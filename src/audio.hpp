#pragma once
// Game sound straight to Windows' audio engine (WASAPI, shared mode) instead of SDL's queue:
// - the smallest period the device allows (IAudioClient3, usually 3–10 ms instead of SDL's ~20 ms);
// - a small jitter buffer that grows after a gap and shrinks back when the network is steady
//   (20 ms to start, 60 ms at most), instead of letting up to 60 ms pile up.
// It follows the default output (headphones plugged in, Bluetooth) by itself. When the device's
// format does not fit (another sample rate, more than stereo from the console), `failed()` turns
// true and the caller goes back to SDL.
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>

class LowLatencyAudio {
public:
	~LowLatencyAudio() { close(); }
	/// Starts the output for interleaved S16 at `rate` Hz with `channels`. Waits up to 2 s for the
	/// device; false (and nothing running) when it cannot be used.
	bool open(int channels, int rate);
	void close();
	void push(const int16_t *pcm, size_t frames);
	bool running() const { return started && !broken; }
	bool failed() const { return broken; }
	/// Sound queued here plus the device's own buffer, in ms (for the log).
	double latencyMs();

private:
	void run();
	bool setup(std::string &why);   // render thread: device, client, format
	void teardown();
	void render();

	std::thread worker;
	std::atomic<bool> quit{false}, started{false}, broken{false};
	std::mutex lock;                // guards the ring and the counters below
	std::condition_variable ready;
	int setupState = 0;             // 0 waiting, 1 ok, 2 failed (first setup)
	std::deque<int16_t> ring;       // interleaved source samples
	int channels = 2, rate = 48000;
	double targetMs = 20;           // jitter buffer the output waits for
	bool filling = true;            // after a gap: wait until the target is buffered again
	double steadySince = 0;
	int underruns = 0, dropped = 0;
	double deviceMs = 0;

	// Render thread only.
	void *enumerator = nullptr, *device = nullptr, *client = nullptr, *renderClient = nullptr;
	void *event = nullptr;
	std::wstring deviceID;
	int outChannels = 2;
	bool outFloat = true;
	unsigned bufferFrames = 0, deviceFrames = 0;
};
