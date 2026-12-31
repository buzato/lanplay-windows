// LANPlay for Windows: PS5 / PS4 Remote Play on the local network, made for the ROG Ally.
// SDL3 (window, Ally controller, audio, touch), FFmpeg (GPU video decoding), Dear ImGui (UI that a
// controller can drive) on top of the same libchiaki core and C bridge as LANPlay for the Mac.
#include "store.hpp"
#include "art.hpp"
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
	std::deque<int> lostWindow;        // frames lost per second, the last 10 seconds
	double offeredAt = -1e9;
	bool reconnecting = false;         // ending a session only to start it again lower
	// Library: the account's games, loaded off the main thread.
	std::mutex libraryLock;
	std::vector<LibraryGame> library;
	std::string libraryError;
	std::atomic<bool> libraryLoading{false};
	double libraryAt = -1e9;
	int libraryFilter = 0;             // 0 all, 1 PS5, 2 PS4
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

static void onDiscovery(void *, const LPDiscoveredHost *hosts, size_t count) {
	std::lock_guard<std::mutex> g(app.foundLock);
	app.found.assign(hosts, hosts + count);
}

static void startDiscovery() {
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
	if (!app.stream || !app.stream->clips) { showToast("Clipes desligados (Configurações → Streaming)."); return; }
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
			message = "O console não respondeu nesta rede. Para jogar fora de casa, entre na PSN em Configurações "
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
		if (app.live.motion && SDL_GamepadSensorEnabled(g, SDL_SENSOR_GYRO)) {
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
	app.lostTotal += s.lost;
	app.lostWindow.push_back(s.lost);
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

static bool bigButton(const char *label, float width = 0) {
	return ImGui::Button(label, ImVec2(width, S(56)));
}

static void fullWindow(const char *name) {
	const ImGuiViewport *vp = ImGui::GetMainViewport();
	ImGui::SetNextWindowPos(vp->Pos);
	ImGui::SetNextWindowSize(vp->Size);
	// Edge to edge: no rounded frame or border around the whole screen.
	ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0);
	ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.043f, 0.051f, 0.067f, 1)); // #0B0D11
	ImGui::Begin(name, nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
	                            ImGuiWindowFlags_NoBringToFrontOnFocus);
	ImGui::PopStyleColor();
	ImGui::PopStyleVar(2);
}

// MARK: - Look (the Mac app's home: dark, PlayStation blue, cards)

namespace look {
const ImU32 bg = IM_COL32(15, 18, 23, 255);
const ImU32 card = IM_COL32(22, 26, 33, 255);
const ImU32 cardLine = IM_COL32(255, 255, 255, 14);
const ImU32 blue = IM_COL32(0, 112, 209, 255);
const ImU32 on = IM_COL32(51, 204, 115, 255);
const ImU32 rest = IM_COL32(255, 158, 51, 255);
const ImU32 gray = IM_COL32(140, 146, 158, 255);
const ImU32 label = IM_COL32(150, 156, 168, 255);
}

// Segoe Fluent Icons (Windows 11) / Segoe MDL2 Assets codepoints.
#define ICON_PLAY u8""
#define ICON_POWER u8""
#define ICON_SETTINGS u8""
#define ICON_HISTORY u8""
#define ICON_ADD u8""
#define ICON_GAMEPAD u8""
#define ICON_MORE u8""
#define ICON_MOON u8""
#define ICON_WIFI u8""
#define ICON_GLOBE u8""

static std::string ago(double unixTime) {
	double d = double(time(nullptr)) - unixTime;
	if (d < 60) return "agora";
	if (d < 3600) return "há " + std::to_string(int(d / 60)) + " min";
	if (d < 86400) return "há " + std::to_string(int(d / 3600)) + " h";
	if (d < 2 * 86400) return "ontem";
	return "há " + std::to_string(int(d / 86400)) + " dias";
}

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

static void pill(const char *text, ImU32 color) {
	ImVec2 size = ImGui::CalcTextSize(text);
	ImVec2 p = ImGui::GetCursorScreenPos();
	float dot = S(8), padX = S(12), padY = S(5);
	ImVec2 end(p.x + padX * 2 + dot + S(7) + size.x, p.y + size.y + padY * 2);
	ImDrawList *dl = ImGui::GetWindowDrawList();
	ImU32 fill = (color & 0x00FFFFFF) | (36u << 24);
	dl->AddRectFilled(p, end, fill, (end.y - p.y) / 2);
	dl->AddCircleFilled(ImVec2(p.x + padX + dot / 2, (p.y + end.y) / 2), dot / 2, color);
	dl->AddText(ImVec2(p.x + padX + dot + S(7), p.y + padY), color, text);
	ImGui::Dummy(ImVec2(end.x - p.x, end.y - p.y));
}

static bool primaryButton(const char *label, float width = 0) {
	ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.0f, 0.44f, 0.82f, 1));
	ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.1f, 0.52f, 0.92f, 1));
	bool r = ImGui::Button(label, ImVec2(width, S(52)));
	ImGui::PopStyleColor(2);
	return r;
}

/// Secondary buttons over a picture: dark glass instead of a light veil, so they never look washed out.
static bool glassButton(const char *label, float width = 0) {
	ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.02f, 0.03f, 0.05f, 0.55f));
	ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.02f, 0.03f, 0.05f, 0.75f));
	ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.0f, 0.0f, 0.0f, 0.85f));
	ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1);
	ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(1, 1, 1, 0.12f));
	bool r = ImGui::Button(label, ImVec2(width, S(52)));
	ImGui::PopStyleColor(4);
	ImGui::PopStyleVar();
	return r;
}

static bool quietButton(const char *label, float width = 0) {
	ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(1, 1, 1, 0.08f));
	ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(1, 1, 1, 0.16f));
	bool r = ImGui::Button(label, ImVec2(width, S(52)));
	ImGui::PopStyleColor(2);
	return r;
}

static void sectionLabel(const char *text) {
	ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(look::label));
	ImGui::PushFont(app.semibold, ImGui::GetStyle().FontSizeBase * 0.72f);
	ImGui::TextUnformatted(text);
	ImGui::PopFont();
	ImGui::PopStyleColor();
}

/// The art next to the console's name: the cover, the game's name on blue, or the console state.
static void heroArt(const Console &c, int state, SDL_Texture *cover, const std::string &game, ImVec2 size) {
	ImDrawList *dl = ImGui::GetWindowDrawList();
	ImVec2 p = ImGui::GetCursorScreenPos(), q(p.x + size.x, p.y + size.y);
	float r = S(14);
	dl->AddRectFilled(ImVec2(p.x + S(4), p.y + S(14)), ImVec2(q.x + S(4), q.y + S(18)), IM_COL32(0, 0, 0, 90), r); // shadow
	if (cover) {
		float tw, th;
		SDL_GetTextureSize(cover, &tw, &th);
		// Fill the frame, cropping the longer side (aspect fill).
		float scale = std::max(size.x / tw, size.y / th);
		float uw = size.x / (tw * scale), uh = size.y / (th * scale);
		ImVec2 uv0((1 - uw) / 2, (1 - uh) / 2), uv1(uv0.x + uw, uv0.y + uh);
		dl->AddImageRounded(ImTextureRef((ImTextureID)(intptr_t)cover), p, q, uv0, uv1, IM_COL32_WHITE, r);
	} else if (!game.empty()) {
		dl->AddRectFilled(p, q, look::blue, r);
		ImGui::PushFont(app.bold, ImGui::GetStyle().FontSizeBase * 0.6f);
		dl->AddText(ImVec2(p.x + S(20), p.y + S(18)), IM_COL32(255, 255, 255, 220), c.ps5 ? "PS5" : "PS4");
		ImGui::PopFont();
		ImGui::PushFont(app.bold, ImGui::GetStyle().FontSizeBase * 1.25f);
		ImGui::PushTextWrapPos(0);
		ImVec2 textSize = ImGui::CalcTextSize(game.c_str(), nullptr, false, size.x - S(40));
		dl->AddText(app.bold, ImGui::GetFontSize(), ImVec2(p.x + S(20), q.y - S(20) - textSize.y), IM_COL32_WHITE,
		            game.c_str(), nullptr, size.x - S(40));
		ImGui::PopTextWrapPos();
		ImGui::PopFont();
	} else {
		dl->AddRectFilled(p, q, IM_COL32(28, 32, 41, 255), r);
		const char *icon = state == LP_HOST_STANDBY ? ICON_MOON : state == LP_HOST_READY ? ICON_GAMEPAD : ICON_GLOBE;
		const char *text = state == LP_HOST_STANDBY ? "Em repouso" : state == LP_HOST_READY ? "Tela inicial" : "Fora desta rede";
		ImGui::PushFont(app.regular, ImGui::GetStyle().FontSizeBase * 2.6f);
		ImVec2 is = ImGui::CalcTextSize(icon);
		dl->AddText(ImVec2((p.x + q.x - is.x) / 2, (p.y + q.y) / 2 - is.y), look::label, icon);
		ImGui::PopFont();
		ImVec2 ts = ImGui::CalcTextSize(text);
		dl->AddText(ImVec2((p.x + q.x - ts.x) / 2, (p.y + q.y) / 2 + S(12)), look::label, text);
	}
	ImGui::Dummy(size);
}

static bool heroCard(int i, float width) {
	Console &c = app.store.consoles[i];
	LPDiscoveredHost h;
	bool found = findHost(c, h);
	int state = found ? h.state : -1;
	PresenceGame game;
	bool playing = runningGame(c, game);
	SDL_Texture *blurred = nullptr;
	SDL_Texture *cover = playing ? app.art.cover(app.renderer, game.titleID, &blurred) : nullptr;
	bool waking = app.wakingIndex == i;

	ImDrawList *dl = ImGui::GetWindowDrawList();
	ImVec2 p = ImGui::GetCursorScreenPos();
	float height = S(330), pad = S(34);
	ImVec2 q(p.x + width, p.y + height);
	// Background: the cover, stretched tiny-to-large (soft), under a dark gradient; or a plain card.
	float round = S(22);
	dl->AddRectFilled(p, q, playing && !cover ? IM_COL32(10, 30, 68, 255) : look::card, round);
	if (blurred) {
		// The cover, blurred and dimmed; darker on the left where the text is. Only the left and right
		// pieces touch the rounded corners, so only they are rounded; the gradient sits in between.
		dl->AddImageRounded(ImTextureRef((ImTextureID)(intptr_t)blurred), p, q, ImVec2(0.12f, 0.12f), ImVec2(0.88f, 0.88f),
		                    IM_COL32(120, 120, 132, 255), round);
		float a = p.x + width * 0.42f, b = p.x + width * 0.82f;
		dl->AddRectFilled(p, ImVec2(a, q.y), IM_COL32(6, 8, 12, 175), round, ImDrawFlags_RoundCornersLeft);
		dl->AddRectFilledMultiColor(ImVec2(a, p.y), ImVec2(b, q.y), IM_COL32(6, 8, 12, 175), IM_COL32(6, 8, 12, 60),
		                            IM_COL32(6, 8, 12, 60), IM_COL32(6, 8, 12, 175));
		dl->AddRectFilled(ImVec2(b, p.y), q, IM_COL32(6, 8, 12, 60), round, ImDrawFlags_RoundCornersRight);
	}
	dl->AddRect(p, q, look::cardLine, S(22));

	ImVec2 art(S(210), S(262));
	ImGui::SetCursorScreenPos(ImVec2(p.x + pad, p.y + (height - art.y) / 2));
	heroArt(c, state, cover, playing ? game.name : "", art);

	float x = p.x + pad + art.x + S(36), y = p.y + S(52);
	ImGui::SetCursorScreenPos(ImVec2(x, y));
	ImGui::BeginGroup();
	if (waking) pill("Acordando…", look::rest);
	else if (playing) pill("Jogando agora", look::on);
	else if (state == LP_HOST_READY) pill("Ligado", look::on);
	else if (state == LP_HOST_STANDBY) pill("Em repouso", look::rest);
	else pill("Não encontrado", look::gray);
	ImGui::SameLine();
	std::string meta = c.nickname + " · " + c.host;
	if (found && h.system_version[0] && SDL_strlen(h.system_version) >= 4)
		meta = c.nickname + " · sistema " + std::to_string(SDL_atoi(std::string(h.system_version, 2).c_str())) + "."
		       + std::string(h.system_version + 2, 2) + " · " + c.host;
	ImGui::SetCursorPosY(ImGui::GetCursorPosY() + S(4));
	ImGui::TextDisabled("%s", meta.c_str());

	ImGui::PushFont(app.bold, ImGui::GetStyle().FontSizeBase * 1.9f);
	ImGui::PushTextWrapPos(p.x + width - pad - ImGui::GetWindowPos().x);
	ImGui::TextUnformatted(playing ? game.name.c_str() : c.nickname.c_str());
	ImGui::PopTextWrapPos();
	ImGui::PopFont();
	if (playing && c.lastTitleID == game.titleID && c.lastSince > 0)
		ImGui::TextDisabled("Aberto desde as %s · %s", clockTime(c.lastSince).c_str(), game.titleID.c_str());
	else if (!playing && !c.lastGame.empty())
		ImGui::TextDisabled("Último jogo: %s · %s", c.lastGame.c_str(), ago(c.lastSeen).c_str());
	else if (!found && app.remote.connected())
		ImGui::TextDisabled("Fora de casa: o LANPlay conecta pela PSN (deixe o console em repouso com a internet ligada).");
	else if (!found)
		ImGui::TextDisabled("O console não respondeu nesta rede. Conecte a conta PSN para jogar pela internet.");
	ImGui::Dummy(ImVec2(0, S(14)));

	bool removed = false;
	ImGui::PushID(i);
	if (waking) {
		if (glassButton("Cancelar", S(180))) app.wakingIndex = -1;
	} else {
		std::string main = playing ? std::string(ICON_PLAY "  Continuar jogando")
		                 : state == LP_HOST_STANDBY ? std::string(ICON_POWER "  Acordar e jogar")
		                 : !found && app.remote.connected() ? std::string(ICON_GLOBE "  Jogar pela internet")
		                 : std::string(ICON_PLAY "  Jogar");
		if (primaryButton(main.c_str(), S(280))) play(i);
		if (i == 0) ImGui::SetItemDefaultFocus(); // the controller starts on "Jogar"
		ImGui::SameLine();
		if (state == LP_HOST_READY && glassButton("Só controle")) startStream(i, true);
		if (state == LP_HOST_READY) ImGui::SameLine();
		if (state == LP_HOST_STANDBY && glassButton("Só acordar")) lp_wakeup(c.host.c_str(), c.registKey.data(), c.ps5);
		if (state == LP_HOST_STANDBY) ImGui::SameLine();
		if (glassButton(ICON_MORE, S(64))) ImGui::OpenPopup("more");
		if (ImGui::BeginPopup("more")) {
			if (ImGui::MenuItem("Esquecer este console")) {
				if (app.wakingIndex == i) app.wakingIndex = -1;
				else if (app.wakingIndex > i) app.wakingIndex--;
				app.store.consoles.erase(app.store.consoles.begin() + i);
				app.store.save();
				removed = true;
			}
			ImGui::EndPopup();
		}
	}
	ImGui::PopID();
	ImGui::EndGroup();
	ImGui::SetCursorScreenPos(ImVec2(p.x, q.y + S(20)));
	ImGui::Dummy(ImVec2(width, 0));
	return removed;
}

static void tile(const char *title, const std::string &value, const std::string &detail, float width) {
	ImDrawList *dl = ImGui::GetWindowDrawList();
	ImVec2 p = ImGui::GetCursorScreenPos(), q(p.x + width, p.y + S(104));
	dl->AddRectFilled(p, q, look::card, S(16));
	dl->AddRect(p, q, look::cardLine, S(16));
	ImGui::SetCursorScreenPos(ImVec2(p.x + S(20), p.y + S(12)));
	ImGui::BeginGroup();
	sectionLabel(title);
	ImGui::PushFont(app.semibold, ImGui::GetStyle().FontSizeBase * 1.1f);
	ImGui::TextUnformatted(value.c_str());
	ImGui::PopFont();
	ImGui::TextDisabled("%s", detail.c_str());
	ImGui::EndGroup();
	ImGui::SetCursorScreenPos(ImVec2(q.x + S(16), p.y));
}

static void tiles(float width) {
	float w = (width - S(32)) / 3;
	ImVec2 start = ImGui::GetCursorScreenPos();
	if (!app.history.records.empty()) {
		auto &r = app.history.records.front();
		char d[96];
		SDL_snprintf(d, sizeof(d), "Rede %.1f ms · chegada→tela %.0f ms · %.0f Mbps", r.rttMs, r.localMs, r.mbps);
		tile("ÚLTIMA SESSÃO", ago(r.start) + " · " + duration(r.seconds), d, w);
	} else {
		tile("ÚLTIMA SESSÃO", "Nenhuma ainda", "Cada sessão aparece aqui quando termina.", w);
	}
	std::string link;
	double ping;
	app.network.read(link, ping);
	char pv[48], pd[80];
	WifiLink wifi = app.network.wifi();
	if (link == "Wi-Fi" && wifi.connected && !wifi.band().empty()) link += " " + wifi.band();
	if (ping >= 0) SDL_snprintf(pv, sizeof(pv), "%s · %.1f ms", link.empty() ? "Rede" : link.c_str(), ping);
	else SDL_snprintf(pv, sizeof(pv), "%s", link.empty() ? "Sem console" : (link + " · sem resposta").c_str());
	SDL_snprintf(pd, sizeof(pd), "%s", ping < 0 ? "O console responde ao ping quando está ligado."
	             : link.rfind("Wi-Fi", 0) == 0 && wifi.slowBand() ? "Wi-Fi de 2,4 GHz: use a rede de 5 GHz do roteador"
	             : link.rfind("Wi-Fi", 0) == 0 && wifi.weak() ? "Sinal fraco: chegue mais perto do roteador"
	             : ping < 8 ? "Recomendado: 1080p, 50 Mbps, ritmo imediato" : ping < 20 ? "Recomendado: 1080p, 30 Mbps"
	             : "Rede lenta: tente 720p e 15 Mbps");
	tile("REDE AGORA", pv, pd, w);
	const char *padName = app.gamepad ? SDL_GetGamepadName(app.gamepad) : nullptr;
	std::string pad = app.gamepad ? (padName ? padName : "Controle") : "Nenhum controle";
	int percent = -1;
	if (app.gamepad) {
		SDL_PowerState ps = SDL_GetGamepadPowerInfo(app.gamepad, &percent);
		if (percent >= 0) pad += " · " + std::to_string(percent) + " %" + (ps == SDL_POWERSTATE_CHARGING ? " (carregando)" : "");
	}
	tile("CONTROLE", pad, app.gamepad ? "View + Menu = menu (sair) · View + B = PS" : "Ligue o modo controle do Ally", w);
	ImGui::SetCursorScreenPos(ImVec2(start.x, start.y + S(104) + S(16)));
	ImGui::Dummy(ImVec2(width, 0));
}

static void welcomeCard(float width) {
	ImDrawList *dl = ImGui::GetWindowDrawList();
	ImVec2 p = ImGui::GetCursorScreenPos(), q(p.x + width, p.y + S(330));
	dl->AddRectFilled(p, q, look::card, S(22));
	dl->AddRect(p, q, look::cardLine, S(22));
	ImGui::SetCursorScreenPos(ImVec2(p.x + S(60), p.y + S(70)));
	ImGui::BeginGroup();
	pill("Primeiros passos", look::blue);
	ImGui::PushFont(app.bold, ImGui::GetStyle().FontSizeBase * 1.9f);
	ImGui::TextUnformatted("Bem-vindo ao LANPlay");
	ImGui::PopFont();
	ImGui::PushTextWrapPos(p.x + width - S(60) - ImGui::GetWindowPos().x);
	ImGui::TextDisabled("Pareie o PS5 uma vez e depois é só jogar, pela rede de casa, com o controle do Ally. "
	                    "No console: Configurações → Sistema → Uso remoto → Vincular dispositivo.");
	ImGui::PopTextWrapPos();
	ImGui::Dummy(ImVec2(0, S(10)));
	if (primaryButton(ICON_ADD "  Parear PS5", S(240))) app.screen = Screen::Pair;
	ImGui::SetItemDefaultFocus();
	ImGui::EndGroup();
	ImGui::SetCursorScreenPos(ImVec2(p.x, q.y + S(20)));
	ImGui::Dummy(ImVec2(width, 0));
}

static void chip(const char *text, ImU32 dot) {
	ImVec2 size = ImGui::CalcTextSize(text);
	ImVec2 p = ImGui::GetCursorScreenPos();
	ImVec2 q(p.x + size.x + S(dot ? 40 : 28), p.y + size.y + S(12));
	ImDrawList *dl = ImGui::GetWindowDrawList();
	dl->AddRectFilled(p, q, IM_COL32(255, 255, 255, 16), (q.y - p.y) / 2);
	float x = p.x + S(14);
	if (dot) { dl->AddCircleFilled(ImVec2(x + S(4), (p.y + q.y) / 2), S(4), dot); x += S(14); }
	dl->AddText(ImVec2(x, p.y + S(6)), IM_COL32(220, 224, 232, 255), text);
	ImGui::Dummy(ImVec2(q.x - p.x, q.y - p.y));
}

static void homeScreen() {
	fullWindow("home");
	const ImGuiViewport *vp = ImGui::GetMainViewport();
	float width = std::min(vp->Size.x - S(80), S(1180));
	float left = (vp->Size.x - width) / 2;

	// Header: the name, then the controller and PSN on the right.
	ImGui::SetCursorPos(ImVec2(left, S(28)));
	ImGui::PushFont(app.bold, ImGui::GetStyle().FontSizeBase * 1.45f);
	ImGui::TextUnformatted("LANPlay");
	ImGui::PopFont();
	const char *padName = app.gamepad ? SDL_GetGamepadName(app.gamepad) : nullptr;
	std::string pad = std::string(ICON_GAMEPAD "  ") + (app.gamepad ? (padName ? padName : "Controle") : "Nenhum controle");
	const char *psnText = app.psn.connected() ? "PSN conectada" : "PSN desligada";
	bool charging;
	int battery = batteryPercent(charging);
	std::string batteryText = battery >= 0 ? std::to_string(battery) + " %" + (charging ? " · carregando" : "") : "";
	float chipsWidth = ImGui::CalcTextSize(pad.c_str()).x + ImGui::CalcTextSize(psnText).x + S(28 + 40 + 12)
	                   + (battery >= 0 ? ImGui::CalcTextSize(batteryText.c_str()).x + S(40 + 12) : 0);
	ImGui::SameLine(left + width - chipsWidth);
	if (battery >= 0) {
		chip(batteryText.c_str(), charging ? look::on : battery <= 20 ? look::rest : look::gray);
		ImGui::SameLine(0, S(12));
	}
	chip(pad.c_str(), 0);
	ImGui::SameLine(0, S(12));
	chip(psnText, app.psn.connected() ? look::on : look::gray);
	ImGui::SetCursorPosX(left);
	ImGui::Dummy(ImVec2(0, S(8)));

	if (updater.state() == Updater::Ready) {
		ImGui::SetCursorPosX(left);
		ImGui::TextColored(ImVec4(0.4f, 0.85f, 0.5f, 1), "LANPlay %s está pronto para instalar.", updater.version().c_str());
		ImGui::SameLine();
		if (ImGui::SmallButton("Atualizar agora")) {
			if (updater.apply(true)) { SDL_Event quit{}; quit.type = SDL_EVENT_QUIT; SDL_PushEvent(&quit); }
			else app.notice = "Não foi possível instalar a atualização; ela será tentada ao abrir de novo.";
		}
	}
	if (!app.crashOffer.empty()) {
		ImGui::SetCursorPosX(left);
		ImGui::PushTextWrapPos(left + width);
		ImGui::TextColored(ImVec4(0.95f, 0.75f, 0.35f, 1), "O LANPlay fechou de repente da última vez. Enviar o log ajuda a corrigir: ele tem "
		                   "dados técnicos (PC, rede local, consoles e jogos), sem senhas nem contas.");
		ImGui::PopTextWrapPos();
		ImGui::SetCursorPosX(left);
		if (ImGui::SmallButton("Enviar o log")) {
			sendLog(app.crashOffer, app.crashOfferKind, true);
			app.crashOffer.clear();
		}
		ImGui::SameLine();
		if (ImGui::SmallButton("Enviar sempre que travar")) {
			sendLog(app.crashOffer, app.crashOfferKind, true);
			app.crashOffer.clear();
			app.store.settings.crashReports = true;
			app.store.save();
		}
		ImGui::SameLine();
		if (ImGui::SmallButton("Agora não##crash")) app.crashOffer.clear();
	} else if (supportShown() && !app.store.supportAsked && app.store.sessionsPlayed >= 20 && updater.state() != Updater::Ready) {
		ImGui::SetCursorPosX(left);
		ImGui::TextDisabled("Curtindo o LANPlay? Ele é gratuito e de código aberto.");
		ImGui::SameLine();
		if (ImGui::SmallButton("Pagar um café")) openSupport();
		ImGui::SameLine();
		if (ImGui::SmallButton("Agora não##support")) { app.store.supportAsked = true; app.store.save(); }
	}
	{ // a notice ("Sessão encerrada.") is news for a few seconds, not part of the screen
		static std::string shown;
		static double since = 0;
		if (app.notice != shown) { shown = app.notice; since = nowSeconds(); }
		if (!app.notice.empty() && nowSeconds() - since > 8 && app.wakingIndex < 0 && !app.autoPlay) app.notice.clear();
	}
	if (!app.notice.empty()) { ImGui::SetCursorPosX(left); ImGui::TextDisabled("%s", app.notice.c_str()); }
	ImGui::Dummy(ImVec2(0, S(6)));

	if (app.store.consoles.empty()) {
		ImGui::SetCursorPosX(left);
		welcomeCard(width);
	}
	for (int i = 0; i < int(app.store.consoles.size()); i++) {
		ImGui::SetCursorPosX(left);
		if (heroCard(i, width)) break;
	}
	if (!app.store.consoles.empty()) {
		app.network.setHost(app.store.consoles[0].host);
		ImGui::SetCursorPosX(left);
		tiles(width);
	}

	// Consoles answering on the network that are not paired yet.
	std::vector<LPDiscoveredHost> found;
	{ std::lock_guard<std::mutex> g(app.foundLock); found = app.found; }
	bool header = false;
	for (auto &h : found) {
		bool known = false;
		for (auto &c : app.store.consoles)
			if (SDL_strcasecmp(c.macHex.c_str(), h.host_id) == 0 || c.host == h.host_addr) known = true;
		if (known) continue;
		if (!header) { ImGui::SetCursorPosX(left); sectionLabel("ENCONTRADOS NA REDE"); header = true; }
		ImGui::PushID(h.host_id);
		ImGui::SetCursorPosX(left);
		ImGui::Text("%s · %s · %s", h.host_name, h.ps5 ? "PS5" : "PS4", h.host_addr);
		ImGui::SameLine();
		if (ImGui::SmallButton("Parear")) {
			SDL_strlcpy(app.pairHost, h.host_addr, sizeof(app.pairHost));
			app.pairPS5 = h.ps5;
			app.screen = Screen::Pair;
		}
		ImGui::PopID();
	}

	// Footer.
	ImGui::Dummy(ImVec2(0, S(4)));
	ImGui::SetCursorPosX(left);
	if (quietButton(ICON_ADD "  Parear outro console")) app.screen = Screen::Pair;
	ImGui::SameLine();
	if (quietButton(u8"\uE8F1" "  Biblioteca")) app.screen = Screen::Library; // Segoe "Library"
	ImGui::SameLine();
	if (quietButton(ICON_HISTORY "  Histórico de sessões")) app.screen = Screen::History;
	ImGui::SameLine();
	if (quietButton(ICON_SETTINGS "  Configurações")) app.screen = Screen::Settings;
	{
		const char *quitLabel = "Sair do LANPlay";
		float w = ImGui::CalcTextSize(quitLabel).x + ImGui::GetStyle().FramePadding.x * 2;
		ImGui::SameLine(std::max(ImGui::GetCursorPosX(), left + width - w));
		ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.75f, 0.78f, 0.84f, 1));
		if (quietButton(quitLabel)) { SDL_Event quit{}; quit.type = SDL_EVENT_QUIT; SDL_PushEvent(&quit); }
		ImGui::PopStyleColor();
	}
	ImGui::End();
}

// MARK: - Library

static void loadLibrary(bool force) {
	if (app.libraryLoading || (!force && nowSeconds() - app.libraryAt < 600)) return;
	if (app.libraryWorker.joinable()) app.libraryWorker.join();
	app.libraryLoading = true;
	app.libraryAt = nowSeconds();
	app.libraryWorker = std::thread([] {
		std::vector<LibraryGame> games;
		std::string error;
		app.psn.library(games, error);
		std::stable_sort(games.begin(), games.end(), [](const LibraryGame &a, const LibraryGame &b) { return a.lastPlayed > b.lastPlayed; });
		std::lock_guard<std::mutex> g(app.libraryLock);
		app.library = std::move(games);
		app.libraryError = error;
		app.libraryLoading = false;
	});
}

/// The console to play a game on: the first paired one of the game's kind (PS5 / PS4), else the first.
static int consoleFor(const std::string &platform) {
	for (size_t i = 0; i < app.store.consoles.size(); i++)
		if ((platform == "PS5") == app.store.consoles[i].ps5) return int(i);
	return app.store.consoles.empty() ? -1 : 0;
}

static void libraryScreen() {
	fullWindow("library");
	loadLibrary(false);
	const ImGuiViewport *vp = ImGui::GetMainViewport();
	float width = std::min(vp->Size.x - S(80), S(1180)), left = (vp->Size.x - width) / 2;
	ImGui::SetCursorPos(ImVec2(left, S(28)));
	ImGui::PushFont(app.bold, ImGui::GetStyle().FontSizeBase * 1.45f);
	ImGui::TextUnformatted("Biblioteca");
	ImGui::PopFont();
	ImGui::SetCursorPosX(left);
	if (quietButton("Voltar", S(180))) app.screen = Screen::Home;
	ImGui::SameLine();
	for (int f = 0; f < 3; f++) {
		static const char *names[] = {"Todos", "PS5", "PS4"};
		if (f) ImGui::SameLine();
		bool on = app.libraryFilter == f;
		if (on) ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.0f, 0.44f, 0.82f, 1));
		if (quietButton(names[f], S(110))) app.libraryFilter = f;
		if (on) ImGui::PopStyleColor();
	}
	ImGui::SameLine();
	if (quietButton("Atualizar", S(160))) loadLibrary(true);
	if (ImGui::IsWindowAppearing()) ImGui::SetItemDefaultFocus();

	std::vector<LibraryGame> games;
	std::string error;
	{
		std::lock_guard<std::mutex> g(app.libraryLock);
		games = app.library;
		error = app.libraryError;
	}
	ImGui::SetCursorPosX(left);
	if (!app.psn.connected()) {
		ImGui::TextDisabled("Entre na PSN em Configurações → Conta PSN para ver os seus jogos.");
		if (primaryButton("Abrir Conta PSN", S(260))) app.screen = Screen::Settings;
		ImGui::End();
		return;
	}
	if (app.libraryLoading && games.empty()) { ImGui::TextDisabled("Carregando os seus jogos…"); ImGui::End(); return; }
	if (!error.empty()) { ImGui::SetCursorPosX(left); ImGui::TextDisabled("%s", error.c_str()); }
	ImGui::SetCursorPosX(left);
	ImGui::TextDisabled("Tocar num jogo abre ele no PS5 (pela PSN, mesmo em repouso) e já conecta. No PS4, só conecta.");

	PresenceGame open;
	bool playing = app.psn.presence(open);
	float card = S(200), gap = S(18);
	int perRow = std::max(1, int((width + gap) / (card + gap)));
	int col = 0;
	ImGui::SetCursorPosX(left);
	for (size_t i = 0; i < games.size(); i++) {
		const LibraryGame &g = games[i];
		if (app.libraryFilter == 1 && g.platform != "PS5") continue;
		if (app.libraryFilter == 2 && g.platform != "PS4") continue;
		if (col) ImGui::SameLine(0, gap);
		else ImGui::SetCursorPosX(left);
		ImGui::PushID(int(i));
		ImVec2 p = ImGui::GetCursorScreenPos();
		bool pressed = ImGui::InvisibleButton("game", ImVec2(card, card * 1.0f + S(64)));
		bool hot = ImGui::IsItemHovered() || ImGui::IsItemFocused();
		ImDrawList *dl = ImGui::GetWindowDrawList();
		ImVec2 q(p.x + card, p.y + card);
		// Only what is on screen: every purchase ever made would be hundreds of downloads and textures.
		SDL_Texture *cover = nullptr;
		if (ImGui::IsItemVisible()) { app.art.hint(g.titleID, g.imageURL); cover = app.art.cover(app.renderer, g.titleID); }
		if (cover) dl->AddImageRounded(ImTextureRef((ImTextureID)(intptr_t)cover), p, q, ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, S(14));
		else dl->AddRectFilled(p, q, look::card, S(14));
		if (hot) dl->AddRect(ImVec2(p.x - S(3), p.y - S(3)), ImVec2(q.x + S(3), q.y + S(3)), look::blue, S(16), 0, S(3));
		bool isOpen = playing && GameArt::normalized(open.titleID) == GameArt::normalized(g.titleID);
		if (isOpen) {
			ImVec2 a(p.x + S(10), p.y + S(10));
			const char *t = "Aberto agora";
			ImVec2 ts = ImGui::CalcTextSize(t);
			dl->AddRectFilled(a, ImVec2(a.x + ts.x + S(16), a.y + ts.y + S(8)), IM_COL32(20, 140, 70, 230), S(8));
			dl->AddText(ImVec2(a.x + S(8), a.y + S(4)), IM_COL32_WHITE, t);
		}
		ImGui::PushClipRect(ImVec2(p.x, q.y), ImVec2(q.x, q.y + S(64)), true);
		dl->AddText(app.semibold, ImGui::GetStyle().FontSizeBase * 0.8f * ImGui::GetStyle().FontScaleDpi, ImVec2(p.x + S(2), q.y + S(8)),
		            IM_COL32(235, 238, 244, 255), g.name.c_str(), nullptr, card - S(4));
		char meta[64];
		SDL_snprintf(meta, sizeof(meta), "%s · %s", g.platform.c_str(), g.minutesPlayed == 0 && g.lastPlayed == 0 ? "nunca aberto" : g.minutesPlayed >= 60 ? (std::to_string(g.minutesPlayed / 60) + " h").c_str()
		                                                                             : (std::to_string(g.minutesPlayed) + " min").c_str());
		dl->AddText(ImVec2(p.x + S(2), q.y + S(40)), look::label, meta);
		ImGui::PopClipRect();
		if (pressed) {
			int index = consoleFor(g.platform);
			if (index < 0) app.notice = "Pareie um console primeiro.";
			else {
				SDL_Log("Biblioteca: jogar %s (%s)", g.name.c_str(), g.titleID.c_str());
				app.screen = Screen::Home;
				if (isOpen) { app.notice.clear(); play(index); }
				else launchGame(index, g.titleID, g.name); // PS5: the game opens by itself (through PSN)
			}
		}
		ImGui::PopID();
		if (++col == perRow) { col = 0; ImGui::Dummy(ImVec2(0, gap * 0.5f)); }
	}
	if (games.empty() && !app.libraryLoading) { ImGui::SetCursorPosX(left); ImGui::TextDisabled("Nenhum jogo na lista da PSN."); }
	ImGui::End();
}

static void historyScreen() {
	fullWindow("history");
	const ImGuiViewport *vp = ImGui::GetMainViewport();
	float width = std::min(vp->Size.x - S(80), S(1180)), left = (vp->Size.x - width) / 2;
	ImGui::SetCursorPos(ImVec2(left, S(28)));
	ImGui::PushFont(app.bold, ImGui::GetStyle().FontSizeBase * 1.45f);
	ImGui::TextUnformatted("Histórico de sessões");
	ImGui::PopFont();
	ImGui::SetCursorPosX(left);
	if (quietButton("Voltar", S(180))) app.screen = Screen::Home;
	ImGui::SetItemDefaultFocus();
	auto totals = app.history.totals();
	if (!totals.empty()) {
		ImGui::SetCursorPosX(left);
		sectionLabel("POR JOGO");
		ImGui::SetCursorPosX(left);
		for (size_t i = 0; i < totals.size() && i < 6; i++) {
			auto &t = totals[i];
			ImVec2 p = ImGui::GetCursorScreenPos();
			ImDrawList *dl = ImGui::GetWindowDrawList();
			ImVec2 q(p.x + S(320), p.y + S(110));
			dl->AddRectFilled(p, q, look::card, S(14));
			SDL_Texture *cover = app.art.cover(app.renderer, t.titleID);
			ImVec2 a(p.x + S(12), p.y + S(12)), b(p.x + S(80), p.y + S(98));
			if (cover) dl->AddImageRounded(ImTextureRef((ImTextureID)(intptr_t)cover), a, b, ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, S(8));
			else dl->AddRectFilled(a, b, look::blue, S(8));
			ImGui::SetCursorScreenPos(ImVec2(p.x + S(94), p.y + S(16)));
			ImGui::BeginGroup();
			ImGui::PushTextWrapPos(q.x - S(10) - ImGui::GetWindowPos().x);
			ImGui::PushFont(app.semibold, ImGui::GetStyle().FontSizeBase);
			ImGui::TextUnformatted(t.name.c_str());
			ImGui::PopFont();
			ImGui::PopTextWrapPos();
			ImGui::TextDisabled("%s · %d %s", duration(t.seconds).c_str(), t.sessions, t.sessions == 1 ? "sessão" : "sessões");
			ImGui::EndGroup();
			ImGui::SetCursorScreenPos(ImVec2(q.x + S(14), p.y));
			if ((i + 1) % 3 == 0) { ImGui::SetCursorScreenPos(ImVec2(ImGui::GetWindowPos().x + left, q.y + S(14))); }
			if (i + 1 == std::min<size_t>(totals.size(), 6)) ImGui::SetCursorScreenPos(ImVec2(ImGui::GetWindowPos().x + left, q.y + S(20)));
		}
	}
	ImGui::SetCursorPosX(left);
	sectionLabel("SESSÕES");
	if (app.history.records.empty()) { ImGui::SetCursorPosX(left); ImGui::TextDisabled("Nenhuma sessão ainda."); }
	for (auto &r : app.history.records) {
		ImGui::SetCursorPosX(left);
		ImGui::Text("%s", (r.game.empty() ? r.console : r.game).c_str());
		ImGui::SameLine(left + S(520));
		ImGui::TextDisabled("%s · %s · rede %.1f ms · chegada→tela %.0f ms · %.0f Mbps", ago(r.start).c_str(),
		                    duration(r.seconds).c_str(), r.rttMs, r.localMs, r.mbps);
	}
	ImGui::End();
}

/// The Ally's lights: the colour a session starts with, presets, and a test.
static void lightsSettings(Settings &s) {
	struct Preset { const char *name; uint32_t rgb; };
	static const Preset presets[] = {{"Azul PS", 0x0070D1}, {"Vermelho", 0xE0102A}, {"Verde", 0x1ED760},
	                                 {"Roxo", 0x8A2BE2}, {"Laranja", 0xFF7A00}, {"Branco", 0xFFFFFF}};
	ImGui::Indent(S(28));
	ImGui::TextDisabled("Sua cor (no começo do jogo, até o jogo mandar a dele, e depois de sair):");
	for (size_t i = 0; i < sizeof(presets) / sizeof(presets[0]); i++) {
		const Preset &p = presets[i];
		ImVec4 c(((p.rgb >> 16) & 255) / 255.f, ((p.rgb >> 8) & 255) / 255.f, (p.rgb & 255) / 255.f, 1);
		ImGui::PushID(int(i));
		if (ImGui::ColorButton(p.name, c, ImGuiColorEditFlags_NoTooltip, ImVec2(S(44), S(44)))) {
			s.lightColor = p.rgb;
			app.lights.restore(s.lightColor); // show it at once (and keep it)
		}
		if (s.lightColor == p.rgb) {
			ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
			ImGui::GetWindowDrawList()->AddRect(ImVec2(a.x - S(3), a.y - S(3)), ImVec2(b.x + S(3), b.y + S(3)), IM_COL32_WHITE, S(6), 0, S(2));
		}
		ImGui::PopID();
		ImGui::SameLine(0, S(14));
	}
	float rgb[3] = {((s.lightColor >> 16) & 255) / 255.f, ((s.lightColor >> 8) & 255) / 255.f, (s.lightColor & 255) / 255.f};
	if (ImGui::ColorEdit3("##custom", rgb, ImGuiColorEditFlags_NoInputs | ImGuiColorEditFlags_NoLabel)) {
		s.lightColor = (uint32_t(rgb[0] * 255 + 0.5f) << 16) | (uint32_t(rgb[1] * 255 + 0.5f) << 8) | uint32_t(rgb[2] * 255 + 0.5f);
		app.lights.setColor(s.lightColor); // live while dragging; saved when the test ends
		app.lightTestUntil = nowSeconds() + 2;
	}
	ImGui::SameLine();
	ImGui::TextDisabled("outra cor");
	if (quietButton("Testar: piscar vermelho, verde e azul")) {
		app.lightTest = 0;
		app.lightTestUntil = nowSeconds() + 3;
	}
	if (app.lightTestUntil > 0) {
		ImGui::SameLine();
		ImGui::TextDisabled("Testando…");
	}
	ImGui::TextDisabled("Controle: %s. Se o Armoury Crate trocar a cor de volta, deixe o efeito dele em Estático.",
	                    app.lights.status().c_str());
	ImGui::Unindent(S(28));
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

static void hudSettings(Settings &s, float width);
static bool profileEditor(GameProfile &p);

static void settingsScreen() {
	fullWindow("settings");
	const ImGuiViewport *vp = ImGui::GetMainViewport();
	float width = std::min(vp->Size.x - S(80), S(980)), left = (vp->Size.x - width) / 2;
	Settings &s = app.store.settings;
	Settings before = s;
	bool wasFullscreen = s.fullscreen;
	std::string accountBefore = app.store.accountIDBase64;

	ImGui::SetCursorPos(ImVec2(left, S(28)));
	ImGui::PushFont(app.bold, ImGui::GetStyle().FontSizeBase * 1.45f);
	ImGui::TextUnformatted("Configurações");
	ImGui::PopFont();
	ImGui::SetCursorPosX(left);
	if (quietButton("Voltar", S(180))) app.screen = Screen::Home;
	ImGui::SetCursorPosX(left);
	ImGui::BeginChild("tabs", ImVec2(width, 0));
	if (ImGui::BeginTabBar("settingsTabs")) {
		if (ImGui::BeginTabItem("Streaming")) {
			ImGui::Dummy(ImVec2(0, S(6)));
			sectionLabel("IMAGEM");
			int res = s.resolution == 4 ? 1 : 0;
			ImGui::SetNextItemWidth(S(360));
			if (ImGui::Combo("Resolução", &res, "720p\0" "1080p\0")) s.resolution = res ? 4 : 3;
			int fps = s.fps == 60 ? 1 : 0;
			ImGui::SetNextItemWidth(S(360));
			if (ImGui::Combo("Quadros por segundo", &fps, "30\0" "60\0")) s.fps = fps ? 60 : 30;
			int mbps = s.bitrateKbps / 1000;
			ImGui::SetNextItemWidth(S(360));
			if (ImGui::SliderInt("Taxa de bits", &mbps, 5, 60, "%d Mbps")) s.bitrateKbps = mbps * 1000;
			ImGui::Checkbox("HEVC (H.265): mais qualidade na mesma taxa", &s.hevc);
			ImGui::Checkbox("Qualidade automática (a taxa acima vira o máximo; aprende o que a rede aguenta)", &s.autoQuality);
			for (auto &c : app.store.consoles) {
				if (!s.autoQuality || c.learnedKbps <= 0) continue;
				ImGui::PushID(c.nickname.c_str());
				ImGui::TextDisabled("   %s: %d Mbps nesta rede", c.nickname.c_str(), c.learnedKbps / 1000);
				ImGui::SameLine();
				if (ImGui::SmallButton("Esquecer")) { c.learnedKbps = 0; app.store.save(); }
				ImGui::PopID();
			}
			ImGui::Dummy(ImVec2(0, S(6)));
			sectionLabel("TELA");
			ImGui::Checkbox("Tela cheia", &s.fullscreen);
			ImGui::Checkbox("Sincronia vertical (sem cortes na imagem, mais latência)", &s.vsync);
			ImGui::Checkbox("Mostrar a barra de status durante o jogo (escolha os campos na aba Painel)", &s.showStats);
			ImGui::Checkbox("Vídeo direto na GPU (menos latência e bateria; desliga sozinho se o LANPlay fechar de repente com ele)", &s.directVideo);
			ImGui::Checkbox("Áudio com menos atraso (direto no WASAPI do Windows, sem a fila do SDL)", &s.lowLatencyAudio);
			ImGui::Checkbox("Voltar ao jogo quando o Ally acordar do repouso", &s.resumeAfterSleep);
			ImGui::BeginDisabled(!app.enhancer.ready());
			ImGui::Checkbox("Melhorar a imagem na GPU: escala Lanczos (720p → tela) e nitidez RCAS do FSR", &s.enhance);
			if (s.enhance) {
				ImGui::SetNextItemWidth(S(360));
				ImGui::SliderFloat("Nitidez", &s.sharpness, 0.0f, 1.0f, "%.2f");
			}
			ImGui::EndDisabled();
			if (!app.enhancer.ready()) ImGui::TextDisabled("   (indisponível neste Windows: veja o session.log)");
			ImGui::Dummy(ImVec2(0, S(6)));
			sectionLabel("HARDWARE DO ALLY");
			{
				int choice = s.powerMode < 0 ? 0 : s.powerMode == AllyPower::Silent ? 1 : s.powerMode == AllyPower::Performance ? 2 : 3;
				ImGui::BeginDisabled(!app.allyPower);
				ImGui::SetNextItemWidth(S(360));
				if (ImGui::Combo("Modo durante o jogo", &choice, "Não mudar\0" "Silencioso (mais bateria)\0" "Desempenho\0" "Turbo\0"))
					s.powerMode = choice == 0 ? -1 : choice == 1 ? AllyPower::Silent : choice == 2 ? AllyPower::Performance : AllyPower::Turbo;
				ImGui::EndDisabled();
				ImGui::TextDisabled(app.allyPower ? "   O modo de antes volta quando o jogo termina. Para streaming, Silencioso basta."
				                                  : "   Disponível só no ROG Ally (driver ATKACPI da ASUS).");
			}
			ImGui::PushTextWrapPos(width - S(20));
			ImGui::TextDisabled("Frame gen: o PS5 manda até 60 fps e a tela do Ally vai a %d Hz. Para 120 fps na tela, ligue o AMD "
			                    "Fluid Motion Frames (AFMF) para o LANPlay no AMD Software / Armoury Crate; ele soma cerca de um "
			                    "quadro de latência. Com a tela em 120 Hz e FreeSync, a sincronia vertical desligada fica sem cortes.",
			                    app.displayHz ? app.displayHz : 120);
			ImGui::PopTextWrapPos();
			ImGui::Checkbox("Modo bateria: fora da tomada, 720p e até 15 Mbps", &s.batterySaver);
			ImGui::Checkbox("Giroscópio do controle (quando ele tem)", &s.motion);
			ImGui::Checkbox("Vibração háptica dos jogos de PS5 nos motores do Ally", &s.hapticRumble);
			if (s.hapticRumble) {
				ImGui::SetNextItemWidth(S(360));
				ImGui::SliderFloat("Intensidade", &s.hapticStrength, 0.25f, 2.0f, "%.2fx");
			}
			ImGui::Checkbox("Wi-Fi em modo de streaming durante o jogo (sem economia de energia nem buscas em segundo plano)", &s.wifiTuning);
			ImGui::Checkbox("DualSense pelo cabo USB: a vibração háptica do PS5 nos atuadores dele", &s.dualSenseHaptics);
			ImGui::Checkbox("DualSense: gatilhos adaptativos dos jogos", &s.triggerEffects);
			if (app.padIsDualSense)
				ImGui::TextDisabled(app.dualSense.isOpen() ? "   DualSense conectado pelo cabo: háptico de verdade."
				                                           : "   DualSense conectado (Bluetooth ou sem a saída de áudio): o háptico vira vibração.");
			if (ImGui::Checkbox("Luzes do Ally com a cor do controle do PS5", &s.lights) && !s.lights)
				app.lights.restore(s.lightColor);
			if (s.lights) lightsSettings(s);
			ImGui::Dummy(ImVec2(0, S(6)));
			sectionLabel("CLIPES");
			int clip = s.clipSeconds == 120 ? 3 : s.clipSeconds == 60 ? 2 : s.clipSeconds == 30 ? 1 : 0;
			ImGui::SetNextItemWidth(S(360));
			if (ImGui::Combo("Guardar os últimos", &clip, "Desligado\0" "30 segundos\0" "1 minuto\0" "2 minutos\0"))
				s.clipSeconds = clip == 3 ? 120 : clip == 2 ? 60 : clip == 1 ? 30 : 0;
			ImGui::TextDisabled("View + RB salva o clipe em Vídeos\\LANPlay; View + LB salva uma captura em Imagens\\LANPlay.");
			ImGui::Dummy(ImVec2(0, S(6)));
			sectionLabel("CONTROLES DO ALLY");
			ImGui::TextDisabled("View + Menu: menu do LANPlay (sair, botão PS) · View + B: botão PS");
			ImGui::TextDisabled("View + Y: barra de status · View + X: clique do touchpad");
			ImGui::TextDisabled("View + A: microfone · View + LB: captura · View + RB: clipe");
			ImGui::TextDisabled("View sozinho: Create · a tela de toque é o touchpad");
			ImGui::EndTabItem();
		}
		if (ImGui::BeginTabItem("Conta PSN")) {
			ImGui::Dummy(ImVec2(0, S(6)));
			sectionLabel("ID DA CONTA (DO PAREAMENTO)");
			static char account[32] = "";
			static bool accountLoaded = false;
			if (!accountLoaded) { SDL_strlcpy(account, app.store.accountIDBase64.c_str(), sizeof(account)); accountLoaded = true; }
			ImGui::SetNextItemWidth(S(360));
			if (ImGui::InputText("ID em base64", account, sizeof(account))) {
				app.store.accountIDBase64 = account;
				app.psn.setAccount(app.store.accountIDBase64);
			}
			ImGui::Dummy(ImVec2(0, S(6)));
			sectionLabel("JOGO ABERTO (PSN)");
			ImGui::PushTextWrapPos(width - S(20));
			ImGui::TextDisabled("O PS5 não diz mais na rede qual jogo está aberto. Com a PSN conectada, o LANPlay "
			                    "lê a sua presença para mostrar a capa e o nome do jogo. O acesso fica guardado "
			                    "criptografado neste Windows.");
			ImGui::PopTextWrapPos();
			ImGui::PushTextWrapPos(width - S(20));
			ImGui::TextDisabled("O mesmo npsso também liga o jogo pela internet: fora de casa, \"Jogar\" conecta pela PSN.");
			ImGui::PopTextWrapPos();
			bool presenceOn = app.psn.connected(), internetOn = app.remote.connected();
			if (presenceOn || internetOn) {
				ImGui::TextColored(presenceOn ? ImVec4(0.3f, 0.8f, 0.45f, 1) : ImVec4(0.6f, 0.6f, 0.6f, 1),
				                   presenceOn ? "Jogo aberto: conectado" : "Jogo aberto: desligado");
				ImGui::TextColored(internetOn ? ImVec4(0.3f, 0.8f, 0.45f, 1) : ImVec4(0.6f, 0.6f, 0.6f, 1),
				                   internetOn ? "Jogar pela internet: conectado" : "Jogar pela internet: desligado");
				PresenceGame g;
				if (app.psn.presence(g)) ImGui::Text("Jogo aberto agora: %s", g.name.c_str());
				else if (presenceOn) ImGui::TextDisabled("%s", app.psn.lastStatus().empty() ? "Nenhum jogo aberto." : app.psn.lastStatus().c_str());
				if (quietButton("Desconectar")) { app.psn.disconnect(); app.remote.disconnect(); }
			}
			// The account ID the Remote Play login reports fills the pairing field when it is empty.
			if (!app.psnBusy && app.store.accountIDBase64.empty() && !app.remote.accountID().empty()) {
				app.store.accountIDBase64 = app.remote.accountID();
				app.psn.setAccount(app.store.accountIDBase64);
				accountLoaded = false;
			}
			if (!presenceOn || !internetOn) {
				// The usual way: Sony's sign-in page in a LANPlay window; the npsso below stays as a fallback.
				ImGui::BeginDisabled(app.psnBusy || LoginWindow::isOpen());
				if (primaryButton(LoginWindow::isOpen() ? "Entrando…" : "Entrar na PSN", S(260))) {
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
				ImGui::EndDisabled();
				ImGui::TextDisabled("Abre a página da Sony aqui mesmo (senha, código de verificação e o teclado de toque funcionam).");
				ImGui::Dummy(ImVec2(0, S(4)));
				if (ImGui::CollapsingHeader("Outra forma: colar o npsso")) {
				ImGui::TextDisabled("1. Entre na conta PlayStation no navegador.");
				ImGui::TextDisabled("2. Abra a página abaixo e copie o valor de \"npsso\" (ou o texto inteiro).");
				if (quietButton("Abrir página do npsso")) SDL_OpenURL("https://ca.account.sony.com/api/v1/ssocookie");
				ImGui::SetNextItemWidth(S(520));
				ImGui::InputText("npsso", app.npsso, sizeof(app.npsso), ImGuiInputTextFlags_Password);
				ImGui::BeginDisabled(app.psnBusy || !app.npsso[0]);
				if (primaryButton(app.psnBusy ? "Conectando…" : "Conectar", S(220))) {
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
				ImGui::EndDisabled();
				}
				if (!app.psnBusy && !app.psnMessage.empty()) ImGui::TextDisabled("%s", app.psnMessage.c_str());
			}
			ImGui::EndTabItem();
		}
		if (ImGui::BeginTabItem("Controles")) {
			ImGui::Dummy(ImVec2(0, S(6)));
			sectionLabel("BOTÕES EXTRAS (M1/M2 DO ALLY, TECLAS, PÁS)");
			ImGui::PushTextWrapPos(width - S(20));
			ImGui::TextDisabled("Os botões traseiros do Ally não chegam aos jogos sozinhos. No Armoury Crate, em Controle → "
			                    "Mapeamento de botões, configure M1 e M2 para uma tecla (por exemplo F13 e F14). Depois toque em "
			                    "\"Adicionar\" aqui e aperte o botão.");
			ImGui::PopTextWrapPos();
			int remove = -1;
			for (size_t i = 0; i < s.bindings.size(); i++) {
				Binding &bnd = s.bindings[i];
				ImGui::PushID(int(i));
				ImGui::AlignTextToFramePadding();
				ImGui::TextUnformatted(bindingName(bnd.kind, bnd.code).c_str());
				ImGui::SameLine(S(280));
				ImGui::SetNextItemWidth(S(300));
				int a = bnd.action - 1;
				std::string items;
				for (int k = 1; k < ActCount; k++) { items += bindActionNames[k]; items += '\0'; }
				if (ImGui::Combo("##action", &a, items.c_str())) bnd.action = a + 1;
				ImGui::SameLine();
				if (ImGui::SmallButton("Remover")) remove = int(i);
				ImGui::PopID();
			}
			if (remove >= 0) s.bindings.erase(s.bindings.begin() + remove);
			if (app.capturing) {
				ImGui::TextColored(ImVec4(1, 0.8f, 0.3f, 1), "Aperte o botão ou a tecla agora… (Esc cancela)");
			} else if (quietButton("Adicionar botão")) {
				app.capturing = true;
				app.capturedKind = -1;
			}
			if (app.capturedKind >= 0) { // a press came in: bind it (default: PS) or select the one it already has
				bool exists = false;
				for (auto &bnd : s.bindings) if (bnd.kind == app.capturedKind && bnd.code == app.capturedCode) exists = true;
				if (!exists) s.bindings.push_back({app.capturedKind, app.capturedCode, s.bindings.empty() ? int(ActPS) : int(ActClip)});
				app.capturedKind = -1;
			}
			ImGui::Dummy(ImVec2(0, S(8)));
			sectionLabel("COMBOS FIXOS");
			ImGui::TextDisabled("View + Menu: menu · View + B: botão PS · View + Y: barra de status · View + X: touchpad");
			ImGui::TextDisabled("View + A: microfone · View + LB: captura · View + RB: clipe · View sozinho: Create");
			ImGui::Dummy(ImVec2(0, S(8)));
			sectionLabel("DUALSENSE NO ALLY");
			ImGui::PushTextWrapPos(width - S(20));
			ImGui::TextDisabled("Pareie o controle do PS5 no Bluetooth do Windows ou ligue pelo cabo: ele passa a ser o controle do "
			                    "jogo. Create faz o papel do View nos combos (Create + Options abre o menu do LANPlay). PS, "
			                    "touchpad, giroscópio, luz, gatilhos adaptativos e o botão de microfone funcionam direto. Pelo "
			                    "cabo USB, a vibração háptica também.");
			ImGui::PopTextWrapPos();
			ImGui::EndTabItem();
		}
		if (ImGui::BeginTabItem("Perfis")) {
			ImGui::Dummy(ImVec2(0, S(6)));
			sectionLabel("PERFIS POR JOGO");
			ImGui::PushTextWrapPos(width - S(20));
			ImGui::TextDisabled("Cada jogo pode ter a própria resolução, quadros, taxa, modo do Ally, vibração e giroscópio. "
			                    "Durante o jogo: View + Menu → \"Perfil deste jogo\". O LANPlay reconhece o jogo pela PSN "
			                    "(Configurações → Conta PSN) ou quando ele é aberto pela Biblioteca.");
			ImGui::PopTextWrapPos();
			bool changed = false;
			int remove = -1;
			for (size_t i = 0; i < app.store.profiles.size(); i++) {
				GameProfile &p = app.store.profiles[i];
				ImGui::PushID(int(i));
				std::string title = (p.name.empty() ? p.titleID : p.name) + "##profile";
				if (ImGui::CollapsingHeader(title.c_str())) {
					ImGui::Indent(S(12));
					if (profileEditor(p)) changed = true;
					if (ImGui::SmallButton("Apagar o perfil")) remove = int(i);
					ImGui::Unindent(S(12));
				}
				ImGui::PopID();
			}
			if (remove >= 0) { app.store.profiles.erase(app.store.profiles.begin() + remove); changed = true; }
			if (app.store.profiles.empty()) ImGui::TextDisabled("Nenhum perfil ainda.");
			// Games from the PSN library that have no profile yet.
			std::vector<std::pair<std::string, std::string>> games;
			{
				std::lock_guard<std::mutex> lg(app.libraryLock);
				for (auto &x : app.library)
					if (!x.titleID.empty() && !app.store.profileFor(x.titleID, x.name)) games.push_back({x.titleID, x.name});
			}
			if (!games.empty()) {
				ImGui::Dummy(ImVec2(0, S(6)));
				static int pick = 0;
				pick = std::clamp(pick, 0, int(games.size()) - 1);
				ImGui::SetNextItemWidth(S(420));
				if (ImGui::BeginCombo("##newProfile", games[size_t(pick)].second.c_str())) {
					for (int k = 0; k < int(games.size()); k++)
						if (ImGui::Selectable(games[size_t(k)].second.c_str(), k == pick)) pick = k;
					ImGui::EndCombo();
				}
				ImGui::SameLine();
				if (quietButton("Criar perfil")) {
					GameProfile p;
					p.titleID = games[size_t(pick)].first;
					p.name = games[size_t(pick)].second;
					app.store.profiles.push_back(p);
					changed = true;
				}
			} else {
				ImGui::TextDisabled("Para criar um perfil antes de jogar, abra a Biblioteca uma vez (conta PSN conectada).");
			}
			if (changed) app.store.save();
			ImGui::EndTabItem();
		}
		if (ImGui::BeginTabItem("Painel")) {
			hudSettings(s, width);
			ImGui::EndTabItem();
		}
		if (ImGui::BeginTabItem("Windows")) {
			ImGui::Dummy(ImVec2(0, S(6)));
			sectionLabel("AVISOS E BANDEJA");
			ImGui::Checkbox("Avisos do Windows: console ligou, jogo aberto, atualização pronta", &s.notifications);
			ImGui::Checkbox("Ao fechar a janela, continuar na bandeja (perto do relógio)", &s.keepInTray);
			ImGui::Dummy(ImVec2(0, S(6)));
			sectionLabel("ATALHO PARA JOGAR DIRETO");
			ImGui::PushTextWrapPos(width - S(20));
			ImGui::TextDisabled("Cria um atalho na área de trabalho que abre o LANPlay, acorda o console se precisar e "
			                    "já conecta. No Armoury Crate: Biblioteca de jogos → Adicionar → escolha o atalho. "
			                    "Na Steam: Adicionar um jogo não Steam.");
			ImGui::PopTextWrapPos();
			static std::string shortcutMessage;
			for (size_t i = 0; i < app.store.consoles.size(); i++) {
				const Console &c = app.store.consoles[i];
				ImGui::PushID(int(i));
				if (quietButton(("Criar atalho: Jogar no " + c.nickname).c_str())) {
					std::string err = createDesktopShortcut("Jogar no " + c.nickname, "--jogar \"" + c.nickname + "\"",
					                                        "LANPlay: conecta ao " + c.nickname);
					shortcutMessage = err.empty() ? "Atalho criado na área de trabalho." : err;
				}
				ImGui::PopID();
			}
			if (app.store.consoles.empty()) ImGui::TextDisabled("Pareie um console primeiro.");
			if (!shortcutMessage.empty()) ImGui::TextDisabled("%s", shortcutMessage.c_str());
			ImGui::EndTabItem();
		}
		if (ImGui::BeginTabItem("Sobre")) {
			ImGui::Dummy(ImVec2(0, S(6)));
			ImGui::Text("LANPlay %s (build %d) para Windows", LP_VERSION, LP_BUILD);
			switch (updater.state()) {
				case Updater::Checking: ImGui::TextDisabled("Procurando atualização…"); break;
				case Updater::Downloading: ImGui::TextDisabled("Baixando a versão %s…", updater.version().c_str()); break;
				case Updater::Ready:
					ImGui::TextColored(ImVec4(0.4f, 0.85f, 0.5f, 1), "A versão %s está pronta.", updater.version().c_str());
					if (!updater.notes().empty()) ImGui::TextDisabled("%s", updater.notes().c_str());
					if (primaryButton("Atualizar agora", S(240))) {
						if (updater.apply(true)) { SDL_Event quit{}; quit.type = SDL_EVENT_QUIT; SDL_PushEvent(&quit); }
					}
					break;
				case Updater::UpToDate:
					ImGui::TextDisabled("Esta é a versão mais nova.");
					if (quietButton("Procurar de novo")) updater.checkAgain();
					break;
				case Updater::Failed:
					ImGui::TextDisabled("Não foi possível procurar atualização: %s", updater.error().c_str());
					if (quietButton("Tentar de novo")) updater.checkAgain();
					break;
				default: break;
			}
			ImGui::Dummy(ImVec2(0, S(6)));
			char *dir = SDL_GetPrefPath("Buzato", "LANPlay");
			ImGui::TextDisabled("Dados e log: %s", dir ? dir : "");
			ImGui::Checkbox("Enviar o log automaticamente quando o LANPlay travar", &s.crashReports);
			ImGui::TextDisabled("O log tem dados técnicos (PC, rede local, consoles e jogos), sem senhas nem contas. Desligado, o LANPlay pergunta.");
			if (quietButton("Enviar o log agora")) {
				std::string folder = prefFolder();
				sendLog("=== session-anterior.log ===\n" + readFile(folder + "session-anterior.log", 900 * 1024) +
				        "\n=== session.log ===\n" + readFile(folder + "session.log", 900 * 1024), "manual", true);
			}
			SDL_free(dir);
			ImGui::TextDisabled("Núcleo: chiaki-ng · vídeo: FFmpeg (D3D11VA) · janela: SDL3 · interface: Dear ImGui");
			ImGui::TextDisabled("Código aberto (AGPL-3.0): github.com/buzato/lanplay-windows");
			if (quietButton("Ver o código")) SDL_OpenURL("https://github.com/buzato/lanplay-windows");
			if (supportShown()) {
				ImGui::SameLine();
				if (quietButton("Pagar um café")) openSupport();
			}
			ImGui::EndTabItem();
		}
		ImGui::EndTabBar();
	}
	ImGui::EndChild();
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
	if (wasFullscreen != s.fullscreen) SDL_SetWindowFullscreen(app.window, s.fullscreen);
	if (before.dualSenseHaptics != s.dualSenseHaptics && app.padIsDualSense) {
		if (s.dualSenseHaptics) app.dualSense.open();
		else app.dualSense.close();
	}
	ImGui::End();
}

static void onRegist(void *, int result, const LPRegisteredHost *host) {
	std::lock_guard<std::mutex> g(app.registLock);
	app.registResult = result;
	if (host) app.registered = *host;
}

static void pairScreen() {
	fullWindow("pair");
	ImGui::TextUnformatted("Parear console");
	ImGui::Separator();
	ImGui::TextWrapped("1. No console: Configurações → Sistema → Uso remoto → Vincular dispositivo.\n"
	                   "2. O ID da conta (base64, 12 caracteres) está no LANPlay do Mac em Configurações → Conta PSN.");
	ImGui::Spacing();
	ImGui::SetNextItemWidth(S(420));
	ImGui::InputText("IP do console", app.pairHost, sizeof(app.pairHost));
	ImGui::Checkbox("PS5 (desmarque para PS4)", &app.pairPS5);
	if (app.pairAccount[0] == 0 && !app.store.accountIDBase64.empty())
		SDL_strlcpy(app.pairAccount, app.store.accountIDBase64.c_str(), sizeof(app.pairAccount));
	ImGui::SetNextItemWidth(S(420));
	ImGui::InputText("ID da conta PSN", app.pairAccount, sizeof(app.pairAccount));
	ImGui::SetNextItemWidth(S(240));
	ImGui::InputText("Código de 8 dígitos", app.pairPin, sizeof(app.pairPin), ImGuiInputTextFlags_CharsDecimal);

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
			app.notice = "Pareado com " + c.nickname + ".";
			app.pairPin[0] = 0;
			app.screen = Screen::Home;
		} else {
			app.notice = "O pareamento falhou: confira o código (ele muda a cada tentativa) e o ID da conta.";
		}
	}

	ImGui::Spacing();
	if (app.regist) {
		ImGui::Text("Pareando…");
	} else {
		if (!app.notice.empty()) ImGui::TextWrapped("%s", app.notice.c_str());
		std::vector<uint8_t> account;
		bool valid = base64Decode(app.pairAccount, account) && account.size() == 8 && SDL_strlen(app.pairPin) == 8
		             && app.pairHost[0];
		ImGui::BeginDisabled(!valid);
		if (bigButton("Parear", S(220))) {
			{ std::lock_guard<std::mutex> g(app.registLock); app.registResult = -1; }
			app.regist = lp_regist_start(app.pairHost, app.pairPS5, account.data(), uint32_t(SDL_atoi(app.pairPin)),
			                             onRegist, nullptr, nullptr);
			if (!app.regist) app.notice = "Não foi possível iniciar o pareamento.";
		}
		ImGui::EndDisabled();
		ImGui::SameLine();
		if (bigButton("Voltar")) { app.notice.clear(); app.screen = Screen::Home; }
	}
	ImGui::End();
}

static void pinDialog(Stream &st) {
	if (!app.pinDialog) return;
	ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
	ImGui::Begin("pin", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize);
	ImGui::Text("O console pede o PIN de login");
	ImGui::InputText("PIN", app.pin, sizeof(app.pin), ImGuiInputTextFlags_CharsDecimal);
	if (bigButton("Enviar")) { st.setPin(app.pin); app.pinDialog = false; app.pin[0] = 0; }
	ImGui::End();
}

/// The console opened its keyboard: type here (the Windows touch keyboard comes up) and send.
static void keyboardDialog(Stream &st) {
	if (!app.keyboardOpen) return;
	ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
	ImGui::Begin("keyboard", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize);
	ImGui::Text("O PS5 pediu um texto");
	if (app.keyboardFocus) { ImGui::SetKeyboardFocusHere(); app.keyboardFocus = false; }
	ImGui::SetNextItemWidth(S(560));
	bool enter = ImGui::InputText("##text", app.keyboardText, sizeof(app.keyboardText), ImGuiInputTextFlags_EnterReturnsTrue);
	if (ImGui::IsItemEdited()) st.keyboardText(app.keyboardText);
	if (bigButton("Enviar", S(270)) || enter) { st.keyboardText(app.keyboardText); st.keyboardDone(true); app.keyboardOpen = false; }
	ImGui::SameLine();
	if (bigButton("Cancelar", S(270))) { st.keyboardDone(false); app.keyboardOpen = false; }
	ImGui::End();
}

static void drawToast() {
	std::string text;
	{
		std::lock_guard<std::mutex> g(app.toastLock);
		if (nowSeconds() > app.toastUntil) return;
		text = app.toast;
	}
	const ImGuiViewport *vp = ImGui::GetMainViewport();
	ImGui::SetNextWindowPos(ImVec2(vp->Pos.x + vp->Size.x / 2, vp->Pos.y + vp->Size.y - S(40)), ImGuiCond_Always, ImVec2(0.5f, 1));
	ImGui::SetNextWindowBgAlpha(0.85f);
	ImGui::Begin("toast", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs |
	                               ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav);
	ImGui::TextUnformatted(text.c_str());
	ImGui::End();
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
	ImGui::SetNextWindowPos(ImVec2(vp->Pos.x, bottom ? vp->Pos.y + vp->Size.y - h : vp->Pos.y));
	ImGui::SetNextWindowSize(ImVec2(vp->Size.x, h));
	ImGui::SetNextWindowBgAlpha(0.62f);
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

/// Settings → Painel: what goes on the bar.
static void hudSettings(Settings &s, float width) {
	ImGui::Dummy(ImVec2(0, S(6)));
	ImGui::Checkbox("Mostrar a barra durante o jogo (View + Y liga e desliga)", &s.showStats);
	int pos = s.hudPosition;
	ImGui::SetNextItemWidth(S(260));
	if (ImGui::Combo("Posição", &pos, "No topo\0" "Embaixo\0")) s.hudPosition = pos;
	uint32_t fields = hudFields();
	for (const char *group : {"Bateria", "Sistema", "Jogo"}) {
		ImGui::Dummy(ImVec2(0, S(4)));
		std::string label = group;
		for (auto &c : label) c = char(toupper((unsigned char)c));
		sectionLabel(label.c_str());
		int col = 0;
		for (int f = 0; f < HudCount; f++) {
			if (SDL_strcmp(hudInfo[f].group, group) != 0) continue;
			if (col % 3) ImGui::SameLine(S(24) + (width - S(40)) / 3 * (col % 3));
			bool on = fields & (1u << f);
			if (ImGui::Checkbox(hudInfo[f].name, &on)) fields = on ? fields | (1u << f) : fields & ~(1u << f);
			col++;
		}
	}
	s.hudFields = fields ? fields : (1u << HudClock); // never "nothing": 0 means the defaults
	ImGui::Dummy(ImVec2(0, S(6)));
	if (quietButton("Voltar ao padrão")) s.hudFields = 0;
	ImGui::TextDisabled("Prévia na barra %s desta tela. Temperatura e consumo do processador dependem do que o Windows expõe neste aparelho.",
	                    s.hudPosition == 1 ? "de baixo" : "do topo");
	drawHud(true);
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

static bool profileEditor(GameProfile &p) {
	bool changed = false;
	int res = p.resolution == 3 ? 1 : p.resolution == 4 ? 2 : 0;
	ImGui::SetNextItemWidth(S(320));
	if (ImGui::Combo("Resolução", &res, "Como nas configurações\0" "720p\0" "1080p\0")) { p.resolution = res == 1 ? 3 : res == 2 ? 4 : 0; changed = true; }
	int fps = p.fps == 30 ? 1 : p.fps == 60 ? 2 : 0;
	ImGui::SetNextItemWidth(S(320));
	if (ImGui::Combo("Quadros por segundo", &fps, "Como nas configurações\0" "30\0" "60\0")) { p.fps = fps == 1 ? 30 : fps == 2 ? 60 : 0; changed = true; }
	bool ownRate = p.bitrateKbps > 0;
	if (ImGui::Checkbox("Taxa de bits própria", &ownRate)) { p.bitrateKbps = ownRate ? app.store.settings.bitrateKbps : 0; changed = true; }
	if (p.bitrateKbps > 0) {
		int mbps = p.bitrateKbps / 1000;
		ImGui::SetNextItemWidth(S(320));
		if (ImGui::SliderInt("Taxa", &mbps, 5, 60, "%d Mbps")) { p.bitrateKbps = mbps * 1000; changed = true; }
	}
	int power = p.powerMode == -2 ? 0 : p.powerMode == -1 ? 1 : p.powerMode == AllyPower::Silent ? 2 : p.powerMode == AllyPower::Performance ? 3 : 4;
	ImGui::BeginDisabled(!app.allyPower);
	ImGui::SetNextItemWidth(S(320));
	if (ImGui::Combo("Modo do Ally", &power, "Como nas configurações\0" "Não mudar\0" "Silencioso\0" "Desempenho\0" "Turbo\0")) {
		static const int modes[5] = {-2, -1, AllyPower::Silent, AllyPower::Performance, AllyPower::Turbo};
		p.powerMode = modes[std::clamp(power, 0, 4)];
		changed = true;
	}
	ImGui::EndDisabled();
	int haptic = std::clamp(p.hapticRumble + 1, 0, 2);
	ImGui::SetNextItemWidth(S(320));
	if (ImGui::Combo("Vibração háptica", &haptic, "Como nas configurações\0" "Desligada\0" "Ligada\0")) { p.hapticRumble = haptic - 1; changed = true; }
	bool ownStrength = p.hapticStrength > 0;
	if (ImGui::Checkbox("Intensidade própria", &ownStrength)) { p.hapticStrength = ownStrength ? app.store.settings.hapticStrength : 0; changed = true; }
	if (p.hapticStrength > 0) {
		ImGui::SetNextItemWidth(S(320));
		if (ImGui::SliderFloat("Intensidade", &p.hapticStrength, 0.25f, 2.0f, "%.2fx")) changed = true;
	}
	int motion = std::clamp(p.motion + 1, 0, 2);
	ImGui::SetNextItemWidth(S(320));
	if (ImGui::Combo("Giroscópio", &motion, "Como nas configurações\0" "Desligado\0" "Ligado\0")) { p.motion = motion - 1; changed = true; }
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
	ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
	ImGui::Begin("profile", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize);
	ImGui::Text("Perfil de %s", name.c_str());
	ImGui::TextDisabled("Vale sempre que este jogo estiver aberto. Imagem e taxa mudam ao reconectar.");
	profileEditor(draft);
	if (bigButton("Salvar", S(380))) {
		if (existing) *existing = draft;
		else app.store.profiles.push_back(draft);
		app.store.save();
		app.profileDialog = false;
		applySessionProfile(true);
	}
	ImGui::SetItemDefaultFocus();
	if (existing && bigButton("Apagar o perfil", S(380))) {
		for (size_t i = 0; i < app.store.profiles.size(); i++)
			if (&app.store.profiles[i] == existing) { app.store.profiles.erase(app.store.profiles.begin() + i); break; }
		app.store.save();
		app.profileDialog = false;
		applySessionProfile(false);
		showToast("Perfil apagado: " + name + " volta às configurações gerais.");
	}
	if (bigButton("Voltar", S(380))) app.profileDialog = false;
	ImGui::End();
}

static void streamOverlay() {
	Stream &st = *app.stream;
	// The console asks for the PIN before the session counts as connected.
	pinDialog(st);
	keyboardDialog(st);
	if (st.phase() == Stream::Connecting && !app.pinDialog) {
		ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
		ImGui::Begin("connecting", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize);
		ImGui::Text(st.viaInternet() ? "Conectando pela internet (PSN)…" : "Conectando…");
		if (st.viaInternet()) ImGui::TextDisabled("Abrir o caminho pela PSN leva alguns segundos.");
		if (bigButton("Desistir")) {
			SDL_Log("Conexão cancelada em \"Desistir\"");
			app.resume.internetUntil = 0; // giving up also stops the retries after sleep
			app.leaveDialog = false, endStream(false);
		}
		ImGui::End();
		return;
	}
	if (app.controllerOnly) {
		ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
		ImGui::Begin("controllerOnly", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
		                                       ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoFocusOnAppearing);
		ImGui::Text("Só controle: o Ally é o controle do console.");
		ImGui::TextDisabled("View + Menu abre o menu para sair.");
		ImGui::End();
	}
	if (app.store.settings.showStats) drawHud(false);
	profileDialog();
	if (app.leaveDialog) {
		ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
		ImGui::Begin("leave", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize);
		ImGui::Text("LANPlay");
		ImGui::TextDisabled("O jogo continua aberto no console se você só sair.");
		if (bigButton("Continuar jogando", S(380))) app.leaveDialog = false;
		ImGui::SetItemDefaultFocus();
		if (bigButton("Botão PS (tela inicial do PS5)", S(380))) { app.leaveDialog = false; app.psUntil = nowSeconds() + 0.12; }
		if (app.offerKbps > 0 && app.sessionIndex >= 0) {
			// Low enough that 1080p would look worse than 720p at the same rate: drop the resolution too.
			bool to720 = app.offerKbps <= 15000 && app.sessionResolution == 4;
			std::string label = std::string("Reconectar ") + (to720 ? "em 720p " : "") + "a " + std::to_string(app.offerKbps / 1000) + " Mbps (menos perda)";
			if (bigButton(label.c_str(), S(380))) {
				int index = app.sessionIndex, kbps = app.offerKbps;
				app.leaveDialog = false;
				app.store.consoles[index].learnedKbps = kbps; // remember it for next time too
				app.store.save();
				reconnectSession(kbps, to720 ? 3 : 0);
				ImGui::End();
				return;
			}
		}
		if (app.profileOffer && app.sessionIndex >= 0 && bigButton("Reconectar com o perfil do jogo", S(380))) {
			app.leaveDialog = false;
			reconnectSession(0, 0);
			ImGui::End();
			return;
		}
		if (!app.sessionTitle.empty() && !app.controllerOnly) {
			std::string label = "Perfil deste jogo (" + (app.sessionGame.empty() ? app.sessionTitle : app.sessionGame) + ")";
			if (label.size() > 60) { // cut on a character boundary (names have accents)
				size_t cut = 57;
				while (cut > 0 && (label[cut] & 0xC0) == 0x80) cut--;
				label = label.substr(0, cut) + "…)";
			}
			if (bigButton(label.c_str(), S(380))) { app.leaveDialog = false; app.profileDialog = true; }
		}
		if (bigButton("Sair", S(380))) { app.leaveDialog = false; endStream(false); ImGui::End(); return; }
		if (bigButton("Sair e pôr o console em repouso", S(380))) { app.leaveDialog = false; endStream(true); ImGui::End(); return; }
		ImGui::End();
	}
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
		SDL_Log("Tela: %dx%d a %d Hz · modo do Ally: %s", dm ? dm->w : 0, dm ? dm->h : 0, app.displayHz,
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
		if (!streaming) SDL_WaitEventTimeout(nullptr, 100); // wakes on input; the event stays queued for the loop below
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
		ImGui_ImplSDL3_NewFrame();
		ImGui::NewFrame();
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
