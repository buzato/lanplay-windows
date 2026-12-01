#include "audio.hpp"

#include <SDL3/SDL.h>

#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>

#include <algorithm>
#include <chrono>
#include <cstring>

namespace {

const GUID kClsidEnumerator = {0xBCDE0395, 0xE52F, 0x467C, {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}};
const GUID kIidEnumerator = {0xA95664D2, 0x9614, 0x4F35, {0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6}};
const GUID kIidClient = {0x1CB9AD4C, 0xDBFA, 0x4C32, {0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2}};
const GUID kIidClient3 = {0x7ED4EE07, 0x8E67, 0x4CD4, {0x8C, 0x1A, 0x2B, 0x7A, 0x59, 0x87, 0xAD, 0x42}};
const GUID kIidRender = {0xF294ACFC, 0x3146, 0x4483, {0xA7, 0xBF, 0xAD, 0xDC, 0xA7, 0xC2, 0x60, 0xE2}};

double seconds() {
	using namespace std::chrono;
	return duration<double>(steady_clock::now().time_since_epoch()).count();
}

template <class T> void release(void *&p) {
	if (p) static_cast<T *>(p)->Release();
	p = nullptr;
}

/// KSDATAFORMAT_SUBTYPE_PCM (1) and _IEEE_FLOAT (3) share every part but Data1.
bool subtype(const GUID &g, unsigned long data1) {
	static const unsigned char tail[8] = {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};
	return g.Data1 == data1 && g.Data2 == 0x0000 && g.Data3 == 0x0010 && std::memcmp(g.Data4, tail, 8) == 0;
}

} // namespace

bool LowLatencyAudio::open(int ch, int hz) {
	close();
	if (ch < 1 || ch > 8 || hz < 8000 || hz > 192000) return false;
	channels = ch;
	rate = hz;
	quit = false;
	broken = false;
	{
		std::lock_guard<std::mutex> g(lock);
		ring.clear();
		setupState = 0;
		targetMs = 20;
		filling = true;
		steadySince = seconds();
		underruns = dropped = 0;
		deviceMs = 0;
	}
	worker = std::thread([this] { run(); });
	std::unique_lock<std::mutex> g(lock);
	ready.wait_for(g, std::chrono::seconds(2), [this] { return setupState != 0; });
	bool ok = setupState == 1;
	g.unlock();
	if (!ok) { close(); return false; }
	started = true;
	return true;
}

void LowLatencyAudio::close() {
	quit = true;
	if (worker.joinable()) worker.join();
	started = false;
	if (underruns || dropped) SDL_Log("Áudio: %d falhas de rede preenchidas, %d acúmulos cortados", underruns, dropped);
	std::lock_guard<std::mutex> g(lock);
	ring.clear();
	underruns = dropped = 0;
}

void LowLatencyAudio::push(const int16_t *pcm, size_t frames) {
	if (!started || broken || !pcm || !frames) return;
	std::lock_guard<std::mutex> g(lock);
	ring.insert(ring.end(), pcm, pcm + frames * size_t(channels));
	// A burst after a stall (Wi-Fi, a busy CPU): never let more than target + 40 ms pile up.
	size_t have = ring.size() / size_t(channels);
	size_t limit = size_t((targetMs + 40) * rate / 1000), target = size_t(targetMs * rate / 1000);
	if (have > limit) {
		ring.erase(ring.begin(), ring.begin() + ptrdiff_t((have - target) * size_t(channels)));
		dropped++;
	}
}

double LowLatencyAudio::latencyMs() {
	std::lock_guard<std::mutex> g(lock);
	return double(ring.size() / size_t(channels)) * 1000.0 / rate + deviceMs;
}

void LowLatencyAudio::run() {
	HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	// MMCSS "Pro Audio": the scheduler serves this thread first, like any audio app's.
	typedef HANDLE(WINAPI * AvSet)(LPCWSTR, LPDWORD);
	typedef BOOL(WINAPI * AvRevert)(HANDLE);
	HMODULE avrt = LoadLibraryW(L"avrt.dll");
	HANDLE mmcss = nullptr;
	if (avrt) {
		auto set = (AvSet)(void *)GetProcAddress(avrt, "AvSetMmThreadCharacteristicsW");
		DWORD task = 0;
		if (set) mmcss = set(L"Pro Audio", &task);
	}
	std::string why;
	bool ok = setup(why);
	{
		std::lock_guard<std::mutex> g(lock);
		setupState = ok ? 1 : 2;
	}
	ready.notify_all();
	if (!ok) {
		SDL_Log("Áudio: WASAPI direto indisponível (%s); usando o SDL", why.c_str());
		teardown();
	}
	double checkAt = seconds() + 1;
	while (ok && !quit) {
		WaitForSingleObject((HANDLE)event, 100);
		if (quit) break;
		bool lost = false;
		render();
		if (!client) lost = true;
		// The default output changed (headphones, Bluetooth, HDMI): move to it.
		if (!lost && seconds() > checkAt) {
			checkAt = seconds() + 1;
			IMMDevice *now = nullptr;
			if (SUCCEEDED(((IMMDeviceEnumerator *)enumerator)->GetDefaultAudioEndpoint(eRender, eConsole, &now)) && now) {
				LPWSTR id = nullptr;
				if (SUCCEEDED(now->GetId(&id)) && id) {
					if (deviceID != id) lost = true;
					CoTaskMemFree(id);
				}
				now->Release();
			}
		}
		if (lost) {
			teardown();
			if (quit) break;
			SDL_Delay(200); // the new device needs a moment
			if (!setup(why)) {
				SDL_Log("Áudio: a nova saída não serve para o WASAPI direto (%s); voltando ao SDL", why.c_str());
				teardown();
				broken = true;
				break;
			}
			std::lock_guard<std::mutex> g(lock);
			filling = true;
		}
	}
	teardown();
	if (mmcss && avrt) {
		auto revert = (AvRevert)(void *)GetProcAddress(avrt, "AvRevertMmThreadCharacteristics");
		if (revert) revert(mmcss);
	}
	if (avrt) FreeLibrary(avrt);
	if (SUCCEEDED(co)) CoUninitialize();
}

bool LowLatencyAudio::setup(std::string &why) {
	char text[160];
	IMMDeviceEnumerator *en = nullptr;
	if (FAILED(CoCreateInstance(kClsidEnumerator, nullptr, CLSCTX_ALL, kIidEnumerator, (void **)&en)) || !en) {
		why = "sem enumerador de áudio";
		return false;
	}
	enumerator = en;
	IMMDevice *dev = nullptr;
	if (FAILED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev)) || !dev) { why = "sem saída de áudio"; return false; }
	device = dev;
	LPWSTR id = nullptr;
	if (SUCCEEDED(dev->GetId(&id)) && id) { deviceID = id; CoTaskMemFree(id); }

	IAudioClient *c = nullptr;
	if (FAILED(dev->Activate(kIidClient, CLSCTX_ALL, nullptr, (void **)&c)) || !c) { why = "sem cliente de áudio"; return false; }
	client = c;
	WAVEFORMATEX *mix = nullptr;
	if (FAILED(c->GetMixFormat(&mix)) || !mix) { why = "formato desconhecido"; return false; }
	bool isFloat = false, isPcm16 = false;
	if (mix->wFormatTag == WAVE_FORMAT_IEEE_FLOAT && mix->wBitsPerSample == 32) isFloat = true;
	else if (mix->wFormatTag == WAVE_FORMAT_PCM && mix->wBitsPerSample == 16) isPcm16 = true;
	else if (mix->wFormatTag == WAVE_FORMAT_EXTENSIBLE && mix->cbSize >= 22) {
		const auto *ext = (const WAVEFORMATEXTENSIBLE *)mix;
		if (subtype(ext->SubFormat, 3) && mix->wBitsPerSample == 32) isFloat = true;
		else if (subtype(ext->SubFormat, 1) && mix->wBitsPerSample == 16) isPcm16 = true;
	}
	bool fits = (isFloat || isPcm16) && int(mix->nSamplesPerSec) == rate && mix->nChannels >= 1
	            && (channels == 2 || channels == int(mix->nChannels)) && mix->nChannels <= 8;
	if (!fits) {
		SDL_snprintf(text, sizeof(text), "saída a %lu Hz, %u canais, %u bits; o console manda %d Hz, %d canais",
		             (unsigned long)mix->nSamplesPerSec, mix->nChannels, mix->wBitsPerSample, rate, channels);
		why = text;
		CoTaskMemFree(mix);
		return false;
	}
	outChannels = mix->nChannels;
	outFloat = isFloat;
	event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
	if (!event) { CoTaskMemFree(mix); why = "sem evento"; return false; }

	// IAudioClient3: the engine's smallest period. It fails when another app already holds the engine
	// at another period; then a fresh client with the normal period (still no SDL queue on top).
	HRESULT hr = E_FAIL;
	UINT32 periodFrames = 0;
	const char *kind = "IAudioClient";
	IAudioClient3 *c3 = nullptr;
	if (SUCCEEDED(dev->Activate(kIidClient3, CLSCTX_ALL, nullptr, (void **)&c3)) && c3) {
		UINT32 def = 0, fundamental = 0, minimum = 0, maximum = 0;
		if (SUCCEEDED(c3->GetSharedModeEnginePeriod(mix, &def, &fundamental, &minimum, &maximum)) && minimum > 0) {
			hr = c3->InitializeSharedAudioStream(AUDCLNT_STREAMFLAGS_EVENTCALLBACK, minimum, mix, nullptr);
			if (SUCCEEDED(hr)) {
				periodFrames = minimum;
				kind = "IAudioClient3";
				release<IAudioClient>(client);
				client = c3; // IAudioClient3 is an IAudioClient
				c3 = nullptr;
			}
		}
		if (c3) c3->Release();
	}
	c = (IAudioClient *)client;
	if (FAILED(hr)) {
		REFERENCE_TIME def = 0, minimum = 0;
		if (SUCCEEDED(c->GetDevicePeriod(&def, &minimum))) periodFrames = UINT32(def * rate / 10000000);
		hr = c->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 0, 0, mix, nullptr);
	}
	CoTaskMemFree(mix);
	if (FAILED(hr)) {
		SDL_snprintf(text, sizeof(text), "Initialize 0x%08lx", (unsigned long)hr);
		why = text;
		return false;
	}
	if (FAILED(c->SetEventHandle((HANDLE)event))) { why = "SetEventHandle"; return false; }
	UINT32 frames = 0;
	if (FAILED(c->GetBufferSize(&frames)) || !frames) { why = "GetBufferSize"; return false; }
	bufferFrames = frames;
	if (!periodFrames || periodFrames > bufferFrames) periodFrames = bufferFrames / 2;
	IAudioRenderClient *rc = nullptr;
	if (FAILED(c->GetService(kIidRender, (void **)&rc)) || !rc) { why = "GetService"; return false; }
	renderClient = rc;
	// Keep two periods in the device: enough not to starve between wake-ups, not the whole buffer.
	deviceFrames = std::max<UINT32>(std::min<UINT32>(periodFrames * 2, bufferFrames), 1);
	if (FAILED(c->Start())) { why = "Start"; return false; }
	{
		std::lock_guard<std::mutex> g(lock);
		deviceMs = double(deviceFrames) * 1000.0 / rate;
	}
	SDL_Log("Áudio: WASAPI direto (%s), período %.1f ms, %u canais %s, buffer de rede inicial %.0f ms", kind,
	        periodFrames * 1000.0 / rate, outChannels, outFloat ? "float" : "16 bits", targetMs);
	return true;
}

void LowLatencyAudio::teardown() {
	if (client) ((IAudioClient *)client)->Stop();
	release<IAudioRenderClient>(renderClient);
	release<IAudioClient>(client);
	release<IMMDevice>(device);
	release<IMMDeviceEnumerator>(enumerator);
	if (event) { CloseHandle((HANDLE)event); event = nullptr; }
	bufferFrames = deviceFrames = 0;
}

void LowLatencyAudio::render() {
	auto *c = (IAudioClient *)client;
	auto *rc = (IAudioRenderClient *)renderClient;
	if (!c || !rc) return;
	UINT32 padding = 0;
	HRESULT hr = c->GetCurrentPadding(&padding);
	if (hr == AUDCLNT_E_DEVICE_INVALIDATED) { teardown(); return; }
	if (FAILED(hr) || padding >= deviceFrames) return;
	UINT32 want = std::min(deviceFrames - padding, bufferFrames - padding);
	if (!want) return;
	BYTE *out = nullptr;
	hr = rc->GetBuffer(want, &out);
	if (hr == AUDCLNT_E_DEVICE_INVALIDATED) { teardown(); return; }
	if (FAILED(hr) || !out) return;
	size_t sampleBytes = outFloat ? 4 : 2;
	std::memset(out, 0, size_t(want) * outChannels * sampleBytes);
	{
		std::lock_guard<std::mutex> g(lock);
		double now = seconds();
		size_t have = ring.size() / size_t(channels), target = size_t(targetMs * rate / 1000);
		if (filling && have >= target) { filling = false; steadySince = now; }
		if (!filling) {
			// Clock drift between the console and this device: when well above the target, play one
			// frame less per wake-up (a fraction of a percent: inaudible) instead of a jump later.
			if (have > target + size_t(rate / 66) && have > want) { ring.erase(ring.begin(), ring.begin() + channels); have--; }
			UINT32 got = UINT32(std::min<size_t>(want, have));
			for (UINT32 f = 0; f < got; f++) {
				int16_t l = ring[size_t(f) * channels], r = channels > 1 ? ring[size_t(f) * channels + 1] : l;
				for (int k = 0; k < outChannels; k++) {
					int16_t v;
					if (channels == outChannels) v = ring[size_t(f) * channels + size_t(k)];
					else if (outChannels == 1) v = int16_t((int(l) + int(r)) / 2);
					else v = k == 0 ? l : k == 1 ? r : 0; // stereo on the front pair, silence on the rest
					size_t at = size_t(f) * outChannels + size_t(k);
					if (outFloat) ((float *)out)[at] = float(v) / 32768.0f;
					else ((int16_t *)out)[at] = v;
				}
			}
			ring.erase(ring.begin(), ring.begin() + ptrdiff_t(size_t(got) * size_t(channels)));
			if (got < want) {
				// The network left a gap: wait for a bigger cushion next time.
				underruns++;
				filling = true;
				targetMs = std::min(60.0, targetMs + 10);
				steadySince = now;
			} else if (now - steadySince > 20 && targetMs > 20) {
				targetMs -= 5; // 20 s without a gap: back towards the smallest cushion
				steadySince = now;
			}
		}
	}
	rc->ReleaseBuffer(want, 0);
}
