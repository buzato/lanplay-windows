#pragma once
// H.264 / HEVC from the console → frames the renderer can draw. Decodes on the GPU (D3D11VA)
// when it can, else on the CPU. Runs on its own thread; the newest frame waits for the main
// thread, older ones are dropped (latency never piles up).
//
// Direct mode: decoding happens on the renderer's own D3D11 device, and the main thread copies
// the decoded slice into the video texture on the GPU (copyToTexture), the way SDL's testffmpeg
// does. Without it, each frame goes GPU → memory → GPU again (av_hwframe_transfer_data and an
// upload), which costs milliseconds and battery.
#include <cstdint>
#include <mutex>
#include <string>

struct AVCodecContext;
struct AVFrame;
struct AVPacket;
struct AVBufferRef;

class VideoDecoder {
public:
	~VideoDecoder();
	/// `rendererDevice`: the renderer's ID3D11Device for direct mode (nullptr: copy through memory).
	bool open(bool hevc, void *rendererDevice = nullptr);
	/// One frame as the console sent it (Annex B). False when decoding failed (ask for a keyframe).
	bool decode(const uint8_t *data, size_t size, double arrived);

	/// The main thread takes the newest frame (nullptr when none arrived since the last call);
	/// it must give it back with release(). `arrived` is when its data came off the network.
	AVFrame *take(double &arrived);
	void release(AVFrame *frame);
	bool hasFrame() { std::lock_guard<std::mutex> g(lock); return ready != nullptr; }

	std::string path() const {
		return !hardware ? "software (CPU)" : direct ? "D3D11VA direto (GPU, sem cópia)" : "D3D11VA (GPU, via memória)";
	}
	bool isDirect() const { return direct; }
	/// Direct mode: the renderer holds the decoder's device lock while it draws, so the decoder
	/// thread and SDL never use the shared D3D11 context at the same time (the AMD driver crashed).
	void lockDevice();
	void unlockDevice();
	/// Direct mode, main thread: copies a GPU frame into `texture` (an ID3D11Texture2D of the same
	/// format, at least the frame's size). False when it could not.
	bool copyToTexture(AVFrame *frame, void *texture);
	/// Fallback for a GPU frame the renderer could not take: a copy in memory (NV12 / P010).
	static bool download(AVFrame *gpu, AVFrame *out);
	/// Average decode time since the last call, in ms; frames dropped for being superseded.
	void takeStats(double &decodeMs, int &dropped);

private:
	AVCodecContext *ctx = nullptr;
	AVBufferRef *device = nullptr;
	AVPacket *packet = nullptr;
	AVFrame *decoded = nullptr;
	bool hardware = false, direct = false;

	std::mutex lock;
	AVFrame *ready = nullptr;     // newest frame waiting for the main thread
	double readyArrived = 0;
	AVFrame *spare = nullptr;     // recycled frame
	double decodeTotal = 0;
	int decodeCount = 0;
	int droppedCount = 0;
};
