#include "dualsense.hpp"

#include <vector>

bool DualSenseHaptics::open() {
	close();
	int count = 0;
	SDL_AudioDeviceID *ids = SDL_GetAudioPlaybackDevices(&count);
	SDL_AudioDeviceID found = 0;
	for (int i = 0; ids && i < count && !found; i++) {
		const char *name = SDL_GetAudioDeviceName(ids[i]);
		if (!name || !(SDL_strcasestr(name, "DualSense") || SDL_strcasestr(name, "Wireless Controller"))) continue;
		SDL_AudioSpec spec{};
		int frames = 0;
		// Only the 4-channel output: as stereo, the haptics would play on the controller's speaker.
		if (SDL_GetAudioDeviceFormat(ids[i], &spec, &frames) && spec.channels >= 4) found = ids[i];
		else SDL_Log("DualSense: saída \"%s\" com %d canais, sem háptico por áudio", name, spec.channels);
	}
	SDL_free(ids);
	if (!found) return false;
	SDL_AudioSpec want{SDL_AUDIO_S16, 4, 48000};
	SDL_AudioStream *s = SDL_OpenAudioDeviceStream(found, &want, nullptr, nullptr);
	if (!s) { SDL_Log("DualSense: não abriu a saída háptica: %s", SDL_GetError()); return false; }
	SDL_ResumeAudioStreamDevice(s);
	{
		std::lock_guard<std::mutex> g(lock);
		stream = s;
		lastLeft = lastRight = 0;
	}
	opened = true;
	SDL_Log("DualSense: vibração háptica pelo cabo USB (%s)", SDL_GetAudioDeviceName(found));
	return true;
}

void DualSenseHaptics::close() {
	SDL_AudioStream *s;
	{
		std::lock_guard<std::mutex> g(lock);
		s = stream;
		stream = nullptr;
		opened = false;
	}
	if (s) SDL_DestroyAudioStream(s);
}

void DualSenseHaptics::push(const int16_t *pcm, size_t frames) {
	std::lock_guard<std::mutex> g(lock);
	if (!stream || !pcm || !frames) return;
	// 3 kHz → 48 kHz: 16 output frames per input frame, interpolated; actuators on channels 3 and 4.
	std::vector<int16_t> out(frames * 16 * 4, 0);
	for (size_t i = 0; i < frames; i++) {
		int l = pcm[2 * i], r = pcm[2 * i + 1];
		for (int k = 0; k < 16; k++) {
			size_t at = (i * 16 + size_t(k)) * 4;
			out[at + 2] = int16_t(lastLeft + (l - lastLeft) * (k + 1) / 16);
			out[at + 3] = int16_t(lastRight + (r - lastRight) * (k + 1) / 16);
		}
		lastLeft = int16_t(l);
		lastRight = int16_t(r);
	}
	// More than 50 ms queued (a stall): drop it, late haptics feel wrong.
	if (SDL_GetAudioStreamQueued(stream) > 48000 * 4 * 2 / 20) SDL_ClearAudioStream(stream);
	SDL_PutAudioStreamData(stream, out.data(), int(out.size() * sizeof(int16_t)));
}
