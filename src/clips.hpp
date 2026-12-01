#pragma once
// Keeps the last stretch of the stream so "save clip" writes the past 30 s (or 1 or 2 min) to an
// MP4, like ClipRecorder on the Mac and the PS5's Create button. Video is kept as it arrives
// (compressed, not re-encoded); audio is kept as PCM and encoded to AAC only when a clip is saved.
// A clip must start on a keyframe and the PS5 sends very few, so while recording the caller asks
// the console for one every 10 seconds (wantsKeyframe).
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

class ClipRecorder {
public:
	void configure(bool hevc, int seconds);
	void pushVideo(const uint8_t *data, size_t size, double time);
	void pushAudio(const int16_t *pcm, size_t frames, int channels, int rate, double time);
	/// True when the newest keyframe is older than 10 s (rate limited: true at most once per 10 s).
	bool wantsKeyframe(double now);
	/// Writes what is kept to `path` (blocking: call from a worker thread). Empty string on success.
	std::string save(const std::string &path, int width, int height);
	void clear();
	int seconds() const { return clipSeconds; }

	static bool isKeyframe(const uint8_t *data, size_t size, bool hevc);

private:
	// Shared, so saving copies pointers under the lock, not hundreds of MB.
	struct Video { double time; std::shared_ptr<const std::vector<uint8_t>> data; bool keyframe; };
	struct Audio { double time; std::shared_ptr<const std::vector<int16_t>> pcm; };
	void trim(double now);

	std::mutex lock;
	bool hevc = true;
	int clipSeconds = 30;
	size_t maxBytes = 450u << 20;
	std::deque<Video> video;
	size_t videoBytes = 0;
	std::deque<Audio> audio;
	int channels = 2, rate = 48000;
	double lastKeyframe = -1e9, lastAsked = -1e9;
};

/// %USERPROFILE%\Videos\LANPlay and Pictures\LANPlay (created when missing), UTF-8.
std::string videosFolder();
std::string picturesFolder();
/// "2026-11-29 21-53-07", for file names.
std::string fileStamp();
