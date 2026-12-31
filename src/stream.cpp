#include "stream.hpp"

#include "remote.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>

double nowSeconds() {
	return double(SDL_GetPerformanceCounter()) / double(SDL_GetPerformanceFrequency());
}

Stream::~Stream() {
	stop(); // joins the starter: nothing uses `cancel` after this
	lp_cancel_free(cancel);
}

void Stream::start(const Console &console, const Settings &settings, const std::vector<uint8_t> &accountID, int disableAV,
                   PsnRemote *internet) {
	internetSession = internet != nullptr;
	if (!video.open(settings.hevc, gpuDevice)) {
		endMessage = "Não foi possível iniciar o decodificador de vídeo.";
		phaseValue = Ended;
		return;
	}
	decoder = std::thread([this] { decodeLoop(); });
	Console c = console;
	Settings s = settings;
	std::vector<uint8_t> account = accountID;
	// lp_session_start can block for seconds: never on the main thread.
	starter = std::thread([this, c, s, account, disableAV, internet] {
		LPConnectConfig cfg;
		std::memset(&cfg, 0, sizeof(cfg));
		cfg.host = c.host.c_str();
		cfg.ps5 = c.ps5;
		std::memcpy(cfg.regist_key, c.registKey.data(), std::min<size_t>(16, c.registKey.size()));
		std::memcpy(cfg.morning, c.rpKey.data(), std::min<size_t>(16, c.rpKey.size()));
		std::memcpy(cfg.psn_account_id, account.data(), std::min<size_t>(8, account.size()));
		cfg.resolution = s.resolution;
		cfg.fps = s.fps;
		cfg.bitrate_kbps = s.bitrateKbps;
		cfg.codec = s.hevc ? LP_CODEC_H265 : LP_CODEC_H264;
		cfg.packet_loss_max = 0.05;
		cfg.disable_av = disableAV;
		cfg.cancel = cancel;
		std::string token;
		if (internet) {
			// Through PSN: an access token and the console's device id on the account.
			std::string failure;
			token = internet->validToken();
			if (token.empty()) failure = "A conta PSN do Remote Play não está conectada (Configurações → Conta PSN).";
			else if (!internet->deviceID(c, token, cfg.psn_duid, failure) && failure.empty()) failure = "Console não encontrado na PSN.";
			if (!failure.empty()) {
				SDL_Log("A conexão pela internet não começou: %s", failure.c_str());
				std::lock_guard<std::mutex> e(eventsLock);
				endMessage = failure;
				phaseValue = Ended;
				starterDone = true;
				return;
			}
			cfg.psn_token = token.c_str();
			cfg.packet_loss_max = 0.1; // the internet loses more than the home network
		}
		LPCallbacks cb;
		std::memset(&cb, 0, sizeof(cb));
		cb.on_video = onVideo;
		cb.on_audio_format = onAudioFormat;
		cb.on_audio = onAudio;
		cb.on_event = onEvent;
		cb.on_haptics = onHaptics;
		cb.on_trigger_effects = onTriggers;
		cb.on_log = onLog;
		char err[256] = {0};
		LPSession *created = lp_session_start(&cfg, cb, this, err, sizeof(err));
		if (created && abandoned) { lp_session_free(created); created = nullptr; } // the user gave up meanwhile
		{
			std::lock_guard<std::mutex> g(sessionLock);
			if (!created) {
				std::lock_guard<std::mutex> e(eventsLock);
				if (!abandoned) endMessage = err[0] ? err : "Não foi possível conectar.";
				SDL_Log("A conexão não começou%s: %s", abandoned ? " (já cancelada)" : "", err[0] ? err : "sem detalhe");
				phaseValue = Ended;
			} else {
				session = created;
			}
		}
		starterDone = true;
	});
}

void Stream::stop(bool rest) {
	if (starter.joinable()) starter.join();
	LPSession *s;
	{
		std::lock_guard<std::mutex> g(sessionLock);
		s = session;
		session = nullptr;
	}
	setMicrophone(false);
	if (s) {
		if (rest) {
			lp_session_goto_bed(s);
			SDL_Delay(700); // give the request a moment to reach the console
		}
		lp_session_free(s);
	}
	if (audio) { SDL_DestroyAudioStream(audio); audio = nullptr; }
	lowAudio.close();
	{
		std::lock_guard<std::mutex> g(queueLock);
		decoderStop = true;
	}
	queueReady.notify_all();
	if (decoder.joinable()) decoder.join();
	phaseValue = Ended;
}

void Stream::decodeLoop() {
	while (true) {
		Packet p;
		{
			std::unique_lock<std::mutex> g(queueLock);
			queueReady.wait(g, [this] { return decoderStop || !queue.empty(); });
			if (decoderStop) return;
			p = std::move(queue.front());
			queue.pop_front();
		}
		// Every frame is decoded (the next ones reference it); only the newest is shown.
		if (!video.decode(p.data.data(), p.data.size(), p.arrived)) requestKeyframe();
	}
}

std::string Stream::message() {
	std::lock_guard<std::mutex> g(eventsLock);
	return endMessage;
}

std::vector<Stream::Event> Stream::takeEvents() {
	std::lock_guard<std::mutex> g(eventsLock);
	std::vector<Event> out;
	out.swap(events);
	return out;
}

void Stream::setController(const LPControllerState &state) {
	std::lock_guard<std::mutex> g(sessionLock);
	if (session) lp_session_set_controller(session, &state);
}

void Stream::setPin(const std::string &pin) {
	std::lock_guard<std::mutex> g(sessionLock);
	if (session) lp_session_set_pin(session, pin.c_str());
}

bool Stream::setMicrophone(bool on) {
	if (on == micOn) return true;
	if (on) {
		// What the bridge's Opus encoder takes: 48 kHz stereo, 16-bit. Opened without the session
		// lock (opening a device can take a moment, and its callback takes that lock).
		SDL_AudioSpec spec{SDL_AUDIO_S16, 2, 48000};
		SDL_AudioStream *m = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_RECORDING, &spec, onMicrophone, this);
		if (!m) { SDL_Log("Microfone: %s", SDL_GetError()); return false; }
		{
			std::lock_guard<std::mutex> g(sessionLock);
			if (!session) { SDL_DestroyAudioStream(m); return false; }
			lp_session_set_microphone(session, true);
		}
		mic = m;
		micOn = true;
		SDL_ResumeAudioStreamDevice(m);
		SDL_Log("Microfone ligado");
		return true;
	}
	SDL_AudioStream *m = mic;
	micOn = false;
	if (m) SDL_DestroyAudioStream(m); // waits for a callback in flight
	mic = nullptr;
	std::lock_guard<std::mutex> g(sessionLock);
	if (session) lp_session_set_microphone(session, false);
	SDL_Log("Microfone desligado");
	return true;
}

void SDLCALL Stream::onMicrophone(void *ctx, SDL_AudioStream *stream, int additional, int) {
	auto *self = static_cast<Stream *>(ctx);
	int16_t buf[480 * 2 * 4];
	while (additional > 0) {
		int got = SDL_GetAudioStreamData(stream, buf, std::min<int>(additional, sizeof(buf)));
		if (got <= 0) break;
		additional -= got;
		if (!self->micOn) continue;
		std::lock_guard<std::mutex> g(self->sessionLock);
		if (self->session) lp_session_push_microphone(self->session, buf, size_t(got) / (2 * sizeof(int16_t)));
	}
}

void Stream::keyboardText(const std::string &utf8) {
	std::lock_guard<std::mutex> g(sessionLock);
	if (session) lp_session_keyboard_set_text(session, utf8.c_str());
}

void Stream::keyboardDone(bool accept) {
	std::lock_guard<std::mutex> g(sessionLock);
	if (!session) return;
	if (accept) lp_session_keyboard_accept(session);
	else lp_session_keyboard_reject(session);
}

void Stream::requestKeyframe() {
	std::lock_guard<std::mutex> g(sessionLock);
	if (session) lp_session_request_idr(session);
}

LPStats Stream::stats() {
	LPStats out;
	std::memset(&out, 0, sizeof(out));
	std::lock_guard<std::mutex> g(sessionLock);
	if (session) lp_session_stats(session, &out);
	return out;
}

int Stream::framesLostLastSecond() { return lost.exchange(0); }

// MARK: libchiaki callbacks (its own threads)

void Stream::onVideo(void *ctx, const uint8_t *buf, size_t size, int32_t lostFrames, bool) {
	auto *self = static_cast<Stream *>(ctx);
	double arrived = nowSeconds();
	if (lostFrames > 0) self->lost += lostFrames;
	// Copy (with FFmpeg's required zero padding) and return at once.
	Packet p;
	p.data.resize(size + 64, 0);
	std::memcpy(p.data.data(), buf, size);
	p.data.resize(size);
	p.arrived = arrived;
	if (self->clips) self->clips->pushVideo(buf, size, arrived);
	{
		std::lock_guard<std::mutex> g(self->queueLock);
		self->queue.push_back(std::move(p));
	}
	self->queueReady.notify_one();
}

void Stream::onAudioFormat(void *ctx, uint32_t channels, uint32_t rate) {
	auto *self = static_cast<Stream *>(ctx);
	self->audioChannels = channels;
	self->audioRate = rate;
	if (self->audio) { SDL_DestroyAudioStream(self->audio); self->audio = nullptr; }
	if (self->lowLatencyAudio && self->lowAudio.open(int(channels), int(rate))) return;
	self->openSdlAudio();
}

void Stream::openSdlAudio() {
	SDL_AudioSpec spec{SDL_AUDIO_S16, int(audioChannels), int(audioRate)};
	audio = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr);
	if (audio) SDL_ResumeAudioStreamDevice(audio);
	SDL_Log("Áudio: SDL (%u canais, %u Hz)%s", audioChannels, audioRate, audio ? "" : " não abriu");
}

void Stream::onAudio(void *ctx, const int16_t *pcm, size_t frames) {
	auto *self = static_cast<Stream *>(ctx);
	if (self->clips) self->clips->pushAudio(pcm, frames, int(self->audioChannels), int(self->audioRate), nowSeconds());
	if (self->lowAudio.running()) { self->lowAudio.push(pcm, frames); return; }
	if (self->lowAudio.failed() && !self->audio && !self->sdlAudioTried) { // the output changed to one WASAPI direct cannot use
		self->sdlAudioTried = true; // once: with no output at all, not on every packet
		self->lowAudio.close();
		self->openSdlAudio();
	}
	if (!self->audio) return;
	int bytes = int(frames * self->audioChannels * sizeof(int16_t));
	// Keep at most ~60 ms queued: sound that lags the picture is worse than a tiny gap.
	int limit = int(self->audioRate * self->audioChannels * sizeof(int16_t) * 60 / 1000);
	if (SDL_GetAudioStreamQueued(self->audio) > limit) SDL_ClearAudioStream(self->audio);
	SDL_PutAudioStreamData(self->audio, pcm, bytes);
}

void Stream::onEvent(void *ctx, int type, int a, int b, const char *text) {
	auto *self = static_cast<Stream *>(ctx);
	std::lock_guard<std::mutex> g(self->eventsLock);
	if (type == LP_EVENT_CONNECTED) self->phaseValue = Streaming;
	if (type == LP_EVENT_QUIT) {
		self->endMessage = (b && text) ? text : "";
		self->phaseValue = Ended;
	}
	self->events.push_back({type, a, b, text ? text : ""});
}

// ~190 times a second, 16 stereo samples each (3 kHz): keep the strongest until the main thread reads it.
void Stream::onHaptics(void *ctx, const int16_t *pcm, size_t frames) {
	auto *self = static_cast<Stream *>(ctx);
	if (!frames) return;
	if (self->dualSense && self->dualSense->isOpen()) self->dualSense->push(pcm, frames);
	uint32_t l = 0, r = 0;
	for (size_t i = 0; i < frames; i++) {
		l += uint32_t(std::abs(int(pcm[2 * i])));
		r += uint32_t(std::abs(int(pcm[2 * i + 1])));
	}
	l /= uint32_t(frames);
	r /= uint32_t(frames);
	auto raise = [](std::atomic<uint32_t> &a, uint32_t v) {
		uint32_t cur = a.load();
		while (v > cur && !a.compare_exchange_weak(cur, v)) {}
	};
	raise(self->hapticLeft, l);
	raise(self->hapticRight, r);
	self->hapticFresh = true;
}

void Stream::onTriggers(void *ctx, uint8_t modeLeft, const uint8_t *left, uint8_t modeRight, const uint8_t *right) {
	auto *self = static_cast<Stream *>(ctx);
	std::lock_guard<std::mutex> g(self->triggerLock);
	self->triggerLeft[0] = modeLeft;
	self->triggerRight[0] = modeRight;
	if (left) std::memcpy(self->triggerLeft + 1, left, 10);
	if (right) std::memcpy(self->triggerRight + 1, right, 10);
	self->triggerFresh = true;
}

bool Stream::takeTriggers(uint8_t left[11], uint8_t right[11]) {
	std::lock_guard<std::mutex> g(triggerLock);
	if (!triggerFresh) return false;
	triggerFresh = false;
	std::memcpy(left, triggerLeft, 11);
	std::memcpy(right, triggerRight, 11);
	return true;
}

bool Stream::takeHaptics(uint32_t &left, uint32_t &right) {
	if (!hapticFresh.exchange(false)) return false;
	left = hapticLeft.exchange(0);
	right = hapticRight.exchange(0);
	return true;
}

void Stream::onLog(void *, int level, const char *msg) {
	SDL_Log("chiaki[%d] %s", level, msg);
}
