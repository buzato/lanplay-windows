#include "crash.hpp"

#include <windows.h>
#include <dbghelp.h>

#include <cstdlib>
#include <exception>

static FILE **logRef = nullptr;
static std::string dumpPath;

static void where(FILE *f, DWORD64 address, const char *prefix) {
	HMODULE module = nullptr;
	char name[MAX_PATH] = "?";
	if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
	                       (LPCSTR)(uintptr_t)address, &module) && module) {
		char path[MAX_PATH];
		if (GetModuleFileNameA(module, path, MAX_PATH)) {
			const char *base = strrchr(path, '\\');
			snprintf(name, sizeof(name), "%s", base ? base + 1 : path);
		}
		fprintf(f, "%s%s+0x%llx\n", prefix, name, (unsigned long long)(address - (DWORD64)(uintptr_t)module));
	} else {
		fprintf(f, "%s0x%llx\n", prefix, (unsigned long long)address);
	}
}

/// The call stack from the faulting context (x64 unwind tables, no symbols needed).
static void stack(FILE *f, CONTEXT ctx) {
	for (int i = 0; i < 40 && ctx.Rip; i++) {
		char prefix[16];
		snprintf(prefix, sizeof(prefix), "  #%02d ", i);
		where(f, ctx.Rip, prefix);
		DWORD64 imageBase = 0;
		PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(ctx.Rip, &imageBase, nullptr);
		if (!fn) { // a leaf function: the return address is on top of the stack
			ctx.Rip = *(DWORD64 *)ctx.Rsp;
			ctx.Rsp += 8;
			continue;
		}
		PVOID handlerData = nullptr;
		DWORD64 establisher = 0;
		RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, ctx.Rip, fn, &ctx, &handlerData, &establisher, nullptr);
	}
}

static void writeDump(EXCEPTION_POINTERS *info) {
	HANDLE file = CreateFileA(dumpPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (file == INVALID_HANDLE_VALUE) return;
	MINIDUMP_EXCEPTION_INFORMATION e{GetCurrentThreadId(), info, FALSE};
	MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), file,
	                  MINIDUMP_TYPE(MiniDumpWithThreadInfo | MiniDumpWithIndirectlyReferencedMemory), info ? &e : nullptr, nullptr, nullptr);
	CloseHandle(file);
}

static LONG WINAPI onCrash(EXCEPTION_POINTERS *info) {
	static volatile LONG once = 0;
	if (InterlockedExchange(&once, 1)) return EXCEPTION_EXECUTE_HANDLER; // a second thread crashing too
	FILE *f = logRef ? *logRef : nullptr;
	if (f) {
		fprintf(f, "\n==== LANPlay travou: exceção 0x%08lx, thread %lu ====\n", info->ExceptionRecord->ExceptionCode, GetCurrentThreadId());
		where(f, (DWORD64)(uintptr_t)info->ExceptionRecord->ExceptionAddress, "em ");
		if (info->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && info->ExceptionRecord->NumberParameters >= 2)
			fprintf(f, "acesso inválido (%s) ao endereço 0x%llx\n", info->ExceptionRecord->ExceptionInformation[0] ? "escrita" : "leitura",
			        (unsigned long long)info->ExceptionRecord->ExceptionInformation[1]);
		fprintf(f, "pilha:\n");
		stack(f, *info->ContextRecord);
		fflush(f);
	}
	writeDump(info);
	if (f) { fprintf(f, "crash.dmp gravado ao lado do log\n"); fflush(f); }
	return EXCEPTION_EXECUTE_HANDLER;
}

static void onTerminate() {
	FILE *f = logRef ? *logRef : nullptr;
	if (f) {
		fprintf(f, "\n==== LANPlay travou: std::terminate (exceção C++ não tratada ou thread destruída ainda rodando) ====\n");
		CONTEXT ctx;
		RtlCaptureContext(&ctx);
		stack(f, ctx);
		fflush(f);
	}
	writeDump(nullptr);
	_exit(3);
}

void installCrashHandler(FILE **log, const std::string &folder) {
	logRef = log;
	dumpPath = folder + "crash.dmp";
	SetUnhandledExceptionFilter(onCrash);
	std::set_terminate(onTerminate);
}
