#pragma once
// The PS5 tells the controller which colour its light bar should be (blue by default, the
// player's colour, red when hurt in some games). On the ROG Ally / Ally X that colour goes to the
// RGB rings around the sticks, written straight to the Ally's controller over HID: report 0x5D,
// the same "Aura" commands Handheld Companion sends (B3 colour, B4 apply, B5 set).
//
// (Windows Dynamic Lighting was tried first: Windows ended the app with 0x80073CFB, apparently
// because it only serves packaged apps.)
//
// Writes run on a worker thread: a HID write can block for a moment.
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

class LightBar {
public:
	~LightBar() { shutdown(); }
	void start();
	void shutdown();
	/// 0xRRGGBB: from the console during a session, or a test from the settings.
	void setColor(uint32_t rgb);
	/// End of a session or of a test: the rings go back to `rgb` (the user's colour).
	void restore(uint32_t rgb);
	/// "Ally encontrado", "nenhum Ally"… for the settings screen.
	std::string status();

private:
	void run();
	std::thread worker;
	std::mutex lock;
	std::condition_variable wake;
	bool stop = false, pending = false, full = true, afterRestore = true;
	uint32_t color = 0, shown = 0xFFFFFFFF;
	std::string state = "ainda não usado";
};
