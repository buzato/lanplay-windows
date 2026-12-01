#pragma once
// The Ally's Wi-Fi during a game, the way Moonlight and Steam Link tune it:
// - media streaming mode on and background scans off. Both last only while LANPlay holds its WLAN
//   handle, so Windows undoes them by itself when the game ends or the app dies;
// - the adapter's power saving at "maximum performance" in the active power plan (on battery it is
//   usually "medium", which wakes the radio late and gives latency spikes). The values from before
//   are put back at the end, and at the next launch if LANPlay crashed meanwhile.
// Plus what the link is (band, channel, signal, rate) for the status bar and the warnings.
#include <string>

struct WifiLink {
	bool connected = false;
	int mhz = 0;       // centre frequency; 0 = unknown (Windows 11 hides it from apps without location access)
	int channel = 0;
	int rssi = 0;      // dBm; 0 = unknown
	int quality = -1;  // Windows' 0…100 signal quality
	int rxMbps = 0, txMbps = 0;
	/// "2,4 GHz", "5 GHz", "6 GHz", "5/6 GHz" (channel only) or "" (unknown).
	std::string band() const;
	bool slowBand() const { return band() == "2,4 GHz"; }
	bool weak() const { return rssi ? rssi < -70 : quality >= 0 && quality < 45; }
};

namespace Wifi {
/// The first connected Wi-Fi adapter (connected = false on cable or with Wi-Fi off). A few ms.
WifiLink query();
/// Tunes every connected Wi-Fi adapter for the game. Safe to call when there is none.
void beginStreaming();
void endStreaming();
/// At launch: puts back a power setting a crash left at "maximum performance".
void recover();
}
