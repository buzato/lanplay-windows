#pragma once
// Automatic updates from Cloudflare R2. The app downloads windows/latest.json and its signature
// (ECDSA P-256, made on the Mac by scripts/publish.sh with a key that never leaves it), and only
// trusts files whose SHA-256 the signed manifest lists. New files are staged in update\ next to
// LANPlay.exe and swapped in when the app restarts or quits: Windows lets a running .exe and a
// loaded DLL be renamed, so no installer is needed.
#include <atomic>
#include <mutex>
#include <string>
#include <thread>

#ifndef LP_BUILD
#define LP_BUILD 0
#endif
#ifndef LP_VERSION
#define LP_VERSION "dev"
#endif

class Updater {
public:
	enum State { Idle, Checking, Downloading, Ready, UpToDate, Failed };

	~Updater();
	/// Checks and downloads in the background.
	void start();
	/// Looks again (LANPlay can stay open for days, in the tray): only when the last check
	/// finished without an update, and not more than once a minute.
	void checkAgain();
	State state() const { return State(stateValue.load()); }
	std::string version();   // the version that is ready (or being downloaded)
	std::string notes();
	std::string error();

	/// Swaps the staged files in. With `relaunch`, starts the new LANPlay.exe (the caller then quits).
	bool apply(bool relaunch);
	/// At startup: removes leftovers of the previous update, and applies one that was fully
	/// downloaded but not yet swapped in. Returns true when the app should quit (it relaunched).
	static bool startup();

private:
	void run();
	std::thread worker;
	std::atomic<int> stateValue{Idle};
	std::mutex lock;
	std::string readyVersion, readyNotes, lastError;
};
