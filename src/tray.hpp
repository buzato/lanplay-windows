#pragma once
// The icon in the Windows notification area, its menu, and Windows notifications (balloons,
// which Windows 10/11 show as toasts). Runs on the main thread: SDL's message pump also delivers
// this window's messages.
#include <string>
#include <vector>

class Tray {
public:
	enum Action { None, Show, Play, Quit };
	bool create(const char *tooltip);
	void destroy();
	/// Consoles listed as "Jogar <name>" in the menu.
	void setConsoles(const std::vector<std::string> &names);
	void notify(const std::string &title, const std::string &text);
	/// What the user picked since the last call; `console` is the index for Play.
	Action take(int &console);
	/// Arguments a second LANPlay.exe forwarded to this one (then it quit); empty when none.
	std::string takeForwarded();
	/// When LANPlay already runs: hands it `args` (it shows itself) and returns true.
	static bool forwardToRunning(const std::string &args);
};

/// A shortcut on the desktop that starts LANPlay with `args` ("--jogar ..."), for Armoury Crate
/// or Steam. Returns an error message, empty on success.
std::string createDesktopShortcut(const std::string &name, const std::string &args, const std::string &description);
