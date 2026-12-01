#include "decoder.hpp"

#include <SDL3/SDL.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
}

#include <d3d10.h>
#include <d3d11.h>

/// An FFmpeg D3D11VA device on the renderer's ID3D11Device (shared with SDL). Null when it cannot.
static AVBufferRef *sharedDevice(void *rendererDevice) {
	auto *dev = static_cast<ID3D11Device *>(rendererDevice);
	if (!dev) return nullptr;
	AVBufferRef *ref = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
	if (!ref) return nullptr;
	auto *hw = (AVD3D11VADeviceContext *)((AVHWDeviceContext *)ref->data)->hwctx;
	dev->AddRef();
	hw->device = dev;                       // FFmpeg releases both when the device goes away
	dev->GetImmediateContext(&hw->device_context);
	// The decoder thread and the renderer share the immediate context: let D3D serialize it.
	ID3D10Multithread *mt = nullptr;
	if (SUCCEEDED(dev->QueryInterface(IID_ID3D10Multithread, (void **)&mt)) && mt) {
		mt->SetMultithreadProtected(TRUE);
		mt->Release();
	}
	if (av_hwdevice_ctx_init(ref) < 0) { // e.g. the device has no video decoding
		av_buffer_unref(&ref);
		return nullptr;
	}
	return ref;
}

static enum AVPixelFormat pickHardware(AVCodecContext *, const enum AVPixelFormat *formats) {
	for (const enum AVPixelFormat *f = formats; *f != AV_PIX_FMT_NONE; f++)
		if (*f == AV_PIX_FMT_D3D11) return *f;
	return formats[0]; // no D3D11 path for this stream: let FFmpeg decode on the CPU
}

VideoDecoder::~VideoDecoder() {
	av_frame_free(&ready);
	av_frame_free(&spare);
	av_frame_free(&decoded);
	av_packet_free(&packet);
	avcodec_free_context(&ctx);
	av_buffer_unref(&device);
}

bool VideoDecoder::open(bool hevc, void *rendererDevice) {
	const AVCodec *codec = avcodec_find_decoder(hevc ? AV_CODEC_ID_HEVC : AV_CODEC_ID_H264);
	if (!codec) return false;
	ctx = avcodec_alloc_context3(codec);
	// Low latency: every frame out as soon as it is complete, no reordering buffer.
	ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
	ctx->flags2 |= AV_CODEC_FLAG2_FAST;
	device = sharedDevice(rendererDevice);
	direct = device != nullptr;
	if (rendererDevice && !direct) SDL_Log("Vídeo: o dispositivo do renderizador não decodifica; usando a cópia pela memória");
	if (direct) ctx->extra_hw_frames = 4; // frames held by the main thread (shown, waiting) beyond the decoder's own
	if (device || av_hwdevice_ctx_create(&device, AV_HWDEVICE_TYPE_D3D11VA, nullptr, nullptr, 0) == 0) {
		ctx->hw_device_ctx = av_buffer_ref(device);
		ctx->get_format = pickHardware;
		hardware = true;
	} else {
		ctx->thread_type = FF_THREAD_SLICE; // CPU: slices in parallel, still no added delay
		ctx->thread_count = 0;
	}
	if (avcodec_open2(ctx, codec, nullptr) < 0) return false;
	packet = av_packet_alloc();
	decoded = av_frame_alloc();
	return true;
}

bool VideoDecoder::decode(const uint8_t *data, size_t size, double arrived) {
	if (!ctx) return false;
	Uint64 start = SDL_GetPerformanceCounter();
	packet->data = const_cast<uint8_t *>(data);
	packet->size = int(size);
	if (avcodec_send_packet(ctx, packet) < 0) return false;
	bool ok = true;
	while (true) {
		int r = avcodec_receive_frame(ctx, decoded);
		if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) break;
		if (r < 0) { ok = false; break; }

		// GPU frames are copied to memory as NV12 (P010 for 10-bit) for the renderer.
		lock.lock();
		AVFrame *out = spare ? spare : av_frame_alloc();
		spare = nullptr;
		lock.unlock();
		av_frame_unref(out);
		if (decoded->format == AV_PIX_FMT_D3D11 && direct) {
			av_frame_ref(out, decoded); // stays on the GPU: the main thread copies it into the texture
		} else if (decoded->format == AV_PIX_FMT_D3D11) {
			if (av_hwframe_transfer_data(out, decoded, 0) < 0) {
				ok = false;
				av_frame_unref(decoded);
				lock.lock();
				if (!spare) spare = out; else av_frame_free(&out);
				lock.unlock();
				break;
			}
			out->color_range = decoded->color_range;
			out->colorspace = decoded->colorspace;
		} else {
			av_frame_ref(out, decoded);
			hardware = false;
		}
		av_frame_unref(decoded);

		lock.lock();
		if (ready) { droppedCount++; av_frame_free(&spare); spare = ready; } // the old one was never shown
		ready = out;
		readyArrived = arrived;
		decodeTotal += double(SDL_GetPerformanceCounter() - start) * 1000.0 / double(SDL_GetPerformanceFrequency());
		decodeCount++;
		lock.unlock();
	}
	return ok;
}

AVFrame *VideoDecoder::take(double &arrived) {
	std::lock_guard<std::mutex> g(lock);
	AVFrame *f = ready;
	ready = nullptr;
	arrived = readyArrived;
	return f;
}

void VideoDecoder::release(AVFrame *frame) {
	av_frame_unref(frame); // a GPU frame goes back to the decoder's pool now, not when recycled
	std::lock_guard<std::mutex> g(lock);
	if (spare) av_frame_free(&frame);
	else spare = frame;
}

void VideoDecoder::takeStats(double &decodeMs, int &dropped) {
	std::lock_guard<std::mutex> g(lock);
	decodeMs = decodeCount ? decodeTotal / decodeCount : 0;
	dropped = droppedCount;
	decodeTotal = 0;
	decodeCount = 0;
	droppedCount = 0;
}

bool VideoDecoder::copyToTexture(AVFrame *frame, void *texture) {
	if (!direct || !device || !texture || frame->format != AV_PIX_FMT_D3D11 || !frame->data[0]) return false;
	auto *hw = (AVD3D11VADeviceContext *)((AVHWDeviceContext *)device->data)->hwctx;
	auto *src = reinterpret_cast<ID3D11Texture2D *>(frame->data[0]);
	UINT slice = UINT(reinterpret_cast<uintptr_t>(frame->data[1]));
	D3D11_BOX box{0, 0, 0, UINT(frame->width) & ~1u, UINT(frame->height) & ~1u, 1}; // NV12/P010: even sizes
	hw->lock(hw->lock_ctx);
	hw->device_context->CopySubresourceRegion(static_cast<ID3D11Texture2D *>(texture), 0, 0, 0, 0, src, slice, &box);
	hw->unlock(hw->lock_ctx);
	return true;
}

bool VideoDecoder::download(AVFrame *gpu, AVFrame *out) {
	if (av_hwframe_transfer_data(out, gpu, 0) < 0) return false;
	out->color_range = gpu->color_range;
	out->colorspace = gpu->colorspace;
	return true;
}

void VideoDecoder::lockDevice() {
	if (!direct || !device) return;
	auto *hw = (AVD3D11VADeviceContext *)((AVHWDeviceContext *)device->data)->hwctx;
	hw->lock(hw->lock_ctx);
}

void VideoDecoder::unlockDevice() {
	if (!direct || !device) return;
	auto *hw = (AVD3D11VADeviceContext *)((AVHWDeviceContext *)device->data)->hwctx;
	hw->unlock(hw->lock_ctx);
}
