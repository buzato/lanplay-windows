#include "store.hpp"

#include <SDL3/SDL.h>
#include <json-c/json.h>

#include <algorithm>
#include <cstdio>

static const char *kAlphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string base64Encode(const uint8_t *data, size_t size) {
	std::string out;
	for (size_t i = 0; i < size; i += 3) {
		uint32_t v = uint32_t(data[i]) << 16;
		if (i + 1 < size) v |= uint32_t(data[i + 1]) << 8;
		if (i + 2 < size) v |= data[i + 2];
		out += kAlphabet[(v >> 18) & 63];
		out += kAlphabet[(v >> 12) & 63];
		out += i + 1 < size ? kAlphabet[(v >> 6) & 63] : '=';
		out += i + 2 < size ? kAlphabet[v & 63] : '=';
	}
	return out;
}

bool base64Decode(const std::string &text, std::vector<uint8_t> &out) {
	out.clear();
	uint32_t v = 0;
	int bits = 0;
	for (char c : text) {
		if (c == '=' || c == ' ' || c == '\n' || c == '\r') continue;
		const char *p = SDL_strchr(kAlphabet, c);
		if (!p || !c) return false;
		v = (v << 6) | uint32_t(p - kAlphabet);
		bits += 6;
		if (bits >= 8) {
			bits -= 8;
			out.push_back(uint8_t(v >> bits));
		}
	}
	return true;
}

std::string toHex(const uint8_t *data, size_t size) {
	std::string out;
	char b[3];
	for (size_t i = 0; i < size; i++) {
		SDL_snprintf(b, sizeof(b), "%02x", data[i]);
		out += b;
	}
	return out;
}

std::string Store::path() {
	char *dir = SDL_GetPrefPath("Buzato", "LANPlay");
	std::string p = dir ? std::string(dir) + "state.json" : "state.json";
	SDL_free(dir);
	return p;
}

static std::string str(json_object *o, const char *key, const std::string &fallback = "") {
	json_object *v;
	if (!json_object_object_get_ex(o, key, &v)) return fallback;
	const char *text = json_object_get_string(v);
	return text ? text : fallback;
}
static int num(json_object *o, const char *key, int fallback) {
	json_object *v;
	return json_object_object_get_ex(o, key, &v) ? json_object_get_int(v) : fallback;
}
static bool flag(json_object *o, const char *key, bool fallback) {
	json_object *v;
	return json_object_object_get_ex(o, key, &v) ? json_object_get_boolean(v) : fallback;
}

void Store::load() {
	json_object *root = json_object_from_file(path().c_str());
	if (!root) return;
	accountIDBase64 = str(root, "accountIDBase64");
	{
		json_object *v;
		if (json_object_object_get_ex(root, "sessionsPlayed", &v)) sessionsPlayed = std::max(0, json_object_get_int(v));
		supportAsked = flag(root, "supportAsked", false);
	}
	json_object *list;
	if (json_object_object_get_ex(root, "consoles", &list)) {
		for (size_t i = 0; i < json_object_array_length(list); i++) {
			json_object *c = json_object_array_get_idx(list, i);
			Console console;
			console.nickname = str(c, "nickname");
			console.host = str(c, "host");
			console.ps5 = flag(c, "ps5", true);
			std::vector<uint8_t> key;
			base64Decode(str(c, "registKey"), key);
			console.registKey.assign(key.begin(), key.end());
			base64Decode(str(c, "rpKey"), console.rpKey);
			console.macHex = str(c, "mac");
			console.lastTitleID = str(c, "lastTitleID");
			console.lastGame = str(c, "lastGame");
			json_object *v;
			if (json_object_object_get_ex(c, "lastSince", &v)) console.lastSince = json_object_get_double(v);
			if (json_object_object_get_ex(c, "lastSeen", &v)) console.lastSeen = json_object_get_double(v);
			if (json_object_object_get_ex(c, "learnedKbps", &v)) console.learnedKbps = json_object_get_int(v);
			// The keys must be whole (wake-up and connecting read 16 bytes); a damaged entry is skipped.
			if (!console.host.empty() && console.registKey.size() >= 16 && console.rpKey.size() >= 16)
				consoles.push_back(console);
		}
	}
	json_object *s;
	if (json_object_object_get_ex(root, "settings", &s)) {
		settings.resolution = num(s, "resolution", settings.resolution);
		settings.fps = num(s, "fps", settings.fps);
		settings.bitrateKbps = num(s, "bitrateKbps", settings.bitrateKbps);
		settings.hevc = flag(s, "hevc", settings.hevc);
		settings.vsync = flag(s, "vsync", settings.vsync);
		settings.showStats = flag(s, "showStats", settings.showStats);
		settings.fullscreen = flag(s, "fullscreen", settings.fullscreen);
		settings.clipSeconds = num(s, "clipSeconds", settings.clipSeconds);
		settings.batterySaver = flag(s, "batterySaver", settings.batterySaver);
		settings.motion = flag(s, "motion", settings.motion);
		settings.notifications = flag(s, "notifications", settings.notifications);
		settings.keepInTray = flag(s, "keepInTray", settings.keepInTray);
		settings.lights = flag(s, "lights", settings.lights);
		settings.crashReports = flag(s, "crashReports", settings.crashReports);
		settings.autoQuality = flag(s, "autoQuality", settings.autoQuality);
		settings.enhance = flag(s, "enhance", settings.enhance);
		settings.powerMode = num(s, "powerMode", settings.powerMode);
		settings.hapticRumble = flag(s, "hapticRumble", settings.hapticRumble);
		settings.wifiTuning = flag(s, "wifiTuning", settings.wifiTuning);
		json_object *sv;
		if (json_object_object_get_ex(s, "hapticStrength", &sv)) settings.hapticStrength = SDL_clamp(float(json_object_get_double(sv)), 0.25f, 2.0f);
		if (json_object_object_get_ex(s, "sharpness", &sv)) settings.sharpness = float(json_object_get_double(sv));
		json_object *list;
		if (json_object_object_get_ex(s, "bindings", &list) && json_object_is_type(list, json_type_array)) {
			for (size_t i = 0; i < json_object_array_length(list); i++) {
				json_object *b = json_object_array_get_idx(list, i);
				if (!json_object_is_type(b, json_type_object)) continue;
				Binding x;
				x.kind = num(b, "kind", 0);
				x.code = num(b, "code", 0);
				x.action = num(b, "action", 0);
				if (x.action > 0) settings.bindings.push_back(x);
			}
		}
		settings.hudFields = uint32_t(num(s, "hudFields", int(settings.hudFields)));
		settings.hudPosition = num(s, "hudPosition", settings.hudPosition);
		// "directVideo" (on by default) crashed in the AMD driver; "directVideo2" was off by default while the
		// render lock was tested. "directVideo3": on again by default, with the crash guard in main.cpp.
		settings.directVideo = flag(s, "directVideo3", settings.directVideo);
		settings.lowLatencyAudio = flag(s, "lowLatencyAudio", settings.lowLatencyAudio);
		settings.resumeAfterSleep = flag(s, "resumeAfterSleep", settings.resumeAfterSleep);
		settings.dualSenseHaptics = flag(s, "dualSenseHaptics", settings.dualSenseHaptics);
		settings.triggerEffects = flag(s, "triggerEffects", settings.triggerEffects);
		settings.lightColor = uint32_t(num(s, "lightColor", int(settings.lightColor))) & 0xFFFFFF;
	}
	json_object *plist;
	if (json_object_object_get_ex(root, "profiles", &plist) && json_object_is_type(plist, json_type_array)) {
		for (size_t i = 0; i < json_object_array_length(plist); i++) {
			json_object *o = json_object_array_get_idx(plist, i);
			if (!json_object_is_type(o, json_type_object)) continue;
			GameProfile p;
			p.titleID = str(o, "titleID");
			p.name = str(o, "name");
			p.resolution = num(o, "resolution", 0);
			if (p.resolution != 3 && p.resolution != 4) p.resolution = 0;
			p.fps = num(o, "fps", 0);
			if (p.fps != 30 && p.fps != 60) p.fps = 0;
			p.bitrateKbps = SDL_clamp(num(o, "bitrateKbps", 0), 0, 100000);
			p.powerMode = SDL_clamp(num(o, "powerMode", -2), -2, 2);
			p.hapticRumble = SDL_clamp(num(o, "hapticRumble", -1), -1, 1);
			p.motion = SDL_clamp(num(o, "motion", -1), -1, 1);
			json_object *v;
			if (json_object_object_get_ex(o, "hapticStrength", &v)) p.hapticStrength = float(json_object_get_double(v));
			if (p.hapticStrength != 0) p.hapticStrength = SDL_clamp(p.hapticStrength, 0.25f, 2.0f);
			if (!p.titleID.empty() || !p.name.empty()) profiles.push_back(p);
		}
	}
	json_object *flist;
	if (json_object_object_get_ex(root, "favorites", &flist) && json_object_is_type(flist, json_type_array))
		for (size_t i = 0; i < json_object_array_length(flist); i++) {
			const char *id = json_object_get_string(json_object_array_get_idx(flist, i));
			if (id && *id) favorites.push_back(id);
		}
	json_object_put(root);
}

GameProfile *Store::profileFor(const std::string &titleID, const std::string &name) {
	if (!titleID.empty())
		for (auto &p : profiles) if (p.titleID == titleID) return &p;
	if (!name.empty())
		for (auto &p : profiles) if (!p.name.empty() && SDL_strcasecmp(p.name.c_str(), name.c_str()) == 0) return &p;
	return nullptr;
}

void Store::save() const {
	json_object *root = json_object_new_object();
	json_object_object_add(root, "accountIDBase64", json_object_new_string(accountIDBase64.c_str()));
	json_object_object_add(root, "sessionsPlayed", json_object_new_int(sessionsPlayed));
	json_object_object_add(root, "supportAsked", json_object_new_boolean(supportAsked));
	json_object *list = json_object_new_array();
	for (const Console &c : consoles) {
		json_object *o = json_object_new_object();
		json_object_object_add(o, "nickname", json_object_new_string(c.nickname.c_str()));
		json_object_object_add(o, "host", json_object_new_string(c.host.c_str()));
		json_object_object_add(o, "ps5", json_object_new_boolean(c.ps5));
		json_object_object_add(o, "registKey", json_object_new_string(
			base64Encode((const uint8_t *)c.registKey.data(), c.registKey.size()).c_str()));
		json_object_object_add(o, "rpKey", json_object_new_string(base64Encode(c.rpKey.data(), c.rpKey.size()).c_str()));
		json_object_object_add(o, "mac", json_object_new_string(c.macHex.c_str()));
		json_object_object_add(o, "lastTitleID", json_object_new_string(c.lastTitleID.c_str()));
		json_object_object_add(o, "lastGame", json_object_new_string(c.lastGame.c_str()));
		json_object_object_add(o, "lastSince", json_object_new_double(c.lastSince));
		json_object_object_add(o, "lastSeen", json_object_new_double(c.lastSeen));
		json_object_object_add(o, "learnedKbps", json_object_new_int(c.learnedKbps));
		json_object_array_add(list, o);
	}
	json_object_object_add(root, "consoles", list);
	json_object *s = json_object_new_object();
	json_object_object_add(s, "resolution", json_object_new_int(settings.resolution));
	json_object_object_add(s, "fps", json_object_new_int(settings.fps));
	json_object_object_add(s, "bitrateKbps", json_object_new_int(settings.bitrateKbps));
	json_object_object_add(s, "hevc", json_object_new_boolean(settings.hevc));
	json_object_object_add(s, "vsync", json_object_new_boolean(settings.vsync));
	json_object_object_add(s, "showStats", json_object_new_boolean(settings.showStats));
	json_object_object_add(s, "fullscreen", json_object_new_boolean(settings.fullscreen));
	json_object_object_add(s, "clipSeconds", json_object_new_int(settings.clipSeconds));
	json_object_object_add(s, "batterySaver", json_object_new_boolean(settings.batterySaver));
	json_object_object_add(s, "motion", json_object_new_boolean(settings.motion));
	json_object_object_add(s, "notifications", json_object_new_boolean(settings.notifications));
	json_object_object_add(s, "keepInTray", json_object_new_boolean(settings.keepInTray));
	json_object_object_add(s, "lights", json_object_new_boolean(settings.lights));
	json_object_object_add(s, "crashReports", json_object_new_boolean(settings.crashReports));
	json_object_object_add(s, "autoQuality", json_object_new_boolean(settings.autoQuality));
	json_object_object_add(s, "enhance", json_object_new_boolean(settings.enhance));
	json_object_object_add(s, "sharpness", json_object_new_double(settings.sharpness));
	json_object_object_add(s, "powerMode", json_object_new_int(settings.powerMode));
	json_object_object_add(s, "hapticRumble", json_object_new_boolean(settings.hapticRumble));
	json_object_object_add(s, "hapticStrength", json_object_new_double(settings.hapticStrength));
	json_object_object_add(s, "wifiTuning", json_object_new_boolean(settings.wifiTuning));
	json_object *bindingList = json_object_new_array();
	for (auto &x : settings.bindings) {
		json_object *b = json_object_new_object();
		json_object_object_add(b, "kind", json_object_new_int(x.kind));
		json_object_object_add(b, "code", json_object_new_int(x.code));
		json_object_object_add(b, "action", json_object_new_int(x.action));
		json_object_array_add(bindingList, b);
	}
	json_object_object_add(s, "bindings", bindingList);
	json_object_object_add(s, "hudFields", json_object_new_int(int(settings.hudFields)));
	json_object_object_add(s, "hudPosition", json_object_new_int(settings.hudPosition));
	json_object_object_add(s, "directVideo3", json_object_new_boolean(settings.directVideo));
	json_object_object_add(s, "lowLatencyAudio", json_object_new_boolean(settings.lowLatencyAudio));
	json_object_object_add(s, "resumeAfterSleep", json_object_new_boolean(settings.resumeAfterSleep));
	json_object_object_add(s, "dualSenseHaptics", json_object_new_boolean(settings.dualSenseHaptics));
	json_object_object_add(s, "triggerEffects", json_object_new_boolean(settings.triggerEffects));
	json_object_object_add(s, "lightColor", json_object_new_int(int(settings.lightColor)));
	json_object_object_add(root, "settings", s);
	json_object *plist = json_object_new_array();
	for (const GameProfile &p : profiles) {
		json_object *o = json_object_new_object();
		json_object_object_add(o, "titleID", json_object_new_string(p.titleID.c_str()));
		json_object_object_add(o, "name", json_object_new_string(p.name.c_str()));
		json_object_object_add(o, "resolution", json_object_new_int(p.resolution));
		json_object_object_add(o, "fps", json_object_new_int(p.fps));
		json_object_object_add(o, "bitrateKbps", json_object_new_int(p.bitrateKbps));
		json_object_object_add(o, "powerMode", json_object_new_int(p.powerMode));
		json_object_object_add(o, "hapticRumble", json_object_new_int(p.hapticRumble));
		json_object_object_add(o, "hapticStrength", json_object_new_double(p.hapticStrength));
		json_object_object_add(o, "motion", json_object_new_int(p.motion));
		json_object_array_add(plist, o);
	}
	json_object_object_add(root, "profiles", plist);
	json_object *flist = json_object_new_array();
	for (auto &f : favorites) json_object_array_add(flist, json_object_new_string(f.c_str()));
	json_object_object_add(root, "favorites", flist);
	json_object_to_file_ext(path().c_str(), root, JSON_C_TO_STRING_PRETTY);
	json_object_put(root);
}
