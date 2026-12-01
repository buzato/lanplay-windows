#include "lights.hpp"

#include <SDL3/SDL.h>

#include <windows.h>
#include <setupapi.h>
extern "C" {
#include <hidsdi.h>
#include <hidpi.h>
}

#include <cstring>
#include <vector>

namespace {

const USHORT kAsus = 0x0B05;
const USHORT kAllyProducts[] = {0x1ABE, 0x1B4C}; // ROG Ally, ROG Ally X
const UCHAR kAura = 0x5D;                         // the Ally's lighting report

struct Device {
	HANDLE handle = INVALID_HANDLE_VALUE;
	USHORT outputLength = 0, featureLength = 0;
	USHORT product = 0;
};

/// The Ally's HID interface that answers the lighting report (Handheld Companion picks it the same way).
Device findAura() {
	Device found;
	GUID hid;
	HidD_GetHidGuid(&hid);
	HDEVINFO set = SetupDiGetClassDevsW(&hid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
	if (set == INVALID_HANDLE_VALUE) return found;
	SP_DEVICE_INTERFACE_DATA iface{};
	iface.cbSize = sizeof(iface);
	for (DWORD i = 0; found.handle == INVALID_HANDLE_VALUE && SetupDiEnumDeviceInterfaces(set, nullptr, &hid, i, &iface); i++) {
		DWORD size = 0;
		SetupDiGetDeviceInterfaceDetailW(set, &iface, nullptr, 0, &size, nullptr);
		if (!size) continue;
		std::vector<uint8_t> buf(size);
		auto *detail = (SP_DEVICE_INTERFACE_DETAIL_DATA_W *)buf.data();
		detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
		if (!SetupDiGetDeviceInterfaceDetailW(set, &iface, detail, size, nullptr, nullptr)) continue;
		HANDLE h = CreateFileW(detail->DevicePath, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
		                       OPEN_EXISTING, 0, nullptr);
		if (h == INVALID_HANDLE_VALUE) continue;
		HIDD_ATTRIBUTES attrs{};
		attrs.Size = sizeof(attrs);
		bool ally = false;
		if (HidD_GetAttributes(h, &attrs) && attrs.VendorID == kAsus)
			for (USHORT p : kAllyProducts) if (attrs.ProductID == p) ally = true;
		PHIDP_PREPARSED_DATA pre = nullptr;
		HIDP_CAPS caps{};
		if (ally && HidD_GetPreparsedData(h, &pre)) {
			HidP_GetCaps(pre, &caps);
			HidD_FreePreparsedData(pre);
		}
		if (ally && caps.FeatureReportByteLength >= 64) {
			std::vector<uint8_t> probe(caps.FeatureReportByteLength, 0);
			probe[0] = kAura;
			if (HidD_GetFeature(h, probe.data(), ULONG(probe.size()))) {
				found.handle = h;
				found.outputLength = caps.OutputReportByteLength;
				found.featureLength = caps.FeatureReportByteLength;
				found.product = attrs.ProductID;
				continue;
			}
		}
		CloseHandle(h);
	}
	SetupDiDestroyDeviceInfoList(set);
	return found;
}

/// One lighting message, padded to the report length: an output report like Handheld Companion
/// (WriteFile), a feature report when the interface has no output report or refuses it.
bool send(const Device &d, const std::vector<uint8_t> &message) {
	if (d.outputLength >= message.size()) {
		std::vector<uint8_t> buf(d.outputLength, 0);
		std::memcpy(buf.data(), message.data(), message.size());
		DWORD written = 0;
		if (WriteFile(d.handle, buf.data(), DWORD(buf.size()), &written, nullptr)) return true;
	}
	if (d.featureLength >= message.size()) {
		std::vector<uint8_t> buf(d.featureLength, 0);
		std::memcpy(buf.data(), message.data(), message.size());
		return HidD_SetFeature(d.handle, buf.data(), ULONG(buf.size())) != 0;
	}
	return false;
}

/// B3: a static colour for one zone (0 = all; 1–4 = the two halves of each ring).
std::vector<uint8_t> colorMessage(uint8_t zone, uint32_t rgb) {
	std::vector<uint8_t> m(17, 0);
	m[0] = kAura;
	m[1] = 0xB3;
	m[2] = zone;
	m[3] = 0;                         // solid colour
	m[4] = uint8_t(rgb >> 16);
	m[5] = uint8_t(rgb >> 8);
	m[6] = uint8_t(rgb);
	m[7] = 0xEB;                      // speed (unused for a solid colour)
	m[8] = 0;                         // direction
	m[9] = 0;
	m[10] = m[4]; m[11] = m[5]; m[12] = m[6]; // second colour: the same
	return m;
}

} // namespace

void LightBar::start() {
	if (!worker.joinable()) worker = std::thread([this] { run(); });
}

void LightBar::shutdown() {
	{
		std::lock_guard<std::mutex> g(lock);
		stop = true;
	}
	wake.notify_all();
	if (worker.joinable()) worker.join();
}

void LightBar::setColor(uint32_t rgb) {
	{
		std::lock_guard<std::mutex> g(lock);
		color = rgb & 0xFFFFFF;
		if (afterRestore) { full = true; afterRestore = false; } // the first colour of a session sets the mode too
		pending = true;
	}
	wake.notify_one();
}

void LightBar::restore(uint32_t rgb) {
	{
		std::lock_guard<std::mutex> g(lock);
		color = rgb & 0xFFFFFF;
		full = true;   // with apply + set: the colour stays after LANPlay
		afterRestore = true;
		pending = true;
	}
	wake.notify_one();
}

std::string LightBar::status() {
	std::lock_guard<std::mutex> g(lock);
	return state;
}

void LightBar::run() {
	Device d;
	bool searched = false;
	while (true) {
		uint32_t rgb;
		bool complete;
		{
			std::unique_lock<std::mutex> g(lock);
			wake.wait(g, [&] { return stop || pending; });
			if (stop) break;
			pending = false;
			rgb = color;
			complete = full;
			full = false;
			if (!complete && rgb == shown) continue;
		}
		if (d.handle == INVALID_HANDLE_VALUE && !searched) {
			d = findAura();
			searched = true;
			std::string s = d.handle == INVALID_HANDLE_VALUE ? "controle do ROG Ally não encontrado"
			              : d.product == 0x1B4C ? "ROG Ally X encontrado" : "ROG Ally encontrado";
			SDL_Log("Luzes: %s (saída %u, recurso %u bytes)", s.c_str(), d.outputLength, d.featureLength);
			std::lock_guard<std::mutex> g(lock);
			state = s;
		}
		if (d.handle == INVALID_HANDLE_VALUE) continue;
		bool ok;
		if (complete) {
			// Like Handheld Companion's ApplyColor: every zone, then apply (B4) and set (B5).
			ok = send(d, colorMessage(0, rgb)) && send(d, {kAura, 0xB4}) && send(d, {kAura, 0xB5, 0, 0, 0});
		} else {
			// In-game changes, like its fast path: the four zones, no apply/set (nothing saved).
			ok = true;
			for (uint8_t zone = 1; zone <= 4; zone++) ok = send(d, colorMessage(zone, rgb)) && ok;
		}
		std::lock_guard<std::mutex> g(lock);
		if (ok) shown = rgb;
		else if (state.find("falhou") == std::string::npos) {
			state += " · a escrita falhou";
			SDL_Log("Luzes: a escrita no controle falhou (erro %lu)", GetLastError());
		}
	}
	if (d.handle != INVALID_HANDLE_VALUE) CloseHandle(d.handle);
}
