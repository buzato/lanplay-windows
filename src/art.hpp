#pragma once
// Cover art for the game open on a console, by title ID, like GameArt on the Mac: the icon PSN
// presence points at, else the PlayStation Store's title API, else Sony's metadata server (PS4).
// Downloaded and decoded (Windows Imaging Component) on a worker thread, cached in
// %APPDATA%\Buzato\LANPlay\covers; textures are made on the main thread.
#include "ui.hpp"

#include <SDL3/SDL.h>

#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

class GameArt {
public:
	~GameArt();
	void start();
	void shutdown();   // stops the worker (before SDL quits)
	/// Presence knows the official icon: try it first.
	void hint(const std::string &titleID, const std::string &url);
	/// Main thread, once per frame before drawing: frees the textures that left the screen a while ago.
	void frame();
	/// Main thread. The cover, card-sized (nullptr until known).
	SDL_Texture *cover(SDL_Renderer *renderer, const std::string &titleID);
	/// Main thread. The cover big enough to light the whole screen; the card-sized one while it loads.
	SDL_Texture *hero(SDL_Renderer *renderer, const std::string &titleID);
	/// The cover's colours; false until known.
	bool palette(const std::string &titleID, ui::Palette &out);
	static std::string normalized(const std::string &titleID);

private:
	struct Decoded { int w = 0, h = 0; std::vector<uint8_t> rgba; ui::Palette palette; };
	struct Texture { SDL_Texture *texture = nullptr; uint64_t used = 0; };
	void run();
	bool load(const std::string &id, Decoded &out);
	static SDL_Texture *upload(SDL_Renderer *renderer, const Decoded &d);
	SDL_Texture *coverLocked(SDL_Renderer *renderer, const std::string &id);

	std::thread worker;
	std::mutex lock;
	std::condition_variable wake;
	std::deque<std::string> queue;
	std::map<std::string, std::string> hints;
	std::map<std::string, Decoded> decoded;  // waiting for the main thread
	std::map<std::string, Texture> textures;
	std::map<std::string, ui::Palette> palettes;
	// The big copies: read again from the file the cover left on disk.
	std::deque<std::string> heroQueue;
	std::map<std::string, Decoded> heroDecoded;
	std::map<std::string, Texture> heroes;
	std::map<std::string, bool> heroRequested;
	uint64_t tick = 1;
	std::map<std::string, bool> requested;
	std::map<std::string, uint64_t> retryAt;
	bool stop = false;
};
