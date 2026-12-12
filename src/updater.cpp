#include "updater.hpp"

#include <SDL3/SDL.h>
#include <curl/curl.h>
#include <json-c/json.h>
#include <mbedtls/pk.h>
#include <mbedtls/sha256.h>

#include <windows.h>

#include <cstdio>
#include <vector>

// Where releases are published: the GitHub releases of the public repository, and the R2 bucket
// lanplay-updates (public r2.dev address) that older builds read. The manifest with the highest
// build among those whose signature checks wins; relative file URLs are under kBase.
static const char *kGitHub = "https://github.com/buzato/lanplay-windows/releases/latest/download/";
static const char *kBase = "https://pub-14ec46e075e345efb77b71cecaf5eb9f.r2.dev/windows/";

// Public half of the signing key (src/update-public-key.pem; the private half is on the Mac only).
static const char *kPublicKey =
	"-----BEGIN PUBLIC KEY-----\n"
	"MFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAEJl6jhQqC6PvP8w4I2SdARyktzH+S\n"
	"HZLXq8URQXkZChkaXkq0Eq3x5XgnNZs0H6pdHCleWeynKmUAQSGi2XX3HQ==\n"
	"-----END PUBLIC KEY-----\n";

// MARK: - Helpers

static std::wstring wide(const std::string &s) {
	int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
	std::wstring w(n > 0 ? n - 1 : 0, L'\0');
	if (n > 1) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
	return w;
}

static std::string exeDir() {
	const char *base = SDL_GetBasePath(); // owned by SDL, ends with a separator
	return base ? base : "";
}

static size_t collect(char *data, size_t size, size_t count, void *user) {
	auto *out = static_cast<std::vector<uint8_t> *>(user);
	out->insert(out->end(), data, data + size * count);
	return size * count;
}

static bool fetch(const std::string &url, std::vector<uint8_t> &out, std::string &err) {
	out.clear();
	CURL *c = curl_easy_init();
	if (!c) { err = "curl"; return false; }
	curl_easy_setopt(c, CURLOPT_URL, url.c_str());
	curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, collect);
	curl_easy_setopt(c, CURLOPT_WRITEDATA, &out);
	curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
	curl_easy_setopt(c, CURLOPT_FAILONERROR, 1L);
	curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 10L);
	curl_easy_setopt(c, CURLOPT_TIMEOUT, 300L);
	curl_easy_setopt(c, CURLOPT_USERAGENT, "LANPlay-Windows/" LP_VERSION);
	CURLcode r = curl_easy_perform(c);
	curl_easy_cleanup(c);
	if (r != CURLE_OK) { err = curl_easy_strerror(r); return false; }
	return true;
}

static std::string sha256Hex(const std::vector<uint8_t> &data) {
	unsigned char digest[32];
	mbedtls_sha256(data.data(), data.size(), digest, 0);
	std::string hex;
	char b[3];
	for (unsigned char d : digest) { SDL_snprintf(b, sizeof(b), "%02x", d); hex += b; }
	return hex;
}

static bool verifySignature(const std::vector<uint8_t> &manifest, const std::vector<uint8_t> &signature) {
	unsigned char digest[32];
	mbedtls_sha256(manifest.data(), manifest.size(), digest, 0);
	mbedtls_pk_context pk;
	mbedtls_pk_init(&pk);
	bool ok = mbedtls_pk_parse_public_key(&pk, (const unsigned char *)kPublicKey, SDL_strlen(kPublicKey) + 1) == 0
	          && mbedtls_pk_verify(&pk, MBEDTLS_MD_SHA256, digest, sizeof(digest), signature.data(), signature.size()) == 0;
	mbedtls_pk_free(&pk);
	return ok;
}

static bool writeFile(const std::string &path, const std::vector<uint8_t> &data) {
	FILE *f = _wfopen(wide(path).c_str(), L"wb");
	if (!f) return false;
	bool ok = fwrite(data.data(), 1, data.size(), f) == data.size();
	return fclose(f) == 0 && ok;
}

static bool readFile(const std::string &path, std::vector<uint8_t> &out) {
	FILE *f = _wfopen(wide(path).c_str(), L"rb");
	if (!f) return false;
	out.clear();
	unsigned char buf[65536];
	size_t n;
	while ((n = fread(buf, 1, sizeof(buf), f)) > 0) out.insert(out.end(), buf, buf + n);
	fclose(f);
	return true;
}

/// The manifest's files: name (in the app folder) and where to get it.
struct Entry { std::string name, url, sha256; };

static bool parseManifest(const std::vector<uint8_t> &bytes, int &build, std::string &version, std::string &notes,
                          std::vector<Entry> &files) {
	std::string text(bytes.begin(), bytes.end());
	json_object *root = json_tokener_parse(text.c_str());
	if (!root) return false;
	json_object *v;
	build = json_object_object_get_ex(root, "build", &v) ? json_object_get_int(v) : 0;
	version = json_object_object_get_ex(root, "version", &v) && json_object_get_string(v) ? json_object_get_string(v) : "";
	notes = json_object_object_get_ex(root, "notes", &v) && json_object_get_string(v) ? json_object_get_string(v) : "";
	json_object *list;
	if (json_object_object_get_ex(root, "files", &list)) {
		for (size_t i = 0; i < json_object_array_length(list); i++) {
			json_object *f = json_object_array_get_idx(list, i);
			Entry e;
			json_object *x;
			if (json_object_object_get_ex(f, "name", &x)) e.name = json_object_get_string(x);
			if (json_object_object_get_ex(f, "url", &x)) e.url = json_object_get_string(x);
			if (json_object_object_get_ex(f, "sha256", &x)) e.sha256 = json_object_get_string(x);
			// Only plain file names: an update can never write outside the app folder.
			if (e.name.empty() || e.name.find_first_of("/\\:") != std::string::npos || e.name[0] == '.') {
				json_object_put(root);
				return false;
			}
			files.push_back(e);
		}
	}
	json_object_put(root);
	return build > 0 && !files.empty();
}

// MARK: - Updater

Updater::~Updater() {
	if (worker.joinable()) worker.join();
}

void Updater::start() {
	if (worker.joinable()) return;
	worker = std::thread([this] { run(); });
}

void Updater::checkAgain() {
	State s = state();
	if (s != UpToDate && s != Failed) return; // still checking, downloading, or an update is ready
	static Uint64 last = 0;
	if (last && SDL_GetTicks() - last < 60000) return;
	last = SDL_GetTicks();
	if (worker.joinable()) worker.join(); // finished: its state says so
	worker = std::thread([this] { run(); });
}

std::string Updater::version() { std::lock_guard<std::mutex> g(lock); return readyVersion; }
std::string Updater::notes() { std::lock_guard<std::mutex> g(lock); return readyNotes; }
std::string Updater::error() { std::lock_guard<std::mutex> g(lock); return lastError; }

void Updater::run() {
	stateValue = Checking;
	std::string err;
	std::vector<uint8_t> manifest;
	std::string bust = "?t=" + std::to_string(SDL_GetTicks()); // never a cached manifest
	int build = -1;
	std::string version, notes;
	std::vector<Entry> files;
	for (const char *base : {kGitHub, kBase}) {
		std::vector<uint8_t> m, sig;
		std::string why;
		if (!fetch(std::string(base) + "latest.json" + bust, m, why) || !fetch(std::string(base) + "latest.sig" + bust, sig, why)) {
			if (err.empty()) err = why;
			continue;
		}
		if (!verifySignature(m, sig)) {
			SDL_Log("Atualização: assinatura do manifesto inválida em %s, ignorada", base);
			if (err.empty()) err = "assinatura inválida";
			continue;
		}
		int b = 0;
		std::string v, n;
		std::vector<Entry> f;
		if (!parseManifest(m, b, v, n, f) || b <= build) continue;
		build = b, version = v, notes = n, files = f, manifest = m;
	}
	if (build < 0) {
		std::lock_guard<std::mutex> g(lock);
		lastError = err.empty() ? "manifesto inválido" : err;
		stateValue = Failed;
		SDL_Log("Atualização: não foi possível consultar (%s)", lastError.c_str());
		return;
	}
	err.clear();
	if (build <= LP_BUILD) {
		stateValue = UpToDate;
		SDL_Log("Atualização: em dia (versão %s, build %d)", LP_VERSION, LP_BUILD);
		return;
	}
	{
		std::lock_guard<std::mutex> g(lock);
		readyVersion = version;
		readyNotes = notes;
	}
	stateValue = Downloading;
	std::string dir = exeDir() + "update\\";
	CreateDirectoryW(wide(dir).c_str(), nullptr);
	DeleteFileW(wide(dir + "ready.json").c_str());
	for (const Entry &e : files) {
		std::vector<uint8_t> data;
		std::string url = e.url.rfind("https://", 0) == 0 ? e.url : std::string(kBase) + e.url;
		if (!fetch(url, data, err) || sha256Hex(data) != e.sha256 || !writeFile(dir + e.name, data)) {
			std::lock_guard<std::mutex> g(lock);
			lastError = err.empty() ? "arquivo " + e.name + " não confere" : err;
			stateValue = Failed;
			SDL_Log("Atualização: falhou em %s (%s)", e.name.c_str(), lastError.c_str());
			return;
		}
	}
	// Written last: its presence means every file is here and was checked.
	writeFile(dir + "ready.json", manifest);
	stateValue = Ready;
	SDL_Log("Atualização %s (build %d) baixada e conferida", version.c_str(), build);
}

static bool applyStaged(bool relaunch) {
	std::string dir = exeDir(), staged = dir + "update\\";
	std::vector<uint8_t> manifest;
	if (!readFile(staged + "ready.json", manifest)) return false;
	int build;
	std::string version, notes;
	std::vector<Entry> files;
	if (!parseManifest(manifest, build, version, notes, files) || build <= LP_BUILD) {
		DeleteFileW(wide(staged + "ready.json").c_str());
		return false;
	}
	for (const Entry &e : files) {
		std::vector<uint8_t> data;
		if (!readFile(staged + e.name, data) || sha256Hex(data) != e.sha256) return false; // checked again before use
	}
	for (const Entry &e : files) {
		std::wstring target = wide(dir + e.name), old = wide(dir + e.name + ".old"), next = wide(staged + e.name);
		DeleteFileW(old.c_str());
		MoveFileExW(target.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING); // allowed even while running
		if (!MoveFileExW(next.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED)) {
			MoveFileExW(old.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING); // put the old one back
			SDL_Log("Atualização: não foi possível trocar %s", e.name.c_str());
			return false;
		}
	}
	DeleteFileW(wide(staged + "ready.json").c_str());
	SDL_Log("Atualização %s (build %d) instalada", version.c_str(), build);
	if (relaunch) {
		std::wstring exe = wide(dir + "LANPlay.exe");
		STARTUPINFOW si{};
		si.cb = sizeof(si);
		PROCESS_INFORMATION pi{};
		// "--reiniciado": the new copy waits for this one to quit instead of handing itself over to it
		// ("--de": which copy, ended if it gets stuck closing).
		std::wstring cmd = L"\"" + exe + L"\" --reiniciado --de=" + std::to_wstring(GetCurrentProcessId());
		if (CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, wide(dir).c_str(), &si, &pi)) {
			CloseHandle(pi.hThread);
			CloseHandle(pi.hProcess);
		}
	}
	return true;
}

bool Updater::apply(bool relaunch) {
	if (worker.joinable()) worker.join();
	return applyStaged(relaunch);
}

bool Updater::startup() {
	// Leftovers of the previous update (the old files could not be deleted while they ran).
	std::string dir = exeDir();
	WIN32_FIND_DATAW fd;
	HANDLE h = FindFirstFileW(wide(dir + "*.old").c_str(), &fd);
	if (h != INVALID_HANDLE_VALUE) {
		do DeleteFileW((wide(dir) + fd.cFileName).c_str());
		while (FindNextFileW(h, &fd));
		FindClose(h);
	}
	return applyStaged(true);
}
