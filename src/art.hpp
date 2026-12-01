#pragma once
// Cover art for the game open on a console, by title ID, like GameArt on the Mac: the icon PSN
// presence points at, else the PlayStation Store's title API, else Sony's metadata server (PS4).
// Downloaded and decoded (Windows Imaging Component) on a worker thread, cached in
// %APPDATA%\Buzato\LANPlay\covers; textures are made on the main thread.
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
	/// Main thread. The cover (nullptr until known); `blurred` gets a tiny copy that, stretched,
	/// is the soft background behind the card.
	SDL_Texture *cover(SDL_Renderer *renderer, const std::string &titleID, SDL_Texture **blurred = nullptr);
	static std::string normalized(const std::string &titleID);

private:
	struct Decoded { int w = 0, h = 0, bw = 0, bh = 0; std::vector<uint8_t> rgba, blur; };
	struct Textures { SDL_Texture *cover = nullptr, *blur = nullptr; };
	void run();
	bool load(const std::string &id, Decoded &out);

	std::thread worker;
	std::mutex lock;
	std::condition_variable wake;
	std::deque<std::string> queue;
	std::map<std::string, std::string> hints;
	std::map<std::string, Decoded> decoded;  // waiting for the main thread
	std::map<std::string, Textures> textures;
	std::map<std::string, bool> requested;
	std::map<std::string, uint64_t> retryAt;
	bool stop = false;
};
