#pragma once
// Internet play: the Remote Play app's PSN login (from the same npsso the presence login uses),
// like PSNAccount / PSNSession on the Mac. Its token lets the bridge reach the console through
// PSN (holepunching) and also tells the account ID needed for pairing. Tokens are kept with
// Windows DPAPI in %APPDATA%\Buzato\LANPlay\psn-remote.dat and never logged.
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <vector>

struct Console;

class PsnRemote {
public:
	void load();
	bool connected();
	/// Blocking (network). Returns an error message, empty on success.
	std::string connect(const std::string &pastedNpsso);
	/// Blocking: finishes the login with the code from the Remote Play app's own sign-in (the 2.0
	/// authorize page, as chiaki-ng): the only token PSN's push-notification server accepts.
	std::string connectWithCode(const std::string &code);
	void disconnect();
	/// The account ID (8 bytes, base64) the login reported; empty when unknown.
	std::string accountID();

	/// Blocking: an access token valid for a few more minutes (refreshed when needed); empty on failure.
	std::string validToken();
	/// Blocking: the console's PSN device id (32 bytes) by its name, or the only console on the account.
	bool deviceID(const Console &console, const std::string &token, uint8_t out[32], std::string &error);

private:
	void save(); // caller holds `lock`
	std::string finishLogin(const std::string &code, bool viaV3);
	std::mutex lock;
	std::string access, refresh, account;
	double expires = 0;
	bool v3 = false; // the tokens came from the v3 (npsso) login: refreshed there first
	std::map<std::string, std::vector<uint8_t>> duids; // by nickname, for this run
};
