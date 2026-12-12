#pragma once
// "Entrar na PSN": Sony's own sign-in page in a window of LANPlay (WebView2, the Edge engine that
// comes with Windows 11), instead of copying the npsso by hand. Once the person is signed in, the
// page's session cookie (npsso) is read (presence, account ID); then the same window opens the Remote
// Play app's own authorize page (the 2.0 one chiaki-ng uses) and catches its code, the only login
// whose token PSN's push-notification server accepts for internet play. Nothing leaves this PC
// except to Sony.
#include <functional>
#include <string>

class LoginWindow {
public:
	/// Opens the window over `owner` (the app's HWND). `done` gets the npsso and the Remote Play code
	/// ("" when the person closed the window before that step), or both "" when the person closed it
	/// first or WebView2 is missing (`error` then says why). Main thread only.
	static bool open(void *owner,
	                 std::function<void(const std::string &npsso, const std::string &remoteCode, const std::string &error)> done);
	static bool isOpen();
	static void close();
};
