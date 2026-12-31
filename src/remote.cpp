#include "remote.hpp"

#include "http.hpp"
#include "psn.hpp"
#include "store.hpp"

#include <SDL3/SDL.h>
#include <json-c/json.h>

extern "C" {
#include <lanplay_bridge.h>
}

#include <windows.h>
#include <wincrypt.h>

#include <cstdio>
#include <cstring>
#include <ctime>

// The official Remote Play app's OAuth client (as chiaki-ng and LANPlay for the Mac use it).
static const char *kClientID = "ba495a24-818c-472b-b12d-ff231c1b5745";
static const char *kClientSecret = "mvaiZkRsAsI1IBkY";
static const char *kRedirect = "https://remoteplay.dl.playstation.net/remoteplay/redirect";
static const char *kScope = "psn:clientapp referenceDataService:countryConfig.read pushNotification:webSocket.desktop.connect "
                            "sessionManager:remotePlaySession.system.update";
static const char *kTokenURL = "https://auth.api.sonyentertainmentnetwork.com/2.0/oauth/token";
// The npsso login gets its code from the v3 authorize, which only the v3 token endpoint accepts
// (the old one answers invalid_grant). But a v3 token is refused (403) by the push-notification
// server internet play needs, so the sign-in window gets a code from the 2.0 authorize instead,
// exchanged at the 2.0 endpoint like chiaki-ng does.
static const char *kTokenURLv3 = "https://ca.account.sony.com/api/authz/v3/oauth/token";

static std::string basicAuth() {
	std::string pair = std::string(kClientID) + ":" + kClientSecret;
	return "Authorization: Basic " + base64Encode((const uint8_t *)pair.data(), pair.size());
}

static std::string dataPath() {
	char *dir = SDL_GetPrefPath("Buzato", "LANPlay");
	std::string p = std::string(dir ? dir : "") + "psn-remote.dat";
	SDL_free(dir);
	return p;
}

static std::string jstr(json_object *o, const char *key) {
	json_object *v;
	if (!o || !json_object_object_get_ex(o, key, &v)) return "";
	const char *s = json_object_get_string(v);
	return s ? s : "";
}

void PsnRemote::load() {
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
	if (!root || !json_object_is_type(root, json_type_object)) { if (root) json_object_put(root); return; }
	std::lock_guard<std::mutex> g(lock);
	access = jstr(root, "access");
	refresh = jstr(root, "refresh");
	account = jstr(root, "account");
	json_object *v;
	v3 = !json_object_object_get_ex(root, "v3", &v) || json_object_get_boolean(v); // saved before build 27: v3
	expires = json_object_object_get_ex(root, "expires", &v) ? json_object_get_double(v) : 0;
	json_object_put(root);
}

void PsnRemote::save() {
	if (refresh.empty() && access.empty()) { DeleteFileA(dataPath().c_str()); return; }
	json_object *root = json_object_new_object();
	json_object_object_add(root, "access", json_object_new_string(access.c_str()));
	json_object_object_add(root, "refresh", json_object_new_string(refresh.c_str()));
	json_object_object_add(root, "account", json_object_new_string(account.c_str()));
	json_object_object_add(root, "expires", json_object_new_double(expires));
	json_object_object_add(root, "v3", json_object_new_boolean(v3));
	std::string text = json_object_to_json_string(root);
	json_object_put(root);
	DATA_BLOB in{DWORD(text.size()), (BYTE *)text.data()}, out{};
	if (!CryptProtectData(&in, L"LANPlay PSN Remote Play", nullptr, nullptr, nullptr, 0, &out)) return;
	// Written beside and then swapped in: closing (or losing power) halfway must not lose the login.
	std::string path = dataPath(), fresh = path + ".new";
	FILE *f = fopen(fresh.c_str(), "wb");
	bool written = f && fwrite(out.pbData, 1, out.cbData, f) == out.cbData;
	if (f && fclose(f) != 0) written = false;
	if (written) MoveFileExA(fresh.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
	LocalFree(out.pbData);
}

bool PsnRemote::connected() {
	std::lock_guard<std::mutex> g(lock);
	return !refresh.empty() || (!access.empty() && expires > double(time(nullptr)));
}

std::string PsnRemote::accountID() {
	std::lock_guard<std::mutex> g(lock);
	return account;
}

void PsnRemote::disconnect() {
	std::lock_guard<std::mutex> g(lock);
	access.clear();
	refresh.clear();
	expires = 0;
	duids.clear();
	save();
}

/// What a redirect says, without its code or any token: "my.account.sony.com/sonyacct/signin/" or an error.
static std::string describeRedirect(const std::string &location) {
	if (location.empty()) return "sem redirecionamento";
	size_t err = location.find("error=");
	if (err != std::string::npos) {
		std::string e = location.substr(err + 6);
		return "erro " + e.substr(0, e.find('&'));
	}
	std::string place = location.substr(0, location.find('?'));
	size_t scheme = place.find("://");
	return "foi para " + (scheme == std::string::npos ? place : place.substr(scheme + 3));
}

static bool tokenRequestAt(const char *url, const std::string &form, std::string &access, std::string &refresh, double &expires) {
	HttpResponse r = httpPost(url, form, {basicAuth(), "Content-Type: application/x-www-form-urlencoded"});
	json_object *root = json_tokener_parse(r.body.c_str());
	std::string a = jstr(root, "access_token");
	if (a.empty()) {
		// Only Sony's error fields, never the body: it could carry a token.
		SDL_Log("PSN (internet): token recusado em %s, HTTP %ld %s %s %s", strstr(url, "/v3/") ? "v3" : "2.0", r.status,
		        r.error.c_str(), jstr(root, "error").c_str(),
		        jstr(root, "error_description").c_str());
		if (root) json_object_put(root);
		return false;
	}
	access = a;
	std::string rf = jstr(root, "refresh_token");
	if (!rf.empty()) refresh = rf;
	json_object *v;
	expires = double(time(nullptr)) + (json_object_object_get_ex(root, "expires_in", &v) ? json_object_get_double(v) : 3600);
	json_object_put(root);
	return true;
}

static bool tokenRequest(const std::string &form, bool viaV3, std::string &access, std::string &refresh, double &expires) {
	const char *first = viaV3 ? kTokenURLv3 : kTokenURL, *second = viaV3 ? kTokenURL : kTokenURLv3;
	return tokenRequestAt(first, form, access, refresh, expires) || tokenRequestAt(second, form, access, refresh, expires);
}

std::string PsnRemote::connect(const std::string &pasted) {
	std::string npsso = Psn::npssoValue(pasted);
	if (npsso.empty()) return "Isso não parece um npsso.";
	std::string url = std::string("https://ca.account.sony.com/api/authz/v3/oauth/authorize?access_type=offline&client_id=")
	                  + kClientID + "&redirect_uri=" + urlEncode(kRedirect) + "&response_type=code&scope=" + urlEncode(kScope);
	HttpResponse r = httpGet(url, {"Cookie: npsso=" + npsso});
	size_t at = r.location.find("?code=");
	if (at == std::string::npos) at = r.location.find("&code=");
	if (at == std::string::npos) {
		SDL_Log("PSN (internet): autorização sem código, HTTP %ld %s, %s", r.status, r.error.c_str(), describeRedirect(r.location).c_str());
		return "A PSN não liberou o Remote Play para esta conta (" + describeRedirect(r.location) + ").";
	}
	at += 1;
	std::string code = r.location.substr(at + 5);
	code = code.substr(0, code.find('&'));
	return finishLogin(code, true);
}

std::string PsnRemote::connectWithCode(const std::string &code) {
	if (code.empty()) return "A PSN não devolveu o código do Remote Play.";
	return finishLogin(code, false);
}

std::string PsnRemote::finishLogin(const std::string &code, bool viaV3) {
	std::string a, rf;
	double exp;
	if (!tokenRequest("grant_type=authorization_code&code=" + urlEncode(code) + "&scope=" + urlEncode(kScope)
	                  + "&redirect_uri=" + urlEncode(kRedirect), viaV3, a, rf, exp))
		return "A PSN não devolveu o acesso do Remote Play (veja o log).";
	// The token's own info has the account's user id: the 8-byte account ID pairing needs.
	std::string id;
	HttpResponse info = httpGet(std::string(kTokenURL) + "/" + a, {basicAuth()});
	json_object *root = json_tokener_parse(info.body.c_str());
	std::string user = jstr(root, "user_id");
	if (root) json_object_put(root);
	if (!user.empty()) {
		uint64_t v = strtoull(user.c_str(), nullptr, 10);
		uint8_t bytes[8];
		for (int i = 0; i < 8; i++) bytes[i] = uint8_t(v >> (8 * i)); // little-endian, like the Mac
		id = base64Encode(bytes, 8);
	}
	std::lock_guard<std::mutex> g(lock);
	access = a;
	refresh = rf;
	expires = exp;
	account = id;
	v3 = viaV3;
	save();
	SDL_Log("PSN conectada (Remote Play pela internet, login %s)%s%s", viaV3 ? "v3 pelo npsso" : "2.0 do Remote Play",
	        rf.empty() ? ", sem token de renovação" : "", id.empty() ? ", sem ID da conta" : "");
	return "";
}

std::string PsnRemote::validToken() {
	std::string a, rf;
	double exp;
	bool viaV3;
	{
		std::lock_guard<std::mutex> g(lock);
		a = access; rf = refresh; exp = expires; viaV3 = v3;
	}
	if (rf.empty()) return !a.empty() && exp > double(time(nullptr)) ? a : ""; // no refresh token: until it expires
	if (!a.empty() && exp - double(time(nullptr)) > 300) return a;
	std::string before = rf;
	if (!tokenRequest("grant_type=refresh_token&refresh_token=" + urlEncode(rf) + "&scope=" + urlEncode(kScope)
	                  + "&redirect_uri=" + urlEncode(kRedirect), viaV3, a, rf, exp))
		return "";
	std::lock_guard<std::mutex> g(lock);
	if (refresh != before) return ""; // disconnected meanwhile
	access = a; refresh = rf; expires = exp;
	save();
	return a;
}

bool PsnRemote::deviceID(const Console &console, const std::string &token, uint8_t out[32], std::string &error) {
	{
		std::lock_guard<std::mutex> g(lock);
		auto known = duids.find(console.nickname);
		if (known != duids.end()) { std::memcpy(out, known->second.data(), 32); return true; }
	}
	LPPsnDevice devices[16];
	int n = lp_psn_list_devices(token.c_str(), console.ps5, devices, 16);
	if (n < 0) { error = "Não foi possível listar os consoles da conta PSN."; return false; }
	const LPPsnDevice *match = nullptr;
	int usable = 0;
	const LPPsnDevice *only = nullptr;
	for (int i = 0; i < n; i++) {
		if (!devices[i].remote_play_enabled) continue;
		usable++;
		only = &devices[i];
		if (SDL_strcasecmp(devices[i].name, console.nickname.c_str()) == 0) match = &devices[i];
	}
	if (!match && usable == 1) match = only;
	if (!match) {
		error = usable ? "A conta PSN tem mais de um console e nenhum se chama " + console.nickname + "."
		               : "O console não aparece na conta PSN com o Uso remoto ligado.";
		return false;
	}
	std::memcpy(out, match->duid, 32);
	std::lock_guard<std::mutex> g(lock);
	duids[console.nickname] = std::vector<uint8_t>(match->duid, match->duid + 32);
	return true;
}
