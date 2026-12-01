#include "clips.hpp"

#include <SDL3/SDL.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/mathematics.h>
}

#include <windows.h>
#include <shlobj.h>
#include <knownfolders.h>

#include <algorithm>
#include <cstring>
#include <ctime>

// MARK: - Annex B helpers

/// Calls `fn(nal, size)` for each NAL unit (without its start code).
template <typename F> static void eachNal(const uint8_t *d, size_t n, F fn) {
	size_t i = 0, start = SIZE_MAX;
	while (i + 3 <= n) {
		if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) {
			if (start != SIZE_MAX) {
				size_t end = i;
				while (end > start && d[end - 1] == 0) end--; // the 4-byte start code's leading zero
				fn(d + start, end - start);
			}
			i += 3;
			start = i;
		} else {
			i++;
		}
	}
	if (start != SIZE_MAX && start < n) fn(d + start, n - start);
}

static int nalType(const uint8_t *nal, bool hevc) { return hevc ? (nal[0] >> 1) & 0x3f : nal[0] & 0x1f; }

bool ClipRecorder::isKeyframe(const uint8_t *data, size_t size, bool hevc) {
	bool key = false;
	eachNal(data, size, [&](const uint8_t *nal, size_t n) {
		if (!n) return;
		int t = nalType(nal, hevc);
		if (hevc ? (t >= 16 && t <= 21) : t == 5) key = true; // IDR / CRA (HEVC), IDR (H.264)
	});
	return key;
}

/// The parameter sets (SPS/PPS, plus VPS for HEVC) of a keyframe, in Annex B: the MP4's extradata.
static std::vector<uint8_t> parameterSets(const std::vector<uint8_t> &frame, bool hevc) {
	std::vector<uint8_t> out;
	eachNal(frame.data(), frame.size(), [&](const uint8_t *nal, size_t n) {
		if (!n) return;
		int t = nalType(nal, hevc);
		if (hevc ? (t >= 32 && t <= 34) : (t == 7 || t == 8)) {
			static const uint8_t sc[4] = {0, 0, 0, 1};
			out.insert(out.end(), sc, sc + 4);
			out.insert(out.end(), nal, nal + n);
		}
	});
	return out;
}

// MARK: - Buffer

void ClipRecorder::configure(bool h, int s) {
	std::lock_guard<std::mutex> g(lock);
	hevc = h;
	clipSeconds = s == 60 || s == 120 ? s : 30;
	maxBytes = size_t(std::max(450, clipSeconds * 8)) << 20; // 450 MB for 30 s, about 8 MB/s above
	video.clear();
	audio.clear();
	videoBytes = 0;
	lastKeyframe = lastAsked = -1e9;
}

void ClipRecorder::clear() { configure(hevc, clipSeconds); }

void ClipRecorder::pushVideo(const uint8_t *data, size_t size, double time) {
	bool key = isKeyframe(data, size, hevc);
	std::lock_guard<std::mutex> g(lock);
	if (video.empty() && !key) return; // a clip can only start on a keyframe
	video.push_back({time, std::make_shared<const std::vector<uint8_t>>(data, data + size), key});
	videoBytes += size;
	if (key) lastKeyframe = time;
	trim(time);
}

void ClipRecorder::pushAudio(const int16_t *pcm, size_t frames, int ch, int r, double time) {
	std::lock_guard<std::mutex> g(lock);
	if (video.empty()) return;
	channels = ch;
	rate = r;
	audio.push_back({time, std::make_shared<const std::vector<int16_t>>(pcm, pcm + frames * ch)});
	while (!audio.empty() && audio.front().time < video.front().time - 1) audio.pop_front();
}

void ClipRecorder::trim(double now) {
	// Drop whole keyframe groups from the front while the next group still covers the clip length
	// (or while over the memory cap).
	while (true) {
		size_t next = 1;
		while (next < video.size() && !video[next].keyframe) next++;
		if (next >= video.size()) {
			// One keyframe group only (the console ignored the keyframe requests): never grow past
			// twice the cap. Start over; the next keyframe begins a new buffer.
			if (videoBytes > 2 * maxBytes) { video.clear(); audio.clear(); videoBytes = 0; }
			break;
		}
		bool old = video[next].time <= now - clipSeconds;
		if (!old && videoBytes <= maxBytes) break;
		for (size_t i = 0; i < next; i++) videoBytes -= video[i].data->size();
		video.erase(video.begin(), video.begin() + next);
	}
}

bool ClipRecorder::wantsKeyframe(double now) {
	std::lock_guard<std::mutex> g(lock);
	if (now - lastKeyframe < 10 || now - lastAsked < 10) return false;
	lastAsked = now;
	return true;
}

// MARK: - Writing the MP4

std::string ClipRecorder::save(const std::string &path, int width, int height) {
	std::deque<Video> v;
	std::deque<Audio> a;
	bool h265;
	int ch, sr;
	{
		std::lock_guard<std::mutex> g(lock);
		v = video;
		a = audio;
		h265 = hevc;
		ch = channels;
		sr = rate;
	}
	while (!v.empty() && !v.front().keyframe) v.pop_front();
	if (v.size() < 2) return "Ainda não há vídeo guardado para um clipe.";
	double t0 = v.front().time;
	std::vector<uint8_t> extradata = parameterSets(*v.front().data, h265);
	if (extradata.empty()) return "O primeiro quadro do clipe não tem os parâmetros do vídeo.";

	AVFormatContext *oc = nullptr;
	if (avformat_alloc_output_context2(&oc, nullptr, "mp4", path.c_str()) < 0 || !oc) return "Não foi possível criar o MP4.";
	std::string error;
	AVCodecContext *enc = nullptr;
	AVFrame *frame = nullptr;
	AVPacket *pkt = av_packet_alloc();
	bool headerWritten = false;

	AVStream *vs = avformat_new_stream(oc, nullptr);
	vs->time_base = AVRational{1, 90000};
	vs->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
	vs->codecpar->codec_id = h265 ? AV_CODEC_ID_HEVC : AV_CODEC_ID_H264;
	if (h265) vs->codecpar->codec_tag = MKTAG('h', 'v', 'c', '1');
	vs->codecpar->width = width > 0 ? width : 1920;
	vs->codecpar->height = height > 0 ? height : 1080;
	vs->codecpar->extradata = (uint8_t *)av_mallocz(extradata.size() + AV_INPUT_BUFFER_PADDING_SIZE);
	std::memcpy(vs->codecpar->extradata, extradata.data(), extradata.size());
	vs->codecpar->extradata_size = int(extradata.size());

	AVStream *as = nullptr;
	const AVCodec *aac = avcodec_find_encoder(AV_CODEC_ID_AAC);
	if (!a.empty() && aac && (enc = avcodec_alloc_context3(aac))) {
		enc->sample_fmt = AV_SAMPLE_FMT_FLTP;
		enc->sample_rate = sr;
		av_channel_layout_default(&enc->ch_layout, ch);
		enc->bit_rate = 160000;
		enc->time_base = AVRational{1, sr};
		if (oc->oformat->flags & AVFMT_GLOBALHEADER) enc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
		if (avcodec_open2(enc, aac, nullptr) == 0) {
			as = avformat_new_stream(oc, nullptr);
			as->time_base = enc->time_base;
			avcodec_parameters_from_context(as->codecpar, enc);
		} else {
			avcodec_free_context(&enc);
		}
	}

	// Writes the encoded audio packets the encoder has ready.
	auto drainAudio = [&]() {
		while (avcodec_receive_packet(enc, pkt) == 0) {
			av_packet_rescale_ts(pkt, enc->time_base, as->time_base);
			pkt->stream_index = as->index;
			av_interleaved_write_frame(oc, pkt);
		}
	};

	if (avio_open(&oc->pb, path.c_str(), AVIO_FLAG_WRITE) < 0) { error = "Não foi possível gravar o arquivo do clipe."; goto done; }
	if (avformat_write_header(oc, nullptr) < 0) { error = "O MP4 recusou o vídeo."; goto done; }
	headerWritten = true;

	{
		// Video and audio are written in time order so the muxer interleaves without buffering it all.
		size_t vi = 0, ai = 0, aiPos = 0;
		int64_t audioPts = -1;
		int frameSize = enc ? (enc->frame_size > 0 ? enc->frame_size : 1024) : 0;
		if (enc) {
			frame = av_frame_alloc();
			frame->format = enc->sample_fmt;
			frame->sample_rate = sr;
			av_channel_layout_copy(&frame->ch_layout, &enc->ch_layout);
			frame->nb_samples = frameSize;
			av_frame_get_buffer(frame, 0);
		}
		while (ai < a.size() && a[ai].time < t0) ai++;
		int filled = 0;
		while (vi < v.size() || (as && ai < a.size())) {
			bool takeVideo = vi < v.size() && (!as || ai >= a.size() || v[vi].time <= a[ai].time);
			if (takeVideo) {
				Video &f = v[vi++];
				av_packet_unref(pkt);
				if (av_new_packet(pkt, int(f.data->size())) < 0) break;
				std::memcpy(pkt->data, f.data->data(), f.data->size());
				pkt->pts = pkt->dts = int64_t((f.time - t0) * 90000);
				if (f.keyframe) pkt->flags |= AV_PKT_FLAG_KEY;
				pkt->stream_index = vs->index;
				av_interleaved_write_frame(oc, pkt);
				continue;
			}
			// Audio: PCM (interleaved s16) → planar float frames of the encoder's size.
			Audio &chunk = a[ai];
			if (audioPts < 0) audioPts = int64_t((chunk.time - t0) * sr);
			const std::vector<int16_t> &pcm = *chunk.pcm;
			size_t frames = pcm.size() / size_t(ch);
			while (aiPos < frames) {
				av_frame_make_writable(frame);
				for (int c = 0; c < ch; c++) ((float *)frame->data[c])[filled] = pcm[aiPos * ch + c] / 32768.0f;
				filled++;
				aiPos++;
				if (filled == frameSize) {
					frame->pts = audioPts;
					audioPts += frameSize;
					filled = 0;
					avcodec_send_frame(enc, frame);
					drainAudio();
				}
			}
			ai++;
			aiPos = 0;
		}
		if (enc) { avcodec_send_frame(enc, nullptr); drainAudio(); }
	}
	if (av_write_trailer(oc) < 0) error = "Não foi possível terminar o MP4.";

done:
	if (!headerWritten && error.empty()) error = "Não foi possível gravar o clipe.";
	if (frame) av_frame_free(&frame);
	if (enc) avcodec_free_context(&enc);
	av_packet_free(&pkt);
	if (oc->pb) avio_closep(&oc->pb);
	avformat_free_context(oc);
	if (!error.empty()) {
		wchar_t wide[MAX_PATH * 2];
		if (MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wide, MAX_PATH * 2)) DeleteFileW(wide);
	}
	return error;
}

// MARK: - Folders

static std::string knownFolder(REFKNOWNFOLDERID id) {
	PWSTR wide = nullptr;
	std::string out;
	if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_CREATE, nullptr, &wide))) {
		std::wstring w = std::wstring(wide) + L"\\LANPlay";
		CreateDirectoryW(w.c_str(), nullptr);
		int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
		out.resize(n > 0 ? n - 1 : 0);
		if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, out.data(), n, nullptr, nullptr);
	}
	if (wide) CoTaskMemFree(wide);
	return out;
}

std::string videosFolder() { return knownFolder(FOLDERID_Videos); }
std::string picturesFolder() { return knownFolder(FOLDERID_Pictures); }

std::string fileStamp() {
	time_t t = time(nullptr);
	tm local;
	localtime_s(&local, &t);
	char b[32];
	strftime(b, sizeof(b), "%Y-%m-%d %H-%M-%S", &local);
	return b;
}
