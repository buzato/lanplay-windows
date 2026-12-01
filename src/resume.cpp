#include "resume.hpp"

#include <SDL3/SDL.h>

#include <windows.h>

#include <atomic>

namespace {

// From powrprof (Windows 8+), loaded at run time: mingw's header lacks the parameter struct.
struct NotifyParams {
	ULONG(CALLBACK *callback)(PVOID context, ULONG type, PVOID setting);
	PVOID context;
};
typedef DWORD(WINAPI *RegisterFn)(DWORD flags, HANDLE recipient, PVOID *handle);
typedef DWORD(WINAPI *UnregisterFn)(PVOID handle);
const DWORD kDeviceNotifyCallback = 2;

std::atomic<bool> resumed{false};
NotifyParams params{};
PVOID registration = nullptr;
HMODULE powrprof = nullptr;
ULONGLONG lastBias = 0;
bool haveBias = false;

ULONG CALLBACK onPower(PVOID, ULONG type, PVOID) {
	if (type == PBT_APMSUSPEND) SDL_Log("Windows: entrando em repouso");
	else if (type == PBT_APMRESUMEAUTOMATIC || type == PBT_APMRESUMESUSPEND) {
		if (!resumed.exchange(true)) SDL_Log("Windows: saiu do repouso");
	}
	return 0;
}

/// Milliseconds the machine has spent asleep since it started (the tick count runs through sleep,
/// the unbiased interrupt time does not).
ULONGLONG sleepBias() {
	ULONGLONG unbiased = 0;
	if (!QueryUnbiasedInterruptTime(&unbiased)) return 0;
	ULONGLONG ticks = GetTickCount64(), awake = unbiased / 10000;
	return ticks > awake ? ticks - awake : 0;
}

} // namespace

namespace Resume {

void start() {
	lastBias = sleepBias();
	haveBias = true;
	powrprof = LoadLibraryW(L"powrprof.dll");
	auto reg = powrprof ? (RegisterFn)(void *)GetProcAddress(powrprof, "PowerRegisterSuspendResumeNotification") : nullptr;
	if (!reg) { SDL_Log("Repouso: aviso do Windows indisponível (só o relógio)"); return; }
	params.callback = onPower;
	params.context = nullptr;
	DWORD r = reg(kDeviceNotifyCallback, &params, &registration);
	if (r != ERROR_SUCCESS) { registration = nullptr; SDL_Log("Repouso: registro falhou (%lu)", (unsigned long)r); }
}

void stop() {
	if (registration && powrprof) {
		auto unreg = (UnregisterFn)(void *)GetProcAddress(powrprof, "PowerUnregisterSuspendResumeNotification");
		if (unreg) unreg(registration);
	}
	registration = nullptr;
}

bool takeResumed() {
	ULONGLONG bias = sleepBias();
	bool jumped = haveBias && bias > lastBias + 2000;
	if (jumped) SDL_Log("Windows: dormiu por %llu s", (unsigned long long)((bias - lastBias) / 1000));
	lastBias = bias;
	haveBias = true;
	bool notified = resumed.exchange(false);
	return notified || jumped;
}

} // namespace Resume
