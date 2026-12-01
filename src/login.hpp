#pragma once
// "Entrar na PSN": Sony's own sign-in page in a window of LANPlay (WebView2, the Edge engine that
// comes with Windows 11), instead of copying the npsso by hand. Once the person is signed in, the
// page's session cookie (npsso) is read and handed back; the existing logins (presence, internet
// play, the account ID) take it from there. The cookie never leaves this PC except to Sony.
#include <functional>
#include <string>

class LoginWindow {
public:
	/// Opens the window over `owner` (the app's HWND). `done` gets the npsso, or "" when the person
	/// closed the window or WebView2 is missing (`error` then says why). Main thread only.
	static bool open(void *owner, std::function<void(const std::string &npsso, const std::string &error)> done);
	static bool isOpen();
	static void close();
};
