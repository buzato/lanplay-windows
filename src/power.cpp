#include "power.hpp"

#include <SDL3/SDL.h>

#include <windows.h>

#include <cstring>

namespace {

const DWORD kControl = 0x0022240C;
const uint32_t kDSTS = 0x53545344, kDEVS = 0x53564544; // "DSTS" (get), "DEVS" (set), little-endian
const uint32_t kPerformanceMode = 0x00120075;

/// One ATKACPI call: method, then the argument length, then the arguments; 16 bytes come back.
bool call(uint32_t method, uint32_t device, uint32_t value, int32_t &result) {
	HANDLE h = CreateFileW(L"\\\\.\\ATKACPI", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
	                       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (h == INVALID_HANDLE_VALUE) return false;
	uint8_t in[16] = {}, out[16] = {};
	uint32_t len = 8;
	memcpy(in, &method, 4);
	memcpy(in + 4, &len, 4);
	memcpy(in + 8, &device, 4);
	memcpy(in + 12, &value, 4);
	DWORD got = 0;
	BOOL ok = DeviceIoControl(h, kControl, in, sizeof(in), out, sizeof(out), &got, nullptr);
	CloseHandle(h);
	memcpy(&result, out, 4);
	return ok != 0;
}

} // namespace

namespace AllyPower {

int get() {
	int32_t r = 0;
	if (!call(kDSTS, kPerformanceMode, 0, r)) return -1;
	int v = r - 65536; // "present" flag in bit 16
	return v >= 0 && v <= 4 ? v : -1;
}

bool set(int mode) {
	int32_t r = -1;
	bool ok = call(kDEVS, kPerformanceMode, uint32_t(mode), r);
	SDL_Log("Modo do Ally: %s (%s)", name(mode), ok ? "aplicado" : "ATKACPI indisponível");
	return ok;
}

const char *name(int mode) {
	switch (mode) {
		case Performance: return "Desempenho";
		case Turbo: return "Turbo";
		case Silent: return "Silencioso";
		default: return "?";
	}
}

} // namespace AllyPower
