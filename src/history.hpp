#pragma once
// Past sessions (%APPDATA%\Buzato\LANPlay\history.json), newest first, for "Última sessão" and
// the history screen with time per game.
#include "wifi.hpp"

#include <string>
#include <vector>

struct SessionRecord {
	std::string console, game, titleID;
	double start = 0;          // unix seconds
	int seconds = 0;
	double rttMs = 0, localMs = 0, mbps = 0;
};

struct GameTotal { std::string name, titleID; int seconds = 0, sessions = 0; double last = 0; };

struct History {
	std::vector<SessionRecord> records;
	void load();
	void add(const SessionRecord &r);
	std::vector<GameTotal> totals() const;
};

/// The network to the console, measured off the main thread every few seconds.
class NetworkProbe {
public:
	~NetworkProbe();
	void start();
	void shutdown();
	void setHost(const std::string &host);
	/// "Wi-Fi", "Cabo" or "" (unknown) and the last ping in ms (< 0 when no answer).
	void read(std::string &link, double &pingMs);
	/// The Wi-Fi link (band, channel, signal), refreshed with the ping.
	WifiLink wifi();
private:
	void run();
	struct Impl;
	Impl *impl = nullptr;
};
