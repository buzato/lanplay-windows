#include "sysmon.hpp"

#include <SDL3/SDL.h>

#include <windows.h>
#include <setupapi.h>
#include <devguid.h>
#include <poclass.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <psapi.h>

#include <algorithm>
#include <string>
#include <vector>

namespace {

/// The first battery's live status through its driver (no admin rights needed).
struct Battery {
	HANDLE handle = INVALID_HANDLE_VALUE;
	ULONG tag = 0;
	ULONG fullCapacity = 0; // mWh

	bool open() {
		HDEVINFO set = SetupDiGetClassDevsW(&GUID_DEVCLASS_BATTERY, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
		if (set == INVALID_HANDLE_VALUE) return false;
		SP_DEVICE_INTERFACE_DATA iface{};
		iface.cbSize = sizeof(iface);
		bool ok = false;
		if (SetupDiEnumDeviceInterfaces(set, nullptr, &GUID_DEVCLASS_BATTERY, 0, &iface)) {
			DWORD size = 0;
			SetupDiGetDeviceInterfaceDetailW(set, &iface, nullptr, 0, &size, nullptr);
			std::vector<uint8_t> buf(size ? size : 1);
			auto *detail = (SP_DEVICE_INTERFACE_DETAIL_DATA_W *)buf.data();
			detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
			if (size && SetupDiGetDeviceInterfaceDetailW(set, &iface, detail, size, nullptr, nullptr)) {
				handle = CreateFileW(detail->DevicePath, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
				                     nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
				DWORD wait = 0, got = 0;
				if (handle != INVALID_HANDLE_VALUE
				    && DeviceIoControl(handle, IOCTL_BATTERY_QUERY_TAG, &wait, sizeof(wait), &tag, sizeof(tag), &got, nullptr) && tag) {
					BATTERY_QUERY_INFORMATION q{};
					q.BatteryTag = tag;
					q.InformationLevel = BatteryInformation;
					BATTERY_INFORMATION info{};
					if (DeviceIoControl(handle, IOCTL_BATTERY_QUERY_INFORMATION, &q, sizeof(q), &info, sizeof(info), &got, nullptr))
						fullCapacity = info.FullChargedCapacity;
					ok = true;
				}
			}
		}
		SetupDiDestroyDeviceInfoList(set);
		if (!ok && handle != INVALID_HANDLE_VALUE) { CloseHandle(handle); handle = INVALID_HANDLE_VALUE; }
		return ok;
	}

	void sample(SystemStats &s) {
		if (handle == INVALID_HANDLE_VALUE) return;
		BATTERY_WAIT_STATUS w{};
		w.BatteryTag = tag;
		BATTERY_STATUS st{};
		DWORD got = 0;
		if (DeviceIoControl(handle, IOCTL_BATTERY_QUERY_STATUS, &w, sizeof(w), &st, sizeof(st), &got, nullptr)) {
			if (st.Rate != BATTERY_UNKNOWN_RATE) {
				LONG rate = LONG(st.Rate); // mW, negative while discharging
				s.batteryWatts = std::abs(rate) / 1000.0;
				if (rate < 0 && st.Capacity != BATTERY_UNKNOWN_CAPACITY)
					s.minutesLeft = int(double(st.Capacity) / double(-rate) * 60.0);
				else if (rate > 0 && fullCapacity && st.Capacity != BATTERY_UNKNOWN_CAPACITY && st.Capacity < fullCapacity)
					s.minutesLeft = int(double(fullCapacity - st.Capacity) / double(rate) * 60.0); // until full
			}
			s.charging = (st.PowerState & BATTERY_CHARGING) != 0;
			s.onBattery = (st.PowerState & BATTERY_DISCHARGING) != 0;
		}
		BATTERY_QUERY_INFORMATION q{};
		q.BatteryTag = tag;
		q.InformationLevel = BatteryTemperature;
		ULONG tenthsKelvin = 0;
		if (DeviceIoControl(handle, IOCTL_BATTERY_QUERY_INFORMATION, &q, sizeof(q), &tenthsKelvin, sizeof(tenthsKelvin), &got, nullptr)
		    && tenthsKelvin > 2000 && tenthsKelvin < 4000)
			s.batteryTempC = tenthsKelvin / 10.0 - 273.15;
	}

	~Battery() { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
};

/// A wildcard performance counter ("\Thermal Zone Information(*)\Temperature"): every instance.
struct Counter {
	PDH_HCOUNTER handle = nullptr;
	bool add(PDH_HQUERY q, const wchar_t *path) { return PdhAddEnglishCounterW(q, path, 0, &handle) == ERROR_SUCCESS; }
	/// Instance name → value.
	std::vector<std::pair<std::wstring, double>> values() {
		std::vector<std::pair<std::wstring, double>> out;
		if (!handle) return out;
		DWORD size = 0, count = 0;
		if (PdhGetFormattedCounterArrayW(handle, PDH_FMT_DOUBLE, &size, &count, nullptr) != PDH_MORE_DATA || !size) return out;
		std::vector<uint8_t> buf(size);
		auto *items = (PDH_FMT_COUNTERVALUE_ITEM_W *)buf.data();
		if (PdhGetFormattedCounterArrayW(handle, PDH_FMT_DOUBLE, &size, &count, items) != ERROR_SUCCESS) return out;
		for (DWORD i = 0; i < count; i++)
			if (items[i].FmtValue.CStatus == PDH_CSTATUS_VALID_DATA || items[i].FmtValue.CStatus == PDH_CSTATUS_NEW_DATA)
				out.push_back({items[i].szName ? items[i].szName : L"", items[i].FmtValue.doubleValue});
		return out;
	}
};

std::string narrow(const std::wstring &w) {
	int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
	std::string s(n > 0 ? n - 1 : 0, '\0');
	if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, s.data(), n, nullptr, nullptr);
	return s;
}

uint64_t fileTime(const FILETIME &f) { return (uint64_t(f.dwHighDateTime) << 32) | f.dwLowDateTime; }

} // namespace

void SystemMonitor::start() {
	if (!worker.joinable()) worker = std::thread([this] { run(); });
}

void SystemMonitor::shutdown() {
	stop = true;
	if (worker.joinable()) worker.join();
}

SystemStats SystemMonitor::read() {
	std::lock_guard<std::mutex> g(lock);
	return latest;
}

void SystemMonitor::run() {
	Battery battery;
	bool hasBattery = battery.open();
	PDH_HQUERY query = nullptr;
	Counter thermalPrecise, thermal, gpu, energy;
	bool pdh = PdhOpenQueryW(nullptr, 0, &query) == ERROR_SUCCESS;
	if (pdh) {
		// "High Precision Temperature" is in tenths of a kelvin; the older one in kelvin.
		if (!thermalPrecise.add(query, L"\\Thermal Zone Information(*)\\High Precision Temperature"))
			thermal.add(query, L"\\Thermal Zone Information(*)\\Temperature");
		gpu.add(query, L"\\GPU Engine(*engtype_3D)\\Utilization Percentage");
		energy.add(query, L"\\Energy Meter(*)\\Power");
		PdhCollectQueryData(query);
	}
	FILETIME idle0{}, kernel0{}, user0{};
	GetSystemTimes(&idle0, &kernel0, &user0);
	bool logged = false;
	while (!stop) {
		for (int i = 0; i < 10 && !stop; i++) SDL_Delay(100);
		if (stop) break;
		SystemStats s;
		int seconds = -1, percent = -1;
		SDL_PowerState power = SDL_GetPowerInfo(&seconds, &percent);
		s.batteryPercent = power == SDL_POWERSTATE_NO_BATTERY || power == SDL_POWERSTATE_UNKNOWN ? -1 : percent;
		s.charging = power == SDL_POWERSTATE_CHARGING;
		s.onBattery = power == SDL_POWERSTATE_ON_BATTERY;
		if (seconds > 0) s.minutesLeft = seconds / 60;
		if (hasBattery) battery.sample(s);

		FILETIME idle, kernel, user;
		if (GetSystemTimes(&idle, &kernel, &user)) {
			uint64_t di = fileTime(idle) - fileTime(idle0);
			uint64_t total = (fileTime(kernel) - fileTime(kernel0)) + (fileTime(user) - fileTime(user0)); // kernel includes idle
			if (total) s.cpuPercent = 100.0 * double(total - di) / double(total);
			idle0 = idle; kernel0 = kernel; user0 = user;
		}
		MEMORYSTATUSEX mem{};
		mem.dwLength = sizeof(mem);
		if (GlobalMemoryStatusEx(&mem)) {
			s.memTotalGB = mem.ullTotalPhys / 1073741824.0;
			s.memUsedGB = (mem.ullTotalPhys - mem.ullAvailPhys) / 1073741824.0;
		}
		PROCESS_MEMORY_COUNTERS pmc{};
		if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) s.appMemMB = pmc.WorkingSetSize / 1048576.0;

		if (pdh && PdhCollectQueryData(query) == ERROR_SUCCESS) {
			for (auto &v : thermalPrecise.values()) if (v.second > 2000) s.thermalC = std::max(s.thermalC, v.second / 10.0 - 273.15);
			for (auto &v : thermal.values()) if (v.second > 200) s.thermalC = std::max(s.thermalC, v.second - 273.15);
			double sum = 0;
			bool any = false;
			for (auto &v : gpu.values()) { sum += v.second; any = true; }
			if (any) s.gpuPercent = std::min(100.0, sum);
			// Energy Meter "Power" is in milliwatts; the package (whole SoC) is the useful one.
			auto meters = energy.values();
			for (auto &v : meters) {
				std::string name = narrow(v.first);
				for (auto &c : name) c = char(tolower((unsigned char)c));
				if (name.find("pkg") != std::string::npos || name.find("package") != std::string::npos || name.find("soc") != std::string::npos)
					s.socWatts = std::max(s.socWatts, v.second / 1000.0);
			}
			if (!logged) {
				logged = true;
				std::string list;
				for (auto &v : meters) list += " " + narrow(v.first) + "=" + std::to_string(int(v.second));
				SDL_Log("Monitor: bateria %s, zonas térmicas %s, GPU %s, medidores de energia:%s",
				        hasBattery ? "sim" : "não", s.thermalC >= 0 ? "sim" : "não", any ? "sim" : "não", list.empty() ? " nenhum" : list.c_str());
			}
		}
		std::lock_guard<std::mutex> g(lock);
		latest = s;
	}
	if (query) PdhCloseQuery(query);
}
