#pragma once
// One Remote Play session: starts it off the main thread, decodes video, plays audio, and hands
// events (rumble, PIN request, end) to the main thread.
#include "audio.hpp"
#include "clips.hpp"
#include "dualsense.hpp"
#include "decoder.hpp"
#include "store.hpp"

extern "C" {
#include <lanplay_bridge.h>
}

#include <SDL3/SDL.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

class PsnRemote;

double nowSeconds(); // host clock shared by every latency measurement

class Stream {
public:
	enum Phase { Connecting = 0, Streaming = 1, Ended = 2 };
	struct Event { int type, a, b; std::string text; };

	~Stream();
	/// `disableAV`: 0 everything, 3 controller only (no picture or sound: the game stays on the TV).
	/// With `internet`, the console is reached through PSN instead of the local network.
	void start(const Console &console, const Settings &settings, const std::vector<uint8_t> &accountID, int disableAV = 0,
	           PsnRemote *internet = nullptr);
	/// Leaves (optionally putting the console in rest mode first). Blocks until the session is gone.
	void stop(bool rest = false);

	Phase phase() const { return Phase(phaseValue.load()); }
	std::string message();                    // why it ended or could not start
	std::vector<Event> takeEvents();
	void setController(const LPControllerState &state);
	void setPin(const std::string &pin);
	void requestKeyframe();
	/// The Ally's microphone to the console (party chat, games). Returns false if it could not open.
	bool setMicrophone(bool on);
	bool microphone() const { return micOn; }
	void keyboardText(const std::string &utf8);
	void keyboardDone(bool accept);
	bool viaInternet() const { return internetSession; }
	/// Still inside lp_session_start (a PSN connection can take tens of seconds).
	bool starting() const { return starter.joinable() && !starterDone; }
	/// Gives up on a session that is still starting without waiting: the attempt is interrupted, and the
	/// starter frees what it made when lp_session_start returns. Call stop() once `starting()` is false.
	void abandon() { abandoned = true; phaseValue = Ended; lp_cancel(cancel); }
	/// DualSense haptics (sent by the PS5 as audio) since the last call: the strongest mean |sample|
	/// of the left and right actuators, 0…32767. False when none came in meanwhile.
	bool takeHaptics(uint32_t &left, uint32_t &right);
	/// The newest adaptive trigger effects (mode + 10 parameters each), when new ones came in.
	bool takeTriggers(uint8_t left[11], uint8_t right[11]);
	/// Sound buffered before the speakers, in ms (0 when SDL plays it).
	double audioLatencyMs() { return lowAudio.running() ? lowAudio.latencyMs() : 0; }
	LPStats stats();
	int framesLostLastSecond();

	VideoDecoder video;
	ClipRecorder *clips = nullptr; // set before start: keeps the last seconds for "save clip"
	void *gpuDevice = nullptr;     // set before start: the renderer's ID3D11Device, for direct video
	bool lowLatencyAudio = false;  // set before start: WASAPI directly instead of SDL's queue
	DualSenseHaptics *dualSense = nullptr; // set before start: a DualSense on USB plays the haptics itself

private:
	static void onVideo(void *ctx, const uint8_t *buf, size_t size, int32_t lost, bool recovered);
	static void onAudioFormat(void *ctx, uint32_t channels, uint32_t rate);
	static void onAudio(void *ctx, const int16_t *pcm, size_t frames);
	static void onEvent(void *ctx, int type, int a, int b, const char *text);
	static void onHaptics(void *ctx, const int16_t *pcm, size_t frames);
	static void onTriggers(void *ctx, uint8_t modeLeft, const uint8_t *left, uint8_t modeRight, const uint8_t *right);
	static void onLog(void *ctx, int level, const char *msg);
	static void SDLCALL onMicrophone(void *ctx, SDL_AudioStream *stream, int additional, int total);
	void decodeLoop();
	void openSdlAudio();

	// Video: the network thread only copies each frame here; decoding runs on its own thread so
	// the socket keeps being drained (the bridge asks for this).
	struct Packet { std::vector<uint8_t> data; double arrived; };
	std::thread decoder;
	std::mutex queueLock;
	std::condition_variable queueReady;
	std::deque<Packet> queue;
	bool decoderStop = false;

	std::thread starter;
	LPCancel *cancel = lp_cancel_new();
	std::mutex sessionLock;
	LPSession *session = nullptr;
	std::atomic<int> phaseValue{Connecting};
	std::atomic<bool> needKeyframe{false};
	std::atomic<bool> starterDone{false}, abandoned{false};
	std::atomic<int> lost{0};
	std::atomic<uint32_t> hapticLeft{0}, hapticRight{0};
	std::atomic<bool> hapticFresh{false};

	std::mutex eventsLock;
	std::vector<Event> events;
	std::string endMessage;

	std::mutex triggerLock;
	uint8_t triggerLeft[11] = {}, triggerRight[11] = {};
	bool triggerFresh = false;

	SDL_AudioStream *audio = nullptr;
	LowLatencyAudio lowAudio;
	bool sdlAudioTried = false;
	SDL_AudioStream *mic = nullptr;
	std::atomic<bool> micOn{false};
	bool internetSession = false;
	uint32_t audioChannels = 2, audioRate = 48000;
};
