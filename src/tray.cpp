#include "tray.hpp"

#include <windows.h>
#include <shellapi.h>

#include <atomic>

static const UINT kTrayMessage = WM_APP + 41;
static const UINT kCmdShow = 1, kCmdQuit = 2, kCmdPlay = 100;

static HWND window = nullptr;
static NOTIFYICONDATAW icon{};
static std::vector<std::wstring> consoles;
static std::atomic<int> pending{Tray::None}, pendingConsole{-1};
static UINT taskbarCreated = 0;
static std::string forwarded;
static const ULONG_PTR kForwardTag = 0x4C50; // "LP"

static std::wstring wide(const std::string &s) {
	int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
	std::wstring w(n > 0 ? n - 1 : 0, L'\0');
	if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
	return w;
}

static void showMenu() {
	HMENU menu = CreatePopupMenu();
	AppendMenuW(menu, MF_STRING, kCmdShow, L"Abrir o LANPlay");
	for (size_t i = 0; i < consoles.size() && i < 8; i++)
		AppendMenuW(menu, MF_STRING, kCmdPlay + UINT(i), (L"Jogar no " + consoles[i]).c_str());
	AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
	AppendMenuW(menu, MF_STRING, kCmdQuit, L"Sair do LANPlay");
	POINT p;
	GetCursorPos(&p);
	SetForegroundWindow(window); // so the menu closes when clicking elsewhere
	UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON, p.x, p.y, 0, window, nullptr);
	DestroyMenu(menu);
	if (cmd == kCmdShow) pending = Tray::Show;
	else if (cmd == kCmdQuit) pending = Tray::Quit;
	else if (cmd >= kCmdPlay && cmd < kCmdPlay + 8) { pendingConsole = int(cmd - kCmdPlay); pending = Tray::Play; }
}

static LRESULT CALLBACK proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
	if (msg == kTrayMessage) {
		switch (LOWORD(lp)) {
			// NOTIFYICON_VERSION_4: a click is NIN_SELECT, the menu key / right click is WM_CONTEXTMENU only.
			case NIN_SELECT: case NIN_KEYSELECT: case NIN_BALLOONUSERCLICK: pending = Tray::Show; break;
			case WM_CONTEXTMENU: showMenu(); break;
		}
		return 0;
	}
	if (msg == WM_COPYDATA) {
		auto *cd = (COPYDATASTRUCT *)lp;
		if (cd && cd->dwData == kForwardTag && cd->cbData < 4096) {
			forwarded.assign((const char *)cd->lpData, cd->cbData);
			if (forwarded.empty()) forwarded = " ";
			pending = Tray::Show;
		}
		return TRUE;
	}
	if (msg == taskbarCreated && taskbarCreated) { // Explorer restarted: add the icon again, same version
		Shell_NotifyIconW(NIM_ADD, &icon);
		Shell_NotifyIconW(NIM_SETVERSION, &icon);
		return 0;
	}
	return DefWindowProcW(hwnd, msg, wp, lp);
}

bool Tray::create(const char *tooltip) {
	if (window) return true;
	HINSTANCE inst = GetModuleHandleW(nullptr);
	WNDCLASSW wc{};
	wc.lpfnWndProc = proc;
	wc.hInstance = inst;
	wc.lpszClassName = L"LANPlayTray";
	RegisterClassW(&wc);
	// A hidden top-level window (not message-only: those miss the TaskbarCreated broadcast).
	window = CreateWindowExW(0, wc.lpszClassName, L"LANPlay", 0, 0, 0, 0, 0, nullptr, nullptr, inst, nullptr);
	if (!window) return false;
	taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
	icon.cbSize = sizeof(icon);
	icon.hWnd = window;
	icon.uID = 1;
	icon.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP | NIF_SHOWTIP;
	icon.uCallbackMessage = kTrayMessage;
	icon.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
	if (!icon.hIcon) icon.hIcon = LoadIconW(nullptr, (LPCWSTR)IDI_APPLICATION);
	wcsncpy(icon.szTip, wide(tooltip).c_str(), ARRAYSIZE(icon.szTip) - 1);
	if (!Shell_NotifyIconW(NIM_ADD, &icon)) return false;
	icon.uVersion = NOTIFYICON_VERSION_4;
	Shell_NotifyIconW(NIM_SETVERSION, &icon);
	return true;
}

void Tray::destroy() {
	if (!window) return;
	Shell_NotifyIconW(NIM_DELETE, &icon);
	DestroyWindow(window);
	window = nullptr;
}

void Tray::setConsoles(const std::vector<std::string> &names) {
	consoles.clear();
	for (auto &n : names) consoles.push_back(wide(n));
}

void Tray::notify(const std::string &title, const std::string &text) {
	if (!window) return;
	NOTIFYICONDATAW n = icon;
	n.uFlags = NIF_INFO;
	n.dwInfoFlags = NIIF_USER | NIIF_LARGE_ICON;
	n.hBalloonIcon = icon.hIcon;
	wcsncpy(n.szInfoTitle, wide(title).c_str(), ARRAYSIZE(n.szInfoTitle) - 1);
	wcsncpy(n.szInfo, wide(text).c_str(), ARRAYSIZE(n.szInfo) - 1);
	Shell_NotifyIconW(NIM_MODIFY, &n);
}

std::string Tray::takeForwarded() {
	std::string out;
	out.swap(forwarded);
	return out;
}

bool Tray::forwardToRunning(const std::string &args) {
	HWND other = FindWindowW(L"LANPlayTray", nullptr);
	if (!other) return false;
	COPYDATASTRUCT cd{kForwardTag, DWORD(args.size()), (PVOID)args.data()};
	DWORD_PTR result = 0;
	return SendMessageTimeoutW(other, WM_COPYDATA, 0, (LPARAM)&cd, SMTO_ABORTIFHUNG, 3000, &result) != 0;
}

Tray::Action Tray::take(int &console) {
	Action a = Action(pending.exchange(None));
	console = pendingConsole;
	return a;
}

// MARK: - Desktop shortcut

#include <shlobj.h>
#include <shobjidl.h>
#include <objbase.h>

std::string createDesktopShortcut(const std::string &name, const std::string &args, const std::string &description) {
	wchar_t exe[MAX_PATH];
	if (!GetModuleFileNameW(nullptr, exe, MAX_PATH)) return "Não foi possível achar o LANPlay.exe.";
	PWSTR desktop = nullptr;
	if (FAILED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &desktop))) return "Área de trabalho não encontrada.";
	std::wstring link = std::wstring(desktop) + L"\\" + wide(name) + L".lnk";
	CoTaskMemFree(desktop);
	std::wstring dir(exe);
	dir = dir.substr(0, dir.find_last_of(L'\\'));
	HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
	std::string error;
	IShellLinkW *sl = nullptr;
	IPersistFile *pf = nullptr;
	if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&sl)))) error = "O Windows não criou o atalho.";
	if (sl) {
		sl->SetPath(exe);
		sl->SetArguments(wide(args).c_str());
		sl->SetWorkingDirectory(dir.c_str());
		sl->SetDescription(wide(description).c_str());
		sl->SetIconLocation(exe, 0);
		if (FAILED(sl->QueryInterface(IID_PPV_ARGS(&pf))) || FAILED(pf->Save(link.c_str(), TRUE))) error = "Não foi possível salvar o atalho.";
		if (pf) pf->Release();
		sl->Release();
	}
	if (SUCCEEDED(init)) CoUninitialize();
	return error;
}
