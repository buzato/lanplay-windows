#include "wifi.hpp"

#include <SDL3/SDL.h>

#include <windows.h>
#include <wlanapi.h>
#include <powrprof.h>

#include <cstring>

// In powrprof.dll since Vista, missing from mingw's header.
extern "C" {
DWORD WINAPI PowerWriteACValueIndex(HKEY, const GUID *, const GUID *, const GUID *, DWORD);
DWORD WINAPI PowerWriteDCValueIndex(HKEY, const GUID *, const GUID *, const GUID *, DWORD);
DWORD WINAPI PowerGetActiveScheme(HKEY, GUID **);
DWORD WINAPI PowerSetActiveScheme(HKEY, const GUID *);
}

namespace {

// Power plan → Wireless Adapter Settings → Power Saving Mode (0 maximum performance … 3 maximum saving).
const GUID kSubgroup = {0x19cbb8fa, 0x5279, 0x450e, {0x9f, 0xac, 0x8a, 0x3d, 0x5f, 0xed, 0xd0, 0xc1}};
const GUID kPowerSaving = {0x12bbebe6, 0x58d6, 0x4636, {0x95, 0xbb, 0x32, 0x17, 0xef, 0x86, 0x7c, 0x1a}};

struct Saved { GUID scheme; DWORD ac, dc; };

HANDLE streaming = nullptr; // held during the game: media streaming mode and "no background scan" live with it
bool changedPower = false;
Saved before{};

std::string recoveryPath() {
	char *dir = SDL_GetPrefPath("Buzato", "LANPlay");
	std::string p = dir ? std::string(dir) + "wifi-power.bin" : "wifi-power.bin";
	SDL_free(dir);
	return p;
}

void writePower(const Saved &s) {
	PowerWriteACValueIndex(nullptr, &s.scheme, &kSubgroup, &kPowerSaving, s.ac);
	PowerWriteDCValueIndex(nullptr, &s.scheme, &kSubgroup, &kPowerSaving, s.dc);
	GUID *active = nullptr; // a value written to the active plan applies only once it is set again
	if (PowerGetActiveScheme(nullptr, &active) == ERROR_SUCCESS && active) {
		if (IsEqualGUID(*active, s.scheme)) PowerSetActiveScheme(nullptr, &s.scheme);
		LocalFree(active);
	}
}

template <class T> bool queryValue(HANDLE h, const GUID &iface, WLAN_INTF_OPCODE op, T &out) {
	DWORD size = 0;
	PVOID data = nullptr;
	WLAN_OPCODE_VALUE_TYPE type;
	if (WlanQueryInterface(h, &iface, op, nullptr, &size, &data, &type) != ERROR_SUCCESS || !data) return false;
	bool ok = size >= sizeof(T);
	if (ok) memcpy(&out, data, sizeof(T));
	WlanFreeMemory(data);
	return ok;
}

} // namespace

std::string WifiLink::band() const {
	if (mhz) return mhz < 3000 ? "2,4 GHz" : mhz < 5925 ? "5 GHz" : "6 GHz";
	if (channel) return channel <= 14 ? "2,4 GHz" : "5/6 GHz";
	return "";
}

namespace Wifi {

WifiLink query() {
	WifiLink link;
	HANDLE h = nullptr;
	DWORD version = 0;
	if (WlanOpenHandle(2, nullptr, &version, &h) != ERROR_SUCCESS) return link; // no WLAN service: cable only
	PWLAN_INTERFACE_INFO_LIST list = nullptr;
	if (WlanEnumInterfaces(h, nullptr, &list) == ERROR_SUCCESS && list) {
		for (DWORD i = 0; i < list->dwNumberOfItems; i++) {
			const WLAN_INTERFACE_INFO &info = list->InterfaceInfo[i];
			if (info.isState != wlan_interface_state_connected) continue;
			const GUID &g = info.InterfaceGuid;
			link.connected = true;
			ULONG channel = 0;
			if (queryValue(h, g, wlan_intf_opcode_channel_number, channel)) link.channel = int(channel);
			LONG rssi = 0;
			if (queryValue(h, g, wlan_intf_opcode_rssi, rssi) && rssi < 0) link.rssi = int(rssi);
			// Rate, quality and (through the BSS list) the exact frequency. Windows 11 24H2 refuses
			// these to apps without location access: then only channel and signal are known.
			DWORD size = 0;
			PVOID data = nullptr;
			WLAN_OPCODE_VALUE_TYPE type;
			if (WlanQueryInterface(h, &g, wlan_intf_opcode_current_connection, nullptr, &size, &data, &type) == ERROR_SUCCESS && data) {
				auto *c = (WLAN_CONNECTION_ATTRIBUTES *)data;
				const WLAN_ASSOCIATION_ATTRIBUTES &a = c->wlanAssociationAttributes;
				link.quality = int(a.wlanSignalQuality);
				link.rxMbps = int(a.ulRxRate / 1000);
				link.txMbps = int(a.ulTxRate / 1000);
				DOT11_SSID ssid = a.dot11Ssid;
				PWLAN_BSS_LIST bss = nullptr;
				if (WlanGetNetworkBssList(h, &g, &ssid, a.dot11BssType, c->wlanSecurityAttributes.bSecurityEnabled, nullptr, &bss)
				        == ERROR_SUCCESS && bss) {
					for (DWORD k = 0; k < bss->dwNumberOfItems; k++) {
						const WLAN_BSS_ENTRY &e = bss->wlanBssEntries[k];
						if (memcmp(e.dot11Bssid, a.dot11Bssid, sizeof(e.dot11Bssid)) != 0) continue;
						link.mhz = int(e.ulChCenterFrequency / 1000);
						if (!link.rssi && e.lRssi < 0) link.rssi = int(e.lRssi);
						break;
					}
					WlanFreeMemory(bss);
				}
				WlanFreeMemory(data);
			}
			break;
		}
		WlanFreeMemory(list);
	}
	WlanCloseHandle(h, nullptr);
	return link;
}

void beginStreaming() {
	if (streaming) return;
	DWORD version = 0;
	if (WlanOpenHandle(2, nullptr, &version, &streaming) != ERROR_SUCCESS) { streaming = nullptr; return; }
	int tuned = 0;
	PWLAN_INTERFACE_INFO_LIST list = nullptr;
	if (WlanEnumInterfaces(streaming, nullptr, &list) == ERROR_SUCCESS && list) {
		for (DWORD i = 0; i < list->dwNumberOfItems; i++) {
			const WLAN_INTERFACE_INFO &info = list->InterfaceInfo[i];
			if (info.isState != wlan_interface_state_connected) continue;
			BOOL off = FALSE, on = TRUE;
			DWORD scan = WlanSetInterface(streaming, &info.InterfaceGuid, wlan_intf_opcode_background_scan_enabled, sizeof(off), &off, nullptr);
			DWORD media = WlanSetInterface(streaming, &info.InterfaceGuid, wlan_intf_opcode_media_streaming_mode, sizeof(on), &on, nullptr);
			SDL_Log("Wi-Fi: buscas em segundo plano %s, modo de streaming %s", scan == ERROR_SUCCESS ? "desligadas" : "sem mudança",
			        media == ERROR_SUCCESS ? "ligado" : "indisponível");
			tuned++;
		}
		WlanFreeMemory(list);
	}
	if (!tuned) { // on cable: nothing to do
		WlanCloseHandle(streaming, nullptr);
		streaming = nullptr;
		return;
	}
	GUID *active = nullptr;
	if (PowerGetActiveScheme(nullptr, &active) != ERROR_SUCCESS || !active) return;
	Saved s{*active, 0, 0};
	LocalFree(active);
	if (PowerReadACValueIndex(nullptr, &s.scheme, &kSubgroup, &kPowerSaving, &s.ac) != ERROR_SUCCESS
	    || PowerReadDCValueIndex(nullptr, &s.scheme, &kSubgroup, &kPowerSaving, &s.dc) != ERROR_SUCCESS || (!s.ac && !s.dc))
		return; // already at maximum performance (or not readable)
	SDL_SaveFile(recoveryPath().c_str(), &s, sizeof(s)); // first, so a crash still puts it back
	if (PowerWriteACValueIndex(nullptr, &s.scheme, &kSubgroup, &kPowerSaving, 0) == ERROR_SUCCESS
	    && PowerWriteDCValueIndex(nullptr, &s.scheme, &kSubgroup, &kPowerSaving, 0) == ERROR_SUCCESS
	    && PowerSetActiveScheme(nullptr, &s.scheme) == ERROR_SUCCESS) {
		before = s;
		changedPower = true;
		SDL_Log("Wi-Fi: economia de energia do adaptador em desempenho máximo (antes: tomada %lu, bateria %lu)",
		        (unsigned long)s.ac, (unsigned long)s.dc);
	} else {
		writePower(s); // undo a half-applied change
		SDL_RemovePath(recoveryPath().c_str());
		SDL_Log("Wi-Fi: o plano de energia não aceitou a mudança");
	}
}

void endStreaming() {
	if (changedPower) {
		writePower(before);
		SDL_RemovePath(recoveryPath().c_str());
		changedPower = false;
		SDL_Log("Wi-Fi: economia de energia do adaptador como antes");
	}
	if (streaming) { // Windows turns background scans and media streaming mode back as the handle closes
		WlanCloseHandle(streaming, nullptr);
		streaming = nullptr;
	}
}

void recover() {
	std::string path = recoveryPath();
	size_t size = 0;
	void *data = SDL_LoadFile(path.c_str(), &size);
	if (!data) return;
	if (size == sizeof(Saved)) {
		Saved s;
		memcpy(&s, data, sizeof(s));
		writePower(s);
		SDL_Log("Wi-Fi: economia de energia do adaptador posta de volta (a sessão anterior não terminou)");
	}
	SDL_free(data);
	SDL_RemovePath(path.c_str());
}

} // namespace Wifi
