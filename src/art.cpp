#include "art.hpp"

#include "http.hpp"

#include <json-c/json.h>
#include <mbedtls/md.h>

#include <windows.h>
#include <shlwapi.h>
#include <wincodec.h>

#include <cstdio>
#include <ctime>

static std::string coversDir() {
	char *dir = SDL_GetPrefPath("Buzato", "LANPlay");
	std::string p = std::string(dir ? dir : "") + "covers\\";
	SDL_free(dir);
	CreateDirectoryA(p.c_str(), nullptr);
	return p;
}

static bool readAll(const std::string &path, std::string &out) {
	FILE *f = fopen(path.c_str(), "rb");
	if (!f) return false;
	char buf[65536];
	size_t n;
	out.clear();
	while ((n = fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
	fclose(f);
	return true;
}

static void writeAll(const std::string &path, const std::string &data) {
	FILE *f = fopen(path.c_str(), "wb");
	if (f) { fwrite(data.data(), 1, data.size(), f); fclose(f); }
}

/// JPEG/PNG/WebP… → RGBA, scaled to fit `maxSide`.
static bool decodeImage(const std::string &bytes, int maxSide, int &w, int &h, std::vector<uint8_t> &rgba) {
	IWICImagingFactory *factory = nullptr;
	if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)))) return false;
	bool ok = false;
	IStream *stream = SHCreateMemStream((const BYTE *)bytes.data(), UINT(bytes.size()));
	IWICBitmapDecoder *decoder = nullptr;
	IWICBitmapFrameDecode *frame = nullptr;
	IWICBitmapScaler *scaler = nullptr;
	IWICFormatConverter *converter = nullptr;
	UINT sw, sh;
	if (stream && SUCCEEDED(factory->CreateDecoderFromStream(stream, nullptr, WICDecodeMetadataCacheOnDemand, &decoder))
	    && SUCCEEDED(decoder->GetFrame(0, &frame)) && SUCCEEDED(frame->GetSize(&sw, &sh)) && sw && sh) {
		double scale = std::min(1.0, double(maxSide) / double(std::max(sw, sh)));
		w = std::max(1, int(sw * scale));
		h = std::max(1, int(sh * scale));
		IWICBitmapSource *source = frame;
		if (scale < 1 && SUCCEEDED(factory->CreateBitmapScaler(&scaler))
		    && SUCCEEDED(scaler->Initialize(frame, UINT(w), UINT(h), WICBitmapInterpolationModeFant)))
			source = scaler;
		else { w = int(sw); h = int(sh); }
		if (SUCCEEDED(factory->CreateFormatConverter(&converter))
		    && SUCCEEDED(converter->Initialize(source, GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0,
		                                       WICBitmapPaletteTypeCustom))) {
			rgba.resize(size_t(w) * h * 4);
			ok = SUCCEEDED(converter->CopyPixels(nullptr, UINT(w * 4), UINT(rgba.size()), rgba.data()));
		}
	}
	if (converter) converter->Release();
	if (scaler) scaler->Release();
	if (frame) frame->Release();
	if (decoder) decoder->Release();
	if (stream) stream->Release();
	factory->Release();
	return ok;
}

std::string GameArt::normalized(const std::string &titleID) {
	std::string t;
	// Only [A-Z0-9_]: the ID becomes a file name and part of URLs, and the LAN can say anything.
	for (char c : titleID) {
		char u = char(toupper((unsigned char)c));
		if ((u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9') || u == '_') t += u;
	}
	if (t.empty()) return t;
	return t.find('_') == std::string::npos ? t + "_00" : t;
}

static void collectURLs(json_object *list, const char *key, std::vector<std::string> &out) {
	if (!list || !json_object_is_type(list, json_type_array)) return;
	for (size_t i = 0; i < json_object_array_length(list); i++) {
		json_object *item = json_object_array_get_idx(list, i), *v;
		if (json_object_object_get_ex(item, key, &v) && json_object_get_string(v)) out.push_back(json_object_get_string(v));
	}
}

/// Image addresses worth trying for a title, best first.
static std::vector<std::string> candidates(const std::string &id, const std::string &hint) {
	std::vector<std::string> urls;
	if (!hint.empty()) urls.push_back(hint);
	wchar_t locale[LOCALE_NAME_MAX_LENGTH] = L"en-US";
	GetUserDefaultLocaleName(locale, LOCALE_NAME_MAX_LENGTH);
	char loc[LOCALE_NAME_MAX_LENGTH * 4] = "en-US";
	if (!WideCharToMultiByte(CP_UTF8, 0, locale, -1, loc, sizeof(loc), nullptr, nullptr)) SDL_strlcpy(loc, "en-US", sizeof(loc));
	std::string lang(loc, 2), region = SDL_strlen(loc) >= 5 ? std::string(loc + 3, 2) : "US";
	for (auto rl : {std::make_pair(region, lang), std::make_pair(std::string("US"), std::string("en"))}) {
		HttpResponse r = httpGet("https://store.playstation.com/store/api/chihiro/00_09_000/titlecontainer/" + rl.first + "/"
		                         + rl.second + "/19/" + id);
		if (r.status != 200) continue;
		json_object *root = json_tokener_parse(r.body.c_str()), *images;
		if (root && json_object_object_get_ex(root, "images", &images)) collectURLs(images, "url", urls);
		if (root) json_object_put(root);
		if (urls.size() > (hint.empty() ? 0u : 1u)) break;
	}
	if (id.rfind("CUSA", 0) == 0) { // PS4: Sony's title metadata server, path signed with an HMAC of the ID
		static const char *keyHex = "F5DE66D2680E255B2DF79E74F890EBF349262F618BCAE2A9ACCDEE5156CE8DF2CDF2D48C71173CDC2594465B87405D197CF1AED3B7E9671EEB56CA6753C2E6B0";
		unsigned char key[64], mac[20];
		for (int i = 0; i < 64; i++) sscanf(keyHex + i * 2, "%2hhx", &key[i]);
		mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA1), key, sizeof(key), (const unsigned char *)id.data(),
		                id.size(), mac);
		char hash[41];
		for (int i = 0; i < 20; i++) snprintf(hash + i * 2, 3, "%02X", mac[i]);
		HttpResponse r = httpGet("https://tmdb.np.dl.playstation.net/tmdb2/" + id + "_" + hash + "/" + id + ".json");
		if (r.status == 200) {
			json_object *root = json_tokener_parse(r.body.c_str()), *icons, *icon;
			if (root && json_object_object_get_ex(root, "icons", &icons)) collectURLs(icons, "icon", urls);
			if (root && json_object_object_get_ex(root, "icon", &icon) && json_object_get_string(icon)) urls.push_back(json_object_get_string(icon));
			if (root) json_object_put(root);
		}
	}
	return urls;
}

bool GameArt::load(const std::string &id, Decoded &out) {
	std::string dir = coversDir(), file = dir + id + ".img", miss = dir + id + ".none", bytes;
	auto decode = [&](const std::string &b) {
		if (!decodeImage(b, 420, out.w, out.h, out.rgba)) return false;
		out.palette = ui::paletteFrom(out.rgba.data(), out.w, out.h);
		return true;
	};
	if (readAll(file, bytes) && decode(bytes)) return true;
	std::string hint;
	{ std::lock_guard<std::mutex> g(lock); hint = hints.count(id) ? hints[id] : ""; }
	WIN32_FILE_ATTRIBUTE_DATA attrs;
	if (hint.empty() && GetFileAttributesExA(miss.c_str(), GetFileExInfoStandard, &attrs)) {
		ULARGE_INTEGER t{{attrs.ftLastWriteTime.dwLowDateTime, attrs.ftLastWriteTime.dwHighDateTime}};
		double age = double(time(nullptr)) - (double(t.QuadPart) / 1e7 - 11644473600.0);
		if (age < 24 * 3600) return false; // nobody had it a moment ago
	}
	bool answered = false; // some server replied: a real miss, not "offline"
	for (const std::string &url : candidates(id, hint)) {
		{ std::lock_guard<std::mutex> g(lock); if (stop) return false; }
		HttpResponse r = httpGet(url);
		if (r.status > 0) answered = true;
		if (r.status == 200 && decode(r.body)) {
			writeAll(file, r.body);
			DeleteFileA(miss.c_str());
			return true;
		}
	}
	if (answered) writeAll(miss, "");
	return false;
}

void GameArt::start() {
	worker = std::thread([this] { run(); });
}

void GameArt::shutdown() {
	{ std::lock_guard<std::mutex> g(lock); stop = true; }
	wake.notify_all();
	if (worker.joinable()) worker.join();
	for (auto *list : {&textures, &heroes}) { // while the renderer still exists
		for (auto &t : *list) if (t.second.texture) SDL_DestroyTexture(t.second.texture);
		list->clear();
	}
}

GameArt::~GameArt() {
	shutdown();
}

void GameArt::run() {
	CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	while (true) {
		std::string id;
		{
			std::unique_lock<std::mutex> g(lock);
			wake.wait(g, [this] { return stop || !queue.empty() || !heroQueue.empty(); });
			if (stop) break;
			if (!heroQueue.empty()) { // the one lighting the screen first
				id = heroQueue.front();
				heroQueue.pop_front();
				g.unlock();
				Decoded big;
				std::string bytes;
				bool ok = readAll(coversDir() + id + ".img", bytes) && decodeImage(bytes, 1100, big.w, big.h, big.rgba);
				g.lock();
				if (ok) heroDecoded[id] = std::move(big); // else: the card-sized copy stays
				continue;
			}
			id = queue.front();
			queue.pop_front();
		}
		Decoded d;
		bool ok = load(id, d);
		std::lock_guard<std::mutex> g(lock);
		if (ok) decoded[id] = std::move(d);
		else retryAt[id] = SDL_GetTicks() + 5 * 60 * 1000; // try again in a few minutes (network may be back)
	}
	CoUninitialize();
}

void GameArt::hint(const std::string &titleID, const std::string &url) {
	std::string id = normalized(titleID);
	if (id.empty() || url.empty()) return;
	std::lock_guard<std::mutex> g(lock);
	if (hints[id] == url) return;
	hints[id] = url;
	if (!textures.count(id)) { requested[id] = true; queue.push_back(id); wake.notify_one(); }
}

SDL_Texture *GameArt::upload(SDL_Renderer *renderer, const Decoded &d) {
	SDL_Texture *t = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STATIC, d.w, d.h);
	if (t) SDL_UpdateTexture(t, nullptr, d.rgba.data(), d.w * 4);
	return t;
}

SDL_Texture *GameArt::coverLocked(SDL_Renderer *renderer, const std::string &id) {
	auto ready = decoded.find(id);
	if (ready != decoded.end()) {
		Texture &t = textures[id];
		if (t.texture) SDL_DestroyTexture(t.texture);
		t.texture = upload(renderer, ready->second);
		palettes[id] = ready->second.palette;
		decoded.erase(ready);
	}
	auto t = textures.find(id);
	if (t != textures.end()) {
		t->second.used = tick;
		return t->second.texture;
	}
	auto retry = retryAt.find(id);
	if (retry != retryAt.end() && SDL_GetTicks() > retry->second) { requested[id] = false; retryAt.erase(retry); }
	if (!requested[id]) { requested[id] = true; queue.push_back(id); wake.notify_one(); }
	return nullptr;
}

SDL_Texture *GameArt::cover(SDL_Renderer *renderer, const std::string &titleID) {
	std::string id = normalized(titleID);
	if (id.empty()) return nullptr;
	std::lock_guard<std::mutex> g(lock);
	return coverLocked(renderer, id);
}

SDL_Texture *GameArt::hero(SDL_Renderer *renderer, const std::string &titleID) {
	std::string id = normalized(titleID);
	if (id.empty()) return nullptr;
	std::lock_guard<std::mutex> g(lock);
	auto ready = heroDecoded.find(id);
	if (ready != heroDecoded.end()) {
		Texture &t = heroes[id];
		if (t.texture) SDL_DestroyTexture(t.texture);
		t.texture = upload(renderer, ready->second);
		heroDecoded.erase(ready);
	}
	auto big = heroes.find(id);
	if (big != heroes.end() && big->second.texture) {
		big->second.used = tick;
		return big->second.texture;
	}
	SDL_Texture *small = coverLocked(renderer, id);
	if (small && !heroRequested[id]) { heroRequested[id] = true; heroQueue.push_back(id); wake.notify_one(); }
	return small;
}

bool GameArt::palette(const std::string &titleID, ui::Palette &out) {
	std::string id = normalized(titleID);
	std::lock_guard<std::mutex> g(lock);
	auto p = palettes.find(id);
	if (p == palettes.end()) return false;
	out = p->second;
	return true;
}

void GameArt::frame() {
	std::lock_guard<std::mutex> g(lock);
	tick++;
	// Nothing used in the last frame goes away (its draw list may still be pending): only what is older.
	auto trim = [&](std::map<std::string, Texture> &list, std::map<std::string, bool> &asked, size_t keep) {
		while (list.size() > keep) {
			auto oldest = list.end();
			for (auto t = list.begin(); t != list.end(); ++t)
				if (t->second.used + 120 < tick && (oldest == list.end() || t->second.used < oldest->second.used)) oldest = t;
			if (oldest == list.end()) return;
			if (oldest->second.texture) SDL_DestroyTexture(oldest->second.texture);
			asked[oldest->first] = false; // read again from the disk when it comes back
			list.erase(oldest);
		}
	};
	trim(textures, requested, 90);
	trim(heroes, heroRequested, 4);
	while (decoded.size() > 40) { requested[decoded.begin()->first] = false; decoded.erase(decoded.begin()); }
	while (heroDecoded.size() > 4) { heroRequested[heroDecoded.begin()->first] = false; heroDecoded.erase(heroDecoded.begin()); } // passed by too quickly to be drawn
}
