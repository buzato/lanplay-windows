#include "login.hpp"

#include <SDL3/SDL.h>

#include <windows.h>
#include <objbase.h>
#include "WebView2.h"

#include <cwchar>
#include <random>
#include <string>

namespace {

// IIDs used with QueryInterface (WebView2Guid.lib is MSVC-only).
const IID IID_WebView2_2 = {0x9E8F0CF8, 0xE670, 0x4B5E, {0xB2, 0xBC, 0x73, 0xE0, 0x61, 0xE3, 0x18, 0x4C}};

// The PlayStation app's sign-in (same client as the presence login). After signing in, Sony
// redirects to the app's own scheme; by then the npsso cookie is set, which is all LANPlay needs.
const wchar_t *kSignIn =
	L"https://ca.account.sony.com/api/authz/v3/oauth/authorize?access_type=offline"
	L"&client_id=09515159-7237-4370-9b40-3806e67c0891"
	L"&redirect_uri=com.scee.psxandroid.scecompcall%3A%2F%2Fredirect&response_type=code"
	L"&scope=psn%3Amobile.v2.core%20psn%3Aclientapp&service_entity=urn%3Aservice-entity%3Apsn"
	L"&smcid=psapp%3Asignin&prompt=login";

// Then the Remote Play app's own authorize page (as chiaki-ng), already signed in: it redirects to
// kRemoteRedirect with the code. No prompt=always, so the Sony session just made is reused.
const wchar_t *kRemotePlay =
	L"https://auth.api.sonyentertainmentnetwork.com/2.0/oauth/authorize?service_entity=urn%3Aservice-entity%3Apsn"
	L"&response_type=code&client_id=ba495a24-818c-472b-b12d-ff231c1b5745"
	L"&redirect_uri=https%3A%2F%2Fremoteplay.dl.playstation.net%2Fremoteplay%2Fredirect"
	L"&scope=psn%3Aclientapp%20referenceDataService%3AcountryConfig.read%20pushNotification%3AwebSocket.desktop.connect"
	L"%20sessionManager%3AremotePlaySession.system.update"
	L"&request_locale=pt_BR&ui=pr&service_logo=ps&layout_type=popup&smcid=remoteplay&PlatformPrivacyWs1=minimal";
const wchar_t *kRemoteRedirect = L"https://remoteplay.dl.playstation.net/remoteplay/redirect";

/// A client device id for the authorize page, like chiaki-ng's psnLoginUrl
/// (chiaki_holepunch_generate_client_device_uid): without it the token reads the push server's
/// address, but the push-notification WebSocket answers 403 and internet play cannot start.
std::wstring clientDuid() {
	std::random_device random;
	wchar_t out[64] = L"0000000700410080";
	size_t at = wcslen(out);
	for (int i = 0; i < 16; i++) at += swprintf(out + at, 64 - at, L"%02x", unsigned(random() & 0xff));
	return out;
}

/// A COM callback from a lambda. QueryInterface answers for any IID: WebView2 only asks for the
/// handler interface it is passing the object as.
template <typename Interface, typename... Args> class Callback : public Interface {
public:
	explicit Callback(std::function<HRESULT(Args...)> fn) : fn(std::move(fn)) {}
	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void **out) override { *out = this; AddRef(); return S_OK; }
	ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&refs); }
	ULONG STDMETHODCALLTYPE Release() override {
		LONG r = InterlockedDecrement(&refs);
		if (!r) delete this;
		return r;
	}
	HRESULT STDMETHODCALLTYPE Invoke(Args... args) override { return fn(args...); }

private:
	virtual ~Callback() = default;
	LONG refs = 1;
	std::function<HRESULT(Args...)> fn;
};

template <typename T> struct NoDeduce { using type = T; };
template <typename Interface, typename... Args>
Interface *make(typename NoDeduce<std::function<HRESULT(Args...)>>::type fn) { // Args given explicitly, lambda converts
	return new Callback<Interface, Args...>(std::move(fn));
}

struct State {
	HWND window = nullptr;
	ICoreWebView2Controller *controller = nullptr;
	ICoreWebView2 *webview = nullptr;
	std::function<void(const std::string &, const std::string &, const std::string &)> done;
	bool finished = false;
	bool checking = false;
	bool remoteStep = false; // the npsso is in: now on the Remote Play authorize page
	std::string npsso;   // found: the next step starts from the window's own message, not inside a WebView2 callback
	std::string code;    // the Remote Play code
};
State *current = nullptr;

std::string narrow(const wchar_t *w) {
	if (!w) return "";
	int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
	std::string s(n > 0 ? n - 1 : 0, '\0');
	if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
	return s;
}

// By value: callers pass fields of the State this deletes.
void finish(std::string npsso, std::string code, std::string error) {
	State *s = current;
	if (!s || s->finished) return;
	s->finished = true;
	auto done = s->done;
	if (s->controller) { s->controller->Close(); s->controller->Release(); s->controller = nullptr; }
	if (s->webview) { s->webview->Release(); s->webview = nullptr; }
	if (s->window) { HWND w = s->window; s->window = nullptr; DestroyWindow(w); }
	current = nullptr;
	delete s;
	if (done) done(npsso, code, error);
}

/// After each page: is the npsso cookie there yet (the person finished signing in)?
void checkCookie() {
	State *s = current;
	if (!s || !s->webview || s->checking) return;
	ICoreWebView2_2 *two = nullptr;
	if (FAILED(s->webview->QueryInterface(IID_WebView2_2, (void **)&two)) || !two) return;
	ICoreWebView2CookieManager *cookies = nullptr;
	two->get_CookieManager(&cookies);
	two->Release();
	if (!cookies) return;
	s->checking = true;
	cookies->GetCookies(L"https://ca.account.sony.com/api", make<ICoreWebView2GetCookiesCompletedHandler, HRESULT, ICoreWebView2CookieList *>(
		[](HRESULT hr, ICoreWebView2CookieList *list) -> HRESULT {
			if (current) current->checking = false;
			if (FAILED(hr) || !list || !current) return S_OK;
			UINT count = 0;
			list->get_Count(&count);
			for (UINT i = 0; i < count; i++) {
				ICoreWebView2Cookie *c = nullptr;
				if (FAILED(list->GetValueAtIndex(i, &c)) || !c) continue;
				LPWSTR name = nullptr, value = nullptr;
				c->get_Name(&name);
				c->get_Value(&value);
				std::string n = narrow(name), v = narrow(value);
				CoTaskMemFree(name);
				CoTaskMemFree(value);
				c->Release();
				if (n == "npsso" && v.size() >= 32 && current->npsso.empty()) {
					SDL_Log("Login PSN: sessão da Sony recebida");
					current->npsso = v;
					PostMessageW(current->window, WM_APP + 2, 0, 0);
					return S_OK;
				}
			}
			return S_OK;
		}));
	cookies->Release();
}

LRESULT CALLBACK proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
	switch (msg) {
		case WM_SIZE:
			if (current && current->controller) {
				RECT r;
				GetClientRect(hwnd, &r);
				current->controller->put_Bounds(r);
			}
			return 0;
		case WM_CLOSE: // closed after the first step: presence still works, internet play does not
			if (current) {
				if (!current->npsso.empty() && current->code.empty()) SDL_Log("Login PSN: janela fechada antes de liberar o Remote Play");
				finish(current->npsso, current->code, "");
			}
			return 0;
		case WM_APP + 1:
			if (current) finish(current->npsso, current->code, "");
			return 0;
		case WM_APP + 2: // signed in: now ask for the Remote Play code with the same session
			if (current && current->webview && !current->remoteStep) {
				current->remoteStep = true;
				SetWindowTextW(hwnd, L"Liberando o Remote Play — LANPlay");
				current->webview->Navigate((std::wstring(kRemotePlay) + L"&duid=" + clientDuid()).c_str());
			}
			return 0;
	}
	return DefWindowProcW(hwnd, msg, wp, lp);
}

using CreateEnvironment = HRESULT(STDAPICALLTYPE *)(PCWSTR, PCWSTR, ICoreWebView2EnvironmentOptions *,
                                                    ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler *);

} // namespace

bool LoginWindow::isOpen() { return current != nullptr; }

void LoginWindow::close() { finish("", "", ""); }

bool LoginWindow::open(void *owner, std::function<void(const std::string &, const std::string &, const std::string &)> done) {
	if (current) return true;
	// WebView2Loader.dll ships next to LANPlay.exe; the WebView2 runtime itself comes with Windows 11.
	HMODULE loader = LoadLibraryW(L"WebView2Loader.dll");
	auto create = loader ? (CreateEnvironment)(void *)GetProcAddress(loader, "CreateCoreWebView2EnvironmentWithOptions") : nullptr;
	if (!create) { done("", "", "O WebView2Loader.dll não está junto do LANPlay."); return false; }
	CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED); // the UI thread; harmless if already initialized

	HINSTANCE inst = GetModuleHandleW(nullptr);
	WNDCLASSW wc{};
	wc.lpfnWndProc = proc;
	wc.hInstance = inst;
	wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
	wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
	wc.lpszClassName = L"LANPlayLogin";
	wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
	RegisterClassW(&wc);
	// Over the app, most of the screen (the Ally's touchscreen and touch keyboard work in it).
	HWND parent = (HWND)owner;
	RECT area;
	HMONITOR mon = MonitorFromWindow(parent, MONITOR_DEFAULTTOPRIMARY);
	MONITORINFO mi{sizeof(mi)};
	GetMonitorInfoW(mon, &mi);
	area = mi.rcWork;
	int w = (area.right - area.left) * 85 / 100, h = (area.bottom - area.top) * 90 / 100;
	HWND hwnd = CreateWindowExW(WS_EX_TOPMOST, wc.lpszClassName, L"Entrar na PSN — LANPlay", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
	                            area.left + ((area.right - area.left) - w) / 2, area.top + ((area.bottom - area.top) - h) / 2, w, h,
	                            parent, nullptr, inst, nullptr);
	if (!hwnd) { done("", "", "Não foi possível abrir a janela de login."); return false; }
	current = new State;
	current->window = hwnd;
	current->done = std::move(done);

	wchar_t data[MAX_PATH];
	char *pref = SDL_GetPrefPath("Buzato", "LANPlay");
	MultiByteToWideChar(CP_UTF8, 0, (std::string(pref ? pref : "") + "webview").c_str(), -1, data, MAX_PATH);
	SDL_free(pref);

	HRESULT hr = create(nullptr, data, nullptr,
		make<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler, HRESULT, ICoreWebView2Environment *>(
			[hwnd](HRESULT result, ICoreWebView2Environment *env) -> HRESULT {
				if (!current || current->window != hwnd) return S_OK;
				if (FAILED(result) || !env) { finish("", "", "O WebView2 não está instalado neste Windows."); return S_OK; }
				env->CreateCoreWebView2Controller(hwnd, make<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler, HRESULT, ICoreWebView2Controller *>(
					[hwnd](HRESULT result, ICoreWebView2Controller *controller) -> HRESULT {
						if (!current || current->window != hwnd) return S_OK;
						if (FAILED(result) || !controller) { finish("", "", "Não foi possível iniciar o WebView2."); return S_OK; }
						controller->AddRef();
						current->controller = controller;
						controller->get_CoreWebView2(&current->webview);
						RECT r;
						GetClientRect(hwnd, &r);
						controller->put_Bounds(r);
						ICoreWebView2 *web = current->webview;
						if (!web) { finish("", "", "Não foi possível iniciar o WebView2."); return S_OK; }
						// Start signed out, so any account can be chosen.
						ICoreWebView2_2 *two = nullptr;
						if (SUCCEEDED(web->QueryInterface(IID_WebView2_2, (void **)&two)) && two) {
							ICoreWebView2CookieManager *cookies = nullptr;
							two->get_CookieManager(&cookies);
							if (cookies) { cookies->DeleteAllCookies(); cookies->Release(); }
							two->Release();
						}
						EventRegistrationToken token;
						web->add_NavigationCompleted(make<ICoreWebView2NavigationCompletedEventHandler, ICoreWebView2 *,
						                                  ICoreWebView2NavigationCompletedEventArgs *>(
							[](ICoreWebView2 *, ICoreWebView2NavigationCompletedEventArgs *) -> HRESULT {
								if (current && !current->remoteStep) checkCookie();
								return S_OK;
							}), &token);
						// The redirect to the PlayStation app's scheme ends the sign-in: never leave the page for it.
						web->add_NavigationStarting(make<ICoreWebView2NavigationStartingEventHandler, ICoreWebView2 *,
						                                 ICoreWebView2NavigationStartingEventArgs *>(
							[](ICoreWebView2 *, ICoreWebView2NavigationStartingEventArgs *args) -> HRESULT {
								LPWSTR uri = nullptr;
								args->get_Uri(&uri);
								bool ours = uri && wcsncmp(uri, L"com.scee.psxandroid.scecompcall:", 32) == 0;
								bool remote = uri && wcsncmp(uri, kRemoteRedirect, wcslen(kRemoteRedirect)) == 0;
								std::string target = remote ? narrow(uri) : "";
								CoTaskMemFree(uri);
								if (ours) { args->put_Cancel(TRUE); if (current && !current->remoteStep) checkCookie(); }
								if (remote && current) {
									args->put_Cancel(TRUE);
									size_t at = target.find("?code=");
									if (at == std::string::npos) at = target.find("&code=");
									if (at != std::string::npos) {
										std::string code = target.substr(at + 6);
										current->code = code.substr(0, code.find('&'));
										SDL_Log("Login PSN: Remote Play liberado");
									} else {
										size_t err = target.find("error=");
										std::string e = err == std::string::npos ? "sem código" : target.substr(err + 6);
										SDL_Log("Login PSN: o Remote Play não foi liberado (%s)", e.substr(0, e.find('&')).c_str());
									}
									PostMessageW(current->window, WM_APP + 1, 0, 0);
								}
								return S_OK;
							}), &token);
						web->Navigate(kSignIn);
						return S_OK;
					}));
				return S_OK;
			}));
	if (FAILED(hr)) { finish("", "", "O WebView2 não está instalado neste Windows."); return false; }
	return true;
}
