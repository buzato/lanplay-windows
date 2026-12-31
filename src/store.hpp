#pragma once
// What LANPlay remembers between runs: paired consoles, stream settings and the PSN account ID,
// in %APPDATA%\Buzato\LANPlay\state.json. The console keys never leave this file and the console.
#include <cstdint>
#include <string>
#include <vector>

struct Console {
	std::string nickname;
	std::string host;
	bool ps5 = true;
	std::string registKey;        // 16 bytes from registration (text, padded with \0)
	std::vector<uint8_t> rpKey;   // 16 bytes ("morning")
	std::string macHex;           // the console's MAC, matches discovery's host_id
	// The last game seen open on it (PSN presence): "aberto desde" and "último jogo".
	std::string lastTitleID, lastGame;
	double lastSince = 0, lastSeen = 0;   // unix seconds
	int learnedKbps = 0;          // automatic quality: the bitrate this console's network handles (0: no limit learned)
};

/// An extra button (the Ally's M1/M2 mapped to a key in Armoury Crate, a paddle, any key) → action.
struct Binding {
	int kind = 0;   // 0 keyboard key (SDL_Keycode), 1 gamepad button (SDL_GamepadButton)
	int code = 0;
	int action = 0; // BindAction in main.cpp
};

struct Settings {
	int resolution = 4;           // 3 = 720p, 4 = 1080p
	int fps = 60;
	int bitrateKbps = 30000;
	bool hevc = true;
	bool vsync = false;           // off: lowest latency (measured on the Mac: 13 ms vs 25 ms)
	bool showStats = false;
	bool fullscreen = true;       // the ROG Ally is a handheld: full screen by default
	int clipSeconds = 30;         // 0 = off; 30, 60 or 120: what "save clip" writes
	bool batterySaver = true;     // on battery: 720p and at most 15 Mbps (decoding and Wi-Fi cost less)
	bool motion = true;           // the controller's gyroscope and accelerometer, when it has them
	bool notifications = true;    // Windows notifications: console on, game opened, update ready
	bool directVideo = true;      // decode on the renderer's GPU device; turned off by itself after a crash in a session that used it
	uint32_t lightColor = 0x0070D1; // the Ally's lights when a session starts (0xRRGGBB), until the game sends one
	// The status bar during a game (View + Y): which fields (HudField bits in main.cpp), and where.
	uint32_t hudFields = 0;       // 0 = not chosen yet: the defaults
	int hudPosition = 0;          // 0 top, 1 bottom
	std::vector<Binding> bindings;
	bool enhance = true;          // GPU: Lanczos scaling when the stream is smaller than the screen, RCAS sharpening
	float sharpness = 0.35f;      // RCAS, 0…1
	bool hapticRumble = true;     // DualSense haptics (PS5 games) turned into the Ally's rumble
	float hapticStrength = 1.0f;  // 0.25…2
	bool wifiTuning = true;       // during a game: Wi-Fi media streaming mode, no background scans, no power saving
	int powerMode = -1;           // Ally (ATKACPI) during a game: -1 leave as is, 2 silent, 0 performance, 1 turbo
	bool autoQuality = true;      // learn the bitrate the network handles; offer to reconnect lower when frames are lost
	bool crashReports = false;    // after a crash, send the log to the LANPlay receiver without asking (opt-in)
	bool lights = true;           // the PS5 light bar colour on the Ally's RGB lights (Dynamic Lighting)
	bool keepInTray = false;      // closing the window keeps LANPlay in the notification area
	bool lowLatencyAudio = true;  // game sound straight to WASAPI with the device's smallest period (else through SDL)
	bool resumeAfterSleep = true; // the Ally slept in the middle of a game: reconnect when it wakes
	bool dualSenseHaptics = true; // a DualSense on USB: the PS5's haptics on its own actuators (not turned into rumble)
	bool triggerEffects = true;   // a DualSense: the games' adaptive trigger effects
};

/// Per game (by PSN title ID): settings that replace the general ones while that game is played.
/// 0 / -1 / -2 below mean "as in the general settings".
struct GameProfile {
	std::string titleID, name;
	int resolution = 0;           // 0 general, 3 720p, 4 1080p
	int fps = 0;                  // 0 general, 30, 60
	int bitrateKbps = 0;          // 0 general
	int powerMode = -2;           // -2 general, -1 leave as is, 0 performance, 1 turbo, 2 silent
	int hapticRumble = -1;        // -1 general, 0 off, 1 on
	float hapticStrength = 0;     // 0 general, 0.25…2
	int motion = -1;              // -1 general, 0 off, 1 on
};

struct Store {
	std::vector<Console> consoles;
	Settings settings;
	std::vector<GameProfile> profiles;
	std::vector<std::string> favorites; // title IDs
	std::string accountIDBase64;
	int sessionsPlayed = 0;       // games started, for the one-time "buy a coffee" note
	bool supportAsked = false;    // that note was shown and answered

	/// The profile for a game, matched by title ID or else by name; nullptr when it has none.
	GameProfile *profileFor(const std::string &titleID, const std::string &name);  // 8 bytes, base64 (the PSN account the console was paired with)

	void load();
	void save() const;
	static std::string path();
};

std::string base64Encode(const uint8_t *data, size_t size);
bool base64Decode(const std::string &text, std::vector<uint8_t> &out);
std::string toHex(const uint8_t *data, size_t size);
