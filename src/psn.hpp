#pragma once
// The PlayStation app's PSN login (from the npsso cookie), only to read what the account is
// playing: the PS5 no longer tells the network which game is open. Same flow as LANPlay for the
// Mac (PSNAppLogin / PSNPresence). Tokens are kept encrypted with Windows DPAPI (tied to the
// Windows user) in %APPDATA%\Buzato\LANPlay\psn.dat; they are never logged.
#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

/// A game the account has played (PSN game list), for the library.
struct LibraryGame {
	std::string titleID, name, imageURL, platform; // "PS5" / "PS4"
	double lastPlayed = 0;                          // unix seconds
	int minutesPlayed = 0;
	bool owned = false, plus = false;             // on the list of purchases; from PlayStation Plus
};

struct PresenceGame {
	std::string titleID;   // "PPSA01547_00"
	std::string name;
	std::string iconURL;
	std::string platform;  // "PS5" / "PS4"
};

class Psn {
public:
	~Psn();
	void load();
	bool connected();          // false too when PSN no longer accepts the stored login
	bool expiredLogin() const { return expired; }
	/// Blocking (network): call from a worker thread. Returns an error message, empty on success.
	std::string connect(const std::string &pastedNpsso);
	void disconnect();
	void cancel() { stop = true; } // closing: a list being read stops at the next page
	void shutdown();   // stops the poller (before SDL quits)

	/// Polls presence while an account is known: every 30 s, every 60 s during a session (`active` off,
	/// for the game profiles when the game changes mid-session).
	void startPresence(const std::string &accountIDBase64);
	void setActive(bool on) { active = on; }
	void setAccount(const std::string &accountIDBase64);
	bool presence(PresenceGame &out);      // false when not in a game (or unknown)
	/// When presence was last read from PSN (unix seconds; 0: never).
	double presenceAt();
	std::string lastStatus();

	static std::string npssoValue(const std::string &pasted);
	/// Blocking (network): the games the account played, most recent first. False on failure.
	bool library(std::vector<LibraryGame> &out, std::string &error);
	/// Blocking (network, up to ~25 s): asks the PS5 named `console` (or the account's only/first PS5) to
	/// start a game, through PSN like the PlayStation app; works with the console in rest mode too.
	/// Returns an error message, empty when the console reported the game started.
	/// `sent` runs as soon as PSN accepted the command (connecting can start while the console wakes).
	std::string launchTitle(const std::string &titleID, const std::string &console, std::function<void()> sent = {});
	static std::string accountNumber(const std::string &accountIDBase64);

private:
	std::string validToken();  // refreshes when about to expire; empty when not connected
	void save();
	void run();

	std::mutex renewing;       // one renewal at a time: PSN may replace the refresh token with each
	std::atomic<bool> expired{false};
	std::mutex lock;
	std::string access, refresh;
	double expires = 0;        // unix seconds
	std::string account;       // base64
	bool hasGame = false;
	double readAt = 0;
	int failures = 0;
	PresenceGame game;
	std::string status;
	std::atomic<bool> active{true}, stop{false};
	std::thread poller;
};
