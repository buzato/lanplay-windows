#include "psn.hpp"

#include "http.hpp"
#include "store.hpp"

#include <SDL3/SDL.h>
#include <json-c/json.h>

#include <windows.h>
#include <wincrypt.h>

#include <cstdio>
#include <ctime>
#include <map>
#include <vector>

static const char *kClientID = "09515159-7237-4370-9b40-3806e67c0891";
static const char *kBasicAuth = "Authorization: Basic MDk1MTUxNTktNzIzNy00MzcwLTliNDAtMzgwNmU2N2MwODkxOnVjUGprYTV0bnRCMktxc1A=";
static const char *kRedirect = "com.scee.psxandroid.scecompcall://redirect";
static const char *kScope = "psn:mobile.v2.core psn:clientapp";
static const char *kTokenURL = "https://ca.account.sony.com/api/authz/v3/oauth/token";

static std::string dataPath() {
	char *dir = SDL_GetPrefPath("Buzato", "LANPlay");
	std::string p = std::string(dir ? dir : "") + "psn.dat";
	SDL_free(dir);
	return p;
}

static double nowUnix() { return double(time(nullptr)); }

static std::string jsonString(json_object *o, const char *key) {
	json_object *v;
	if (!o || !json_object_object_get_ex(o, key, &v)) return "";
	const char *s = json_object_get_string(v);
	return s ? s : "";
}

Psn::~Psn() { shutdown(); }

void Psn::shutdown() {
	stop = true;
	if (poller.joinable()) poller.join();
}

// MARK: - Tokens (DPAPI-encrypted file)

void Psn::load() {
	FILE *f = fopen(dataPath().c_str(), "rb");
	if (!f) return;
	std::vector<BYTE> blob;
	BYTE buf[4096];
	size_t n;
	while ((n = fread(buf, 1, sizeof(buf), f)) > 0) blob.insert(blob.end(), buf, buf + n);
	fclose(f);
	DATA_BLOB in{DWORD(blob.size()), blob.data()}, out{};
	if (!CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, 0, &out)) return;
	std::string text((const char *)out.pbData, out.cbData);
	LocalFree(out.pbData);
	json_object *root = json_tokener_parse(text.c_str());
	if (!root) return;
	std::lock_guard<std::mutex> g(lock);
	access = jsonString(root, "access");
	refresh = jsonString(root, "refresh");
	json_object *v;
	expires = json_object_object_get_ex(root, "expires", &v) ? json_object_get_double(v) : 0;
	json_object_put(root);
}

void Psn::save() { // caller holds `lock`
	if (refresh.empty()) { DeleteFileA(dataPath().c_str()); return; }
	json_object *root = json_object_new_object();
	json_object_object_add(root, "access", json_object_new_string(access.c_str()));
	json_object_object_add(root, "refresh", json_object_new_string(refresh.c_str()));
	json_object_object_add(root, "expires", json_object_new_double(expires));
	std::string text = json_object_to_json_string(root);
	json_object_put(root);
	DATA_BLOB in{DWORD(text.size()), (BYTE *)text.data()}, out{};
	if (!CryptProtectData(&in, L"LANPlay PSN", nullptr, nullptr, nullptr, 0, &out)) return;
	// Written beside and then swapped in: closing (or losing power) halfway must not lose the login.
	std::string path = dataPath(), fresh = path + ".new";
	FILE *f = fopen(fresh.c_str(), "wb");
	bool written = f && fwrite(out.pbData, 1, out.cbData, f) == out.cbData;
	if (f && fclose(f) != 0) written = false;
	if (written) MoveFileExA(fresh.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
	LocalFree(out.pbData);
}

bool Psn::connected() {
	std::lock_guard<std::mutex> g(lock);
	return !refresh.empty() && !expired;
}

/// Accepts the bare value or the whole line the npsso page shows ({"npsso":"…"}).
std::string Psn::npssoValue(const std::string &pasted) {
	std::string s = pasted;
	size_t key = s.find("\"npsso\"");
	if (key != std::string::npos) {
		size_t a = s.find('"', s.find(':', key) + 1);
		size_t b = a == std::string::npos ? a : s.find('"', a + 1);
		if (a != std::string::npos && b != std::string::npos) s = s.substr(a + 1, b - a - 1);
	}
	std::string out;
	for (char c : s) if (isalnum((unsigned char)c)) out += c;
	return out.size() >= 32 ? out : "";
}

/// `refused`: PSN answered that this login is no longer valid (as opposed to no network, or PSN down).
static bool exchange(const std::string &form, std::string &access, std::string &refresh, double &expires, bool *refused = nullptr) {
	HttpResponse r = httpPost(kTokenURL, form, {kBasicAuth, "Content-Type: application/x-www-form-urlencoded"});
	json_object *root = json_tokener_parse(r.body.c_str());
	std::string a = jsonString(root, "access_token");
	if (a.empty()) {
		std::string reason = jsonString(root, "error"); // e.g. "invalid_grant"; the code only, never the text
		SDL_Log("PSN: o acesso não foi renovado (HTTP %ld%s%s)", r.status, reason.empty() ? "" : ", ", reason.substr(0, 40).c_str());
		if (refused) *refused = (r.status == 400 || r.status == 401) && reason == "invalid_grant";
		if (root) json_object_put(root);
		return false;
	}
	access = a;
	std::string rf = jsonString(root, "refresh_token");
	if (!rf.empty()) refresh = rf;
	json_object *v;
	expires = nowUnix() + (json_object_object_get_ex(root, "expires_in", &v) ? json_object_get_double(v) : 3600);
	json_object_put(root);
	return true;
}

std::string Psn::connect(const std::string &pasted) {
	std::string npsso = npssoValue(pasted);
	if (npsso.empty()) return "Isso não parece um npsso. Copie o valor da página (64 letras e números).";
	std::string url = std::string("https://ca.account.sony.com/api/authz/v3/oauth/authorize?access_type=offline&client_id=")
	                  + kClientID + "&redirect_uri=" + urlEncode(kRedirect) + "&response_type=code&scope=" + urlEncode(kScope);
	HttpResponse r = httpGet(url, {"Cookie: npsso=" + npsso});
	size_t at = r.location.find("code=");
	if (at == std::string::npos) return "A PSN não aceitou o npsso. Entre em playstation.com no navegador e copie de novo.";
	std::string code = r.location.substr(at + 5);
	code = code.substr(0, code.find('&'));
	std::string access, refresh;
	double expires;
	if (!exchange("code=" + urlEncode(code) + "&redirect_uri=" + urlEncode(kRedirect)
	              + "&grant_type=authorization_code&token_format=jwt", access, refresh, expires))
		return "A PSN não devolveu o acesso.";
	std::lock_guard<std::mutex> g(lock);
	this->access = access;
	this->refresh = refresh;
	this->expires = expires;
	expired = false;
	save();
	SDL_Log("PSN conectada (presença)");
	return "";
}

void Psn::disconnect() {
	std::lock_guard<std::mutex> g(lock);
	expired = false;
	access.clear();
	refresh.clear();
	hasGame = false;
	save();
}

std::string Psn::validToken() {
	if (expired) return "";
	std::lock_guard<std::mutex> one(renewing);
	std::string a, rf, before;
	double exp;
	{
		std::lock_guard<std::mutex> g(lock);
		a = access; rf = refresh; exp = expires;
	}
	before = rf;
	if (rf.empty()) return "";
	if (!a.empty() && exp - nowUnix() > 120) return a;
	bool refused = false;
	if (!exchange("refresh_token=" + urlEncode(rf) + "&grant_type=refresh_token&scope=" + urlEncode(kScope)
	              + "&token_format=jwt", a, rf, exp, &refused)) {
		std::lock_guard<std::mutex> g(lock);
		if (refused && refresh == before) expired = true; // the screens ask to sign in again
		return "";
	}
	std::lock_guard<std::mutex> g(lock);
	if (refresh != before) return ""; // disconnected or reconnected meanwhile: keep that
	access = a; refresh = rf; expires = exp;
	save();
	return a;
}

// MARK: - Presence

/// PSN wants the account as a decimal number; the app keeps it as 8 little-endian bytes in base64.
std::string Psn::accountNumber(const std::string &b64) {
	std::vector<uint8_t> bytes;
	if (!base64Decode(b64, bytes) || bytes.size() != 8) return "";
	uint64_t v = 0;
	for (int i = 7; i >= 0; i--) v = (v << 8) | bytes[i];
	return std::to_string(v);
}

void Psn::setAccount(const std::string &b64) {
	std::lock_guard<std::mutex> g(lock);
	account = b64;
}

void Psn::startPresence(const std::string &b64) {
	setAccount(b64);
	if (poller.joinable()) return;
	poller = std::thread([this] { run(); });
}

bool Psn::presence(PresenceGame &out) {
	std::lock_guard<std::mutex> g(lock);
	if (hasGame) out = game;
	return hasGame;
}

double Psn::presenceAt() {
	std::lock_guard<std::mutex> g(lock);
	return readAt;
}

std::string Psn::lastStatus() {
	std::lock_guard<std::mutex> g(lock);
	return status;
}

void Psn::run() {
	double next = 0;
	std::string lastLog;
	while (!stop) {
		SDL_Delay(250);
		if (nowUnix() < next) continue;
		next = nowUnix() + (active ? 30 : 60);
		std::string acct;
		{ std::lock_guard<std::mutex> g(lock); acct = accountNumber(account); }
		std::string token = acct.empty() ? "" : validToken();
		if (token.empty()) { std::lock_guard<std::mutex> g(lock); hasGame = false; continue; }
		HttpResponse r = httpGet("https://m.np.playstation.com/api/userProfile/v1/internal/users/" + acct
		                         + "/basicPresences?type=primary", {"Authorization: Bearer " + token});
		PresenceGame g2;
		bool found = false;
		if (r.status == 200) {
			json_object *root = json_tokener_parse(r.body.c_str()), *bp, *list;
			if (root && json_object_object_get_ex(root, "basicPresence", &bp) && json_object_is_type(bp, json_type_object)
			    && json_object_object_get_ex(bp, "gameTitleInfoList", &list) && json_object_is_type(list, json_type_array)
			    && json_object_array_length(list) > 0) {
				json_object *first = json_object_array_get_idx(list, 0);
				g2.titleID = jsonString(first, "npTitleId");
				g2.name = jsonString(first, "titleName");
				g2.iconURL = jsonString(first, "conceptIconUrl");
				if (g2.iconURL.empty()) g2.iconURL = jsonString(first, "npTitleIconUrl");
				g2.platform = jsonString(first, "launchPlatform");
				if (g2.platform.empty()) g2.platform = jsonString(first, "format");
				found = !g2.titleID.empty();
				if (g2.name.empty()) g2.name = g2.titleID;
			}
			if (root) json_object_put(root);
		}
		std::string line = "Presença PSN: HTTP " + std::to_string(r.status) + (found ? " · " + g2.name + " (" + g2.titleID + ")" : " · sem jogo");
		if (line != lastLog) { SDL_Log("%s", line.c_str()); lastLog = line; }
		std::lock_guard<std::mutex> g(lock);
		status = line;
		if (r.status == 200 || r.status == 404) { hasGame = found; if (found) game = g2; failures = 0; readAt = nowUnix(); }
		else if (++failures >= 3) hasGame = false; // an old "playing" should not stay on screen forever
		if (refresh.empty()) hasGame = false;      // disconnected while the request was in flight
	}
}

// MARK: - Library (PSN game list)

static double parseISO(const std::string &t) { // "2026-11-29T21:53:07.000Z"
	int y, mo, d, h = 0, mi = 0, se = 0;
	if (sscanf(t.c_str(), "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &se) < 3) return 0;
	tm x{};
	x.tm_year = y - 1900; x.tm_mon = mo - 1; x.tm_mday = d; x.tm_hour = h; x.tm_min = mi; x.tm_sec = se;
	return double(_mkgmtime(&x));
}

static int parseDuration(const std::string &p) { // "PT12H30M15S" → minutes
	int hours = 0, minutes = 0;
	size_t h = p.find('H'), m = p.find('M'), t = p.find('T');
	if (t == std::string::npos) return 0;
	if (h != std::string::npos) hours = atoi(p.c_str() + t + 1);
	if (m != std::string::npos) minutes = atoi(p.c_str() + (h != std::string::npos ? h + 1 : t + 1));
	return hours * 60 + minutes;
}

/// Adds the games bought or claimed and never opened (the list above has only the ones played), from the
/// web library's own query: a stored query, named by its hash. Any failure leaves `out` as it was.
static void addPurchased(const std::string &token, std::vector<LibraryGame> &out, const std::atomic<bool> &stop) {
	static const char *kHash = "827a423f6a8ddca4107ac01395af2ec0eafd8396fc7fa204aaf9b7ed2eefa168";
	auto key = [](const std::string &id) { return id.substr(0, id.find('_')); }; // "PPSA01547_00" → "PPSA01547"
	std::map<std::string, size_t> known;
	for (size_t i = 0; i < out.size(); i++) known[key(out[i].titleID)] = i;
	const int size = 100;
	for (int start = 0, page = 0; page < 20 && !stop; page++) {
		std::string variables = "{\"isActive\":true,\"platform\":[\"ps4\",\"ps5\"],\"size\":" + std::to_string(size) + ",\"start\":"
		                        + std::to_string(start) + ",\"sortBy\":\"ACTIVE_DATE\",\"sortDirection\":\"desc\"}";
		std::string extensions = std::string("{\"persistedQuery\":{\"version\":1,\"sha256Hash\":\"") + kHash + "\"}}";
		HttpResponse r = httpGet("https://web.np.playstation.com/api/graphql/v1/op?operationName=getPurchasedGameList&variables="
		                         + urlEncode(variables) + "&extensions=" + urlEncode(extensions),
		                         {"Authorization: Bearer " + token, "Accept: application/json", "Content-Type: application/json"});
		json_object *root = r.status == 200 ? json_tokener_parse(r.body.c_str()) : nullptr, *data, *list, *games;
		size_t count = 0;
		bool ok = root && json_object_object_get_ex(root, "data", &data) && json_object_is_type(data, json_type_object)
		          && json_object_object_get_ex(data, "purchasedTitlesRetrieve", &list) && json_object_is_type(list, json_type_object)
		          && json_object_object_get_ex(list, "games", &games) && json_object_is_type(games, json_type_array);
		if (ok) {
			count = json_object_array_length(games);
			for (size_t i = 0; i < count; i++) {
				json_object *t = json_object_array_get_idx(games, i), *image;
				if (!json_object_is_type(t, json_type_object)) continue;
				LibraryGame g;
				g.titleID = jsonString(t, "titleId");
				g.name = jsonString(t, "name");
				if (g.titleID.empty() || g.name.empty()) continue;
				g.owned = true;
				g.plus = jsonString(t, "membership") == "PS_PLUS";
				auto it = known.find(key(g.titleID));
				if (it != known.end()) { out[it->second].owned = true; out[it->second].plus = g.plus; continue; }
				if (json_object_object_get_ex(t, "image", &image) && json_object_is_type(image, json_type_object)) g.imageURL = jsonString(image, "url");
				g.platform = SDL_strcasecmp(jsonString(t, "platform").c_str(), "PS4") == 0 ? "PS4" : "PS5";
				known[key(g.titleID)] = out.size();
				out.push_back(g);
			}
		} else {
			SDL_Log("Jogos comprados: a PSN não devolveu a lista (HTTP %ld, página %d)", r.status, page);
		}
		if (root) json_object_put(root);
		if (count == 0) break; // the end, or a failure
		start += int(count);
	}
}

bool Psn::library(std::vector<LibraryGame> &out, std::string &error) {
	out.clear();
	std::string token = validToken();
	if (token.empty()) { error = "Entre na PSN em Ajustes, Conta PSN."; return false; }
	for (int offset = 0; offset < 600 && !stop; offset += 200) {
		HttpResponse r = httpGet("https://m.np.playstation.com/api/gamelist/v2/users/me/titles?categories=ps4_game,ps5_native_game"
		                         "&limit=200&offset=" + std::to_string(offset), {"Authorization: Bearer " + token});
		if (r.status != 200) { error = "A PSN não devolveu a lista de jogos (HTTP " + std::to_string(r.status) + ")."; return !out.empty(); }
		json_object *root = json_tokener_parse(r.body.c_str()), *titles;
		size_t count = 0;
		if (root && json_object_object_get_ex(root, "titles", &titles) && json_object_is_type(titles, json_type_array)) {
			count = json_object_array_length(titles);
			for (size_t i = 0; i < count; i++) {
				json_object *t = json_object_array_get_idx(titles, i);
				LibraryGame g;
				g.titleID = jsonString(t, "titleId");
				g.name = jsonString(t, "localizedName");
				if (g.name.empty()) g.name = jsonString(t, "name");
				g.imageURL = jsonString(t, "localizedImageUrl");
				if (g.imageURL.empty()) g.imageURL = jsonString(t, "imageUrl");
				std::string category = jsonString(t, "category");
				g.platform = category.find("ps5") != std::string::npos ? "PS5" : "PS4";
				g.lastPlayed = parseISO(jsonString(t, "lastPlayedDateTime"));
				g.minutesPlayed = parseDuration(jsonString(t, "playDuration"));
				if (!g.titleID.empty() && !g.name.empty()) out.push_back(g);
			}
		}
		if (root) json_object_put(root);
		if (count < 200) break;
	}
	size_t played = out.size();
	addPurchased(token, out, stop);
	SDL_Log("Biblioteca PSN: %zu jogos já abertos, %zu nunca abertos", played, out.size() - played);
	return true;
}

// MARK: - Starting a game on the PS5 (PSN "cloud assisted navigation", as the PlayStation app does)

static const char *kNav = "https://web.np.playstation.com/api/cloudAssistedNavigation/v2/users/me/";

std::string Psn::launchTitle(const std::string &titleID, const std::string &console, std::function<void()> sent) {
	std::string token = validToken();
	if (token.empty()) return "Entre na PSN para abrir jogos no console.";
	std::vector<std::string> headers = {"Authorization: Bearer " + token, "Accept: application/json",
	                                    "Content-Type: application/json; charset=utf-8", "User-Agent: RpNetHttpUtilImpl"};
	// The console's PSN device id, by its name on the account (else the first PS5).
	HttpResponse r = httpGet(std::string(kNav) + "clients?platform=PS5&includeFields=device&limit=10&offset=0", headers);
	std::string duid;
	json_object *root = json_tokener_parse(r.body.c_str()), *clients;
	if (root && json_object_object_get_ex(root, "clients", &clients) && json_object_is_type(clients, json_type_array)) {
		for (size_t i = 0; i < json_object_array_length(clients); i++) {
			json_object *c = json_object_array_get_idx(clients, i), *device;
			std::string id = jsonString(c, "duid");
			std::string name = json_object_object_get_ex(c, "device", &device) ? jsonString(device, "name") : "";
			if (duid.empty()) duid = id;
			if (!console.empty() && SDL_strcasecmp(name.c_str(), console.c_str()) == 0) { duid = id; break; }
		}
	}
	if (root) json_object_put(root);
	if (duid.empty()) {
		SDL_Log("Abrir jogo: nenhum PS5 na conta (HTTP %ld)", r.status);
		return "A PSN não mostrou nenhum PS5 nesta conta.";
	}
	std::string id = titleID.substr(0, titleID.find('_')); // "PPSA01547_00" → "PPSA01547"
	std::string body = "{\"commandDetail\":{\"platform\":\"PS5\",\"duid\":\"" + duid +
	                   "\",\"commandType\":\"launchTitle\",\"parameters\":{\"titleIds\":[\"" + id + "\"]}}}";
	r = httpPost(std::string(kNav) + "commands", body, headers);
	root = json_tokener_parse(r.body.c_str());
	std::string command = jsonString(root, "commandId");
	if (root) json_object_put(root);
	SDL_Log("Abrir jogo %s: HTTP %ld%s", id.c_str(), r.status, command.empty() ? ", sem commandId" : "");
	if (r.status < 200 || r.status >= 300 || command.empty()) return "A PSN recusou o pedido para abrir o jogo (HTTP " + std::to_string(r.status) + ").";
	if (sent) sent();
	// The answer only says the command was queued: ask how it went (the console may be waking up).
	for (int i = 0; i < 16; i++) {
		SDL_Delay(1500);
		r = httpGet(std::string(kNav) + "commands?platform=PS5&commandIds=" + command +
		            "&includeFields=actions%2CcommandDetail&commandStatus=executing%2Ccompleted", headers);
		root = json_tokener_parse(r.body.c_str());
		json_object *list, *one = nullptr;
		if (root && json_object_object_get_ex(root, "commands", &list) && json_object_is_type(list, json_type_array)
		    && json_object_array_length(list) > 0)
			one = json_object_array_get_idx(list, 0);
		else if (root && json_object_object_get_ex(root, "command", &list))
			one = list;
		std::string status = jsonString(one, "commandStatus"), result = jsonString(one, "commandResult");
		if (root) json_object_put(root);
		if (status == "completed" && result != "failed" && result != "failure" && result != "error" && result != "rejected") {
			SDL_Log("Abrir jogo %s: o console confirmou", id.c_str());
			return "";
		}
		if (status == "failed" || status == "rejected" || status == "cancelled" || result == "failed" || result == "failure"
		    || result == "error" || result == "rejected") {
			SDL_Log("Abrir jogo %s: %s / %s", id.c_str(), status.c_str(), result.c_str());
			return "O console não abriu o jogo (" + (result.empty() ? status : result) + ").";
		}
	}
	SDL_Log("Abrir jogo %s: sem confirmação em 24 s", id.c_str());
	return ""; // no answer yet: it may still be starting (the console was asleep)
}
