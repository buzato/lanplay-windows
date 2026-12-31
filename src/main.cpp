// LANPlay for Windows: PS5 / PS4 Remote Play on the local network, made for the ROG Ally.
// SDL3 (window, Ally controller, audio, touch), FFmpeg (GPU video decoding), Dear ImGui (UI that a
// controller can drive) on top of the same libchiaki core and C bridge as LANPlay for the Mac.
#include "store.hpp"
#include "art.hpp"
#include "screens.hpp"
#include "clips.hpp"
#include "crash.hpp"
#include "enhance.hpp"
#include "power.hpp"
#include "resume.hpp"
#include "remote.hpp"
#include "tray.hpp"
#include "history.hpp"
#include "http.hpp"
#include "lights.hpp"
#include "login.hpp"
#include "motion.hpp"
#include "psn.hpp"
#include "stream.hpp"
#include "sysmon.hpp"
#include "updater.hpp"
#include "wifi.hpp"

#include <curl/curl.h>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <tlhelp32.h>

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <imgui.h>
#include <imgui_impl_sdl3.h>
#include <imgui_impl_sdlrenderer3.h>

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/pixfmt.h>
#include <lanplay_bridge.h>
}

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <ctime>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

// MARK: - Log file (%APPDATA%\Buzato\LANPlay\session.log), for looking at a failure afterwards

static FILE *logFile = nullptr;
static void writeLog(void *, int, SDL_LogPriority, const char *message) {
	if (!logFile) return;
	SDL_Time t;
	SDL_GetCurrentTime(&t);
	SDL_DateTime d;
	SDL_TimeToDateTime(t, &d, true);
	// The process id: two LANPlay running at once (they share this file) show up as two numbers.
	fprintf(logFile, "%02d:%02d:%02d.%03d [%lu] %s\n", d.hour, d.minute, d.second, d.nanosecond / 1000000,
	        (unsigned long)GetCurrentProcessId(), message);
	fflush(logFile);
}

// MARK: - App state

enum class Screen { Home, Pair, Settings, History, Library, Stream };

struct Found { LPDiscoveredHost host; };

struct App {
	SDL_Window *window = nullptr;
	SDL_Renderer *renderer = nullptr;
	SDL_Gamepad *gamepad = nullptr;
	Store store;
	Screen screen = Screen::Home;
	std::string notice;
	std::string crashOffer;            // the last run crashed and logs are not sent by themselves: its log, to offer
	const char *crashOfferKind = "crash";

	// Discovery (its own thread fills `found`).
	LPDiscovery *discovery = nullptr;
	std::mutex foundLock;
	std::vector<LPDiscoveredHost> found;

	// Pairing.
	LPRegist *regist = nullptr;
	std::mutex registLock;
	int registResult = -1;            // -1 waiting, 0 ok, 1 failed, 2 canceled
	LPRegisteredHost registered{};
	char pairHost[64] = "";
	char pairAccount[32] = "";
	char pairPin[16] = "";
	bool pairPS5 = true;

	// Waking a console in rest mode before playing.
	int wakingIndex = -1;
	double wakeDeadline = 0, readySince = 0;

	// Session.
	std::unique_ptr<Stream> stream;
	// Automatic quality: the bitrate this session runs at, frames lost, and a lower one to offer.
	int sessionKbps = 0, lostTotal = 0, offerKbps = 0;
	// Extra buttons: capturing the next press in the settings; buttons held (so they never reach the console).
	bool capturing = false;
	int capturedKind = -1, capturedCode = 0;
	double l3Until = 0, r3Until = 0, optionsUntil = 0;
	double psPressedAt = -1e9;         // the PS5's home animates in and out: a burst that says nothing about the network
	std::deque<int> lostWindow;        // frames lost per second, the last 10 seconds
	double offeredAt = -1e9;
	bool reconnecting = false;         // ending a session only to start it again lower
	// Library: the account's games, loaded off the main thread.
	std::mutex libraryLock;
	std::vector<LibraryGame> library;
	std::string libraryError;
	std::atomic<bool> libraryLoading{false};
	double libraryAt = -1e9;
	std::thread libraryWorker;
	// Starting a game on the PS5 through PSN (library, --title-id): sent → connect; after a login PIN, ask again.
	std::thread launchWorker;
	std::atomic<int> launchState{0};   // 0 idle, 1 asking PSN, 2 accepted (connect now), 3 finished
	std::mutex launchLock;
	std::string launchError, relaunchTitle, autoPlayTitle;
	int launchIndex = -1;
	bool pinThisSession = false;
	Stream *lockedStream = nullptr;    // the session whose decoder lock the frame being drawn holds
	std::vector<std::unique_ptr<Stream>> abandoned; // given up while still connecting: freed once lp_session_start returns
	double discoveryStart = 0;
	SDL_Texture *videoTexture = nullptr;
	int textureW = 0, textureH = 0, textureFormat = -1;
	bool leaveDialog = false;
	bool pinDialog = false;
	char pin[16] = "";

	// Controller combos (the Ally has no PS button or touchpad).
	bool viewHeld = false, viewUsedInCombo = false;
	bool comboActive = false;
	double psUntil = 0, shareUntil = 0, touchClickUntil = 0;
	bool touching = false;
	SDL_FingerID touchFinger = 0;
	float touchX = 0, touchY = 0;
	uint32_t heldBack = 0;            // SDL buttons a combo used: not sent until released
	LPControllerState lastSent{};

	// Like the Mac: what the account plays (PSN), covers, history, the network to the console.
	Psn psn;
	GameArt art;
	History history;
	NetworkProbe network;
	int sessionIndex = -1;
	bool controllerOnly = false;
	bool sessionConnected = false; // the console answered and the session started (not just tried)
	bool shuttingDown = false;
	double sessionPlayed = 0;          // seconds of this session, without the time the Ally slept
	double sessionStart = 0, sumRtt = 0, sumLocal = 0, sumMbps = 0;
	int statSamples = 0, localSamples = 0;
	char npsso[128] = "";
	std::atomic<bool> psnBusy{false}; // the worker writes psnMessage, then clears this
	std::string psnMessage;
	std::thread psnWorker;
	ImFont *regular = nullptr, *semibold = nullptr, *bold = nullptr;

	// Internet play, clips, screenshots, the console's keyboard, the tray.
	PsnRemote remote;
	ClipRecorder clips;
	Tray tray;
	Enhancer enhancer;                 // Lanczos + RCAS on the GPU
	bool allyPower = false;            // ATKACPI answers: the operating mode can be set
	int previousPower = -1;            // the mode before the game, put back at the end
	// Rumble: the PS5's classic rumble plus, in PS5 games, the DualSense haptics turned into rumble.
	Uint16 rumbleLow = 0, rumbleHigh = 0, hapticLow = 0, hapticHigh = 0, sentLow = 0, sentHigh = 0;
	double hapticUntil = 0, rumbleSentAt = 0;
	int displayHz = 0;
	SystemMonitor monitor;             // battery, watts, temperatures, CPU/GPU, memory for the status bar
	LightBar lights;                   // the light bar colour on the Ally's RGB lights
	double lightTestUntil = 0;         // a test or a colour being picked: the user's colour comes back after it
	int lightTest = -1;                // the red/green/blue test: which step is on (-1: no test)
	std::thread saver;                 // writes a clip or a screenshot off the main thread
	std::atomic<bool> saving{false};
	bool screenshotPending = false;
	std::mutex toastLock;
	std::string toast;                 // a short message over the screen ("Clipe salvo…")
	double toastUntil = 0;
	bool keyboardOpen = false;
	char keyboardText[512] = "";
	bool keyboardFocus = false;
	bool windowHidden = false, trayHintShown = false;
	std::vector<int> lastStates;       // per console, for "PS5 ligado" notifications
	std::string lastNotifiedGame;
	bool updateNotified = false;
	bool autoPlay = false;             // --jogar: play as soon as the console answers
	// Started by a game launcher (Winhanced…) as if LANPlay were chiaki-ng or PXPlay: play one
	// console, then quit when the session ends so the launcher knows the game is over.
	struct Launcher {
		bool active = false, forwarded = false, started = false, streamed = false, standbyOnExit = false;
		int exitCode = 0;
	} launcher;
	std::string autoPlayName;
	double autoPlayDeadline = 0;

	// Game profiles: the game this session is for (title ID, name), the settings in effect (general
	// plus that game's profile), and whether its profile wants a reconnect (other image settings).
	std::string sessionTitle, sessionGame, launchName;
	int sessionResolution = 0, sessionFps = 0;
	Settings live;
	bool profileDialog = false, profileOffer = false;
	int lastSessionIndex = -1;
	double lastSessionEnd = -1e9;
	// The Ally slept in the middle of a game: reconnect to that console once Windows is back.
	struct ResumePlan {
		int index = -1;
		bool internet = false, controllerOnly = false;
		std::string host;              // the console must still be the same one (consoles can be removed)
		double startAt = 0, deadline = 0, readySince = 0, rediscoverAt = 0;
		// Through PSN: the phone's or the hotel's internet takes a while after waking. A try that
		// fails before connecting is repeated until this time.
		double internetUntil = 0;
	} resume;
	double lastLoop = 0;
	// A DualSense paired or cabled to the Ally: preferred over the built-in controls; on USB it also
	// plays the PS5's haptics on its actuators.
	DualSenseHaptics dualSense;
	bool padIsDualSense = false;

	// Latency: arrival → after present, per second.
	std::vector<double> latencies;
	double statsAt = 0;
	struct Shown { double avg = 0, p95 = 0, decode = 0, fps = 0; int dropped = 0, lost = 0; LPStats net{}; } shown;
	int framesThisSecond = 0;
	double logAt = 0;
	std::vector<double> logWindow;
};

static App app;
static Updater updater;
static size_t homeConsole = 0;       // which paired console the home screen is about
static std::string chosenGame;       // the game lighting the screen (title ID)
static bool chosenByHand = false;    // picked by the person, not just the last one played: only then does the PS5 open it
static BuiltInMotion tilt; // the Ally's own gyroscope, for controllers without one

static void onDiscovery(void *, const LPDiscoveredHost *hosts, size_t count) {
	std::lock_guard<std::mutex> g(app.foundLock);
	app.found.assign(hosts, hosts + count);
}

static void startDiscovery() {
#ifdef LANPLAY_TOUR
	if (SDL_getenv("TOUR_LEVE")) return; // someone is playing on this machine: its ports are the session's
#endif
	if (app.discovery) return;
	std::vector<const char *> known;
	for (auto &c : app.store.consoles) known.push_back(c.host.c_str());
	app.discovery = lp_discovery_start_known(onDiscovery, nullptr, known.data(), known.size());
	app.discoveryStart = nowSeconds();
}
static void stopDiscovery() {
	if (app.discovery) { lp_discovery_free(app.discovery); app.discovery = nullptr; }
	std::lock_guard<std::mutex> g(app.foundLock);
	app.found.clear();
}
/// The networks to search are listed when the search starts. While no console answers, start it again
/// now and then: the Wi-Fi may have come up, or changed, since.
static void updateDiscovery() {
	// The router gave a paired console another address: the MAC says it is the same one.
	if (app.discovery && !app.stream && app.resume.index < 0) {
		bool changed = false;
		std::lock_guard<std::mutex> g(app.foundLock);
		for (auto &c : app.store.consoles)
			for (auto &h : app.found) {
				if (c.macHex.empty() || SDL_strcasecmp(h.host_id, c.macHex.c_str()) != 0 || !h.host_addr[0]) continue;
				// Only an address: a name someone typed (DNS, VPN) stays.
				if (c.host != h.host_addr && c.host.find_first_not_of("0123456789.") == std::string::npos) {
					SDL_Log("%s mudou de endereço: %s → %s", c.nickname.c_str(), c.host.c_str(), h.host_addr);
					c.host = h.host_addr;
					changed = true;
				}
				break; // the first answer, the one findHost uses (the old address may linger for a moment)
			}
		if (changed) app.store.save();
	}
	if (!app.discovery || nowSeconds() - app.discoveryStart < 20) return;
	{
		std::lock_guard<std::mutex> g(app.foundLock);
		if (!app.found.empty()) { app.discoveryStart = nowSeconds(); return; }
	}
	stopDiscovery();
	startDiscovery();
}

static bool findHost(const Console &c, LPDiscoveredHost &out) {
	std::lock_guard<std::mutex> g(app.foundLock);
	for (auto &h : app.found) {
		// With both MACs known only the MAC counts: on another network (a friend's house, a hotel) a
		// different console can answer from the same address, e.g. 192.168.1.198.
		bool sameMac = !c.macHex.empty() && SDL_strcasecmp(h.host_id, c.macHex.c_str()) == 0;
		bool macKnown = !c.macHex.empty() && h.host_id[0];
		if (sameMac || (!macKnown && c.host == h.host_addr)) {
			out = h;
			return true;
		}
	}
	return false;
}

static const char *stateText(const Console &c) {
	LPDiscoveredHost h;
	if (!findHost(c, h)) return "não encontrado";
	switch (h.state) {
		case LP_HOST_READY: return "ligado";
		case LP_HOST_STANDBY: return "em repouso";
		default: return "respondendo";
	}
}

// MARK: - Sessions

static std::vector<uint8_t> accountID() {
	std::vector<uint8_t> id;
	base64Decode(app.store.accountIDBase64, id);
	return id;
}

static void showToast(const std::string &text) {
	std::lock_guard<std::mutex> g(app.toastLock);
	app.toast = text;
	app.toastUntil = nowSeconds() + 3.5;
}

// MARK: - Supporting the project

/// Where "Pagar um café" leads (a donation page). Empty: the button and the note stay hidden.
static const char *kSupportURL = "";

static bool supportShown() { return kSupportURL[0] != 0; }

static void openSupport() {
	SDL_OpenURL(kSupportURL);
	app.store.supportAsked = true;
	app.store.save();
}

static void sendLog(const std::string &text, const char *kind, bool tell);


/// Runs `job` on the saver thread (one clip or screenshot at a time).
template <typename F> static bool runSaver(F job) {
	if (app.saving) return false;
	if (app.saver.joinable()) app.saver.join();
	app.saving = true;
	app.saver = std::thread([job] { job(); app.saving = false; });
	return true;
}

static std::string shortPath(const std::string &folder) {
	size_t at = folder.rfind('\\', folder.size() >= 9 ? folder.size() - 9 : 0); // "Videos\LANPlay"
	return at == std::string::npos ? folder : folder.substr(at + 1);
}

/// The last 30 s / 1 min / 2 min of the session to Videos\LANPlay, as an MP4.
static void saveClip() {
	if (!app.stream || !app.stream->clips) { showToast("Clipes desligados. Ligue em Ajustes, Clipes."); return; }
	LPStats st = app.stream->stats();
	int w = int(st.width), h = int(st.height);
	std::string folder = videosFolder();
	if (folder.empty()) { showToast("Pasta de vídeos não encontrada."); return; }
	std::string path = folder + "\\Clipe " + fileStamp() + ".mp4";
	showToast("Salvando o clipe…");
	if (!runSaver([path, w, h, folder] {
		std::string err = app.clips.save(path, w, h);
		showToast(err.empty() ? "Clipe salvo em " + shortPath(folder) : err);
		SDL_Log("Clipe: %s", err.empty() ? "salvo" : err.c_str());
	})) showToast("Ainda salvando o anterior…");
}

/// The picture on screen (without the menus) to Pictures\LANPlay, as a PNG.
static void takeScreenshot() {
	app.screenshotPending = false;
	SDL_Surface *shot = SDL_RenderReadPixels(app.renderer, nullptr);
	if (!shot) { showToast("Não foi possível capturar a tela."); return; }
	std::string folder = picturesFolder();
	std::string path = folder + "\\Captura " + fileStamp() + ".png";
	if (folder.empty() || !runSaver([shot, path, folder] {
		bool ok = SDL_SavePNG(shot, path.c_str());
		SDL_DestroySurface(shot);
		showToast(ok ? "Captura salva em " + shortPath(folder) : "Não foi possível salvar a captura.");
	})) { SDL_DestroySurface(shot); showToast("Ainda salvando o anterior…"); }
}

/// "78 %" and whether it is charging; percent < 0 when there is no battery.
static int batteryPercent(bool &charging) {
	int percent = -1;
	SDL_PowerState st = SDL_GetPowerInfo(nullptr, &percent);
	charging = st == SDL_POWERSTATE_CHARGING || st == SDL_POWERSTATE_CHARGED;
	return st == SDL_POWERSTATE_NO_BATTERY || st == SDL_POWERSTATE_UNKNOWN ? -1 : percent;
}

static int roundKbps(double kbps) { return std::max(10000, int(kbps / 5000 + 0.5) * 5000); }

static bool runningGame(const Console &c, PresenceGame &g);

/// The game a session is about to show: the one being opened from the library, the one the console
/// or PSN says is open, the one the previous session had (reconnecting), or the last one seen.
static void identifyGame(int index, std::string &titleID, std::string &name) {
	const Console &c = app.store.consoles[index];
	std::string previousTitle = titleID, previousName = name;
	titleID.clear();
	name.clear();
	PresenceGame g;
	if (!app.relaunchTitle.empty()) { titleID = app.relaunchTitle; name = app.launchName; }
	else if (runningGame(c, g)) { titleID = g.titleID; name = g.name; }
	else if (index == app.lastSessionIndex && nowSeconds() - app.lastSessionEnd < 180 && !previousTitle.empty()) {
		titleID = previousTitle;
		name = previousName;
	} else if (!c.lastTitleID.empty() && double(time(nullptr)) - c.lastSeen < 300) {
		titleID = c.lastTitleID;
		name = c.lastGame;
	}
	if (name.empty() && !titleID.empty()) {
		std::lock_guard<std::mutex> lg(app.libraryLock);
		for (auto &x : app.library) if (x.titleID == titleID) { name = x.name; break; }
	}
}

static void applyProfile(Settings &s, const GameProfile *p) {
	if (!p) return;
	if (p->resolution) s.resolution = p->resolution;
	if (p->fps) s.fps = p->fps;
	if (p->bitrateKbps) s.bitrateKbps = p->bitrateKbps;
	if (p->powerMode != -2) s.powerMode = p->powerMode;
	if (p->hapticRumble >= 0) s.hapticRumble = p->hapticRumble == 1;
	if (p->hapticStrength > 0) s.hapticStrength = p->hapticStrength;
	if (p->motion >= 0) s.motion = p->motion == 1;
}

/// Automatic quality from the Wi-Fi link: on 2,4 GHz or a very weak signal 720p and 15 Mbps, on a weak
/// one 20 Mbps, and never more than ~40% of the link rate to the router. Returns what changed.
static std::string networkQuality(Settings &s) {
	std::string link;
	double ping = 0;
	app.network.read(link, ping);
	WifiLink w = app.network.wifi();
	if (link == "Cabo" || !w.connected) return "";
	int cap = 0;
	bool lower = false;
	std::string why;
	bool veryWeak = w.rssi ? w.rssi < -75 : (w.quality >= 0 && w.quality < 35);
	if (w.slowBand()) { cap = 15000; lower = true; why = "Wi-Fi de 2,4 GHz"; }
	else if (veryWeak) { cap = 15000; lower = true; why = "Sinal de Wi-Fi muito fraco"; }
	else if (w.weak()) { cap = 20000; why = "Sinal de Wi-Fi fraco"; }
	if (w.rxMbps > 0) {
		int byLink = roundKbps(w.rxMbps * 1000 * 0.4);
		if (byLink < s.bitrateKbps && (!cap || byLink < cap)) {
			cap = byLink;
			if (why.empty()) why = "Wi-Fi a " + std::to_string(w.rxMbps) + " Mbps com o roteador";
		}
	}
	std::string changed;
	if (lower && s.resolution > 3) { s.resolution = 3; changed = "720p"; }
	if (cap && cap < s.bitrateKbps) {
		s.bitrateKbps = cap;
		changed += (changed.empty() ? "" : " e ") + std::to_string(cap / 1000) + " Mbps";
	}
	if (changed.empty()) return "";
	SDL_Log("Qualidade pela rede: %s (%s, canal %d, %d dBm, %d Mbps) → %s", why.c_str(), w.band().c_str(), w.channel, w.rssi,
	        w.rxMbps, changed.c_str());
	return why + ": " + changed + " nesta sessão.";
}

/// What a session on `index` runs with: general settings, the game's profile, then the limits
/// (battery, internet, the Wi-Fi link, what this network handled last time).
static Settings sessionSettings(int index, bool internet, bool controllerOnly, const GameProfile *profile, std::string *netNote) {
	Settings settings = app.store.settings;
	applyProfile(settings, profile);
	if (settings.batterySaver && SDL_GetPowerInfo(nullptr, nullptr) == SDL_POWERSTATE_ON_BATTERY) {
		// Off the charger: 720p and a lower bitrate cost less to decode and to receive over Wi-Fi.
		settings.resolution = 3;
		settings.bitrateKbps = std::min(settings.bitrateKbps, 15000);
		if (netNote) SDL_Log("Modo bateria: 720p, %d kbps", settings.bitrateKbps);
	}
	if (internet) settings.bitrateKbps = std::min(settings.bitrateKbps, 20000); // most upload links cannot do more
	std::string note;
	if (settings.autoQuality && !internet && !controllerOnly) note = networkQuality(settings);
	if (netNote) *netNote = note;
	const Console &target = app.store.consoles[index];
	if (settings.autoQuality && target.learnedKbps > 0 && target.learnedKbps < settings.bitrateKbps) {
		settings.bitrateKbps = target.learnedKbps; // what this network handled last time
		if (netNote) SDL_Log("Qualidade automática: %d kbps (aprendido para %s)", settings.bitrateKbps, target.nickname.c_str());
	}
	return settings;
}

/// Present while a session decodes on the renderer's GPU device: if LANPlay dies during it, the next
/// start turns direct video off (the AMD driver crashed with it once).
static std::string directVideoMarker() {
	char *dir = SDL_GetPrefPath("Buzato", "LANPlay");
	std::string p = dir ? std::string(dir) + "video-direto.ativo" : "video-direto.ativo";
	SDL_free(dir);
	return p;
}

static void startStream(int index, bool controllerOnly = false, bool internet = false, int forceKbps = 0, int forceResolution = 0) {
	identifyGame(index, app.sessionTitle, app.sessionGame); // before discovery stops: the console may say
	stopDiscovery(); // the console answers discovery on the same ports
	app.psn.setActive(false);
	app.resume.index = -1;
	homeConsole = size_t(index); // the home screen follows, also from a shortcut, a launcher or the tray
	app.store.sessionsPlayed++; // saved with the session's other changes
	app.sessionConnected = false;
	const GameProfile *profile = app.store.profileFor(app.sessionTitle, app.sessionGame);
	std::string netNote;
	Settings settings = sessionSettings(index, internet, controllerOnly, profile, &netNote);
	if (!app.sessionTitle.empty())
		SDL_Log("Jogo: %s (%s)%s", app.sessionGame.empty() ? "?" : app.sessionGame.c_str(), app.sessionTitle.c_str(),
		        profile ? " · com perfil" : "");
	if (forceKbps) settings.bitrateKbps = forceKbps;
	if (forceResolution) settings.resolution = forceResolution;
	app.live = settings;
	app.sessionResolution = settings.resolution;
	app.sessionFps = settings.fps;
	app.profileOffer = app.profileDialog = false;
	app.sessionKbps = settings.bitrateKbps;
	app.lostTotal = 0;
	app.offerKbps = 0;
	app.lostWindow.clear();
	app.stream = std::make_unique<Stream>();
	bool clipping = settings.clipSeconds > 0 && !controllerOnly;
	if (clipping) app.clips.configure(settings.hevc, settings.clipSeconds);
	app.stream->clips = clipping ? &app.clips : nullptr;
	if (settings.directVideo && SDL_strcmp(SDL_GetRendererName(app.renderer), "direct3d11") == 0)
		app.stream->gpuDevice = SDL_GetPointerProperty(SDL_GetRendererProperties(app.renderer), SDL_PROP_RENDERER_D3D11_DEVICE_POINTER, nullptr);
	if (app.stream->gpuDevice) SDL_SaveFile(directVideoMarker().c_str(), "1", 1);
	app.stream->lowLatencyAudio = settings.lowLatencyAudio && !controllerOnly;
	app.stream->dualSense = &app.dualSense;
	if (settings.lights) app.lights.setColor(settings.lightColor); // until the game sends its own
	app.keyboardOpen = false;
	app.pinThisSession = false;
	if (app.allyPower && settings.powerMode >= 0) { // e.g. Silent: decoding video needs little power
		int now = AllyPower::get();
		if (now >= 0 && now != settings.powerMode && AllyPower::set(settings.powerMode) && app.previousPower < 0) app.previousPower = now;
	}
	if (settings.wifiTuning) Wifi::beginStreaming();
	{
		std::string link;
		double ping;
		app.network.read(link, ping);
		WifiLink w = app.network.wifi();
		if (!netNote.empty()) { if (!app.reconnecting) showToast(netNote); }
		else if (link != "Cabo" && w.connected && !app.reconnecting) {
			if (w.slowBand()) showToast("Wi-Fi de 2,4 GHz: mais lento e com mais interferência. Use a rede de 5 GHz do roteador.");
			else if (w.weak()) showToast("Sinal de Wi-Fi fraco: chegue mais perto do roteador.");
		}
	}
	app.stream->start(app.store.consoles[index], settings, accountID(), controllerOnly ? 3 : 0, // 3: no video and no audio, like the Mac
	                  internet ? &app.remote : nullptr);
	app.sessionIndex = index;
	app.controllerOnly = controllerOnly;
	app.launcher.started = true;
	app.sessionStart = nowSeconds();
	app.sessionPlayed = 0;
	app.sumRtt = app.sumLocal = app.sumMbps = 0;
	app.statSamples = app.localSamples = 0;
	app.screen = Screen::Stream;
	app.leaveDialog = app.pinDialog = false;
	app.latencies.clear();
	app.statsAt = app.logAt = nowSeconds();
	SDL_SetRenderVSync(app.renderer, app.store.settings.vsync ? 1 : 0);
	if (!controllerOnly) SDL_HideCursor();
	SDL_Log("Conectando a %s (%s): %dp, %d fps, %d kbps, %s, áudio %s", app.store.consoles[index].nickname.c_str(),
	        internet ? "pela internet (PSN)" : app.store.consoles[index].host.c_str(), settings.resolution == 4 ? 1080 : 720,
	        settings.fps, settings.bitrateKbps, settings.hevc ? "HEVC" : "H.264",
	        app.stream->lowLatencyAudio ? "WASAPI direto" : "SDL");
}

static void finishLauncher(int code);

static void sendTriggers(const uint8_t left[11], const uint8_t right[11]) {
	if (!app.gamepad || !app.padIsDualSense) return;
	DualSenseEffects fx{};
	fx.enableBits1 = 0x04 | 0x08; // both triggers
	std::memcpy(fx.leftTrigger, left, 11);
	std::memcpy(fx.rightTrigger, right, 11);
	SDL_SendGamepadEffect(app.gamepad, &fx, sizeof(fx));
}

/// After a game: triggers without resistance and the user's colour on the light bar.
static void clearDualSense() {
	if (!app.gamepad || !app.padIsDualSense) return;
	const uint8_t off[11] = {0x05}; // "off" effect
	sendTriggers(off, off);
	uint32_t c = app.store.settings.lightColor;
	SDL_SetGamepadLED(app.gamepad, Uint8(c >> 16), Uint8(c >> 8), Uint8(c));
}

static void endStream(bool rest) {
	if (!app.stream) return;
	if (tilt.readings() > 0) SDL_Log("Giroscópio do aparelho: %d leituras na sessão de %.0f s", tilt.readings(), app.sessionPlayed);
	tilt.want(false);
	chosenByHand = false;
	if (!app.reconnecting && app.launcher.active && app.launcher.standbyOnExit && app.launcher.streamed) rest = true; // --on-stream-exit=standby
	std::string message = app.stream->message();
	// A local session that never connected (the console did not answer on this network): away from
	// home, try again through PSN; without the PSN login, say how to play from outside.
	int viaPSN = -1;
	bool viaPSNOnly = app.controllerOnly;
	// Back from sleep through PSN and the internet is not up yet: try again in a few seconds.
	int resumeAgain = -1;
	if (!app.sessionConnected && app.stream->viaInternet() && !app.stream->starting() && !app.reconnecting
	    && !app.shuttingDown && nowSeconds() < app.resume.internetUntil && app.sessionIndex >= 0
	    && app.sessionIndex < int(app.store.consoles.size())) {
		resumeAgain = app.sessionIndex;
		SDL_Log("Depois do repouso a conexão pela internet não abriu (%s): tentando de novo", message.c_str());
	} else {
		app.resume.internetUntil = 0;
	}
	if (!app.sessionConnected && !app.stream->viaInternet() && !app.stream->starting() && !message.empty()
	    && !app.reconnecting && !app.shuttingDown && app.sessionIndex >= 0 && app.sessionIndex < int(app.store.consoles.size())) {
		if (app.remote.connected()) {
			viaPSN = app.sessionIndex;
			SDL_Log("A rede local não respondeu (%s): tentando pela internet (PSN)", message.c_str());
		} else {
			SDL_Log("A rede local não respondeu (%s) e a PSN para jogar pela internet está desligada", message.c_str());
			message = "O console não respondeu nesta rede. Para jogar fora de casa, entre na PSN em Ajustes "
			          "(\"Jogar pela internet\" precisa ficar conectado).";
		}
	}
	if (app.sessionIndex >= 0 && app.sessionIndex < int(app.store.consoles.size())) {
		const Console &c = app.store.consoles[app.sessionIndex];
		SessionRecord r;
		r.console = c.nickname;
		r.start = double(time(nullptr)) - (nowSeconds() - app.sessionStart);
		r.seconds = int(app.sessionPlayed);
		r.rttMs = app.statSamples ? app.sumRtt / app.statSamples : 0;
		r.mbps = app.statSamples ? app.sumMbps / app.statSamples : 0;
		r.localMs = app.localSamples ? app.sumLocal / app.localSamples : 0;
		PresenceGame g;
		if (app.psn.presence(g)) { r.game = g.name; r.titleID = g.titleID; }
		else if (!c.lastGame.empty() && double(time(nullptr)) - c.lastSeen < 3600) { r.game = c.lastGame; r.titleID = c.lastTitleID; }
		app.history.add(r);
	}
	// Automatic quality: learn from how this session went (at least a minute of it).
	if (app.sessionIndex >= 0 && app.sessionIndex < int(app.store.consoles.size()) && app.store.settings.autoQuality
	    && !app.controllerOnly && app.sessionPlayed >= 60 && app.sessionKbps > 0) {
		Console &c = app.store.consoles[app.sessionIndex];
		double perMinute = app.lostTotal / (app.sessionPlayed / 60.0);
		int before = c.learnedKbps;
		if (perMinute > 20) c.learnedKbps = roundKbps(app.sessionKbps * 0.75);          // lossy: start lower next time
		else if (perMinute < 2 && c.learnedKbps > 0) {                                     // clean: try a little higher
			c.learnedKbps = app.sessionKbps + 5000;
			if (c.learnedKbps >= app.store.settings.bitrateKbps) c.learnedKbps = 0;          // the user's maximum works
		}
		if (c.learnedKbps != before) {
			SDL_Log("Qualidade automática: %.1f quadros perdidos/min a %d kbps → próxima vez %s", perMinute, app.sessionKbps,
			        c.learnedKbps ? (std::to_string(c.learnedKbps) + " kbps").c_str() : "sem limite");
			app.store.save();
		}
	}
	app.lastSessionIndex = app.sessionIndex;
	app.lastSessionEnd = nowSeconds();
	if (!app.reconnecting) app.relaunchTitle.clear(); // a game asked for before a session that never connected
	app.sessionIndex = -1;
	app.profileDialog = app.profileOffer = false;
	app.psn.setActive(true);
	app.screenshotPending = false;
	// Ended from a menu while the frame holds the decoder's lock: let go before the decoder goes away.
	if (app.lockedStream == app.stream.get()) { app.lockedStream->video.unlockDevice(); app.lockedStream = nullptr; }
	if (app.stream->starting()) {
		// Still connecting (a PSN path can take tens of seconds): do not freeze the window waiting.
		app.stream->abandon();
		app.abandoned.push_back(std::move(app.stream));
	} else {
		app.stream->stop(rest);
	}
	app.stream.reset();
	SDL_RemovePath(directVideoMarker().c_str()); // ended without a crash
	app.clips.clear(); // up to hundreds of MB of video
	if (app.previousPower >= 0 && !app.reconnecting) { AllyPower::set(app.previousPower); app.previousPower = -1; }
	if (!app.reconnecting) Wifi::endStreaming();
	app.rumbleLow = app.rumbleHigh = app.hapticLow = app.hapticHigh = app.sentLow = app.sentHigh = 0;
	app.hapticUntil = 0;
	if (app.store.settings.lights) app.lights.restore(app.store.settings.lightColor); // the user's colour again
	app.keyboardOpen = false;
	if (app.videoTexture) { SDL_DestroyTexture(app.videoTexture); app.videoTexture = nullptr; }
	if (app.gamepad) SDL_RumbleGamepad(app.gamepad, 0, 0, 0);
	clearDualSense();
	app.screen = Screen::Home;
	app.notice = message.empty() ? "Sessão encerrada." : message;
	SDL_SetRenderVSync(app.renderer, 1); // menus: no need to spin
	SDL_ShowCursor();
	if (viaPSN >= 0) {
		app.notice = "Conectando pela internet (PSN)…";
		startStream(viaPSN, viaPSNOnly, true);
		return;
	}
	if (resumeAgain >= 0) {
		auto &r = app.resume;
		r.index = resumeAgain;
		r.host = app.store.consoles[resumeAgain].host;
		r.internet = true;
		r.controllerOnly = viaPSNOnly;
		r.startAt = nowSeconds() + 5;
		r.deadline = r.internetUntil;
		app.notice = "Esperando a internet voltar para reconectar a " + app.store.consoles[resumeAgain].nickname + "…";
		startDiscovery();
		return;
	}
	startDiscovery();
	if (app.launcher.active && !app.reconnecting) finishLauncher(app.launcher.streamed ? 0 : 14);
}

static void play(int index) {
	const Console &c = app.store.consoles[index];
	LPDiscoveredHost h;
	bool here = findHost(c, h);
	SDL_Log("Jogar %s: %s nesta rede, PSN para jogar pela internet %s", c.nickname.c_str(),
	        here ? (std::string("respondeu em ") + h.host_addr).c_str() : "não respondeu",
	        app.remote.connected() ? "conectada" : "desligada");
	if (!here && app.remote.connected()) {
		if (nowSeconds() - app.discoveryStart < 3) {
			// The console may simply not have answered yet: give the network a moment before PSN.
			app.autoPlay = true;
			app.autoPlayName = c.nickname;
			app.autoPlayDeadline = app.discoveryStart + 3;
			app.notice = "Procurando " + c.nickname + " na rede…";
			return;
		}
		startStream(index, false, true); // away from home: through PSN
		return;
	}
	if (here && h.state == LP_HOST_STANDBY) {
		if (lp_wakeup(c.host.c_str(), c.registKey.data(), c.ps5) != 0) {
			app.notice = "Não foi possível enviar o sinal para acordar o console.";
			return;
		}
		app.wakingIndex = index;
		app.wakeDeadline = nowSeconds() + 60;
		app.readySince = 0;
		app.notice = "Acordando " + c.nickname + "…";
		return;
	}
	startStream(index);
}

/// Asks the PS5 (through PSN) to start `titleID`, then connects as soon as PSN accepted it. On a PS4,
/// without the PlayStation-app login, or when already asking, it just connects.
static void launchGame(int index, const std::string &titleID, const std::string &name) {
	const Console &c = app.store.consoles[index];
	if (app.launchState != 0) showToast("O pedido anterior ainda está na PSN: conectando sem abrir outro jogo.");
	if (!c.ps5 || !app.psn.connected() || titleID.empty() || app.launchState != 0) { play(index); return; }
	if (app.launchWorker.joinable()) app.launchWorker.join();
	app.launchState = 1;
	app.launchIndex = index;
	app.relaunchTitle = titleID;
	app.launchName = name;
	app.notice = "Abrindo " + (name.empty() ? titleID : name) + " no " + c.nickname + "…";
	std::string console = c.nickname;
	app.launchWorker = std::thread([titleID, console] {
		std::string err = app.psn.launchTitle(titleID, console, [] { app.launchState = 2; });
		{ std::lock_guard<std::mutex> g(app.launchLock); app.launchError = err; }
		app.launchState = 3;
	});
}

/// Main loop: connect once PSN took the command; report a failure.
static void updateLaunch() {
	int state = app.launchState;
	if (state == 2 || state == 3) {
		bool connect = app.launchIndex >= 0;
		int index = app.launchIndex;
		app.launchIndex = -1;
		if (connect && !app.stream && app.wakingIndex < 0 && index < int(app.store.consoles.size())) play(index);
	}
	if (state == 3) {
		app.launchState = 0;
		std::string err;
		{ std::lock_guard<std::mutex> g(app.launchLock); err.swap(app.launchError); }
		if (!err.empty()) { showToast(err); SDL_Log("Abrir jogo: %s", err.c_str()); }
	}
}

static void updateWaking() {
	if (app.wakingIndex < 0) return;
	LPDiscoveredHost h;
	double now = nowSeconds();
	if (findHost(app.store.consoles[app.wakingIndex], h) && h.state == LP_HOST_READY) {
		if (app.readySince == 0) app.readySince = now;
		if (now - app.readySince > 3) { // Remote Play starts a moment after the console says "on"
			int i = app.wakingIndex;
			app.wakingIndex = -1;
			app.notice.clear();
			startStream(i);
		}
	} else if (now > app.wakeDeadline) {
		app.notice = app.store.consoles[app.wakingIndex].nickname + " não ligou em 60 segundos.";
		app.wakingIndex = -1;
	}
}

// MARK: - Controller → console

// MARK: - Extra buttons

enum BindAction { ActNone, ActPS, ActCreate, ActTouchpad, ActOptions, ActL3, ActR3, ActClip, ActScreenshot, ActMic, ActMenu,
                  ActStats, ActCount };
static const char *bindActionNames[ActCount] = {"Nada", "Botão PS", "Create", "Clique do touchpad", "Options", "L3", "R3",
                                                "Salvar clipe", "Captura de tela", "Microfone", "Menu do LANPlay",
                                                "Barra de status"};

static void runAction(int action) {
	double now = nowSeconds();
	switch (action) {
		case ActPS: app.psUntil = now + 0.12; break;
		case ActCreate: app.shareUntil = now + 0.12; break;
		case ActTouchpad: app.touchClickUntil = now + 0.12; break;
		case ActOptions: app.optionsUntil = now + 0.12; break;
		case ActL3: app.l3Until = now + 0.12; break;
		case ActR3: app.r3Until = now + 0.12; break;
		case ActClip: saveClip(); break;
		case ActScreenshot: app.screenshotPending = true; break;
		case ActMic:
			if (app.stream) {
				bool on = !app.stream->microphone();
				if (app.stream->setMicrophone(on)) showToast(on ? "Microfone ligado" : "Microfone desligado");
			}
			break;
		case ActMenu: app.leaveDialog = true; break;
		case ActStats: app.store.settings.showStats = !app.store.settings.showStats; app.store.save(); break;
		default: break;
	}
}

static int boundAction(int kind, int code) {
	for (auto &b : app.store.settings.bindings)
		if (b.kind == kind && b.code == code) return b.action;
	return ActNone;
}

static std::string bindingName(int kind, int code) {
	if (kind == 0) { const char *n = SDL_GetKeyName(SDL_Keycode(code)); return std::string("Tecla ") + (n && *n ? n : "?"); }
	const char *n = SDL_GetGamepadStringForButton(SDL_GamepadButton(code));
	return std::string("Botão ") + (n ? n : std::to_string(code).c_str());
}

static void sendController() {
	if (!app.stream || app.stream->phase() != Stream::Streaming) return;
	LPControllerState s{};
	double now = nowSeconds();
	SDL_Gamepad *g = app.gamepad;
	bool dialog = app.leaveDialog || app.pinDialog || app.keyboardOpen || app.profileDialog;
	// A button still held when a LANPlay menu closes (the A that chose "Continuar") must not reach the game.
	static bool wasDialog = false;
	if (g && wasDialog && !dialog)
		for (int btn = 0; btn < 32; btn++)
			if (SDL_GetGamepadButton(g, SDL_GamepadButton(btn))) app.heldBack |= 1u << btn;
	wasDialog = dialog;
	if (g && !dialog) {
		// A button bound to an action never reaches the console as itself.
		auto b = [&](SDL_GamepadButton btn) { return SDL_GetGamepadButton(g, btn) && !boundAction(1, btn); };
		bool view = b(SDL_GAMEPAD_BUTTON_BACK), menu = b(SDL_GAMEPAD_BUTTON_START);

		// View is a modifier on the Ally: View+Menu = LANPlay's menu (leave, PS button); View+B = PS;
		// View+Y = panel; View+X = touchpad click; View alone = Create.
		if (view && !app.viewHeld) app.viewUsedInCombo = false;
		if (view && menu) {
			if (!app.comboActive) {
				app.comboActive = true;
				app.leaveDialog = true;
				SDL_Log("View + Menu: menu do LANPlay");
			}
			app.viewUsedInCombo = true;
		} else {
			app.comboActive = false;
		}
		static bool bWas = false;
		bool bButton = b(SDL_GAMEPAD_BUTTON_EAST);
		if (view && bButton && !bWas) { app.psUntil = now + 0.12; app.viewUsedInCombo = true; }
		bWas = bButton;
		static bool yWas = false, xWas = false, aWas = false, lbWas = false, rbWas = false;
		bool y = b(SDL_GAMEPAD_BUTTON_NORTH), x = b(SDL_GAMEPAD_BUTTON_WEST), a = b(SDL_GAMEPAD_BUTTON_SOUTH);
		bool lb = b(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER), rb = b(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER);
		if (view && a && !aWas) { // View+A: the Ally's microphone
			bool on = !app.stream->microphone();
			if (app.stream->setMicrophone(on)) showToast(on ? "Microfone ligado" : "Microfone desligado");
			else showToast("Não foi possível abrir o microfone (Configurações do Windows → Privacidade → Microfone).");
			app.viewUsedInCombo = true;
		}
		if (view && lb && !lbWas) { app.screenshotPending = true; app.viewUsedInCombo = true; } // View+LB: screenshot
		if (view && rb && !rbWas) { saveClip(); app.viewUsedInCombo = true; }                  // View+RB: clip
		aWas = a; lbWas = lb; rbWas = rb;
		if (view && y && !yWas) {
			app.store.settings.showStats = !app.store.settings.showStats;
			app.store.save();
			app.viewUsedInCombo = true;
		}
		if (view && x && !xWas) { app.touchClickUntil = now + 0.12; app.viewUsedInCombo = true; }
		yWas = y; xWas = x;
		// A DualSense's microphone button: the Ally's microphone, like View + A.
		static bool micWas = false;
		bool micButton = app.padIsDualSense && b(SDL_GAMEPAD_BUTTON_MISC1);
		if (micButton && !micWas) {
			bool on = !app.stream->microphone();
			if (app.stream->setMicrophone(on)) showToast(on ? "Microfone ligado" : "Microfone desligado");
			else showToast("Não foi possível abrir o microfone (Configurações do Windows → Privacidade → Microfone).");
		}
		micWas = micButton;
		if (!view && app.viewHeld && !app.viewUsedInCombo) app.shareUntil = now + 0.12;
		app.viewHeld = view;

		// While View is held the face buttons and Menu belong to the combos, and a button a combo
		// used stays held back until it is released (letting go of View first must not send it).
		auto mark = [&](SDL_GamepadButton btn) { if (view && b(btn)) app.heldBack |= 1u << btn; };
		mark(SDL_GAMEPAD_BUTTON_SOUTH); mark(SDL_GAMEPAD_BUTTON_EAST); mark(SDL_GAMEPAD_BUTTON_WEST);
		mark(SDL_GAMEPAD_BUTTON_NORTH); mark(SDL_GAMEPAD_BUTTON_START);
		mark(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER); mark(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER);
		for (int btn = 0; btn < 32; btn++)
			if ((app.heldBack & (1u << btn)) && !b(SDL_GamepadButton(btn))) app.heldBack &= ~(1u << btn);
		auto free = [&](SDL_GamepadButton btn) { return b(btn) && !(app.heldBack & (1u << btn)); };
		if (free(SDL_GAMEPAD_BUTTON_SOUTH)) s.buttons |= 1 << 0;   // ✕
		if (free(SDL_GAMEPAD_BUTTON_EAST)) s.buttons |= 1 << 1;    // ○
		if (free(SDL_GAMEPAD_BUTTON_WEST)) s.buttons |= 1 << 2;    // □
		if (free(SDL_GAMEPAD_BUTTON_NORTH)) s.buttons |= 1 << 3;   // △
		if (free(SDL_GAMEPAD_BUTTON_START)) s.buttons |= 1 << 12;  // Options
		if (b(SDL_GAMEPAD_BUTTON_DPAD_LEFT)) s.buttons |= 1 << 4;
		if (b(SDL_GAMEPAD_BUTTON_DPAD_RIGHT)) s.buttons |= 1 << 5;
		if (b(SDL_GAMEPAD_BUTTON_DPAD_UP)) s.buttons |= 1 << 6;
		if (b(SDL_GAMEPAD_BUTTON_DPAD_DOWN)) s.buttons |= 1 << 7;
		if (free(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER)) s.buttons |= 1 << 8;
		if (free(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER)) s.buttons |= 1 << 9;
		if (b(SDL_GAMEPAD_BUTTON_LEFT_STICK)) s.buttons |= 1 << 10;
		if (b(SDL_GAMEPAD_BUTTON_RIGHT_STICK)) s.buttons |= 1 << 11;
		if (b(SDL_GAMEPAD_BUTTON_TOUCHPAD)) s.buttons |= 1 << 14; // a DualSense's touchpad click
		// PS, on pads that have the button (not while View or Menu is down: some pads report a
		// "guide" press for View+Menu, which would open the PS5's home instead of LANPlay's menu).
		static bool guideWas = false;
		bool guide = b(SDL_GAMEPAD_BUTTON_GUIDE);
		if (guide != guideWas) SDL_Log("Botão guia do controle: %s%s", guide ? "apertado" : "solto", view || menu ? " (ignorado: View/Menu)" : "");
		guideWas = guide;
		if (guide && !view && !menu) s.buttons |= 1 << 15;

		auto trigger = [&](SDL_GamepadAxis a) { return uint8_t(std::clamp(SDL_GetGamepadAxis(g, a), (Sint16)0, (Sint16)32767) * 255 / 32767); };
		s.l2 = trigger(SDL_GAMEPAD_AXIS_LEFT_TRIGGER);
		s.r2 = trigger(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER);
		// SDL and the console agree: up is negative.
		s.lx = SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_LEFTX);
		s.ly = SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_LEFTY);
		s.rx = SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_RIGHTX);
		s.ry = SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_RIGHTY);
		// Motion (SDL's convention is chiaki's: rad/s, and m/s² with +g on the axis pointing up).
		bool padTurns = SDL_GamepadSensorEnabled(g, SDL_SENSOR_GYRO);
		tilt.want(app.live.motion && !padTurns);
		if (app.live.motion && !padTurns) {
			float gy[3], ac[3];
			if (tilt.read(gy, ac)) {
				s.has_motion = true;
				s.gyro_x = gy[0]; s.gyro_y = gy[1]; s.gyro_z = gy[2];
				s.accel_x = ac[0]; s.accel_y = ac[1]; s.accel_z = ac[2];
			}
			static double told = 0; // once a session
			if (told != app.sessionStart && app.sessionPlayed > 10) {
				told = app.sessionStart;
				SDL_Log("Giroscópio: %s, %d leituras em %.0f s", tilt.status().c_str(), tilt.readings(), app.sessionPlayed);
			}
		} else if (app.live.motion) {
			float gy[3] = {0, 0, 0}, ac[3] = {0, 0, 0};
			if (SDL_GetGamepadSensorData(g, SDL_SENSOR_GYRO, gy, 3)) {
				s.has_motion = true;
				s.gyro_x = gy[0]; s.gyro_y = gy[1]; s.gyro_z = gy[2];
				if (SDL_GetGamepadSensorData(g, SDL_SENSOR_ACCEL, ac, 3)) {
					s.accel_x = ac[0] / SDL_STANDARD_GRAVITY;
					s.accel_y = ac[1] / SDL_STANDARD_GRAVITY;
					s.accel_z = ac[2] / SDL_STANDARD_GRAVITY;
				} else {
					s.accel_y = 1; // resting flat
				}
			}
		}
	}
	if (now < app.psUntil) s.buttons |= 1 << 15;
	if (now < app.shareUntil) s.buttons |= 1 << 13;
	if (now < app.touchClickUntil) s.buttons |= 1 << 14;
	if (now < app.optionsUntil) s.buttons |= 1 << 12;
	if (now < app.l3Until) s.buttons |= 1 << 10;
	if (now < app.r3Until) s.buttons |= 1 << 11;
	if (s.buttons & (1 << 15)) app.psPressedAt = now;
	// The Ally's screen is the DualSense touchpad.
	if (app.touching && !dialog) {
		s.touch_down = true;
		s.touch_x = uint16_t(std::clamp(app.touchX, 0.f, 1.f) * 1919);
		s.touch_y = uint16_t(std::clamp(app.touchY, 0.f, 1.f) * 941);
	}
	// …and a real DualSense's touchpad is the touchpad.
	if (g && !dialog && !s.touch_down && SDL_GetNumGamepadTouchpads(g) > 0) {
		bool down = false;
		float x = 0, y = 0, pressure = 0;
		if (SDL_GetGamepadTouchpadFinger(g, 0, 0, &down, &x, &y, &pressure) && down) {
			s.touch_down = true;
			s.touch_x = uint16_t(std::clamp(x, 0.f, 1.f) * 1919);
			s.touch_y = uint16_t(std::clamp(y, 0.f, 1.f) * 941);
		}
	}
	if (std::memcmp(&s, &app.lastSent, sizeof(s)) != 0) {
		app.stream->setController(s);
		app.lastSent = s;
	}
}

// MARK: - Video

static void drawVideo() {
	double arrived = 0;
	bool arrivedShown = false;
	AVFrame *f = app.stream->video.take(arrived);
	AVFrame *cpu = nullptr; // a GPU frame the renderer could not take directly, copied to memory
	if (f && f->format == AV_PIX_FMT_D3D11) {
		AVHWFramesContext *frames = f->hw_frames_ctx ? (AVHWFramesContext *)f->hw_frames_ctx->data : nullptr;
		int sw = frames ? frames->sw_format : AV_PIX_FMT_NV12;
		bool drawn = false;
		if (app.stream->video.isDirect() && (sw == AV_PIX_FMT_NV12 || sw == AV_PIX_FMT_P010LE)) {
			if (!app.videoTexture || f->width != app.textureW || f->height != app.textureH || app.textureFormat != AV_PIX_FMT_D3D11) {
				if (app.videoTexture) SDL_DestroyTexture(app.videoTexture);
				SDL_PropertiesID p = SDL_CreateProperties();
				SDL_SetNumberProperty(p, SDL_PROP_TEXTURE_CREATE_FORMAT_NUMBER, sw == AV_PIX_FMT_NV12 ? SDL_PIXELFORMAT_NV12 : SDL_PIXELFORMAT_P010);
				SDL_SetNumberProperty(p, SDL_PROP_TEXTURE_CREATE_ACCESS_NUMBER, SDL_TEXTUREACCESS_STATIC);
				SDL_SetNumberProperty(p, SDL_PROP_TEXTURE_CREATE_WIDTH_NUMBER, f->width);
				SDL_SetNumberProperty(p, SDL_PROP_TEXTURE_CREATE_HEIGHT_NUMBER, f->height);
				SDL_SetNumberProperty(p, SDL_PROP_TEXTURE_CREATE_COLORSPACE_NUMBER,
				                      f->color_range == AVCOL_RANGE_JPEG ? SDL_COLORSPACE_BT709_FULL : SDL_COLORSPACE_BT709_LIMITED);
				app.videoTexture = SDL_CreateTextureWithProperties(app.renderer, p);
				SDL_DestroyProperties(p);
				app.textureW = f->width; app.textureH = f->height; app.textureFormat = AV_PIX_FMT_D3D11;
			}
			void *texture = app.videoTexture ? SDL_GetPointerProperty(SDL_GetTextureProperties(app.videoTexture),
			                                                          SDL_PROP_TEXTURE_D3D11_TEXTURE_POINTER, nullptr) : nullptr;
			drawn = app.stream->video.copyToTexture(f, texture); // GPU → GPU: no trip through memory
			if (!drawn) {
				static bool warned = false;
				if (!warned) { SDL_Log("Vídeo: a textura do renderizador não aceitou o quadro direto; copiando pela memória"); warned = true; }
			}
		}
		if (drawn) {
			app.stream->video.release(f);
			f = nullptr;
			app.framesThisSecond++;
			arrivedShown = true;
		} else {
			cpu = av_frame_alloc();
			if (!VideoDecoder::download(f, cpu)) av_frame_free(&cpu);
			app.stream->video.release(f);
			f = cpu;
		}
	}
	if (f) {
		int fmt = f->format;
		if (!app.videoTexture || f->width != app.textureW || f->height != app.textureH || fmt != app.textureFormat) {
			if (app.videoTexture) SDL_DestroyTexture(app.videoTexture);
			SDL_PixelFormat pf = fmt == AV_PIX_FMT_NV12 ? SDL_PIXELFORMAT_NV12
			                   : fmt == AV_PIX_FMT_P010LE ? SDL_PIXELFORMAT_P010 : SDL_PIXELFORMAT_IYUV;
			SDL_PropertiesID p = SDL_CreateProperties();
			SDL_SetNumberProperty(p, SDL_PROP_TEXTURE_CREATE_FORMAT_NUMBER, pf);
			SDL_SetNumberProperty(p, SDL_PROP_TEXTURE_CREATE_ACCESS_NUMBER, SDL_TEXTUREACCESS_STREAMING);
			SDL_SetNumberProperty(p, SDL_PROP_TEXTURE_CREATE_WIDTH_NUMBER, f->width);
			SDL_SetNumberProperty(p, SDL_PROP_TEXTURE_CREATE_HEIGHT_NUMBER, f->height);
			SDL_SetNumberProperty(p, SDL_PROP_TEXTURE_CREATE_COLORSPACE_NUMBER,
			                      f->color_range == AVCOL_RANGE_JPEG ? SDL_COLORSPACE_BT709_FULL : SDL_COLORSPACE_BT709_LIMITED);
			app.videoTexture = SDL_CreateTextureWithProperties(app.renderer, p);
			SDL_DestroyProperties(p);
			app.textureW = f->width; app.textureH = f->height; app.textureFormat = fmt;
		}
		if (fmt == AV_PIX_FMT_NV12 || fmt == AV_PIX_FMT_P010LE)
			SDL_UpdateNVTexture(app.videoTexture, nullptr, f->data[0], f->linesize[0], f->data[1], f->linesize[1]);
		else
			SDL_UpdateYUVTexture(app.videoTexture, nullptr, f->data[0], f->linesize[0], f->data[1], f->linesize[1],
			                     f->data[2], f->linesize[2]);
		if (f == cpu) av_frame_free(&cpu);
		else app.stream->video.release(f);
		app.framesThisSecond++;
		arrivedShown = true;
	}
	if (app.videoTexture) {
		int w, h;
		SDL_GetRenderOutputSize(app.renderer, &w, &h);
		float scale = std::min(w / float(app.textureW), h / float(app.textureH));
		SDL_FRect dst{(w - app.textureW * scale) / 2, (h - app.textureH * scale) / 2, app.textureW * scale, app.textureH * scale};
		// GPU enhancement (scaling + sharpening); the plain draw when it is off or not available.
		if (!app.store.settings.enhance || !app.enhancer.draw(app.videoTexture, dst, app.store.settings.sharpness))
			SDL_RenderTexture(app.renderer, app.videoTexture, nullptr, &dst);
	}
	if (arrivedShown) app.latencies.push_back(arrived); // completed after present (see the main loop)
}

static void updateStats() {
	double now = nowSeconds();
	if (now - app.statsAt < 1) return;
	app.statsAt = now;
	auto &s = app.shown;
	std::vector<double> v = app.logWindow;
	if (!v.empty()) {
		std::sort(v.begin(), v.end());
		double sum = 0;
		for (double x : v) sum += x;
		s.avg = sum / v.size();
		s.p95 = v[std::min(v.size() - 1, size_t(v.size() * 0.95))];
	}
	app.stream->video.takeStats(s.decode, s.dropped);
	s.fps = app.framesThisSecond;
	app.framesThisSecond = 0;
	s.lost = app.stream->framesLostLastSecond();
	int counted = now - app.psPressedAt < 6 ? 0 : s.lost;
	app.lostTotal += counted;
	app.lostWindow.push_back(counted);
	if (app.lostWindow.size() > 10) app.lostWindow.pop_front();
	if (app.store.settings.autoQuality && !app.controllerOnly && app.sessionKbps > 10000 && now - app.offeredAt > 90) {
		int sum = 0;
		for (int x : app.lostWindow) sum += x;
		if (sum >= 15) { // about 1.5 frames a second for 10 s: the network does not keep up
			app.offeredAt = now;
			app.offerKbps = roundKbps(app.sessionKbps * 0.7);
			if (app.offerKbps >= app.sessionKbps) app.offerKbps = app.sessionKbps - 5000;
			SDL_Log("Qualidade automática: %d quadros perdidos em 10 s a %d kbps; oferecendo %d", sum, app.sessionKbps, app.offerKbps);
			showToast("A rede está perdendo quadros. View + Menu → \"Reconectar a " + std::to_string(app.offerKbps / 1000) + " Mbps\".");
		}
	}
	s.net = app.stream->stats();
	if (s.net.rtt_ms > 0) { app.sumRtt += s.net.rtt_ms; app.sumMbps += s.net.bitrate_mbps; app.statSamples++; }
	if (s.avg > 0) { app.sumLocal += s.avg; app.localSamples++; }
	if (now - app.logAt >= 5 && !app.logWindow.empty()) {
		app.logAt = now;
		double audioMs = app.stream->audioLatencyMs();
		SDL_Log("Latência local: %.1f ms (p95 %.0f) · decodificação %.1f ms · %s · %.0f fps · %d pulados · vsync %s · áudio %s",
		        s.avg, s.p95, s.decode, app.stream->video.path().c_str(), s.fps, s.dropped,
		        app.store.settings.vsync ? "sim" : "não", audioMs > 0 ? (std::to_string(int(audioMs + 0.5)) + " ms").c_str() : "SDL");
	}
	app.logWindow.clear();
}

// MARK: - UI

static float S(float v) { return v * ImGui::GetStyle().FontScaleDpi; }

static std::string duration(int seconds) {
	if (seconds >= 3600) return std::to_string(seconds / 3600) + " h " + std::to_string(seconds % 3600 / 60) + " min";
	if (seconds >= 60) return std::to_string(seconds / 60) + " min";
	return std::to_string(seconds) + " s";
}

static std::string clockTime(double unixTime) {
	SDL_DateTime d;
	SDL_TimeToDateTime(SDL_Time(unixTime * 1e9), &d, true);
	char b[8];
	SDL_snprintf(b, sizeof(b), "%02d:%02d", d.hour, d.minute);
	return b;
}

/// The game open on a console: PSN presence while the console is on (the LAN answer no longer says).
static bool runningGame(const Console &c, PresenceGame &g) {
	LPDiscoveredHost h;
	if (!findHost(c, h) || h.state != LP_HOST_READY) return false;
	if (h.running_titleid[0]) { g.titleID = h.running_titleid; g.name = h.running_app[0] ? h.running_app : h.running_titleid; return true; }
	if (!app.psn.presence(g)) return false;
	return g.platform.empty() || SDL_strcasecmp(g.platform.c_str(), c.ps5 ? "PS5" : "PS4") == 0;
}

/// Remembers the game each console runs ("aberto desde", "último jogo"), once a second.
static void updateLastGames() {
	static double at = 0;
	double now = double(time(nullptr));
	if (now - at < 1) return;
	at = now;
	bool changed = false;
	for (Console &c : app.store.consoles) {
		PresenceGame g;
		if (!runningGame(c, g)) continue;
		if (g.titleID != c.lastTitleID || now - c.lastSeen > 600) { c.lastTitleID = g.titleID; c.lastSince = now; changed = true; }
		if (g.name != c.lastGame) { c.lastGame = g.name; changed = true; }
		if (now - c.lastSeen > 60) { c.lastSeen = now; changed = true; }
		if (!g.iconURL.empty()) app.art.hint(g.titleID, g.iconURL);
	}
	if (changed) app.store.save();
}

// MARK: - Screens (src/screens.cpp draws them; here: what they show and what the buttons do)

enum SettingsCategory { CatImage, CatSound, CatControls, CatEnergy, CatPanel, CatProfiles, CatClips, CatPSN, CatConsoles, CatAbout };
static int settingsCategory = CatImage;

static void sendLog(const std::string &text, const char *kind, bool tell);
static void openSettings(int category) { settingsCategory = category; app.screen = Screen::Settings; }
static void quitLANPlay() { SDL_Event quit{}; quit.type = SDL_EVENT_QUIT; SDL_PushEvent(&quit); }

static bool sameTitle(const std::string &a, const std::string &b) {
	return !a.empty() && !b.empty() && GameArt::normalized(a) == GameArt::normalized(b);
}

/// 8.8 → "8,8".
static std::string comma(double v, int digits = 1) {
	char b[32];
	SDL_snprintf(b, sizeof(b), "%.*f", digits, v);
	for (char *c = b; *c; c++) if (*c == '.') *c = ',';
	return b;
}

static std::string hoursText(int minutes) {
	if (minutes < 60) return std::to_string(minutes) + (minutes == 1 ? " minuto" : " minutos");
	return std::to_string(minutes / 60) + (minutes < 120 ? " hora" : " horas");
}

static std::string controllerName() {
	if (!app.gamepad) return "Nenhum";
	const char *n = SDL_GetGamepadName(app.gamepad);
	return n && *n ? n : "Controle";
}

static screens::Bar topBarState(int current) {
	screens::Bar b;
	b.tabs = {"Jogar", "Biblioteca", "Sessões", "Ajustes"};
	b.current = current;
	b.battery = batteryPercent(b.charging);
	b.clock = clockTime(double(time(nullptr)));
	return b;
}

static void followTab(const screens::Bar &b) {
	static const Screen order[] = {Screen::Home, Screen::Library, Screen::History, Screen::Settings};
	if (b.wanted >= 0 && b.wanted < 4 && b.wanted != b.current) app.screen = order[b.wanted];
}

static SDL_Texture *artFor(const std::string &titleID) {
	ui::artIs(GameArt::normalized(titleID));
	return app.art.hero(app.renderer, titleID);
}

/// The colours of the screen: the session's game while playing, else the one chosen on the home screen.
static ui::Palette currentPalette() {
	ui::Palette p;
	const std::string &id = app.stream && !app.sessionTitle.empty() ? app.sessionTitle : chosenGame;
	if (!id.empty()) app.art.palette(id, p);
	return p;
}

// MARK: - Library

static std::string libraryCachePath() {
	char *dir = SDL_GetPrefPath("Buzato", "LANPlay");
	std::string p = std::string(dir ? dir : "") + "library.tsv";
	SDL_free(dir);
	return p;
}

/// The list from last time, so the home screen has its games before PSN answers.
static void loadLibraryCache() {
	size_t size = 0;
	char *data = (char *)SDL_LoadFile(libraryCachePath().c_str(), &size);
	if (!data) return;
	std::vector<LibraryGame> games;
	std::string all(data, size);
	SDL_free(data);
	for (size_t at = 0; at < all.size() && games.size() < 5000;) {
		size_t end = all.find('\n', at);
		if (end == std::string::npos) end = all.size();
		std::vector<std::string> f;
		for (size_t p = at; p <= end;) {
			size_t t = std::min(all.find('\t', p), end);
			f.push_back(all.substr(p, t - p));
			p = t + 1;
		}
		at = end + 1;
		if (f.size() < 8 || f[1].empty()) continue;
		LibraryGame g;
		g.titleID = f[0]; g.name = f[1]; g.imageURL = f[2]; g.platform = f[3];
		g.lastPlayed = SDL_atof(f[4].c_str());
		g.minutesPlayed = SDL_atoi(f[5].c_str());
		g.owned = f[6] == "1"; g.plus = f[7] == "1";
		games.push_back(g);
	}
	std::lock_guard<std::mutex> g(app.libraryLock);
	app.library = std::move(games);
}

static void saveLibraryCache(const std::vector<LibraryGame> &games) {
	std::string out;
	auto field = [&](std::string v, char end) {
		for (char &c : v) if (c == '\t' || c == '\n' || c == '\r') c = ' ';
		out += v + end;
	};
	for (auto &g : games) {
		field(g.titleID, '\t'); field(g.name, '\t'); field(g.imageURL, '\t'); field(g.platform, '\t');
		field(std::to_string((long long)g.lastPlayed), '\t'); field(std::to_string(g.minutesPlayed), '\t');
		field(g.owned ? "1" : "0", '\t'); field(g.plus ? "1" : "0", '\n');
	}
	std::string path = libraryCachePath(), fresh = path + ".new";
	if (SDL_SaveFile(fresh.c_str(), out.data(), out.size())) SDL_RenamePath(fresh.c_str(), path.c_str());
}

static void forgetLibrary() {
	std::lock_guard<std::mutex> g(app.libraryLock);
	app.library.clear();
	app.libraryAt = -1e9;
	SDL_RemovePath(libraryCachePath().c_str());
}

/// Lower case and without accents: "ragnarok" finds "Ragnarök".
static std::string plain(const std::string &s) {
	static const char *latin = "aaaaaaaceeeeiiiidnooooo ouuuuypsaaaaaaaceeeeiiiidnooooo ouuuuypy"; // U+00C0…U+00FF
	std::string out;
	for (size_t i = 0; i < s.size(); i++) {
		unsigned char c = (unsigned char)s[i];
		if (c == 0xC3 && i + 1 < s.size()) { out += latin[(unsigned char)s[++i] & 0x3F]; continue; }
		if (c == 0xE2 && i + 2 < s.size()) { i += 2; continue; } // ™, ’, –
		if (c == 0xC2 && i + 1 < s.size()) { i++; continue; }    // ®
		out += char(tolower(c));
	}
	return out;
}

/// PSN lists the PS4 and the PS5 editions apart. One card per game: the edition already played, else the PS5's.
static void oneEdition(std::vector<LibraryGame> &games) {
	auto letters = [](const std::string &name) {
		std::string out;
		for (char c : plain(name)) if (isalnum((unsigned char)c)) out += c;
		return out;
	};
	auto played = [](const LibraryGame &g) { return g.minutesPlayed > 0 || g.lastPlayed > 0; };
	std::map<std::string, size_t> best;
	for (size_t i = 0; i < games.size(); i++) {
		std::string key = letters(games[i].name);
		if (key.empty()) continue; // a name with no latin letters: keep every one
		auto it = best.find(key);
		if (it == best.end()) { best[key] = i; continue; }
		const LibraryGame &a = games[it->second], &b = games[i];
		if (played(a) != played(b) ? played(b) : a.platform != "PS5" && b.platform == "PS5") it->second = i;
	}
	std::vector<LibraryGame> out;
	for (size_t i = 0; i < games.size(); i++) {
		std::string key = letters(games[i].name);
		if (key.empty() || best[key] == i || played(games[i])) out.push_back(games[i]); // what was played always stays
	}
	games.swap(out);
}

static void loadLibrary(bool force) {
	if (!app.psn.connected() || app.libraryLoading || (!force && nowSeconds() - app.libraryAt < 600)) return;
	if (app.libraryWorker.joinable()) app.libraryWorker.join();
	app.libraryLoading = true;
	app.libraryAt = nowSeconds();
	bool ps4 = false; // with a PS4 paired, its editions matter too
	for (auto &c : app.store.consoles) ps4 |= !c.ps5;
	app.libraryWorker = std::thread([ps4] {
		std::vector<LibraryGame> games;
		std::string error;
		bool ok = app.psn.library(games, error);
		size_t all = games.size();
		if (!ps4) oneEdition(games);
		if (all != games.size()) SDL_Log("Biblioteca: %zu jogos, sem as edições repetidas (%zu)", games.size(), all - games.size());
		std::stable_sort(games.begin(), games.end(), [](const LibraryGame &a, const LibraryGame &b) { return a.lastPlayed > b.lastPlayed; });
		if (ok && !games.empty() && app.psn.connected()) saveLibraryCache(games);
		std::lock_guard<std::mutex> g(app.libraryLock);
		if (!games.empty()) app.library = std::move(games); // offline: the list from last time stays
		app.libraryError = error;
		app.libraryLoading = false;
	});
}

/// The console to play a game on: the one on the home screen when it is of the game's kind, else the
/// first that is (PS5 / PS4), else the first.
static int consoleFor(const std::string &platform) {
	auto &cs = app.store.consoles;
	bool ps5 = platform == "PS5";
	if (homeConsole < cs.size() && cs[homeConsole].ps5 == ps5) return int(homeConsole);
	for (size_t i = 0; i < cs.size(); i++) if (cs[i].ps5 == ps5) return int(i);
	return cs.empty() ? -1 : int(std::min(homeConsole, cs.size() - 1));
}

static std::string gameMeta(const LibraryGame &g) {
	std::string played = g.minutesPlayed == 0 && g.lastPlayed == 0 ? "Nunca aberto" : g.minutesPlayed ? hoursText(g.minutesPlayed) : "Já aberto";
	return played + ", " + (g.platform.empty() ? "PS5" : g.platform) + (g.plus ? ", Plus" : "");
}

static bool isFavorite(const std::string &titleID) {
	for (auto &f : app.store.favorites) if (sameTitle(f, titleID)) return true;
	return false;
}

static screens::Game cardFor(const LibraryGame &g) {
	screens::Game c;
	c.id = g.titleID.empty() ? g.name : g.titleID;
	c.name = g.name;
	c.meta = gameMeta(g);
	c.imageURL = g.imageURL;
	c.favorite = !g.titleID.empty() && isFavorite(g.titleID);
	return c;
}

static SDL_Texture *coverFor(const screens::Game &g) {
	app.art.hint(g.id, g.imageURL);
	return app.art.cover(app.renderer, g.id);
}

/// Opens `g` on the console at `index` (or goes back to it when it is the one open) and connects.
static void playGame(int index, const LibraryGame &g, bool isOpen) {
	const Console &c = app.store.consoles[size_t(index)];
	chosenGame = g.titleID;
	chosenByHand = true;
	SDL_Log("Jogar %s (%s)%s", g.name.c_str(), g.titleID.c_str(), isOpen ? ", já aberto" : "");
	app.notice.clear();
	LPDiscoveredHost h;
	bool resting = findHost(c, h) && h.state == LP_HOST_STANDBY;
	// The game left open in rest mode is there when the console wakes: no need to ask PSN for it.
	if (isOpen || (resting && sameTitle(g.titleID, c.lastTitleID))) play(index);
	else launchGame(index, g.titleID, g.name); // PS5: the game opens by itself (through PSN)
}

static void libraryScreen() {
	loadLibrary(false);
	screens::Library v;
	static char search[64] = "";
	static int filter = 0;
	v.filters = {"Todos", "Favoritos", "Nunca abertos", "PS5", "PS4"};
	v.filter = filter;
	v.search = search;
	v.searchSize = sizeof(search);
	v.cover = coverFor;
	v.art = artFor(chosenGame);
	PresenceGame open;
	bool playing = app.psn.presence(open);
	std::vector<LibraryGame> games;
	std::string error, needle = plain(search);
	{
		std::lock_guard<std::mutex> g(app.libraryLock);
		for (auto &x : app.library) {
			bool never = x.minutesPlayed == 0 && x.lastPlayed == 0;
			if ((filter == 1 && !isFavorite(x.titleID)) || (filter == 2 && !never) || (filter == 3 && x.platform != "PS5") || (filter == 4 && x.platform != "PS4")) continue;
			if (!needle.empty() && plain(x.name).find(needle) == std::string::npos) continue;
			games.push_back(x);
		}
		error = app.libraryError;
		if (app.library.empty() && !error.empty()) v.message = error;
	}
	v.loading = app.libraryLoading;
	static std::string told; // the list on screen is from last time: say why, once
	if (v.loading) told.clear();
	else if (!error.empty() && v.message.empty() && told != error) { told = error; showToast("Lista da última vez. " + error); }
	if (!app.psn.connected() && games.empty() && filter == 0 && !search[0]) {
		v.message = app.psn.expiredLogin() ? "A sua entrada na PSN venceu. Entre de novo para atualizar os seus jogos."
		                                   : "Entre na PSN para ver aqui os jogos que você já abriu e os que comprou.";
		v.messageAction = "Entrar na PSN";
	} else if (!v.message.empty()) v.messageAction = "Tentar de novo";
	if (v.loading) v.message.clear();
	for (auto &g : games) {
		v.games.push_back(cardFor(g));
		v.games.back().open = playing && sameTitle(open.titleID, g.titleID);
	}
	screens::Bar bar = topBarState(1);
	screens::LibraryAnswer a = screens::library(v, bar);
	size_t i = size_t(a.index);
	switch (a.kind) {
		case screens::LibraryAnswer::Filter: filter = a.index; break;
		case screens::LibraryAnswer::Reload: loadLibrary(true); showToast("Atualizando a lista da PSN…"); break;
		case screens::LibraryAnswer::MessageAction: if (app.psn.connected()) loadLibrary(true); else openSettings(CatPSN); break;
		case screens::LibraryAnswer::Back: app.screen = Screen::Home; break;
		case screens::LibraryAnswer::Favorite: {
			if (i >= games.size() || games[i].titleID.empty()) break;
			auto &f = app.store.favorites;
			bool had = isFavorite(games[i].titleID);
			if (had) f.erase(std::remove_if(f.begin(), f.end(), [&](const std::string &x) { return sameTitle(x, games[i].titleID); }), f.end());
			else f.push_back(games[i].titleID);
			app.store.save();
			showToast(games[i].name + (had ? " saiu dos favoritos" : " entrou nos favoritos"));
			break;
		}
		case screens::LibraryAnswer::Launch: {
			if (i >= games.size()) break;
			int index = consoleFor(games[i].platform);
			app.screen = Screen::Home;
			if (index < 0) { app.notice = "Pareie um console primeiro."; break; }
			homeConsole = size_t(index);
			playGame(index, games[i], v.games[i].open);
			break;
		}
		default: break;
	}
	followTab(bar);
}

// MARK: - Connecting

/// What is happening between "Jogar" and the picture, step by step; the steps are chosen when it starts.
static std::vector<std::string> connectSteps;

static bool connectingScreen(const std::string &first, bool last, const std::string &title, const std::string &titleID,
                             const Console &c, const std::string &detail) {
	if (!first.empty() && (connectSteps.empty() || connectSteps[0] != first)) connectSteps = {first, "Conectando"};
	if (connectSteps.empty()) connectSteps = {"Conectando"};
	screens::Connecting v;
	v.title = title.empty() ? c.nickname : title;
	v.console = c.ps5 ? "PS5" : "PS4";
	v.wireLabel = app.stream && app.stream->viaInternet() ? "Pela internet" : "";
	v.steps = connectSteps;
	v.step = last ? int(connectSteps.size()) - 1 : 0;
	v.detail = detail;
	v.art = artFor(titleID);
	return screens::connecting(v);
}

// MARK: - Home

/// The games of the shelf, the most recent first and the open one at the front.
static std::vector<LibraryGame> shelfGames(const Console &c, const PresenceGame *open) {
	std::vector<LibraryGame> out;
	std::string front = open ? open->titleID : c.lastTitleID, frontName = open ? open->name : c.lastGame;
	{
		std::lock_guard<std::mutex> g(app.libraryLock);
		for (auto &x : app.library)
			if (sameTitle(x.titleID, front)) { out.push_back(x); break; }
		if (out.empty() && !front.empty()) {
			LibraryGame x;
			x.titleID = front;
			x.name = frontName.empty() ? front : frontName;
			x.platform = c.ps5 ? "PS5" : "PS4";
			x.lastPlayed = c.lastSeen;
			if (open) x.imageURL = open->iconURL;
			out.push_back(x);
		}
		for (auto &x : app.library) {
			if (out.size() >= 7) break;
			if (x.titleID.empty() || sameTitle(x.titleID, front) || (!c.ps5 && x.platform == "PS5")) continue;
			out.push_back(x);
		}
	}
	if (out.size() < 2) // no PSN: what was played through LANPlay
		for (auto &t : app.history.totals()) {
			if (out.size() >= 7) break;
			if (t.titleID.empty() || sameTitle(t.titleID, front)) continue;
			LibraryGame x;
			x.titleID = t.titleID; x.name = t.name; x.platform = c.ps5 ? "PS5" : "PS4";
			x.minutesPlayed = t.seconds / 60; x.lastPlayed = t.last;
			out.push_back(x);
		}
	return out;
}

/// What to tell on the home screen, one thing at a time, and its buttons.
enum class HomeNotice { None, Crash, Update, SignIn, Support };
static bool updateLater = false, signInLater = false;

static HomeNotice homeNotice(screens::Notice &n) {
	if (!app.crashOffer.empty()) {
		n.text = "O LANPlay fechou de repente da última vez. O log ajuda a corrigir: tem dados técnicos (PC, rede, consoles e jogos), sem senhas nem contas.";
		n.actions = {"Enviar o log", "Enviar sempre que travar", "Agora não"};
		return HomeNotice::Crash;
	}
	if (updater.state() == Updater::Ready && !updateLater) {
		n.text = "LANPlay " + updater.version() + " está pronto para instalar.";
		n.actions = {"Atualizar agora", "Depois"};
		return HomeNotice::Update;
	}
	if (app.psn.expiredLogin() && !signInLater) {
		n.text = "A sua entrada na PSN venceu. Sem ela o LANPlay não atualiza os jogos nem abre um direto.";
		n.actions = {"Entrar na PSN", "Agora não"};
		return HomeNotice::SignIn;
	}
	if (supportShown() && !app.store.supportAsked && app.store.sessionsPlayed >= 20) {
		n.text = "Curtindo o LANPlay? Ele é gratuito e de código aberto.";
		n.actions = {"Pagar um café", "Agora não"};
		return HomeNotice::Support;
	}
	return HomeNotice::None;
}

static void installUpdate() {
	if (updater.apply(true)) quitLANPlay();
	else app.notice = "Não foi possível instalar a atualização; ela será tentada ao abrir de novo.";
}

static void answerNotice(HomeNotice which, int action) {
	if (which == HomeNotice::Crash) {
		if (action < 2) sendLog(app.crashOffer, app.crashOfferKind, true);
		if (action == 1) { app.store.settings.crashReports = true; app.store.save(); }
		app.crashOffer.clear();
	} else if (which == HomeNotice::Update) {
		if (action == 0) installUpdate();
		else updateLater = true;
	} else if (which == HomeNotice::SignIn) {
		if (action == 0) openSettings(CatPSN);
		else signInLater = true;
	} else if (which == HomeNotice::Support) {
		if (action == 0) openSupport();
		app.store.supportAsked = true;
		app.store.save();
	}
}

/// Paired consoles aside, the first one that answered on the network.
static std::vector<LPDiscoveredHost> unpairedHosts() {
	std::vector<LPDiscoveredHost> all, out;
	{ std::lock_guard<std::mutex> g(app.foundLock); all = app.found; }
	for (auto &h : all) {
		bool known = false;
		for (auto &c : app.store.consoles)
			if (SDL_strcasecmp(c.macHex.c_str(), h.host_id) == 0 || c.host == h.host_addr) known = true;
		if (!known) out.push_back(h);
	}
	return out;
}

static void pairWith(const LPDiscoveredHost *h) {
	if (h) { SDL_strlcpy(app.pairHost, h->host_addr, sizeof(app.pairHost)); app.pairPS5 = h->ps5; }
	app.notice.clear();
	app.screen = Screen::Pair;
}

/// A notice ("Sessão encerrada.") is news for a few seconds, not part of the screen.
static void showNotice(bool above) {
	static std::string shown;
	static double since = 0;
	if (app.notice != shown) { shown = app.notice; since = nowSeconds(); }
	if (app.notice.empty()) return;
	if (nowSeconds() - since > 8) app.notice.clear();
	else screens::toast(app.notice, above ? 92 : ui::designHeight() - 200);
}

static void homeQuit() { // Menu twice: one press alone is easy to do by accident
	static double asked = -10;
	if (nowSeconds() - asked < 3) { quitLANPlay(); return; }
	asked = nowSeconds();
	showToast("Aperte Menu de novo para sair do LANPlay");
}

static void welcomeScreen() {
	auto hosts = unpairedHosts();
	screens::Home v;
	v.title = "Vamos parear o seu PS5";
	v.status = "É só uma vez. No console, abra Configurações, Sistema, Uso remoto, Vincular dispositivo: ele mostra um código.";
	v.primary = "Parear";
	v.primaryIcon = ui::Icon::Plus;
	v.console = "PS5";
	v.wire = hosts.empty() ? ui::Wire::None : ui::Wire::Rest;
	v.wireLabel = hosts.empty() ? "Procurando na rede" : std::string(hosts[0].host_name) + " respondeu";
	HomeNotice which = homeNotice(v.notice);
	screens::Bar bar = topBarState(0);
	screens::HomeAnswer a = screens::home(v, bar);
	showNotice(!v.notice.text.empty());
	if (a.kind == screens::HomeAnswer::Primary) pairWith(hosts.empty() ? nullptr : &hosts[0]);
	else if (a.kind == screens::HomeAnswer::Notice) answerNotice(which, a.index);
	else if (a.kind == screens::HomeAnswer::Quit) homeQuit();
	followTab(bar);
}

static void homeScreen() {
	auto &consoles = app.store.consoles;
	if (consoles.empty()) { chosenGame.clear(); welcomeScreen(); return; }
	if (homeConsole >= consoles.size()) homeConsole = 0;
	loadLibrary(false);

	// On the way to a game: waking, asking PSN for it, waiting for the console.
	int busy = app.wakingIndex >= 0 ? app.wakingIndex : app.launchState != 0 && app.launchIndex >= 0 ? app.launchIndex
	         : app.resume.index >= 0 ? app.resume.index : -1;
	if (busy < 0 && app.autoPlay) {
		busy = int(homeConsole);
		for (size_t i = 0; i < consoles.size(); i++) if (SDL_strcasecmp(consoles[i].nickname.c_str(), app.autoPlayName.c_str()) == 0) busy = int(i);
	}
	if (busy >= 0 && busy < int(consoles.size())) {
		const Console c = consoles[size_t(busy)];
		homeConsole = size_t(busy);
		app.network.setHost(c.host);
		const char *ps = c.ps5 ? "o PS5" : "o PS4";
		bool waking = app.wakingIndex >= 0, launching = app.launchState != 0 && app.launchIndex >= 0;
		std::string first = waking ? std::string("Acordando ") + ps : launching ? "Abrindo o jogo" : app.resume.index >= 0
		                  ? std::string("Esperando ") + ps : std::string("Procurando ") + ps;
		std::string id = !app.relaunchTitle.empty() ? app.relaunchTitle : waking || launching ? chosenGame : c.lastTitleID, name;
		if (id.empty()) id = c.lastTitleID;
		{
			std::lock_guard<std::mutex> g(app.libraryLock);
			for (auto &x : app.library) if (sameTitle(x.titleID, id)) { name = x.name; break; }
		}
		if (name.empty() && sameTitle(id, c.lastTitleID)) name = c.lastGame;
		if (connectingScreen(first, false, name, id, c, app.notice)) {
			SDL_Log("Cancelado antes de conectar (%s)", first.c_str());
			bool resuming = app.resume.index >= 0;
			if (launching) showToast("Cancelado. O pedido já foi à PSN: o jogo ainda pode abrir no console.");
			app.wakingIndex = -1;
			app.launchIndex = -1; // the request to PSN finishes by itself; it no longer connects
			app.resume.index = -1;
			app.autoPlay = false;
			app.relaunchTitle.clear();
			app.notice.clear();
			if (resuming) { // the session it was coming back to ends here
				app.resume.internetUntil = 0;
				if (app.previousPower >= 0) { AllyPower::set(app.previousPower); app.previousPower = -1; }
				if (app.launcher.active) finishLauncher(app.launcher.streamed ? 0 : 14);
			}
		}
		return;
	}
	connectSteps.clear();

	Console &c = consoles[homeConsole];
	const std::string ps = c.ps5 ? "PS5" : "PS4";
	app.network.setHost(c.host);
	LPDiscoveredHost h;
	bool found = findHost(c, h);
	int state = found ? h.state : -1;
	static double missingSince = 0; // it may just not have answered yet
	if (found) missingSince = 0;
	else if (missingSince == 0) missingSince = nowSeconds();
	PresenceGame open;
	bool playing = runningGame(c, open);
	std::vector<LibraryGame> games = shelfGames(c, playing ? &open : nullptr);

	// The chosen game: the one that has just been opened on the console, else what was chosen here.
	static std::string lastOpen;
	std::string openID = playing ? open.titleID : "";
	if (openID != lastOpen) { lastOpen = openID; if (!openID.empty()) { chosenGame = openID; chosenByHand = false; } }
	if (!chosenByHand && !games.empty()) chosenGame = games[0].titleID; // the open one, else the last one
	int selected = -1;
	for (size_t i = 0; i < games.size(); i++) if (sameTitle(games[i].titleID, chosenGame)) { selected = int(i); break; }
	if (selected < 0 && !chosenGame.empty()) { // chosen in the library, further back than the shelf goes
		std::lock_guard<std::mutex> g(app.libraryLock);
		for (auto &x : app.library) if (sameTitle(x.titleID, chosenGame)) { games.insert(games.begin() + (playing && !games.empty() ? 1 : 0), x); selected = playing && games.size() > 1 ? 1 : 0; break; }
	}
	if (selected < 0) { selected = 0; chosenGame = games.empty() ? "" : games[0].titleID; }
	const LibraryGame *game = games.empty() ? nullptr : &games[size_t(selected)];
	bool isOpen = game && playing && sameTitle(open.titleID, game->titleID);
	bool opens = game && !isOpen && c.ps5 && game->platform != "PS4" ? app.psn.connected() : false; // PSN can start it

	screens::Home v;
	v.title = game ? game->name : c.nickname;
	v.art = game ? artFor(game->titleID) : nullptr;
	v.console = consoles.size() > 1 ? c.nickname : ps;
	v.consoles = int(consoles.size());
	for (auto &g : games) {
		v.shelf.push_back(cardFor(g));
		screens::Game &card = v.shelf.back();
		card.open = playing && sameTitle(open.titleID, g.titleID);
		card.cover = coverFor(card);
	}
	v.selected = selected;

	enum Act { None, Play, Launch, Controller, Wake, Search, Internet };
	Act act[3] = {None, None, None};
	std::string played = !game ? "" : game->minutesPlayed == 0 && game->lastPlayed == 0 ? "Você ainda não abriu este jogo. "
	                   : game->minutesPlayed ? (game->minutesPlayed < 60 ? hoursText(game->minutesPlayed) + " de jogo. " : hoursText(game->minutesPlayed) + " de jogo. ") : "";
	Act start = opens && chosenByHand && !(state == LP_HOST_STANDBY && game && sameTitle(game->titleID, c.lastTitleID)) ? Launch : Play;
	if (state == LP_HOST_READY) {
		if (isOpen) {
			v.status = c.lastTitleID == open.titleID && c.lastSince > 0 ? "Aberto no " + ps + " desde " + clockTime(c.lastSince) : "Aberto no " + ps;
			v.primary = "Continuar jogando"; act[0] = Play;
			v.second = "Só controle"; v.secondIcon = ui::Icon::Pad; act[1] = Controller;
		} else if (opens) {
			v.status = played + "O " + ps + " abre o jogo e o LANPlay já conecta.";
			v.primary = "Abrir e jogar"; act[0] = Launch;
			v.second = "Só conectar"; v.secondIcon = ui::Icon::Console; act[1] = Play;
			v.third = "Só controle"; v.thirdIcon = ui::Icon::Pad; act[2] = Controller;
		} else {
			v.status = "O " + ps + " está ligado.";
			v.primary = "Jogar"; act[0] = Play;
			v.second = "Só controle"; v.secondIcon = ui::Icon::Pad; act[1] = Controller;
		}
		std::string link;
		double ping;
		app.network.read(link, ping);
		WifiLink w = app.network.wifi();
		bool wifi = link != "Cabo" && w.connected;
		v.wire = ui::Wire::On;
		v.wireLabel = wifi && !w.band().empty() ? w.band() : link.empty() ? "Na rede" : link;
		if (ping >= 0) v.wireLabel += ", " + comma(ping) + " ms";
		if (wifi && w.slowBand()) v.wireLabel += ", prefira a rede de 5 GHz";
		else if (wifi && w.weak()) v.wireLabel += ", sinal fraco";
	} else if (state == LP_HOST_STANDBY) {
		v.status = played + (start == Launch ? "O " + ps + " acorda e abre este jogo." : "O " + ps + " está em repouso.");
		v.primary = "Acordar e jogar"; act[0] = start;
		v.second = "Só acordar"; v.secondIcon = ui::Icon::Moon; act[1] = Wake;
		v.wire = ui::Wire::Rest;
		if (start == Launch) { v.third = "Só conectar"; v.thirdIcon = ui::Icon::Console; act[2] = Play; }
		v.wireLabel = "Pronto para acordar";
	} else if (nowSeconds() - missingSince < 4) {
		v.status = "Procurando o " + ps + " na rede…";
		v.primary = "Jogar"; act[0] = Play;
		v.wireLabel = "Procurando";
	} else if (app.remote.connected()) {
		v.status = played + "O " + ps + " não respondeu nesta rede: o jogo vem pela internet. Ele precisa estar ligado ou em repouso.";
		if (start == Launch) { // another game was picked: say so, and let them just connect
			v.primary = "Abrir pela internet";
			v.second = "Só conectar"; v.secondIcon = ui::Icon::Console; act[1] = Play;
			v.third = "Procurar de novo"; v.thirdIcon = ui::Icon::Refresh; act[2] = Search;
		} else {
			v.primary = "Jogar pela internet";
			v.second = "Procurar de novo"; v.secondIcon = ui::Icon::Refresh; act[1] = Search;
		}
		v.primaryIcon = ui::Icon::Globe; act[0] = start;
		v.wire = ui::Wire::Away;
		v.wireLabel = "Pela internet";
	} else {
		v.status = "O " + ps + " não respondeu nesta rede. Veja se ele está ligado ou em repouso.";
		v.primary = "Procurar de novo"; v.primaryIcon = ui::Icon::Refresh; act[0] = Search;
		v.second = "Tentar mesmo assim"; v.secondIcon = ui::Icon::Play; act[1] = Play;
		v.third = "Jogar pela internet"; v.thirdIcon = ui::Icon::Globe; act[2] = Internet;
		v.wireLabel = "Sem resposta";
	}
	if (!app.gamepad) v.status += " Nenhum controle: ligue o modo controle do Ally.";
	HomeNotice which = homeNotice(v.notice);

	screens::Bar bar = topBarState(0);
	screens::HomeAnswer a = screens::home(v, bar);
	showNotice(!v.notice.text.empty());
	int index = int(homeConsole);
	auto run = [&](Act what) {
		switch (what) {
			case Play: play(index); break;
			case Launch: playGame(index, *game, isOpen); break;
			case Controller: startStream(index, true); break;
			case Wake:
				showToast(lp_wakeup(c.host.c_str(), c.registKey.data(), c.ps5) == 0 ? "Sinal enviado: o " + ps + " liga em alguns segundos."
				                                                                     : "Não foi possível enviar o sinal para acordar o console.");
				break;
			case Search: missingSince = 0; stopDiscovery(); startDiscovery(); showToast("Procurando o " + ps + " na rede…"); break;
			case Internet: openSettings(CatPSN); break;
			default: break;
		}
	};
	switch (a.kind) {
		case screens::HomeAnswer::Primary: run(act[0]); break;
		case screens::HomeAnswer::Second: run(act[1]); break;
		case screens::HomeAnswer::Third: run(act[2]); break;
		case screens::HomeAnswer::Select: if (a.index < int(games.size())) { chosenGame = games[size_t(a.index)].titleID; chosenByHand = true; } break;
		case screens::HomeAnswer::Launch:
			if (a.index < int(games.size())) {
				LibraryGame g = games[size_t(a.index)];
				playGame(index, g, playing && sameTitle(open.titleID, g.titleID));
			}
			break;
		case screens::HomeAnswer::All: app.screen = Screen::Library; break;
		case screens::HomeAnswer::NextConsole:
			homeConsole = (homeConsole + 1) % consoles.size();
			chosenGame.clear();
			chosenByHand = false;
			lastOpen.clear();
			break;
		case screens::HomeAnswer::Notice: answerNotice(which, a.index); break;
		case screens::HomeAnswer::Quit: homeQuit(); break;
		default: break;
	}
	followTab(bar);
}

// MARK: - Sessions

static void historyScreen() {
	screens::Sessions v;
	double all = 0;
	for (auto &r : app.history.records) all += r.seconds;
	v.title = app.history.records.empty() ? "Nenhuma sessão ainda" : hoursText(int(all / 60)) + " de jogo pelo Ally";
	auto totals = app.history.totals();
	int most = 1;
	for (auto &t : totals) most = std::max(most, t.seconds);
	for (size_t i = 0; i < totals.size() && i < 5; i++)
		v.totals.push_back({totals[i].name, duration(totals[i].seconds), float(totals[i].seconds) / float(most), app.art.cover(app.renderer, totals[i].titleID)});
	for (auto &r : app.history.records) {
		if (v.sessions.size() >= 100) break;
		SDL_DateTime d;
		SDL_TimeToDateTime(SDL_Time(r.start * 1e9), &d, true);
		char when[32];
		SDL_snprintf(when, sizeof(when), "%02d/%02d, %02d:%02d", d.day, d.month, d.hour, d.minute);
		v.sessions.push_back({when, r.game.empty() ? r.console : r.game, duration(r.seconds),
		                      r.rttMs > 0 ? comma(r.rttMs) + " ms, " + comma(r.mbps, 0) + " Mbps" : "sem medida",
		                      r.localMs > 0 ? comma(r.localMs) + " ms" : "sem medida"});
	}
	v.art = artFor(chosenGame);
	screens::Bar bar = topBarState(2);
	if (screens::sessions(v, bar)) app.screen = Screen::Home;
	followTab(bar);
}

// MARK: - Sending logs (the receiver on Coolify: logserver/ in this repo)

static const char *kLogsURL = "https://lanplay-logs.buzato.dev.br/v1/log";
static const char *kLogsToken = "Authorization: Bearer lpup-6d2e91c4b7f05a38"; // send-only

static std::string prefFolder() {
	char *dir = SDL_GetPrefPath("Buzato", "LANPlay");
	std::string f = dir ? dir : "";
	SDL_free(dir);
	return f;
}

static std::string readFile(const std::string &path, size_t maxBytes = 1800 * 1024) {
	FILE *f = fopen(path.c_str(), "rb");
	if (!f) return "";
	std::string out;
	char buf[65536];
	size_t n;
	while ((n = fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
	fclose(f);
	if (out.size() > maxBytes) out = "[…início cortado…]\n" + out.substr(out.size() - maxBytes); // the end says why
	return out;
}

/// Sends `text` in the background; `done` gets the result message (empty = do not tell).
static void sendLog(const std::string &text, const char *kind, bool tell) {
	std::string body = std::string("LANPlay ") + LP_VERSION + " (build " + std::to_string(LP_BUILD) + ")\n" + text;
	std::string url = std::string(kLogsURL) + "?kind=" + kind + "&build=" + std::to_string(LP_BUILD);
	std::thread([body, url, tell] {
		HttpResponse r = httpPost(url, body, {kLogsToken, "Content-Type: text/plain; charset=utf-8"});
		SDL_Log("Envio do log: HTTP %ld", r.status);
		if (tell) showToast(r.status == 200 ? "Log enviado. Obrigado!" : "Não foi possível enviar o log (HTTP " + std::to_string(r.status) + ").");
	}).detach();
}

/// At startup: when the last run crashed or ended without its normal goodbye (Windows ended it),
/// send that run's log when the user allowed it once and for all; otherwise offer it on the home screen.
static void reportLastRun() {
	std::string previous = readFile(prefFolder() + "session-anterior.log");
	if (previous.empty()) return;
	bool crashed = previous.find("==== LANPlay travou") != std::string::npos;
	bool clean = previous.find("LANPlay fechou normalmente") != std::string::npos;
	bool updated = previous.find("instalada") != std::string::npos; // closed to swap in an update
	if (!crashed && (clean || updated)) return;
	if (!app.store.settings.crashReports) {
		app.crashOffer = previous;
		app.crashOfferKind = crashed ? "crash" : "unexpected";
		return;
	}
	SDL_Log("A execução anterior %s: enviando o log", crashed ? "travou" : "fechou sem a saída normal");
	sendLog(previous, crashed ? "crash" : "unexpected", false);
}

// MARK: - Settings

/// A row with one of `values`; the current one is added when it is not on the list.
static bool pickRow(const char *label, int &value, std::vector<int> values, const std::function<std::string(int)> &name,
                    const char *help, bool enabled = true) {
	if (std::find(values.begin(), values.end(), value) == values.end()) {
		values.push_back(value);
		std::sort(values.begin(), values.end());
	}
	std::vector<std::string> names;
	for (int v : values) names.push_back(name(v));
	int i = int(std::find(values.begin(), values.end(), value) - values.begin());
	if (!ui::rowChoice(label, i, names, help, enabled)) return false;
	value = values[size_t(i)];
	return true;
}

static std::string mbpsText(int kbps) { return std::to_string(kbps / 1000) + " Mbps"; }
static const std::vector<int> kRates = {5000, 10000, 15000, 20000, 25000, 30000, 35000, 40000, 45000, 50000, 55000, 60000};

static bool percentRow(const char *label, float &value, float step, float low, float high, const char *help, bool enabled = true) {
	std::vector<int> values;
	for (float v = low; v < high + step / 2; v += step) values.push_back(int(std::lround(v * 100)));
	int percent = int(std::lround(value * 100));
	if (!pickRow(label, percent, values, [](int v) { return std::to_string(v) + "%"; }, help, enabled)) return false;
	value = float(percent) / 100;
	return true;
}

/// Something that cannot be undone: the second press, within a few seconds, does it.
static bool confirmRow(const char *label, const std::string &value, const char *help) {
	static std::string armed;
	static double until = 0;
	std::string key = std::to_string(ImGui::GetID(label));
	bool waiting = armed == key && nowSeconds() < until;
	if (!ui::rowAction(label, waiting ? "Aperte de novo para confirmar" : value, help)) return false;
	if (waiting) { armed.clear(); return true; }
	armed = key;
	until = nowSeconds() + 5;
	return false;
}

static void loginPSN() {
	void *hwnd = SDL_GetPointerProperty(SDL_GetWindowProperties(app.window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr);
	if (app.store.settings.fullscreen) SDL_SetWindowFullscreen(app.window, false); // the sign-in window goes on top
	LoginWindow::open(hwnd, [](const std::string &npsso, const std::string &remoteCode, const std::string &error) {
		if (app.store.settings.fullscreen) SDL_SetWindowFullscreen(app.window, true);
		if (npsso.empty()) { app.psnMessage = error; return; }
		app.psnBusy = true;
		app.psnMessage.clear();
		if (app.psnWorker.joinable()) app.psnWorker.join();
		app.psnWorker = std::thread([npsso, remoteCode] {
			std::string a = app.psn.connect(npsso);
			// The Remote Play page's code gives the token internet play needs; the npsso
			// one only when the window was closed before that step.
			std::string b = remoteCode.empty() ? app.remote.connect(npsso) : app.remote.connectWithCode(remoteCode);
			app.psnMessage = a.empty() && b.empty() ? "Conectada." : !a.empty() ? a : b;
			SDL_Log("Login PSN: jogo aberto %s, jogar pela internet %s", app.psn.connected() ? "conectado" : "desligado",
			        app.remote.connected() ? "conectado" : "desligado");
			app.psnBusy = false;
		});
	});
}

static void imageRows(Settings &s) {
	int res = s.resolution == 4 ? 1 : 0, fps = s.fps == 60 ? 1 : 0;
	if (ui::rowChoice("Resolução", res, {"720p", "1080p"}, "1080p usa toda a tela do Ally. 720p gasta menos rede e bateria.")) s.resolution = res ? 4 : 3;
	if (ui::rowChoice("Quadros por segundo", fps, {"30", "60"}, "O PS5 manda no máximo 60. Para 120 na tela, ligue o AFMF para o LANPlay no "
	                  "AMD Software ou no Armoury Crate; ele soma cerca de um quadro de atraso.")) s.fps = fps ? 60 : 30;
	pickRow("Taxa máxima", s.bitrateKbps, kRates, mbpsText, "Mais taxa, menos blocos na imagem e mais rede. Em casa, 30 Mbps ou mais; com sinal fraco, 15.");
	ui::rowToggle("Ajustar a taxa sozinho", s.autoQuality, "Aprende quanto a rede de cada console aguenta. A taxa máxima vira o teto.");
	for (size_t i = 0; i < app.store.consoles.size(); i++) {
		Console &c = app.store.consoles[i];
		if (!s.autoQuality || c.learnedKbps <= 0) continue;
		ImGui::PushID(int(i));
		if (ui::rowAction(("Esquecer a taxa de " + c.nickname).c_str(), mbpsText(c.learnedKbps), "O que o LANPlay aprendeu nesta rede. Esquecer volta a começar pela taxa máxima.")) {
			c.learnedKbps = 0;
			app.store.save();
		}
		ImGui::PopID();
	}
	ui::rowToggle("HEVC (H.265)", s.hevc, "Mais qualidade na mesma taxa. Desligue só se a imagem falhar.");
	ui::rowToggle("Melhorar a imagem", s.enhance, app.enhancer.ready() ? "Na placa de vídeo: amplia 720p com mais definição e desfaz o borrado da compressão."
	                                                                 : "Indisponível neste Windows: o motivo está no log.", app.enhancer.ready());
	if (s.enhance) percentRow("Nitidez", s.sharpness, 0.05f, 0, 1, "Quanto do borrado da compressão desfazer. Muito alto cria contornos.", app.enhancer.ready());
	ui::rowToggle("Sincronia vertical", s.vsync, "Tira os cortes na imagem e soma alguns milissegundos de atraso. Com a tela em 120 Hz e FreeSync, deixe desligada.");
	ui::rowToggle("Vídeo direto na GPU", s.directVideo, "Menos atraso e menos bateria. Desliga sozinho se o LANPlay fechar de repente com ele ligado.");
	ui::rowToggle("Tela cheia", s.fullscreen, "Desligada, o LANPlay vira uma janela.");
	ui::rowNote("Resolução, quadros, taxa e HEVC valem a partir da próxima conexão.");
}

static void soundRows(Settings &s) {
	ui::rowToggle("Som com menos atraso", s.lowLatencyAudio, "Direto na placa de som do Windows (WASAPI), sem fila no caminho.");
	ui::rowToggle("Vibração háptica dos jogos de PS5", s.hapticRumble, "Transforma a vibração fina do DualSense em vibração nos motores do Ally.");
	if (s.hapticRumble) percentRow("Intensidade", s.hapticStrength, 0.25f, 0.25f, 2, "A força da vibração háptica nos motores do Ally.");
	ui::rowToggle("DualSense pelo cabo: vibração de verdade", s.dualSenseHaptics, "Com o controle do PS5 ligado no USB, a vibração háptica sai nos atuadores dele.");
	ui::rowToggle("DualSense: gatilhos adaptativos", s.triggerEffects, "A resistência dos gatilhos que os jogos de PS5 pedem.");
	if (app.padIsDualSense) ui::rowNote(app.dualSense.isOpen() ? "DualSense conectado pelo cabo: vibração de verdade."
	                                                          : "DualSense no Bluetooth, ou sem a saída de som: a vibração háptica vira vibração comum.");
}

static void controlRows(Settings &s) {
	int percent = -1;
	std::string pad = controllerName();
	if (app.gamepad) {
		SDL_PowerState ps = SDL_GetGamepadPowerInfo(app.gamepad, &percent);
		if (percent >= 0) pad += ", " + std::to_string(percent) + "%" + (ps == SDL_POWERSTATE_CHARGING ? " carregando" : "");
	}
	ui::rowNote("Controle em uso: " + pad + (app.gamepad ? "" : ". Ligue o modo controle do Ally."));
	ui::rowToggle("Giroscópio", s.motion, "Mira por movimento nos jogos que usam: o giroscópio do próprio Ally, ou o do DualSense quando ele está ligado.");
	ui::rowHeading("Botões extras");
	int remove = -1;
	std::vector<std::string> actions;
	for (int k = 1; k < ActCount; k++) actions.push_back(bindActionNames[k]);
	for (size_t i = 0; i < s.bindings.size(); i++) {
		Binding &b = s.bindings[i];
		ImGui::PushID(int(i));
		int a = b.action - 1;
		std::string name = bindingName(b.kind, b.code);
		if (ui::rowChoice(name.c_str(), a, actions, "O que este botão faz durante o jogo.")) b.action = a + 1;
		if (confirmRow(("Remover " + name).c_str(), "", "O botão volta a valer como antes.")) remove = int(i);
		ImGui::PopID();
	}
	if (remove >= 0) s.bindings.erase(s.bindings.begin() + remove);
	if (ui::rowAction("Adicionar botão", app.capturing ? "Aperte o botão agora (Esc cancela)" : "", "Para M1, M2, teclas e pás: escolha aqui e depois aperte o botão.")) {
		app.capturing = true;
		app.capturedKind = -1;
	}
	if (app.capturedKind >= 0) { // a press came in: bind it (default: PS) or keep the one it already has
		bool exists = false;
		for (auto &b : s.bindings) if (b.kind == app.capturedKind && b.code == app.capturedCode) exists = true;
		if (!exists) s.bindings.push_back({app.capturedKind, app.capturedCode, s.bindings.empty() ? int(ActPS) : int(ActClip)});
		app.capturedKind = -1;
	}
	ui::rowNote("Os botões traseiros do Ally não chegam aos jogos sozinhos. No Armoury Crate, em Controle, Mapeamento de botões, "
	            "dê a M1 e M2 uma tecla (F13 e F14, por exemplo) e adicione aqui.");
	ui::rowHeading("Combinações durante o jogo");
	ui::rowNote("View + Menu: menu do LANPlay\nView + B: botão PS\nView + X: clique do touchpad\nView + Y: barra de status\n"
	            "View + A: microfone\nView + LB: capturar a tela\nView + RB: salvar o clipe\nView sozinho: Create\nTela de toque: touchpad");
	ui::rowHeading("DualSense no Ally");
	ui::rowNote("Pareie o controle do PS5 no Bluetooth do Windows ou ligue pelo cabo: ele passa a ser o controle do jogo. Create faz o "
	            "papel do View (Create + Options abre o menu). PS, touchpad, giroscópio, luz, gatilhos e microfone funcionam direto.");
}

struct LightPreset { const char *name; uint32_t rgb; };
static const LightPreset lightPresets[] = {{"Azul PlayStation", 0x0070D1}, {"Vermelho", 0xE0102A}, {"Laranja", 0xFF7A00}, {"Amarelo", 0xFFC400},
                                           {"Verde", 0x1ED760}, {"Ciano", 0x00C8E0}, {"Roxo", 0x8A2BE2}, {"Rosa", 0xFF3D9A}, {"Branco", 0xFFFFFF}};

static void energyRows(Settings &s) {
	std::vector<std::string> modes = {"Não mudar", "Silencioso", "Desempenho", "Turbo"};
	int choice = s.powerMode < 0 ? 0 : s.powerMode == AllyPower::Silent ? 1 : s.powerMode == AllyPower::Performance ? 2 : 3;
	if (ui::rowChoice("Modo do Ally durante o jogo", choice, modes, app.allyPower ? "O modo de antes volta quando o jogo termina. Para streaming, Silencioso basta e gasta menos."
	                  : "Só no ROG Ally, com o driver da ASUS.", app.allyPower))
		s.powerMode = choice == 0 ? -1 : choice == 1 ? AllyPower::Silent : choice == 2 ? AllyPower::Performance : AllyPower::Turbo;
	ui::rowToggle("Poupar na bateria", s.batterySaver, "Fora da tomada, usa 720p e até 15 Mbps.");
	ui::rowToggle("Voltar ao jogo depois do repouso", s.resumeAfterSleep, "O Ally dormiu no meio do jogo: ao acordar, o LANPlay reconecta sozinho.");
	ui::rowToggle("Wi-Fi em modo de jogo", s.wifiTuning, "Durante o jogo, sem economia de energia nem buscas de rede em segundo plano.");
	ui::rowHeading("Luzes");
	if (ui::rowToggle("Luzes com a cor do jogo", s.lights, "Os anéis do Ally acendem com a cor que o jogo manda para o controle do PS5.") && !s.lights)
		app.lights.restore(s.lightColor);
	if (!s.lights) return;
	std::vector<std::string> names;
	int which = -1;
	for (auto &p : lightPresets) { if (p.rgb == s.lightColor) which = int(names.size()); names.push_back(p.name); }
	names.push_back("Outra");
	int custom = int(names.size()) - 1;
	static bool other = false; // "Outra" chosen, with a colour that happens to be one of the list
	if (which < 0) other = true;
	int shown = other ? custom : which;
	bool changed = false;
	if (ui::rowChoice("Sua cor", shown, names, "Vale no começo do jogo, até ele mandar a dele, e depois de sair.")) {
		other = shown == custom;
		if (!other) { s.lightColor = lightPresets[shown].rgb; changed = true; }
	}
	if (other) {
		float h, sat, val;
		ImGui::ColorConvertRGBtoHSV(((s.lightColor >> 16) & 255) / 255.f, ((s.lightColor >> 8) & 255) / 255.f, (s.lightColor & 255) / 255.f, h, sat, val);
		int hue = int(std::lround(h * 24)) % 24, strength = std::clamp(int(std::lround(sat * 10)), 0, 10);
		std::vector<std::string> hues, strengths;
		for (int i = 0; i < 24; i++) hues.push_back(std::to_string(i * 15) + "°");
		for (int i = 0; i <= 10; i++) strengths.push_back(std::to_string(i * 10) + "%");
		bool a = ui::rowChoice("Tom", hue, hues, "A volta das cores: 0° vermelho, 120° verde, 240° azul.");
		bool b = ui::rowChoice("Intensidade da cor", strength, strengths, "0% é branco.");
		if (a || b) {
			float r, g, bl;
			ImGui::ColorConvertHSVtoRGB(float(hue) / 24, float(strength) / 10, 1, r, g, bl);
			s.lightColor = (uint32_t(r * 255 + 0.5f) << 16) | (uint32_t(g * 255 + 0.5f) << 8) | uint32_t(bl * 255 + 0.5f);
			changed = true;
		}
	}
	if (changed) app.lights.restore(s.lightColor); // shown at once (and kept)
	if (ui::rowAction("Testar as luzes", app.lightTestUntil > 0 ? "Testando" : "", "Pisca vermelho, verde e azul.")) {
		app.lightTest = 0;
		app.lightTestUntil = nowSeconds() + 3;
	}
	ui::rowNote("Controle das luzes: " + app.lights.status() + ". Se o Armoury Crate trocar a cor de volta, deixe o efeito dele em Estático.");
}

static void drawHud(bool preview);
static void hudRows(Settings &s);
static bool profileRows(GameProfile &p);

static void profilesRows() {
	bool changed = false;
	int remove = -1;
	static int editing = -1;
	auto &profiles = app.store.profiles;
	ui::rowNote("Cada jogo pode ter a própria imagem, taxa, modo do Ally, vibração e giroscópio. Durante o jogo, View + Menu também abre o perfil dele.");
	for (size_t i = 0; i < profiles.size(); i++) {
		GameProfile &p = profiles[i];
		ImGui::PushID(int(i));
		bool on = editing == int(i);
		if (ui::rowAction((p.name.empty() ? p.titleID : p.name).c_str(), on ? "Fechar" : "Editar", "O que este jogo muda nas configurações gerais.")) editing = on ? -1 : int(i);
		if (editing == int(i)) {
			if (profileRows(p)) changed = true;
			if (confirmRow("Apagar este perfil", "", "O jogo volta a usar as configurações gerais.")) remove = int(i);
		}
		ImGui::PopID();
	}
	if (remove >= 0) { profiles.erase(profiles.begin() + remove); editing = -1; changed = true; }
	std::vector<std::pair<std::string, std::string>> games; // the library's, without a profile yet
	{
		std::lock_guard<std::mutex> g(app.libraryLock);
		for (auto &x : app.library)
			if (!x.titleID.empty() && !app.store.profileFor(x.titleID, x.name)) games.push_back({x.titleID, x.name});
	}
	if (games.empty()) ui::rowNote("Para criar um perfil antes de jogar, entre na PSN: a lista dos seus jogos aparece aqui.");
	else {
		ui::rowHeading("Novo perfil");
		static int pick = 0;
		pick = std::clamp(pick, 0, int(games.size()) - 1);
		std::vector<std::string> names;
		for (auto &g : games) names.push_back(g.second);
		ui::rowChoice("Jogo", pick, names, "Dos seus jogos, os que ainda não têm perfil. O mais recente vem primeiro.");
		if (ui::rowAction("Criar o perfil", "", "Começa igual às configurações gerais.")) {
			GameProfile p;
			p.titleID = games[size_t(pick)].first;
			p.name = games[size_t(pick)].second;
			profiles.push_back(p);
			editing = int(profiles.size()) - 1;
			changed = true;
		}
	}
	if (changed) app.store.save();
}

static void clipRows(Settings &s) {
	pickRow("Guardar os últimos", s.clipSeconds, {0, 30, 60, 120}, [](int v) {
		return v == 0 ? std::string("Desligado") : v < 60 ? std::to_string(v) + " segundos" : v == 60 ? std::string("1 minuto") : std::to_string(v / 60) + " minutos";
	}, "O LANPlay guarda o fim do jogo na memória; View + RB salva em vídeo.");
	ui::rowNote("View + RB salva o clipe na pasta Vídeos, LANPlay.\nView + LB salva uma captura na pasta Imagens, LANPlay.");
}

static void accountRows() {
	bool presence = app.psn.connected(), internet = app.remote.connected();
	ui::rowNote("Com a PSN, o LANPlay mostra os seus jogos, sabe qual está aberto, abre qualquer um direto e joga fora de casa. O acesso fica "
	            "criptografado neste Windows.");
	if (presence || internet) {
		PresenceGame g;
		std::string now = app.psn.presence(g) ? "Aberto agora: " + g.name : app.psn.lastStatus();
		ui::rowNote(std::string("Seus jogos: ") + (presence ? "conectado" : "desligado") + "\nJogar pela internet: " + (internet ? "conectado" : "desligado")
		            + (presence && !now.empty() ? "\n" + now : ""));
	}
	if (!presence || !internet) {
		bool opening = app.psnBusy || LoginWindow::isOpen();
		if (ui::rowAction(presence || internet ? "Entrar de novo na PSN" : "Entrar na PSN", opening ? "Entrando" : "", "Abre a página da Sony aqui mesmo: senha, código de verificação e teclado de toque funcionam.", !opening)) loginPSN();
	}
	if ((presence || internet) && confirmRow("Sair da PSN", "", "Apaga o acesso deste Windows. Os consoles continuam pareados.")) {
		app.psn.disconnect();
		app.remote.disconnect();
		forgetLibrary();
	}
	if (!app.psnBusy && !app.psnMessage.empty()) ui::rowNote(app.psnMessage);
	// The account ID the Remote Play login reports fills the pairing field when it is empty.
	static char account[32] = "";
	static std::string loaded = "-";
	if (!app.psnBusy && app.store.accountIDBase64.empty() && !app.remote.accountID().empty()) {
		app.store.accountIDBase64 = app.remote.accountID();
		app.psn.setAccount(app.store.accountIDBase64);
	}
	if (loaded != app.store.accountIDBase64) { loaded = app.store.accountIDBase64; SDL_strlcpy(account, loaded.c_str(), sizeof(account)); }
	ui::rowHeading("Se precisar");
	if (ui::rowInput("ID da conta", account, sizeof(account), "O ID da sua conta em base64, usado para parear. Entrar na PSN preenche sozinho.")) {
		app.store.accountIDBase64 = loaded = account;
		app.psn.setAccount(app.store.accountIDBase64);
	}
	if (presence && internet) return;
	static bool manual = false;
	if (ui::rowAction("Entrar colando o npsso", manual ? "Fechar" : "", "Para quando a página da Sony não abre aqui.")) manual = !manual;
	if (!manual) return;
	if (ui::rowAction("Abrir a página do npsso", "", "Entre na conta PlayStation no navegador antes. Depois copie o valor de npsso, ou o texto inteiro.")) SDL_OpenURL("https://ca.account.sony.com/api/v1/ssocookie");
	ui::rowInput("npsso", app.npsso, sizeof(app.npsso), "Cole aqui o valor copiado.", ImGuiInputTextFlags_Password);
	if (ui::rowAction("Conectar", app.psnBusy ? "Conectando" : "", "", !app.psnBusy && app.npsso[0])) {
		app.psnBusy = true;
		app.psnMessage.clear();
		if (app.psnWorker.joinable()) app.psnWorker.join();
		std::string pasted = app.npsso;
		SDL_memset(app.npsso, 0, sizeof(app.npsso));
		app.psnWorker = std::thread([pasted] {
			std::string a = app.psn.connect(pasted);
			std::string b = app.remote.connect(pasted);
			app.psnMessage = a.empty() && b.empty() ? "Conectada." : !a.empty() && !b.empty() ? a : (a.empty() ? b : a);
			app.psnBusy = false;
		});
	}
}

static void consoleRows() {
	auto &consoles = app.store.consoles;
	int remove = -1;
	for (size_t i = 0; i < consoles.size(); i++) {
		const Console &c = consoles[i];
		LPDiscoveredHost h;
		bool found = findHost(c, h);
		std::string detail = std::string(stateText(c)) + ", " + c.host;
		if (found && SDL_strlen(h.system_version) >= 4)
			detail += ", sistema " + std::to_string(SDL_atoi(std::string(h.system_version, 2).c_str())) + "." + std::string(h.system_version + 2, 2);
		ImGui::PushID(int(i));
		ui::rowHeading(c.nickname);
		ui::rowNote((c.ps5 ? "PS5 " : "PS4 ") + detail);
		if (consoles.size() > 1 && ui::rowAction("Mostrar na tela inicial", homeConsole == i ? "É este" : "", "Na tela inicial, X também troca de console.")) { homeConsole = i; chosenGame.clear(); chosenByHand = false; }
		if (ui::rowAction("Criar atalho para jogar direto", "", "Na área de trabalho: abre o LANPlay, acorda o console e conecta. Dá para adicionar no Armoury Crate e na Steam.")) {
			std::string err = createDesktopShortcut("Jogar no " + c.nickname, "--jogar \"" + c.nickname + "\"", "LANPlay: conecta ao " + c.nickname);
			showToast(err.empty() ? "Atalho criado na área de trabalho" : err);
		}
		if (confirmRow("Esquecer este console", "", "Para jogar nele de novo será preciso parear outra vez.")) remove = int(i);
		ImGui::PopID();
	}
	if (remove >= 0) {
		if (app.wakingIndex == remove) app.wakingIndex = -1;
		else if (app.wakingIndex > remove) app.wakingIndex--;
		if (app.launchIndex == remove) app.launchIndex = -1;
		else if (app.launchIndex > remove) app.launchIndex--;
		app.resume.index = -1;
		consoles.erase(consoles.begin() + remove);
		homeConsole = 0;
		app.store.save();
	}
	auto hosts = unpairedHosts();
	ui::rowHeading("Parear");
	for (auto &h : hosts) {
		ImGui::PushID(h.host_id);
		if (ui::rowAction((std::string("Parear ") + h.host_name).c_str(), h.ps5 ? "PS5" : "PS4", "Respondeu nesta rede e ainda não está pareado.")) pairWith(&h);
		ImGui::PopID();
	}
	if (ui::rowAction("Parear outro console", "", "Pelo endereço, para quando ele não aparece sozinho.")) pairWith(nullptr);
}

static void aboutRows(Settings &s) {
	std::string status;
	bool ready = false;
	switch (updater.state()) {
		case Updater::Checking: status = "Procurando atualização"; break;
		case Updater::Downloading: status = "Baixando a versão " + updater.version(); break;
		case Updater::Ready: ready = true; break;
		case Updater::UpToDate: status = "Esta é a versão mais nova"; break;
		case Updater::Failed: status = "Não foi possível procurar: " + updater.error(); break;
		default: break;
	}
	ui::rowNote(std::string("LANPlay ") + LP_VERSION + ", build " + std::to_string(LP_BUILD) + (status.empty() ? "" : "\n" + status));
	if (ready) {
		if (ui::rowAction(("Atualizar para a versão " + updater.version()).c_str(), "", "Fecha, troca os arquivos e abre de novo.")) installUpdate();
		if (!updater.notes().empty()) ui::rowNote(updater.notes());
	} else {
		bool idle = updater.state() == Updater::UpToDate || updater.state() == Updater::Failed;
		if (ui::rowAction("Procurar atualização", "", "O LANPlay também procura sozinho ao abrir e a cada meia hora.", idle)) updater.checkAgain();
	}
	ui::rowHeading("No Windows");
	ui::rowToggle("Avisos do Windows", s.notifications, "Quando o console liga, um jogo abre ou uma atualização fica pronta.");
	ui::rowToggle("Continuar na bandeja ao fechar", s.keepInTray, "Fechar a janela deixa o LANPlay perto do relógio.");
	ui::rowHeading("Se algo der errado");
	ui::rowToggle("Enviar o log quando travar", s.crashReports, "O log tem dados técnicos (PC, rede local, consoles e jogos), sem senhas nem contas. Desligado, o LANPlay pergunta.");
	if (ui::rowAction("Enviar o log agora", "", "As duas últimas execuções, para investigar um problema.")) {
		std::string folder = prefFolder();
		sendLog("=== session-anterior.log ===\n" + readFile(folder + "session-anterior.log", 900 * 1024) +
		        "\n=== session.log ===\n" + readFile(folder + "session.log", 900 * 1024), "manual", true);
	}
	ui::rowHeading("Sobre");
	if (ui::rowAction("Ver o código", "GitHub", "O LANPlay é livre (AGPL-3.0): github.com/buzato/lanplay-windows")) SDL_OpenURL("https://github.com/buzato/lanplay-windows");
	if (supportShown() && ui::rowAction("Pagar um café", "", "O LANPlay é gratuito.")) openSupport();
	if (ui::rowAction("Sair do LANPlay", "", "Na tela inicial, o botão Menu também sai.")) quitLANPlay();
	ui::rowNote("Dados e log em " + prefFolder() + "\nNúcleo chiaki-ng, vídeo FFmpeg, janela SDL3, interface Dear ImGui.");
}

static void settingsScreen() {
	Settings &s = app.store.settings;
	Settings before = s;
	std::string accountBefore = app.store.accountIDBase64;
	screens::Bar bar = topBarState(3);
	int category = settingsCategory;
	int wanted = screens::settingsBegin({"Imagem", "Som e vibração", "Controles", "Luzes e energia", "Barra de status", "Perfis", "Clipes", "Conta PSN",
	                                     "Consoles", "LANPlay"}, category, artFor(chosenGame), bar);
	switch (category) {
		case CatImage: imageRows(s); break;
		case CatSound: soundRows(s); break;
		case CatControls: controlRows(s); break;
		case CatEnergy: energyRows(s); break;
		case CatPanel: hudRows(s); break;
		case CatProfiles: profilesRows(); break;
		case CatClips: clipRows(s); break;
		case CatPSN: accountRows(); break;
		case CatConsoles: consoleRows(); break;
		default: aboutRows(s); break;
	}
	bool back = screens::settingsEnd();
	if (category == CatPanel) drawHud(true);
	if (settingsCategory == category) settingsCategory = wanted;
	if (category != CatControls) app.capturing = false;
	if (back && !app.capturing && app.screen == Screen::Settings) app.screen = Screen::Home;
	if (app.screen == Screen::Settings) followTab(bar);

	auto same = [](const Settings &a, const Settings &b) {
		return a.resolution == b.resolution && a.fps == b.fps && a.bitrateKbps == b.bitrateKbps && a.hevc == b.hevc
		       && a.vsync == b.vsync && a.showStats == b.showStats && a.fullscreen == b.fullscreen
		       && a.clipSeconds == b.clipSeconds && a.batterySaver == b.batterySaver && a.motion == b.motion
		       && a.notifications == b.notifications && a.keepInTray == b.keepInTray && a.lights == b.lights
		       && a.directVideo == b.directVideo && a.lightColor == b.lightColor && a.crashReports == b.crashReports
		       && a.hudFields == b.hudFields && a.hudPosition == b.hudPosition && a.autoQuality == b.autoQuality
		       && a.enhance == b.enhance && a.sharpness == b.sharpness && a.powerMode == b.powerMode
		       && a.hapticRumble == b.hapticRumble && a.hapticStrength == b.hapticStrength && a.wifiTuning == b.wifiTuning
		       && a.lowLatencyAudio == b.lowLatencyAudio && a.resumeAfterSleep == b.resumeAfterSleep
		       && a.dualSenseHaptics == b.dualSenseHaptics && a.triggerEffects == b.triggerEffects
		       && a.bindings.size() == b.bindings.size()
		       && std::equal(a.bindings.begin(), a.bindings.end(), b.bindings.begin(), [](const Binding &x, const Binding &y) {
			          return x.kind == y.kind && x.code == y.code && x.action == y.action;
		          });
	};
	if (!same(before, s) || accountBefore != app.store.accountIDBase64) app.store.save();
	if (before.fullscreen != s.fullscreen) SDL_SetWindowFullscreen(app.window, s.fullscreen);
	if (before.dualSenseHaptics != s.dualSenseHaptics && app.padIsDualSense) {
		if (s.dualSenseHaptics) app.dualSense.open();
		else app.dualSense.close();
	}
}

// MARK: - Pairing

static void onRegist(void *, int result, const LPRegisteredHost *host) {
	std::lock_guard<std::mutex> g(app.registLock);
	app.registResult = result;
	if (host) app.registered = *host;
}

static void pairScreen() {
	int result;
	LPRegisteredHost got;
	{ std::lock_guard<std::mutex> g(app.registLock); result = app.registResult; got = app.registered; }
	if (app.regist && result >= 0) {
		lp_regist_free(app.regist);
		app.regist = nullptr;
		if (result == 0) {
			Console c;
			c.nickname = got.nickname[0] ? got.nickname : app.pairHost;
			c.host = app.pairHost;
			c.ps5 = app.pairPS5;
			c.registKey.assign(got.regist_key, got.regist_key + 16);
			c.rpKey.assign(got.rp_key, got.rp_key + 16);
			c.macHex = toHex(got.mac, 6);
			app.store.consoles.push_back(c);
			app.store.accountIDBase64 = app.pairAccount;
			app.store.save();
			homeConsole = app.store.consoles.size() - 1;
			app.notice = "Pareado com " + c.nickname;
			app.pairPin[0] = 0;
			app.screen = Screen::Home;
			return;
		}
		app.notice = "O pareamento falhou. Confira o código (ele muda a cada tentativa) e o ID da conta.";
	}
	if (app.pairAccount[0] == 0 && !app.store.accountIDBase64.empty())
		SDL_strlcpy(app.pairAccount, app.store.accountIDBase64.c_str(), sizeof(app.pairAccount));

	ui::beginScreen("pairBack", artFor(chosenGame), 0.12f);
	ImGui::End();
	screens::panelBegin("pair", "Parear um console", "No console: Configurações, Sistema, Uso remoto, Vincular dispositivo. Digite aqui o código de 8 dígitos que ele mostra.");
	int kind = app.pairPS5 ? 0 : 1;
	ui::rowInput("Código do console", app.pairPin, sizeof(app.pairPin), "", ImGuiInputTextFlags_CharsDecimal);
	ui::rowInput("Endereço do console", app.pairHost, sizeof(app.pairHost));
	if (ui::rowChoice("Tipo", kind, {"PS5", "PS4"})) app.pairPS5 = kind == 0;
	ui::rowInput("ID da conta PSN", app.pairAccount, sizeof(app.pairAccount));
	bool busy = app.regist != nullptr;
	std::vector<uint8_t> account;
	bool accountOK = base64Decode(app.pairAccount, account) && account.size() == 8;
	bool valid = accountOK && SDL_strlen(app.pairPin) == 8 && app.pairHost[0];
	if (!accountOK && ui::rowAction("Entrar na PSN para preencher o ID", LoginWindow::isOpen() || app.psnBusy ? "Entrando" : "", "", !LoginWindow::isOpen() && !app.psnBusy)) loginPSN();
	if (!app.psnBusy && !accountOK && !app.remote.accountID().empty()) SDL_strlcpy(app.pairAccount, app.remote.accountID().c_str(), sizeof(app.pairAccount));
	ImGui::Dummy(ImVec2(1, ui::U(8)));
	bool cancel = false;
	if (ui::button("doPair", busy ? "Pareando…" : "Parear", ui::Icon::None, valid && !busy, 0, 82) && valid && !busy) {
		{ std::lock_guard<std::mutex> g(app.registLock); app.registResult = -1; }
		app.notice.clear();
		app.regist = lp_regist_start(app.pairHost, app.pairPS5, account.data(), uint32_t(SDL_atoi(app.pairPin)), onRegist, nullptr, nullptr);
		if (!app.regist) app.notice = "Não foi possível iniciar o pareamento.";
	}
	ImGui::SameLine(0, ui::U(16));
	if (ui::button("cancelPair", "Voltar", ui::Icon::None, false, 0, 82)) cancel = true;
	if (!app.notice.empty()) { ImGui::Dummy(ImVec2(1, ui::U(6))); ui::rowNote(app.notice); }
	if (screens::panelEnd()) cancel = true;
	if (cancel && !busy) { app.notice.clear(); app.screen = Screen::Home; }
}

static void pinDialog(Stream &st) {
	if (!app.pinDialog) return;
	screens::panelBegin("pin", "PIN de login", "O console pede o PIN do seu usuário para entrar.", 900);
	ui::rowInput("PIN", app.pin, sizeof(app.pin), "", ImGuiInputTextFlags_CharsDecimal);
	ImGui::Dummy(ImVec2(1, ui::U(8)));
	if (ui::button("sendPin", "Enviar", ui::Icon::None, true, 0, 82)) { st.setPin(app.pin); app.pinDialog = false; app.pin[0] = 0; }
	screens::panelEnd();
}

/// The console opened its keyboard: type here (the Windows touch keyboard comes up) and send.
static void keyboardDialog(Stream &st) {
	if (!app.keyboardOpen) return;
	screens::panelBegin("keyboard", "O console pediu um texto", "", 1100);
	// Not on the first frame: opening the panel moves the focus itself and would cancel this.
	if (app.keyboardFocus && !ImGui::IsWindowAppearing()) { ImGui::SetKeyboardFocusHere(); app.keyboardFocus = false; }
	bool enter = ui::rowInput("Texto", app.keyboardText, sizeof(app.keyboardText), "", ImGuiInputTextFlags_EnterReturnsTrue);
	if (ImGui::IsItemEdited()) st.keyboardText(app.keyboardText);
	ImGui::Dummy(ImVec2(1, ui::U(8)));
	if (ui::button("sendText", "Enviar", ui::Icon::None, true, 0, 82) || enter) { st.keyboardText(app.keyboardText); st.keyboardDone(true); app.keyboardOpen = false; }
	ImGui::SameLine(0, ui::U(16));
	if (ui::button("cancelText", "Cancelar", ui::Icon::None, false, 0, 82)) { st.keyboardDone(false); app.keyboardOpen = false; }
	screens::panelEnd();
}

static void drawToast() {
	std::string text;
	{
		std::lock_guard<std::mutex> g(app.toastLock);
		if (nowSeconds() > app.toastUntil) return;
		text = app.toast;
	}
	screens::toast(text);
}

// MARK: - Status bar (View + Y): one line, the fields the user picked

enum HudField : uint32_t {
	HudBattery, HudBatteryTime, HudWatts, HudSocWatts, HudTemp, HudBatteryTemp, HudCpu, HudGpu, HudMemory, HudAppMemory,
	HudFps, HudStreamFps, HudLatency, HudLatencyP95, HudRtt, HudBitrate, HudLost, HudDecode, HudResolution, HudNetwork,
	HudMic, HudClock, HudDisplay, HudPower, HudWifi, HudWifiRate, HudCount
};

struct HudInfo { const char *name, *group; };
static const HudInfo hudInfo[HudCount] = {
	{"Bateria (%)", "Bateria"}, {"Tempo de bateria", "Bateria"}, {"Consumo (W da bateria)", "Bateria"},
	{"Consumo do processador (W)", "Bateria"}, {"Temperatura", "Sistema"}, {"Temperatura da bateria", "Bateria"},
	{"Uso da CPU", "Sistema"}, {"Uso da GPU", "Sistema"}, {"Memória do sistema", "Sistema"}, {"Memória do LANPlay", "Sistema"},
	{"FPS na tela", "Jogo"}, {"FPS do console", "Jogo"}, {"Latência (chegada→tela)", "Jogo"}, {"Latência p95", "Jogo"},
	{"Rede (RTT)", "Jogo"}, {"Taxa de bits", "Jogo"}, {"Quadros perdidos", "Jogo"}, {"Decodificação", "Jogo"},
	{"Resolução", "Jogo"}, {"Conexão (local / internet)", "Jogo"}, {"Microfone", "Jogo"}, {"Relógio", "Sistema"},
	{"Tela (Hz)", "Sistema"}, {"Modo do Ally", "Sistema"}, {"Wi-Fi (banda, canal, sinal)", "Jogo"},
	{"Velocidade do Wi-Fi", "Jogo"},
};

static uint32_t hudFields() {
	uint32_t f = app.store.settings.hudFields;
	if (f) return f;
	return (1u << HudBattery) | (1u << HudBatteryTime) | (1u << HudWatts) | (1u << HudTemp) | (1u << HudFps)
	     | (1u << HudLatency) | (1u << HudRtt) | (1u << HudBitrate) | (1u << HudClock);
}

/// The bar itself. `preview`: drawn in the settings (stream fields show a dash).
static void drawHud(bool preview) {
	uint32_t fields = hudFields();
	SystemStats sys = app.monitor.read();
	const auto &st = app.shown;
	bool live = app.stream && !preview;
	const ImVec4 dim(0.62f, 0.66f, 0.72f, 1), good(0.92f, 0.94f, 0.97f, 1), warn(1.0f, 0.66f, 0.25f, 1), bad(1.0f, 0.38f, 0.34f, 1);
	struct Item { std::string label, value; ImVec4 color; };
	std::vector<Item> items;
	char b[64];
	auto add = [&](HudField f, const char *label, const std::string &value, ImVec4 color) {
		if (fields & (1u << f)) items.push_back({label, value, color});
	};
	auto num = [&](const char *fmt, double v) { SDL_snprintf(b, sizeof(b), fmt, v); return std::string(b); };
	const std::string none = "—";

	if (sys.batteryPercent >= 0)
		add(HudBattery, sys.charging ? "Carregando" : "Bateria", std::to_string(sys.batteryPercent) + "%",
		    sys.batteryPercent <= 15 && !sys.charging ? bad : sys.batteryPercent <= 30 && !sys.charging ? warn : good);
	else add(HudBattery, "Bateria", "na tomada", dim);
	if (sys.minutesLeft >= 0) {
		SDL_snprintf(b, sizeof(b), "%dh%02d%s", sys.minutesLeft / 60, sys.minutesLeft % 60, sys.charging ? " p/ encher" : "");
		add(HudBatteryTime, "Resta", b, good);
	} else add(HudBatteryTime, "Resta", none, dim);
	add(HudWatts, sys.charging ? "Entrando" : "Consumo", sys.batteryWatts >= 0 ? num("%.1f W", sys.batteryWatts) : none,
	    sys.batteryWatts > 25 ? warn : good);
	add(HudSocWatts, "SoC", sys.socWatts >= 0 ? num("%.1f W", sys.socWatts) : none, good);
	add(HudTemp, "Temp", sys.thermalC >= 0 ? num("%.0f °C", sys.thermalC) : none, sys.thermalC >= 90 ? bad : sys.thermalC >= 80 ? warn : good);
	add(HudBatteryTemp, "Bat", sys.batteryTempC >= 0 ? num("%.0f °C", sys.batteryTempC) : none, sys.batteryTempC >= 45 ? warn : good);
	add(HudCpu, "CPU", sys.cpuPercent >= 0 ? num("%.0f%%", sys.cpuPercent) : none, good);
	add(HudGpu, "GPU", sys.gpuPercent >= 0 ? num("%.0f%%", sys.gpuPercent) : none, good);
	if (sys.memTotalGB > 0) {
		SDL_snprintf(b, sizeof(b), "%.1f/%.0f GB", sys.memUsedGB, sys.memTotalGB);
		add(HudMemory, "RAM", b, sys.memUsedGB / sys.memTotalGB > 0.9 ? warn : good);
	} else add(HudMemory, "RAM", none, dim);
	add(HudAppMemory, "LANPlay", sys.appMemMB >= 0 ? num("%.0f MB", sys.appMemMB) : none, good);

	add(HudFps, "FPS", live ? num("%.0f", st.fps) : none, live && st.fps > 0 && st.fps < 50 ? warn : good);
	add(HudStreamFps, "Console", live && st.net.fps ? num("%.0f fps", double(st.net.fps)) : none, good);
	add(HudLatency, "Latência", live && st.avg > 0 ? num("%.1f ms", st.avg) : none, st.avg > 30 ? warn : good);
	add(HudLatencyP95, "p95", live && st.p95 > 0 ? num("%.0f ms", st.p95) : none, st.p95 > 50 ? warn : good);
	add(HudRtt, "Rede", live && st.net.rtt_ms > 0 ? num("%.1f ms", st.net.rtt_ms) : none,
	    st.net.rtt_ms > 40 ? bad : st.net.rtt_ms > 15 ? warn : good);
	add(HudBitrate, "Taxa", live ? num("%.1f Mbps", st.net.bitrate_mbps) : none, good);
	add(HudLost, "Perdidos", live ? std::to_string(st.lost) + "/s" : none, st.lost > 0 ? warn : good);
	add(HudDecode, "Decod.", live ? num("%.1f ms", st.decode) : none, st.decode > 8 ? warn : good);
	if (live && st.net.width) { SDL_snprintf(b, sizeof(b), "%ux%u", st.net.width, st.net.height); add(HudResolution, "Res", b, good); }
	else add(HudResolution, "Res", none, dim);
	if (live) {
		std::string link;
		double ping;
		app.network.read(link, ping);
		add(HudNetwork, "Conexão", app.stream->viaInternet() ? "internet (PSN)" : link.empty() ? "local" : link, good);
		add(HudMic, "Mic", app.stream->microphone() ? "ligado" : "desligado", app.stream->microphone() ? warn : dim);
	} else {
		add(HudNetwork, "Conexão", none, dim);
		add(HudMic, "Mic", none, dim);
	}
	add(HudDisplay, "Tela", app.displayHz ? std::to_string(app.displayHz) + " Hz" : none, good);
	{
		int mode = app.allyPower ? (app.previousPower >= 0 || app.store.settings.powerMode >= 0 ? app.store.settings.powerMode : -1) : -1;
		add(HudPower, "Modo", mode >= 0 && app.stream ? AllyPower::name(mode) : app.allyPower ? "Armoury Crate" : none, good);
	}
	{
		WifiLink w = app.network.wifi();
		if (w.connected) {
			std::string v = w.band();
			if (w.channel) v += (v.empty() ? "canal " : " · canal ") + std::to_string(w.channel);
			if (w.rssi) v += " · " + std::to_string(w.rssi) + " dBm";
			else if (w.quality >= 0) v += " · " + std::to_string(w.quality) + "%";
			add(HudWifi, "Wi-Fi", v, w.rssi && w.rssi < -75 ? bad : w.slowBand() || w.weak() ? warn : good);
			add(HudWifiRate, "Link", w.rxMbps ? std::to_string(w.rxMbps) + " Mbps" : none, w.rxMbps && w.rxMbps < 150 ? warn : good);
		} else {
			add(HudWifi, "Wi-Fi", "desconectado", dim);
			add(HudWifiRate, "Link", none, dim);
		}
	}
	{
		time_t t = time(nullptr);
		tm local;
		localtime_s(&local, &t);
		strftime(b, sizeof(b), "%H:%M", &local);
		add(HudClock, "", b, good);
	}
	if (items.empty()) return;

	const ImGuiViewport *vp = ImGui::GetMainViewport();
	float h = ImGui::GetFontSize() * 0.9f + S(14);
	bool bottom = app.store.settings.hudPosition == 1;
	float y = preview ? vp->Size.y - ui::U(62) - h : bottom ? vp->Size.y - h : 0; // the preview sits above the hints
	ImGui::SetNextWindowPos(ImVec2(vp->Pos.x, vp->Pos.y + y));
	ImGui::SetNextWindowSize(ImVec2(vp->Size.x, h));
	ImGui::SetNextWindowBgAlpha(preview ? 1 : 0.62f);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(16), S(7)));
	ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0);
	ImGui::Begin(preview ? "hudPreview" : "hud", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
	             ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings);
	ImGui::PushFont(app.semibold, ImGui::GetStyle().FontSizeBase * 0.82f);
	for (size_t i = 0; i < items.size(); i++) {
		if (i) ImGui::SameLine(0, S(22));
		if (!items[i].label.empty()) {
			ImGui::TextColored(dim, "%s", items[i].label.c_str());
			ImGui::SameLine(0, S(6));
		}
		ImGui::TextColored(items[i].color, "%s", items[i].value.c_str());
	}
	ImGui::PopFont();
	ImGui::End();
	ImGui::PopStyleVar(3);
}

/// Settings → Barra de status: what goes on it.
static void hudRows(Settings &s) {
	ui::rowToggle("Mostrar durante o jogo", s.showStats, "Uma linha com o que você escolher. View + Y liga e desliga.");
	ui::rowChoice("Posição", s.hudPosition, {"No topo", "Embaixo"});
	uint32_t fields = hudFields();
	for (const char *group : {"Bateria", "Sistema", "Jogo"}) {
		ui::rowHeading(group);
		for (int f = 0; f < HudCount; f++) {
			if (SDL_strcmp(hudInfo[f].group, group) != 0) continue;
			bool on = fields & (1u << f);
			if (ui::rowToggle(hudInfo[f].name, on, "A prévia da barra aparece embaixo desta tela.")) fields = on ? fields | (1u << f) : fields & ~(1u << f);
		}
	}
	if (fields != hudFields()) s.hudFields = fields ? fields : (1u << HudClock); // never "nothing": 0 means the defaults
	if (ui::rowAction("Voltar ao padrão")) s.hudFields = 0;
	ui::rowNote("Temperatura e consumo do processador dependem do que o Windows informa neste aparelho.");
}

/// Ends the session only to start it again on the same console (lower bitrate, a profile's settings).
static void reconnectSession(int kbps, int resolution) {
	int index = app.sessionIndex;
	bool internet = app.stream->viaInternet(), only = app.controllerOnly;
	app.reconnecting = true;
	endStream(false);
	app.reconnecting = false;
	startStream(index, only, internet, kbps, resolution);
}

/// The settings a game's profile changes during a session (rumble, gyroscope, the Ally's mode). Image,
/// frame rate and bitrate need a reconnect: when they differ, the menu offers it.
static void applySessionProfile(bool announce) {
	if (app.sessionIndex < 0 || app.sessionIndex >= int(app.store.consoles.size()) || !app.stream) return;
	const GameProfile *p = app.store.profileFor(app.sessionTitle, app.sessionGame);
	Settings target = sessionSettings(app.sessionIndex, app.stream->viaInternet(), app.controllerOnly, p, nullptr);
	app.live.hapticRumble = target.hapticRumble;
	app.live.hapticStrength = target.hapticStrength;
	app.live.motion = target.motion;
	if (app.allyPower) {
		int now = AllyPower::get();
		if (target.powerMode >= 0 && now >= 0 && now != target.powerMode && AllyPower::set(target.powerMode) && app.previousPower < 0)
			app.previousPower = now;
		else if (target.powerMode < 0 && app.previousPower >= 0) { AllyPower::set(app.previousPower); app.previousPower = -1; }
	}
	app.live.powerMode = target.powerMode;
	// Only what the profile itself sets (the Wi-Fi or the battery changing meanwhile is no reason to reconnect).
	app.profileOffer = !app.controllerOnly && p
	                   && ((p->resolution && target.resolution != app.sessionResolution) || (p->fps && target.fps != app.sessionFps)
	                       || (p->bitrateKbps && target.bitrateKbps != app.sessionKbps));
	if (!announce || !p) return;
	std::string name = app.sessionGame.empty() ? app.sessionTitle : app.sessionGame;
	showToast(app.profileOffer ? "Perfil de " + name + ": View + Menu → \"Reconectar com o perfil do jogo\" para a imagem dele."
	                           : "Perfil de " + name + " aplicado.");
}

/// During a session, PSN says which game is open (every 60 s): another game → its profile.
static void checkGameChange() {
	static double at = 0;
	double now = nowSeconds();
	if (now - at < 5 || !app.stream || app.sessionIndex < 0 || app.stream->phase() != Stream::Streaming) return;
	at = now;
	double startedUnix = double(time(nullptr)) - (now - app.sessionStart);
	PresenceGame g;
	if (app.psn.presenceAt() < startedUnix + 1 || !app.psn.presence(g) || g.titleID.empty() || g.titleID == app.sessionTitle) return;
	const Console &c = app.store.consoles[app.sessionIndex];
	if (!g.platform.empty() && SDL_strcasecmp(g.platform.c_str(), c.ps5 ? "PS5" : "PS4") != 0) return;
	app.sessionTitle = g.titleID;
	app.sessionGame = g.name;
	SDL_Log("Jogo aberto agora: %s (%s)", g.name.c_str(), g.titleID.c_str());
	applySessionProfile(true);
}

/// Windows came back from sleep (or the loop stood still for 10 s) in the middle of a game: the session
/// is gone, so end it and reconnect to the same console as soon as it answers.
static void onSystemResumed() {
	static double last = -1e9;
	double now = nowSeconds();
	if (now - last < 20) return;
	last = now;
	if (!app.store.settings.resumeAfterSleep || !app.stream || app.sessionIndex < 0 || app.sessionIndex >= int(app.store.consoles.size()))
		return;
	int index = app.sessionIndex;
	bool internet = app.stream->viaInternet(), only = app.controllerOnly;
	std::string name = app.store.consoles[index].nickname;
	SDL_Log("Repouso no meio do jogo: reconectando a %s", name.c_str());
	app.leaveDialog = app.pinDialog = app.profileDialog = false;
	app.reconnecting = true; // keeps the Ally's mode and the launcher waiting
	endStream(false);
	app.reconnecting = false;
	Wifi::endStreaming(); // the adapter came back reset: tuned again when the session starts
	app.resume.index = index;
	app.resume.host = app.store.consoles[index].host;
	app.resume.internet = internet;
	app.resume.controllerOnly = only;
	app.resume.startAt = now + (internet ? 6 : 1);
	app.resume.deadline = now + 90;
	app.resume.readySince = 0;
	app.resume.rediscoverAt = now + 6;
	app.notice = "Voltando ao jogo em " + name + "…";
}

static void updateResume() {
	auto &r = app.resume;
	if (r.index < 0) return;
	if (app.stream || app.wakingIndex >= 0 || r.index >= int(app.store.consoles.size()) || app.store.consoles[r.index].host != r.host) {
		r.index = -1; // started by hand, or the console was removed meanwhile
		return;
	}
	double now = nowSeconds();
	const Console &c = app.store.consoles[r.index];
	if (now > r.deadline) {
		r.index = -1;
		app.notice = c.nickname + " não respondeu depois do repouso. Toque em Jogar para tentar de novo.";
		if (app.previousPower >= 0) { AllyPower::set(app.previousPower); app.previousPower = -1; }
		if (app.launcher.active) finishLauncher(app.launcher.streamed ? 0 : 14);
		return;
	}
	if (now < r.startAt) return;
	int index = r.index;
	bool only = r.controllerOnly;
	if (r.internet) {
		r.internetUntil = r.deadline;
		r.index = -1;
		startStream(index, only, true);
		return;
	}
	if (now > r.rediscoverAt) { // the discovery socket may predate the Wi-Fi coming back
		stopDiscovery();
		startDiscovery();
		r.rediscoverAt = now + 8;
	}
	LPDiscoveredHost h;
	if (!findHost(c, h)) { r.readySince = 0; return; }
	if (h.state == LP_HOST_STANDBY) { r.index = -1; play(index); return; } // the console slept too: wake it
	if (h.state != LP_HOST_READY) return;
	if (!r.readySince) r.readySince = now;
	if (now - r.readySince < 1) return;
	r.index = -1;
	startStream(index, only);
}

// MARK: - Game profiles (UI)

static bool profileRows(GameProfile &p) {
	bool changed = false;
	const char *general = "Como no geral";
	changed |= pickRow("Resolução", p.resolution, {0, 3, 4}, [&](int v) { return v == 0 ? std::string(general) : v == 3 ? std::string("720p") : std::string("1080p"); }, "Muda ao reconectar.");
	changed |= pickRow("Quadros por segundo", p.fps, {0, 30, 60}, [&](int v) { return v ? std::to_string(v) : std::string(general); }, "Muda ao reconectar.");
	std::vector<int> rates = kRates;
	rates.insert(rates.begin(), 0);
	changed |= pickRow("Taxa máxima", p.bitrateKbps, rates, [&](int v) { return v ? mbpsText(v) : std::string(general); }, "Muda ao reconectar.");
	static const int modes[5] = {-2, -1, AllyPower::Silent, AllyPower::Performance, AllyPower::Turbo};
	int power = 0;
	for (int i = 0; i < 5; i++) if (modes[i] == p.powerMode) power = i;
	if (ui::rowChoice("Modo do Ally", power, {general, "Não mudar", "Silencioso", "Desempenho", "Turbo"}, "", app.allyPower)) { p.powerMode = modes[power]; changed = true; }
	int haptic = std::clamp(p.hapticRumble + 1, 0, 2);
	if (ui::rowChoice("Vibração háptica", haptic, {general, "Desligada", "Ligada"})) { p.hapticRumble = haptic - 1; changed = true; }
	int strength = int(std::lround(p.hapticStrength * 100));
	if (pickRow("Intensidade da vibração", strength, {0, 25, 50, 75, 100, 125, 150, 175, 200}, [&](int v) { return v ? std::to_string(v) + "%" : std::string(general); }, "")) {
		p.hapticStrength = float(strength) / 100;
		changed = true;
	}
	int motion = std::clamp(p.motion + 1, 0, 2);
	if (ui::rowChoice("Giroscópio", motion, {general, "Desligado", "Ligado"})) { p.motion = motion - 1; changed = true; }
	return changed;
}

/// View + Menu → "Perfil deste jogo": edit the open game's profile without leaving it.
static void profileDialog() {
	static GameProfile draft;
	static std::string draftFor;
	if (!app.profileDialog) { draftFor.clear(); return; }
	std::string key = app.sessionTitle + "|" + app.sessionGame;
	GameProfile *existing = app.store.profileFor(app.sessionTitle, app.sessionGame);
	if (draftFor != key) {
		draft = existing ? *existing : GameProfile{};
		if (!existing) { draft.titleID = app.sessionTitle; draft.name = app.sessionGame; }
		draftFor = key;
	}
	std::string name = app.sessionGame.empty() ? app.sessionTitle : app.sessionGame;
	enum { Nothing, Save, Remove, Close } act = Nothing;
	screens::panelBegin("profile", "Perfil de " + name, "Vale sempre que este jogo estiver aberto. Imagem e taxa mudam ao reconectar.");
	profileRows(draft);
	ImGui::Dummy(ImVec2(1, ui::U(8)));
	if (ui::button("saveProfile", "Salvar", ui::Icon::None, true, 0, 82)) act = Save;
	ImGui::SameLine(0, ui::U(16));
	if (existing) {
		if (ui::button("removeProfile", "Apagar o perfil", ui::Icon::None, false, 0, 82)) act = Remove;
		ImGui::SameLine(0, ui::U(16));
	}
	if (ui::button("closeProfile", "Voltar", ui::Icon::None, false, 0, 82)) act = Close;
	if (screens::panelEnd() && act == Nothing) act = Close;
	if (act == Nothing) return;
	app.profileDialog = false;
	if (act == Save) {
		if (existing) *existing = draft;
		else app.store.profiles.push_back(draft);
		app.store.save();
		applySessionProfile(true);
	} else if (act == Remove) {
		for (size_t i = 0; i < app.store.profiles.size(); i++)
			if (&app.store.profiles[i] == existing) { app.store.profiles.erase(app.store.profiles.begin() + i); break; }
		app.store.save();
		applySessionProfile(false);
		showToast("Perfil apagado: " + name + " volta às configurações gerais");
	}
}

static void gameMenu(Stream &st) {
	enum { Nothing, Close, PS, Clip, Shot, Mic, Lower, WithProfile, NewRate, Profile, Leave, Rest } act = Nothing;
	Settings &s = app.store.settings;
	static int wantedKbps = 0;
	screens::GameMenu v;
	const Console *c = app.sessionIndex >= 0 && app.sessionIndex < int(app.store.consoles.size()) ? &app.store.consoles[size_t(app.sessionIndex)] : nullptr;
	v.title = !app.sessionGame.empty() ? app.sessionGame : c ? c->nickname : "LANPlay";
	bool charging;
	int battery = batteryPercent(charging);
	v.status = std::string(app.controllerOnly ? "Só controle há " : "Jogando há ") + duration(int(app.sessionPlayed)) + (battery >= 0 ? ", " + std::to_string(battery) + "% de bateria" : "");
	const auto &n = app.shown;
	v.network = n.net.rtt_ms > 0 ? comma(n.net.rtt_ms) + " ms" : "sem medida";
	v.screen = n.avg > 0 ? comma(n.avg) + " ms" : "sem medida";
	v.picture = app.controllerOnly ? "sem vídeo" : comma(n.net.bitrate_mbps, 0) + " Mbps";
	v.console = !c || c->ps5 ? "PS5" : "PS4";
	v.wire = st.viaInternet() ? ui::Wire::Away : ui::Wire::On;
	WifiLink w = app.network.wifi();
	v.wireLabel = st.viaInternet() ? "Internet" : w.connected && !w.band().empty() ? w.band() : "Em casa";
	static double lastShown = 0;
	if (nowSeconds() - lastShown > 1) wantedKbps = app.sessionKbps; // just opened
	lastShown = nowSeconds();

	screens::gameMenuBegin(v);
	if (app.offerKbps > 0 && app.sessionIndex >= 0) {
		// Low enough that 1080p would look worse than 720p at the same rate: drop the resolution too.
		bool to720 = app.offerKbps <= 15000 && app.sessionResolution == 4;
		if (ui::rowAction("Reconectar com menos perda", (to720 ? "720p, " : "") + mbpsText(app.offerKbps))) act = Lower;
	}
	if (app.profileOffer && app.sessionIndex >= 0 && ui::rowAction("Reconectar com o perfil do jogo")) act = WithProfile;
	if (ui::rowAction("Botão PS", "View + B")) act = PS;
	if (!app.controllerOnly) {
		if (s.clipSeconds > 0 && ui::rowAction(("Salvar os últimos " + (s.clipSeconds < 60 ? std::to_string(s.clipSeconds) + " segundos" : s.clipSeconds == 60 ? std::string("60 segundos") : std::to_string(s.clipSeconds / 60) + " minutos")).c_str(), "View + RB")) act = Clip;
		if (ui::rowAction("Capturar a tela", "View + LB")) act = Shot;
		if (wantedKbps > 0) {
			pickRow("Taxa máxima", wantedKbps, kRates, mbpsText, "");
			if (wantedKbps != app.sessionKbps && ui::rowAction(("Reconectar com " + mbpsText(wantedKbps)).c_str())) act = NewRate;
		}
		if (s.enhance && app.enhancer.ready() && percentRow("Nitidez", s.sharpness, 0.05f, 0, 1, "")) app.store.save();
	}
	bool mic = st.microphone();
	if (ui::rowToggle("Microfone", mic)) act = Mic;
	if (ui::rowToggle("Barra de status", s.showStats)) app.store.save();
	if (!app.sessionTitle.empty() && !app.controllerOnly && ui::rowAction("Perfil deste jogo", app.store.profileFor(app.sessionTitle, app.sessionGame) ? "Em uso" : "")) act = Profile;
	int answer = screens::gameMenuEnd();
	if (answer == 1) act = Close;
	else if (answer == 2) act = Leave;
	else if (answer == 3) act = Rest;

	// The window is closed by now: what follows may end the session.
	if (act == Nothing) return;
	if (act == Mic) { runAction(ActMic); return; }
	app.leaveDialog = false;
	switch (act) {
		case PS: app.psUntil = nowSeconds() + 0.12; break;
		case Clip: saveClip(); break;
		case Shot: app.screenshotPending = true; break;
		case Lower: {
			int index = app.sessionIndex, kbps = app.offerKbps;
			bool to720 = kbps <= 15000 && app.sessionResolution == 4;
			app.store.consoles[size_t(index)].learnedKbps = kbps; // remember it for next time too
			app.store.save();
			reconnectSession(kbps, to720 ? 3 : 0);
			break;
		}
		case NewRate: {
			int kbps = wantedKbps, resolution = app.sessionResolution;
			s.bitrateKbps = std::max(s.bitrateKbps, kbps);
			app.store.save();
			reconnectSession(kbps, resolution);
			break;
		}
		case WithProfile: reconnectSession(0, 0); break;
		case Profile: app.profileDialog = true; break;
		case Leave: endStream(false); break;
		case Rest: endStream(true); break;
		default: break;
	}
}

static void streamOverlay() {
	Stream &st = *app.stream;
	if (st.phase() == Stream::Connecting && !app.pinDialog) {
		const Console c = app.store.consoles[size_t(std::clamp(app.sessionIndex, 0, int(app.store.consoles.size()) - 1))];
		std::string id = !app.sessionTitle.empty() ? app.sessionTitle : !app.relaunchTitle.empty() ? app.relaunchTitle : c.lastTitleID;
		std::string name = !app.sessionGame.empty() ? app.sessionGame : sameTitle(id, c.lastTitleID) ? c.lastGame : "";
		if (connectingScreen("", true, app.controllerOnly ? "Só controle" : name, id, c,
		                     st.viaInternet() ? "Abrir o caminho pela PSN leva alguns segundos." : "")) {
			SDL_Log("Conexão cancelada em \"Cancelar\"");
			app.resume.internetUntil = 0; // giving up also stops the retries after sleep
			app.leaveDialog = false;
			endStream(false);
		}
		return;
	}
	connectSteps.clear();
	// The console asks for the PIN before the session counts as connected.
	pinDialog(st);
	keyboardDialog(st);
	if (app.controllerOnly && !app.leaveDialog && !app.pinDialog && !app.keyboardOpen) {
		screens::panelBegin("controllerOnly", "O Ally é o controle do console", "O jogo aparece na TV. View + Menu abre o menu para sair.", 900);
		screens::panelEnd();
	}
	if (app.store.settings.showStats) drawHud(false);
	profileDialog();
	if (app.leaveDialog) gameMenu(st);
}

// MARK: - Rumble

/// One side of the DualSense haptics (mean |sample|, 0…32767) as rumble strength for the Ally.
static Uint16 hapticLevel(uint32_t meanAbs) {
	const float gate = 250; // below: silence and noise
	if (meanAbs <= gate) return 0;
	float v = SDL_min((meanAbs - gate) / 4000.0f * app.live.hapticStrength, 1.0f);
	v = 0.18f + 0.82f * v; // the Ally's motors barely turn below ~15%
	return Uint16(SDL_min(v, 1.0f) * 65535);
}

/// Every frame: the stronger of the classic rumble and the haptics, sent when it changes.
static void updateRumble() {
	if (!app.gamepad || !app.stream) return;
	double now = nowSeconds();
	uint32_t l = 0, r = 0;
	// A DualSense on USB plays the haptics on its own actuators: no need to fake them with rumble.
	if (app.stream->takeHaptics(l, r) && app.live.hapticRumble && !app.dualSense.isOpen()) {
		app.hapticLow = hapticLevel(l);   // left actuator → low-frequency (left) motor
		app.hapticHigh = hapticLevel(r);  // right actuator → high-frequency (right) motor
		app.hapticUntil = now + 0.08;
	} else if (app.hapticUntil > 0 && now > app.hapticUntil) {
		app.hapticLow = app.hapticHigh = 0;
		app.hapticUntil = 0;
	}
	Uint16 low = SDL_max(app.rumbleLow, app.hapticLow), high = SDL_max(app.rumbleHigh, app.hapticHigh);
	bool changed = low != app.sentLow || high != app.sentHigh;
	bool stopping = changed && !low && !high;
	bool refresh = (low || high) && now - app.rumbleSentAt > 0.2;
	if (!stopping && !refresh && !(changed && now - app.rumbleSentAt >= 0.015)) return;
	// Haptics arrive as a steady stream: a short duration stops the motors when it stops. The
	// classic rumble lasts until the PS5 sends the next value.
	SDL_RumbleGamepad(app.gamepad, low, high, app.rumbleLow || app.rumbleHigh ? 5000 : 250);
	app.sentLow = low;
	app.sentHigh = high;
	app.rumbleSentAt = now;
}

static void handleStreamEvents() {
	for (auto &e : app.stream->takeEvents()) {
		switch (e.type) {
			case LP_EVENT_CONNECTED:
				SDL_Log("Conectado");
				app.sessionConnected = true;
				app.launcher.streamed = true;
				// A console that asked for the login PIN had nobody signed in when the game was asked
				// for, and started nothing: ask again now (like PXPlay).
				if (app.pinThisSession && !app.relaunchTitle.empty() && app.launchState == 0 && app.sessionIndex >= 0) {
					std::string title = app.relaunchTitle, console = app.store.consoles[app.sessionIndex].nickname;
					if (app.launchWorker.joinable()) app.launchWorker.join();
					app.launchState = 1;
					app.launchIndex = -1; // already connected
					app.launchWorker = std::thread([title, console] {
						std::string err = app.psn.launchTitle(title, console);
						{ std::lock_guard<std::mutex> g(app.launchLock); app.launchError = err; }
						app.launchState = 3;
					});
				}
				app.relaunchTitle.clear();
				break;
			case LP_EVENT_RUMBLE:
				app.rumbleLow = Uint16(e.a * 257);
				app.rumbleHigh = Uint16(e.b * 257);
				break;
			case LP_EVENT_LOGIN_PIN: app.pinDialog = true; app.pinThisSession = true; break;
			case LP_EVENT_LED_COLOR:
				if (app.store.settings.lights) app.lights.setColor(uint32_t(e.a) & 0xFFFFFF);
				if (app.gamepad && app.padIsDualSense) SDL_SetGamepadLED(app.gamepad, Uint8(e.a >> 16), Uint8(e.a >> 8), Uint8(e.a));
				break;
			case LP_EVENT_KEYBOARD_OPEN:
				app.keyboardOpen = true;
				app.keyboardFocus = true;
				app.keyboardText[0] = 0;
				break;
			case LP_EVENT_KEYBOARD_TEXT: SDL_strlcpy(app.keyboardText, e.text.c_str(), sizeof(app.keyboardText)); break;
			case LP_EVENT_KEYBOARD_CLOSED: app.keyboardOpen = false; break;
			case LP_EVENT_QUIT: SDL_Log("Sessão terminou: %s", e.text.c_str()); break;
			default: break;
		}
	}
	updateRumble();
	uint8_t left[11], right[11];
	if (app.stream->takeTriggers(left, right) && app.store.settings.triggerEffects) sendTriggers(left, right);
	if (app.stream->phase() == Stream::Ended) endStream(false);
}

// MARK: - Background: notifications, tray, "--jogar"

// Arguments travel joined by \x1f (unit separator): names with spaces survive the hand-over to a
// running LANPlay.
static std::vector<std::string> splitArgs(const std::string &joined) {
	std::vector<std::string> out;
	size_t at = 0;
	while (at <= joined.size()) {
		size_t next = joined.find('\x1f', at);
		if (next == std::string::npos) next = joined.size();
		if (next > at) out.push_back(joined.substr(at, next - at));
		at = next + 1;
	}
	return out;
}

/// "--name=value" or "--name value"; `found` tells whether the option is there at all.
static std::string option(const std::vector<std::string> &a, const char *name, bool *found = nullptr) {
	std::string eq = std::string(name) + "=";
	if (found) *found = false;
	for (size_t i = 0; i < a.size(); i++) {
		if (a[i].rfind(eq, 0) == 0) { if (found) *found = true; return a[i].substr(eq.size()); }
		if (a[i] == name) {
			if (found) *found = true;
			return i + 1 < a.size() && a[i + 1].rfind("--", 0) != 0 ? a[i + 1] : "";
		}
	}
	return "";
}

/// "--jogar" or "--jogar <console name>": `name` empty means the first console.
static bool parsePlay(const std::vector<std::string> &a, std::string &name) {
	bool found;
	name = option(a, "--jogar", &found);
	return found;
}

/// The command line for the log, with passwords and license data masked.
static std::string loggable(const std::vector<std::string> &a) {
	std::string out;
	for (size_t i = 0; i < a.size(); i++) {
		std::string v = a[i];
		for (const char *secret : {"--passcode", "--license-key", "--license-email", "--registkey", "--morning"}) {
			std::string s(secret);
			if (v.rfind(s + "=", 0) == 0) v = s + "=***";
			else if (i > 0 && a[i - 1] == s) v = "***";
		}
		out += (out.empty() ? "" : " ") + (v.find(' ') != std::string::npos ? "\"" + v + "\"" : v);
	}
	return out;
}

static std::string hexOnly(const std::string &s) {
	std::string out;
	for (char c : s) if (isxdigit((unsigned char)c)) out += char(tolower((unsigned char)c));
	return out;
}

/// The paired console a launcher asked for: by name, MAC (PXPlay's console id) or address; the
/// only one when there is just one. -1 when none matches.
static int launcherConsole(const std::string &name, const std::string &mac, const std::string &host) {
	auto &cs = app.store.consoles;
	for (size_t i = 0; i < cs.size(); i++) {
		if (!name.empty() && SDL_strcasecmp(cs[i].nickname.c_str(), name.c_str()) == 0) return int(i);
		if (!mac.empty() && !cs[i].macHex.empty() && hexOnly(cs[i].macHex) == hexOnly(mac)) return int(i);
	}
	for (size_t i = 0; i < cs.size(); i++)
		if (!host.empty() && cs[i].host == host) return int(i);
	return cs.size() == 1 ? 0 : -1;
}

/// Started the way a launcher starts chiaki-ng ("stream <nickname> <host> [--fullscreen] …") or
/// PXPlay ("--integration-api=1 --launch-mode=direct-stream --console-id=<mac> …"). Returns true
/// when this is such a start (then LANPlay plays that console and quits at the end); `exitNow` is
/// set when there is nothing to play (the exit code is in app.launcher.exitCode).
static bool setupLauncher(const std::vector<std::string> &a, bool forwarded, bool &exitNow) {
	exitNow = false;
	// Positional arguments, skipping the values of chiaki-ng's options that take one.
	std::vector<std::string> pos;
	for (size_t i = 0; i < a.size(); i++) {
		const std::string &v = a[i];
		if (v.rfind("--", 0) == 0) {
			bool takesValue = v == "--profile" || v == "--registkey" || v == "--morning" || v == "--passcode";
			if (takesValue) i++;
			continue;
		}
		pos.push_back(v);
	}
	bool integration;
	std::string api = option(a, "--integration-api", &integration);
	bool pxplay = integration && option(a, "--launch-mode") == "direct-stream";
	bool chiakiStream = !pos.empty() && pos[0] == "stream";
	bool chiakiList = !pos.empty() && pos[0] == "list";
	if (chiakiList && !forwarded) { // what chiaki-ng prints: one line per paired console
		for (auto &c : app.store.consoles) printf("Host: %s \n", c.nickname.c_str());
		fflush(stdout);
		exitNow = true;
		return true;
	}
	if (!pxplay && !chiakiStream) {
		if (integration) { SDL_Log("Launcher: --integration-api sem --launch-mode=direct-stream"); }
		return false;
	}
	std::string name, mac, host;
	if (pxplay) {
		if (api != "1") { app.launcher.exitCode = 10; exitNow = !forwarded; SDL_Log("Launcher: versão da API %s desconhecida", api.c_str()); return true; }
		mac = option(a, "--console-id");
		host = option(a, "--console-ip");
		app.launcher.standbyOnExit = option(a, "--on-stream-exit") == "standby";
		app.autoPlayTitle = option(a, "--title-id");
		if (!app.autoPlayTitle.empty()) SDL_Log("Launcher: pediu o jogo %s", app.autoPlayTitle.c_str());
	} else {
		if (pos.size() >= 3) name = pos[1];
		host = pos.size() >= 2 ? pos.back() : "";
	}
	int index = launcherConsole(name, mac, host);
	std::string who = option(a, "--launcher");
	SDL_Log("Launcher (%s, como %s): console %s", who.empty() ? "?" : who.c_str(), pxplay ? "PXPlay" : "chiaki-ng",
	        index >= 0 ? app.store.consoles[index].nickname.c_str() : "não encontrado");
	if (index < 0) {
		app.launcher.exitCode = 12; // PXPlay's "console not found"
		app.notice = "O launcher pediu um console que não está pareado no LANPlay.";
		exitNow = !forwarded;
		return true;
	}
	app.launcher = {};
	app.launcher.active = true;
	app.launcher.forwarded = forwarded;
	app.launcher.standbyOnExit = pxplay && option(a, "--on-stream-exit") == "standby";
	app.autoPlay = true;
	app.autoPlayName = app.store.consoles[index].nickname;
	app.autoPlayDeadline = nowSeconds() + 5;
	return true;
}

/// The session a launcher asked for is over: quit (its exit code tells the launcher), or, when the
/// request came through a running LANPlay, tell the waiting copy.
static void finishLauncher(int code) {
	if (!app.launcher.active) return;
	bool forwarded = app.launcher.forwarded;
	app.launcher = {};
	app.launcher.exitCode = code;
	SDL_Log("Launcher: sessão terminada (código %d)", code);
	if (forwarded) {
		HANDLE done = OpenEventW(EVENT_MODIFY_STATE, FALSE, L"Local\\LANPlay.launcherDone");
		if (done) { SetEvent(done); CloseHandle(done); }
		return;
	}
	SDL_Event quit{};
	quit.type = SDL_EVENT_QUIT;
	SDL_PushEvent(&quit);
}

static void showWindow() {
	updater.checkAgain(); // back from the tray: maybe a new version came out meanwhile
	SDL_ShowWindow(app.window);
	SDL_RestoreWindow(app.window);
	SDL_RaiseWindow(app.window);
	app.windowHidden = false;
}

/// Plays as soon as the console answers on the network (or, after a few seconds, via PSN / wake).
static void updateAutoPlay() {
	if (app.store.consoles.empty()) app.autoPlay = false; // nothing to play: do not stay armed until pairing
	if (!app.autoPlay || app.stream) return;
	int index = 0;
	for (size_t i = 0; i < app.store.consoles.size(); i++)
		if (SDL_strcasecmp(app.store.consoles[i].nickname.c_str(), app.autoPlayName.c_str()) == 0) index = int(i);
	LPDiscoveredHost h;
	bool here = findHost(app.store.consoles[index], h);
	if ((here && (h.state == LP_HOST_READY || h.state == LP_HOST_STANDBY)) || nowSeconds() > app.autoPlayDeadline) {
		app.autoPlay = false;
		app.notice.clear();
		std::string title;
		title.swap(app.autoPlayTitle);
		if (app.wakingIndex < 0) { if (title.empty()) play(index); else launchGame(index, title, ""); }
	}
}

static void notify(const std::string &title, const std::string &text) {
	if (app.store.settings.notifications && !app.stream) app.tray.notify(title, text);
}

/// Console turned on, a game opened, an update is ready: once a second.
static void updateNotifications() {
	static double at = 0;
	double now = nowSeconds();
	if (now - at < 1) return;
	at = now;
	app.lastStates.resize(app.store.consoles.size(), -2);
	std::vector<std::string> names;
	for (size_t i = 0; i < app.store.consoles.size(); i++) {
		const Console &c = app.store.consoles[i];
		names.push_back(c.nickname);
		LPDiscoveredHost h;
		int state = findHost(c, h) ? h.state : -1;
		int before = app.lastStates[i];
		// -2: not seen yet (no notification for what was already true when LANPlay opened).
		if (before == LP_HOST_STANDBY && state == LP_HOST_READY && app.wakingIndex != int(i))
			notify(c.nickname + " ligou", "Toque para abrir o LANPlay e jogar.");
		if (state != -1 || before == -2) app.lastStates[i] = state; // a missed answer is not "turned off"
		PresenceGame g;
		if (runningGame(c, g) && !g.titleID.empty() && g.titleID != app.lastNotifiedGame) {
			if (!app.lastNotifiedGame.empty()) notify("Jogo aberto no " + c.nickname, g.name);
			app.lastNotifiedGame = g.titleID;
		} else if (app.lastNotifiedGame.empty()) {
			app.lastNotifiedGame = "-"; // first pass: remember that nothing was open
		}
	}
	app.tray.setConsoles(names);
	if (!app.updateNotified && updater.state() == Updater::Ready) {
		app.updateNotified = true;
		notify("Atualização do LANPlay pronta", "A versão " + updater.version() + " instala ao reabrir o app.");
	}
}

static void handleTray() {
	std::string forwarded = app.tray.takeForwarded();
	if (!forwarded.empty() && app.stream) { // already playing: a waiting launcher copy must not hang
		HANDLE done = OpenEventW(EVENT_MODIFY_STATE, FALSE, L"Local\\LANPlay.launcherDone");
		if (done) { SetEvent(done); CloseHandle(done); }
		showToast("Já há um jogo aberto no LANPlay.");
	}
	if (!forwarded.empty() && !app.stream) {
		std::vector<std::string> a = splitArgs(forwarded);
		SDL_Log("Linha de comando (repassada): %s", loggable(a).c_str());
		std::string name;
		bool exitNow;
		if (setupLauncher(a, true, exitNow)) {
			if (!app.launcher.active) { // nothing to play: release the waiting copy at once
				HANDLE done = OpenEventW(EVENT_MODIFY_STATE, FALSE, L"Local\\LANPlay.launcherDone");
				if (done) { SetEvent(done); CloseHandle(done); }
			}
		} else if (parsePlay(a, name)) {
			app.autoPlay = true; app.autoPlayName = name; app.autoPlayDeadline = nowSeconds() + 5;
		}
	}
	int console = -1;
	switch (app.tray.take(console)) {
		case Tray::Show: showWindow(); break;
		case Tray::Play:
			showWindow();
			if (!app.stream && console >= 0 && console < int(app.store.consoles.size())) play(console);
			break;
		case Tray::Quit: { SDL_Event quit{}; quit.type = SDL_EVENT_QUIT; SDL_PushEvent(&quit); break; }
		default: break;
	}
}

static void enableMotion(SDL_Gamepad *g) {
	if (!g) return;
	bool gyro = SDL_GamepadHasSensor(g, SDL_SENSOR_GYRO) && SDL_SetGamepadSensorEnabled(g, SDL_SENSOR_GYRO, true);
	if (SDL_GamepadHasSensor(g, SDL_SENSOR_ACCEL)) SDL_SetGamepadSensorEnabled(g, SDL_SENSOR_ACCEL, true);
	const char *name = SDL_GetGamepadName(g);
	SDL_Log("Controle: %s · giroscópio %s", name ? name : "?", gyro ? "sim" : "não");
}

/// Makes `g` the controller LANPlay reads (and closes the one before).
static void useGamepad(SDL_Gamepad *g) {
	if (app.gamepad && app.gamepad != g) {
		clearDualSense();
		SDL_RumbleGamepad(app.gamepad, 0, 0, 0);
		SDL_CloseGamepad(app.gamepad);
	}
	app.gamepad = g;
	app.padIsDualSense = g && SDL_GetGamepadType(g) == SDL_GAMEPAD_TYPE_PS5;
	app.sentLow = app.sentHigh = 0;
	app.heldBack = 0;
	enableMotion(g);
	app.dualSense.close();
	if (app.padIsDualSense) {
		if (app.store.settings.dualSenseHaptics) app.dualSense.open(); // USB only; on Bluetooth the haptics become rumble
		uint32_t c = app.store.settings.lightColor;
		SDL_SetGamepadLED(g, Uint8(c >> 16), Uint8(c >> 8), Uint8(c));
	}
}

/// A controller arrived: the first one is used; a DualSense takes over from the Ally's built-in controls.
static void gamepadAdded(SDL_JoystickID id) {
	if (app.gamepad && (app.padIsDualSense || SDL_GetGamepadTypeForID(id) != SDL_GAMEPAD_TYPE_PS5)) return;
	SDL_Gamepad *g = SDL_OpenGamepad(id);
	if (!g) return;
	bool takeover = app.gamepad != nullptr;
	useGamepad(g);
	if (takeover && app.padIsDualSense)
		showToast(app.dualSense.isOpen() ? "DualSense conectado: háptico, gatilhos adaptativos, touchpad e luz."
		                                 : "DualSense conectado: gatilhos adaptativos, touchpad e luz. Pelo cabo USB, o háptico também.");
}

/// The controller in use went away: fall back to another one (a DualSense first).
static void gamepadRemoved(SDL_JoystickID id) {
	if (!app.gamepad || SDL_GetGamepadID(app.gamepad) != id) return;
	app.dualSense.close();
	SDL_CloseGamepad(app.gamepad);
	app.gamepad = nullptr;
	app.padIsDualSense = false;
	int count = 0;
	SDL_JoystickID *ids = SDL_GetGamepads(&count);
	SDL_JoystickID pick = 0;
	for (int i = 0; ids && i < count; i++) {
		if (ids[i] == id) continue;
		if (!pick || SDL_GetGamepadTypeForID(ids[i]) == SDL_GAMEPAD_TYPE_PS5) pick = ids[i];
	}
	SDL_free(ids);
	if (pick) {
		SDL_Gamepad *g = SDL_OpenGamepad(pick);
		if (g) useGamepad(g);
	}
}

// MARK: - Main

/// Ends other LANPlay.exe: only `onlyId` when given (the copy that asked for a restart), else all.
static void endOtherCopies(DWORD onlyId) {
	HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
	if (snap == INVALID_HANDLE_VALUE) return;
	PROCESSENTRY32W pe{};
	pe.dwSize = sizeof(pe);
	for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
		if (_wcsicmp(pe.szExeFile, L"LANPlay.exe") != 0 || pe.th32ProcessID == GetCurrentProcessId()) continue;
		if (onlyId && pe.th32ProcessID != onlyId) continue;
		HANDLE other = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pe.th32ProcessID);
		if (other) { TerminateProcess(other, 1); WaitForSingleObject(other, 5000); CloseHandle(other); }
	}
	CloseHandle(snap);
}
static const char *startupNote = nullptr; // logged once the log file is open

#ifdef LANPLAY_TOUR
#include "../tools/tour/tour.inc"
#endif

int main(int argc, char **argv) {
	std::vector<std::string> argList(argv + 1, argv + argc);
	std::string args;
	for (size_t i = 0; i < argList.size(); i++) { if (i) args += '\x1f'; args += argList[i]; }
	bool launcherStart = false;
	for (auto &a : argList) if (a == "stream" || a.rfind("--integration-api", 0) == 0) launcherStart = true;
	// One LANPlay at a time: a second start (the "--jogar" shortcut while it sits in the tray)
	// hands its arguments to the one running and quits.
	// After "Atualizar agora" the old copy is still closing: wait for it instead of handing over to it.
	bool restarted = args.find("--reiniciado") != std::string::npos;
	HANDLE single = CreateMutexW(nullptr, TRUE, L"Local\\LANPlay.single");
	if (single && GetLastError() == ERROR_ALREADY_EXISTS) {
		if (restarted) {
			// The old copy releases it when it quits. One that does not (stuck closing) asked for this
			// restart itself ("--de=<its id>"): end only that one, two copies fight over the log, the
			// tray and the PSN login.
			DWORD w = WaitForSingleObject(single, 30000);
			if (w == WAIT_TIMEOUT) {
				DWORD from = 0;
				for (auto &a : argList) if (a.rfind("--de=", 0) == 0) from = DWORD(strtoul(a.c_str() + 5, nullptr, 10));
				if (from) endOtherCopies(from);
				w = WaitForSingleObject(single, 5000);
			}
			if (w != WAIT_OBJECT_0 && w != WAIT_ABANDONED) startupNote = "a cópia anterior não fechou ao atualizar";
		} else {
			// A launcher waits for the process to end: hand over, then wait until that session is over.
			HANDLE done = launcherStart ? CreateEventW(nullptr, FALSE, FALSE, L"Local\\LANPlay.launcherDone") : nullptr;
			// The copy running may still be starting (its tray window comes a moment later) or closing
			// (then it frees the mutex and this copy simply starts): keep trying for a while.
			bool handed = false, owned = false;
			for (ULONGLONG until = GetTickCount64() + 30000; !handed && !owned && GetTickCount64() < until;) {
				handed = Tray::forwardToRunning(args.empty() ? " " : args);
				if (!handed) {
					DWORD w = WaitForSingleObject(single, 150);
					owned = w == WAIT_OBJECT_0 || w == WAIT_ABANDONED;
				}
			}
			if (handed) {
				while (done && WaitForSingleObject(done, 1000) == WAIT_TIMEOUT && FindWindowW(L"LANPlayTray", nullptr)) {}
				if (done) CloseHandle(done);
				return 0;
			}
			if (done) CloseHandle(done);
			if (!owned) { // never a second copy: the stuck one goes only if the person says so
				int answer = MessageBoxW(nullptr, L"O LANPlay já está aberto, mas não está respondendo.\n\n"
				                                  L"Encerrar essa cópia e abrir de novo?", L"LANPlay",
				                         MB_YESNO | MB_ICONQUESTION | MB_TOPMOST);
				if (answer != IDYES) return 0;
				endOtherCopies(0);
				DWORD w = WaitForSingleObject(single, 5000);
				if (w != WAIT_OBJECT_0 && w != WAIT_ABANDONED) {
					MessageBoxW(nullptr, L"Não foi possível encerrar o outro LANPlay. Feche-o pelo Gerenciador de Tarefas.",
					            L"LANPlay", MB_OK | MB_ICONWARNING | MB_TOPMOST);
					return 0;
				}
				startupNote = "a cópia anterior travada foi encerrada";
			}
		}
	}
	SDL_SetHint(SDL_HINT_QUIT_ON_LAST_WINDOW_CLOSE, "0"); // closing may keep LANPlay in the tray
	SDL_SetHint(SDL_HINT_ENABLE_SCREEN_KEYBOARD, "1"); // the Ally's extra keys look like a keyboard: always offer the touch one
	if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMEPAD)) return 1;
	{
		char *dir = SDL_GetPrefPath("Buzato", "LANPlay");
		std::string folder = dir ? dir : "";
		SDL_free(dir);
		// Keep the previous run's log: after a crash it is the one that says why.
		MoveFileExA((folder + "session.log").c_str(), (folder + "session-anterior.log").c_str(), MOVEFILE_REPLACE_EXISTING);
		logFile = fopen((folder + "session.log").c_str(), "w");
		SDL_SetLogOutputFunction(writeLog, nullptr);
		installCrashHandler(&logFile, folder);
	}
	SDL_Log("LANPlay %s (build %d)", LP_VERSION, LP_BUILD);
	{
		// Other LANPlay.exe running now (there should be none: the second start hands over and quits).
		int others = 0;
		HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
		if (snap != INVALID_HANDLE_VALUE) {
			PROCESSENTRY32W pe{};
			pe.dwSize = sizeof(pe);
			for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe))
				if (_wcsicmp(pe.szExeFile, L"LANPlay.exe") == 0 && pe.th32ProcessID != GetCurrentProcessId()) {
					others++;
					SDL_Log("Outro LANPlay aberto: processo %lu", (unsigned long)pe.th32ProcessID);
				}
			CloseHandle(snap);
		}
		if (!others) SDL_Log("Nenhum outro LANPlay aberto");
		if (startupNote) SDL_Log("Abertura: %s", startupNote);
	}
	curl_global_init(CURL_GLOBAL_DEFAULT);
	// An update downloaded last time is swapped in before anything else (the new one relaunches).
	if (Updater::startup()) { if (logFile) fclose(logFile); return 0; }
	lp_init();
	app.store.load();
	{
		// The last run ended in the middle of a session with direct video (crash, freeze, forced close):
		// turn it off rather than risk the same again.
		std::string marker = directVideoMarker();
		if (SDL_GetPathInfo(marker.c_str(), nullptr)) {
			SDL_RemovePath(marker.c_str());
			char *dir = SDL_GetPrefPath("Buzato", "LANPlay");
			std::string folder = dir ? dir : "";
			SDL_free(dir);
			std::string previous;
			if (FILE *f = fopen((folder + "session-anterior.log").c_str(), "rb")) {
				char buf[65536];
				size_t n;
				while ((n = fread(buf, 1, sizeof(buf), f)) > 0) previous.append(buf, n);
				fclose(f);
			}
			bool clean = previous.find("LANPlay fechou normalmente") != std::string::npos;
			if (!clean && app.store.settings.directVideo) {
				app.store.settings.directVideo = false;
				app.store.save();
				app.notice = "O vídeo direto na GPU foi desligado: o LANPlay fechou de repente num jogo com ele ligado.";
				SDL_Log("Vídeo direto desligado: a execução anterior terminou no meio de uma sessão com ele");
			}
		}
	}

	float scale = SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay());
	if (scale <= 0) scale = 1;
	app.window = SDL_CreateWindow("LANPlay", int(1280 * scale), int(720 * scale),
	                              SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY |
	                              (app.store.settings.fullscreen ? SDL_WINDOW_FULLSCREEN : 0));
	app.renderer = SDL_CreateRenderer(app.window, "direct3d11");
	if (!app.renderer) app.renderer = SDL_CreateRenderer(app.window, nullptr);
	SDL_SetRenderVSync(app.renderer, 1);

	IMGUI_CHECKVERSION();
	ImGui::CreateContext();
	ImGuiIO &io = ImGui::GetIO();
	io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
	io.IniFilename = nullptr;
	ImGui::StyleColorsDark();
	ImGuiStyle &style = ImGui::GetStyle();
	style.WindowRounding = 12;
	style.FrameRounding = 10;
	style.FramePadding = ImVec2(16, 10);
	style.ItemSpacing = ImVec2(12, 12);
	style.Colors[ImGuiCol_Button] = ImVec4(0.0f, 0.44f, 0.82f, 1.0f);       // PlayStation blue
	style.Colors[ImGuiCol_ButtonHovered] = ImVec4(0.1f, 0.52f, 0.92f, 1.0f);
	style.Colors[ImGuiCol_WindowBg] = ImVec4(0.06f, 0.07f, 0.09f, 1.0f);
	style.Colors[ImGuiCol_NavCursor] = ImVec4(0.30f, 0.62f, 1.0f, 1.0f); // the controller's focus ring
	style.ScaleAllSizes(scale);
	style.FontScaleDpi = scale;
	// Segoe UI in three weights, each with the system icon font merged in (Fluent on Windows 11, MDL2 on 10).
	auto loadFont = [&](const char *file) -> ImFont * {
		ImFont *f = io.Fonts->AddFontFromFileTTF(file, 22.0f);
		if (!f) return nullptr;
		ImFontConfig merge;
		merge.MergeMode = true;
		merge.GlyphOffset = ImVec2(0, 3);
		static const ImWchar icons[] = {0xE700, 0xF8FF, 0};
		if (!io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\SegoeIcons.ttf", 20.0f, &merge, icons))
			io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\segmdl2.ttf", 20.0f, &merge, icons);
		return f;
	};
	app.regular = loadFont("C:\\Windows\\Fonts\\segoeui.ttf");
	if (!app.regular) app.regular = io.Fonts->AddFontDefault();
	app.semibold = loadFont("C:\\Windows\\Fonts\\seguisb.ttf");
	if (!app.semibold) app.semibold = app.regular;
	app.bold = loadFont("C:\\Windows\\Fonts\\segoeuib.ttf");
	if (!app.bold) app.bold = app.semibold;
	io.FontDefault = app.regular;
	style.FontSizeBase = 22.0f;
	ui::fonts = {app.regular, app.semibold, app.bold, app.bold};
	io.ConfigErrorRecoveryEnableAssert = false; // a slip in the interface is logged, never the end of a game
	io.ConfigErrorRecoveryEnableTooltip = false;
	ImGui_ImplSDL3_InitForSDLRenderer(app.window, app.renderer);
	ImGui_ImplSDLRenderer3_Init(app.renderer);

	startDiscovery();
	updater.start();
	app.history.load();
	app.art.start();
	Wifi::recover(); // a crash in the middle of a game left the adapter at maximum performance
	Resume::start();
	app.network.start();
	app.psn.load();
	if (app.psn.connected()) loadLibraryCache();
	app.psn.startPresence(app.store.accountIDBase64);
	app.remote.load();
	SDL_Log("Jogar pela internet (PSN): %s", app.remote.connected() ? "conectado" : "desligado");
	reportLastRun();
	app.tray.create("LANPlay");
	app.lights.start();
	app.enhancer.init(app.renderer);
	{
		int mode = AllyPower::get();
		app.allyPower = mode >= 0;
		const SDL_DisplayMode *dm = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(app.window));
		app.displayHz = dm ? int(dm->refresh_rate + 0.5f) : 0;
		SDL_Log("Tela: %dx%d a %d Hz (%s) · modo do Ally: %s", dm ? dm->w : 0, dm ? dm->h : 0, app.displayHz, SDL_GetRendererName(app.renderer),
		        app.allyPower ? AllyPower::name(mode) : "indisponível");
	}
	app.monitor.start(); // the Ally's RGB rings, over HID (Dynamic Lighting crashed unpackaged apps)
	{
		if (!argList.empty()) SDL_Log("Linha de comando: %s", loggable(argList).c_str());
		std::string name;
		bool exitNow = false;
		if (setupLauncher(argList, false, exitNow)) {
			if (exitNow) { SDL_Event quit{}; quit.type = SDL_EVENT_QUIT; SDL_PushEvent(&quit); }
		} else if (parsePlay(argList, name)) {
			app.autoPlay = true; app.autoPlayName = name; app.autoPlayDeadline = nowSeconds() + 5;
		}
	}
	bool running = true;
	while (running) {
		SDL_Event e;
		bool streaming = app.screen == Screen::Stream && app.stream;
		// Menus wait for input; a session polls so each frame is shown the moment it is decoded.
		if (!streaming) SDL_WaitEventTimeout(nullptr, ui::animating() ? 1 : 100); // wakes on input; the event stays queued for the loop below
		while (SDL_PollEvent(&e)) {
			// Settings → Controles is waiting for a press: that press is the new binding, not UI input.
			if (app.capturing && (e.type == SDL_EVENT_KEY_DOWN || e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN)) {
				app.capturing = false;
				if (e.type == SDL_EVENT_KEY_DOWN && e.key.key == SDLK_ESCAPE) continue;
				app.capturedKind = e.type == SDL_EVENT_KEY_DOWN ? 0 : 1;
				app.capturedCode = e.type == SDL_EVENT_KEY_DOWN ? int(e.key.key) : int(e.gbutton.button);
				continue;
			}
			ImGui_ImplSDL3_ProcessEvent(&e);
			if (e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN || e.type == SDL_EVENT_GAMEPAD_BUTTON_UP || e.type == SDL_EVENT_KEY_DOWN || e.type == SDL_EVENT_KEY_UP
			    || e.type == SDL_EVENT_MOUSE_BUTTON_DOWN || e.type == SDL_EVENT_MOUSE_BUTTON_UP || e.type == SDL_EVENT_MOUSE_WHEEL)
				ui::keepAnimating(); // the answer to a press takes a few frames
			switch (e.type) {
				case SDL_EVENT_QUIT: SDL_Log("Fechando: pedido de saída"); running = false; break;
				case SDL_EVENT_GAMEPAD_ADDED: gamepadAdded(e.gdevice.which); break;
				case SDL_EVENT_AUDIO_DEVICE_ADDED: // a cabled DualSense's sound card shows up after the controller
					if (!e.adevice.recording && app.padIsDualSense && app.store.settings.dualSenseHaptics && !app.dualSense.isOpen())
						app.dualSense.open();
					break;
				case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
					if (app.store.settings.keepInTray && !app.stream) {
						SDL_HideWindow(app.window);
						app.windowHidden = true;
						if (!app.trayHintShown) {
							app.trayHintShown = true;
							app.tray.notify("O LANPlay continua aberto", "Ele está na bandeja, perto do relógio. Clique com o botão direito para sair.");
						}
					} else {
						SDL_Log("Fechando: janela fechada");
						running = false;
					}
					break;
				case SDL_EVENT_GAMEPAD_REMOVED: gamepadRemoved(e.gdevice.which); break;
				case SDL_EVENT_FINGER_DOWN:
					if (!app.touching) { app.touching = true; app.touchFinger = e.tfinger.fingerID; }
					[[fallthrough]];
				case SDL_EVENT_FINGER_MOTION:
					if (app.touching && e.tfinger.fingerID == app.touchFinger) { app.touchX = e.tfinger.x; app.touchY = e.tfinger.y; }
					break;
				case SDL_EVENT_FINGER_UP: case SDL_EVENT_FINGER_CANCELED: // canceled: Windows took the touch (edge swipe)
					if (e.tfinger.fingerID == app.touchFinger) app.touching = false;
					break;
				case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
					if (streaming && !app.leaveDialog && !app.keyboardOpen) runAction(boundAction(1, e.gbutton.button));
					break;
				case SDL_EVENT_KEY_DOWN:
					if (streaming && !e.key.repeat && !app.leaveDialog && !app.keyboardOpen) {
						int action = boundAction(0, int(e.key.key));
						if (action) { runAction(action); break; }
					}
					if (streaming && e.key.key == SDLK_ESCAPE) app.leaveDialog = !app.leaveDialog;
					if (streaming && e.key.key == SDLK_F1) { app.store.settings.showStats = !app.store.settings.showStats; app.store.save(); }
					break;
				default: break;
			}
		}
		{ // Windows slept (or the loop stood still for 10 s) in the middle of a game: reconnect on wake.
			double t = nowSeconds();
			bool stalled = app.stream && app.lastLoop > 0 && t - app.lastLoop > 10;
			// Asleep (or frozen by Windows) the loop stands still: those hours are not play time.
			if (app.stream && app.lastLoop > 0) app.sessionPlayed += std::min(t - app.lastLoop, 1.0);
			app.lastLoop = t;
			if (Resume::takeResumed() || stalled) onSystemResumed();
		}
		streaming = app.screen == Screen::Stream && app.stream;
		// In the game the controller belongs to the console, except while a dialog is open.
		bool dialog = streaming && (app.leaveDialog || app.pinDialog || app.keyboardOpen || app.profileDialog
		                            || app.stream->phase() == Stream::Connecting);
		if (streaming && !dialog) io.ConfigFlags &= ~ImGuiConfigFlags_NavEnableGamepad;
		else io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;

		updateDiscovery();
		updateWaking();
		updateResume();
		checkGameChange();
		updateLastGames();
		updateNotifications();
		handleTray();
		updateAutoPlay();
		updateLaunch();
		if (app.launcher.active && !app.autoPlay && !app.launcher.started && !app.stream && app.wakingIndex < 0)
			finishLauncher(14); // could not even start (the console did not wake, PSN unavailable…)
		{ // LANPlay may stay open for days: look for updates every 30 minutes outside a game
			static double nextCheck = nowSeconds() + 1800;
			if (!app.stream && nowSeconds() > nextCheck) { nextCheck = nowSeconds() + 1800; updater.checkAgain(); }
		}
		if (app.lightTest >= 0 && app.lightTestUntil > 0) { // red, green, blue: one second each
			static const uint32_t steps[3] = {0xFF0000, 0x00FF00, 0x0000FF};
			int step = std::clamp(int(3 - (app.lightTestUntil - nowSeconds())), 0, 2);
			if (step != app.lightTest || app.lightTest == 0) { app.lights.setColor(steps[step]); app.lightTest = step; }
		}
		if (app.lightTestUntil > 0 && nowSeconds() > app.lightTestUntil) { // the test is over: the user's colour again
			app.lightTestUntil = 0;
			app.lightTest = -1;
			if (!app.stream) app.lights.restore(app.store.settings.lightColor);
		}
		// Sessions given up while connecting: clean up once their start has returned.
		for (size_t i = 0; i < app.abandoned.size();) {
			if (app.abandoned[i]->starting()) { i++; continue; }
			app.abandoned[i]->stop();
			app.abandoned.erase(app.abandoned.begin() + i);
		}
		if (streaming && app.stream) { handleStreamEvents(); if (app.stream) sendController(); }
		if (app.stream && app.stream->clips && app.stream->phase() == Stream::Streaming && app.clips.wantsKeyframe(nowSeconds()))
			app.stream->requestKeyframe(); // clips start on a keyframe, and the PS5 sends few
		if (app.windowHidden && !(app.screen == Screen::Stream && app.stream)) continue; // in the tray: nothing to draw
		streaming = app.screen == Screen::Stream && app.stream;
		if (streaming) {
			// Draw when a frame is ready (at once: that is the latency), when a dialog is open, and
			// every 100 ms for the panel. Otherwise wait 1 ms instead of spinning the battery away.
			static double lastDraw = 0;
			double now = nowSeconds();
			bool panelDue = app.store.settings.showStats && now - lastDraw > 0.1;
			bool dialogDue = dialog && now - lastDraw > 1.0 / 60; // menus over the game: 60 Hz is plenty
			bool statusDue = app.controllerOnly && now - lastDraw > 0.25; // no video: a small status card instead
			if (!app.stream->video.hasFrame() && !dialogDue && !panelDue && !statusDue) {
				SDL_Delay(1);
				continue;
			}
			lastDraw = now;
		}

		ImGui_ImplSDLRenderer3_NewFrame();
		{ // a button being captured in the settings is not input for the screen, until it is released
			static bool deaf = false;
			bool held = false;
			for (int b = 0; app.gamepad && b < SDL_GAMEPAD_BUTTON_COUNT; b++) held |= SDL_GetGamepadButton(app.gamepad, SDL_GamepadButton(b));
			bool now = app.capturing || (deaf && held);
			if (now != deaf) {
				deaf = now;
				if (deaf) ImGui_ImplSDL3_SetGamepadMode(ImGui_ImplSDL3_GamepadMode_Manual, nullptr, 0);
				else ImGui_ImplSDL3_SetGamepadMode(ImGui_ImplSDL3_GamepadMode_AutoFirst);
			}
		}
		ImGui_ImplSDL3_NewFrame();
		ImGui::NewFrame();
		app.art.frame();
		ui::frame(currentPalette());
		SDL_SetRenderDrawColor(app.renderer, 0, 0, 0, 255);
		// Direct video: SDL and the decoder thread share one D3D11 context; draw only while holding
		// the decoder's lock (the AMD driver crashed when both ran at once).
		app.lockedStream = app.screen == Screen::Stream && app.stream ? app.stream.get() : nullptr;
		if (app.lockedStream) app.lockedStream->video.lockDevice();
		SDL_RenderClear(app.renderer);
		switch (app.screen) {
			case Screen::Home: homeScreen(); break;
			case Screen::Pair: pairScreen(); break;
			case Screen::Settings: settingsScreen(); break;
			case Screen::History: historyScreen(); break;
			case Screen::Library: libraryScreen(); break;
			case Screen::Stream:
				if (app.stream) {
					drawVideo();
					if (app.screenshotPending) takeScreenshot(); // the picture only, before any menu is drawn
					streamOverlay();
				}
				break;
		}
		drawToast();
		ImGui::Render();
		ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), app.renderer);
#ifdef LANPLAY_TOUR
		tourFrame();
#endif
		SDL_RenderPresent(app.renderer);
		if (app.lockedStream) { app.lockedStream->video.unlockDevice(); app.lockedStream = nullptr; }
		if (app.stream) {
			double now = nowSeconds();
			for (double arrived : app.latencies) app.logWindow.push_back((now - arrived) * 1000);
			app.latencies.clear();
			updateStats();
		}
	}

	app.shuttingDown = true;
	endStream(false);
	stopDiscovery();
	SDL_HideWindow(app.window); // what is left can take a few seconds: no frozen window meanwhile
	app.psn.cancel();
	if (app.psnWorker.joinable()) app.psnWorker.join();
	if (app.saver.joinable()) app.saver.join(); // a clip being written
	if (app.launchWorker.joinable()) app.launchWorker.join();
	if (app.libraryWorker.joinable()) app.libraryWorker.join();
	// A PSN connection still being opened was told to stop; give it a moment to undo what it did on Sony's
	// servers, without a window. One that takes longer (a request in flight) must not keep LANPlay, or the
	// launcher waiting for it, open: it is left behind and the process ends without waiting for it.
	bool leftBehind = false;
	if (!app.abandoned.empty()) {
		double until = nowSeconds() + 3;
		for (auto &st : app.abandoned) {
			while (st->starting() && nowSeconds() < until) SDL_Delay(20);
			if (st->starting()) { leftBehind = true; (void)st.release(); }
			else st->stop();
		}
		app.abandoned.clear();
	}
	// Stop the worker threads while SDL and the log still exist (not in App's static destructor).
	app.psn.shutdown();
	app.art.shutdown();
	Wifi::endStreaming();
	Resume::stop();
	app.dualSense.close();
	app.network.shutdown();
	app.tray.destroy();
	app.lights.shutdown();
	app.monitor.shutdown();
	if (updater.state() == Updater::Ready) updater.apply(false); // next launch is the new version
	ImGui_ImplSDLRenderer3_Shutdown();
	ImGui_ImplSDL3_Shutdown();
	ImGui::DestroyContext();
	SDL_DestroyRenderer(app.renderer);
	SDL_DestroyWindow(app.window);
	SDL_Log("LANPlay fechou normalmente (código %d)%s", app.launcher.exitCode, leftBehind ? ", sem esperar a tentativa pela PSN" : "");
	if (leftBehind) { // its thread still uses SDL and the log: end here, with both alive
		if (logFile) fflush(logFile);
		TerminateProcess(GetCurrentProcess(), UINT(app.launcher.exitCode));
	}
	SDL_SetLogOutputFunction(nullptr, nullptr);
	SDL_Quit();
	if (logFile) { FILE *f = logFile; logFile = nullptr; fclose(f); }
	return app.launcher.exitCode; // for a launcher: 0 when the session ran, 12 console unknown, 14 failed
}
