#include "history.hpp"

#include <SDL3/SDL.h>
#include <json-c/json.h>

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <icmpapi.h>

#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>
#include <thread>

static std::string historyPath() {
	char *dir = SDL_GetPrefPath("Buzato", "LANPlay");
	std::string p = std::string(dir ? dir : "") + "history.json";
	SDL_free(dir);
	return p;
}

static std::string jstr(json_object *o, const char *k) {
	json_object *v;
	if (!json_object_object_get_ex(o, k, &v)) return "";
	const char *s = json_object_get_string(v);
	return s ? s : "";
}
static double jnum(json_object *o, const char *k) {
	json_object *v;
	return json_object_object_get_ex(o, k, &v) ? json_object_get_double(v) : 0;
}

void History::load() {
	json_object *root = json_object_from_file(historyPath().c_str());
	if (!root) return;
	if (!json_object_is_type(root, json_type_array)) { json_object_put(root); return; }
	for (size_t i = 0; i < json_object_array_length(root); i++) {
		json_object *o = json_object_array_get_idx(root, i);
		SessionRecord r;
		r.console = jstr(o, "console");
		r.game = jstr(o, "game");
		r.titleID = jstr(o, "titleID");
		r.start = jnum(o, "start");
		r.seconds = int(jnum(o, "seconds"));
		r.rttMs = jnum(o, "rttMs");
		r.localMs = jnum(o, "localMs");
		r.mbps = jnum(o, "mbps");
		records.push_back(r);
	}
	json_object_put(root);
}

void History::add(const SessionRecord &r) {
	if (r.seconds < 10) return; // a connection that did not get going
	records.insert(records.begin(), r);
	if (records.size() > 300) records.resize(300);
	json_object *root = json_object_new_array();
	for (auto &x : records) {
		json_object *o = json_object_new_object();
		json_object_object_add(o, "console", json_object_new_string(x.console.c_str()));
		json_object_object_add(o, "game", json_object_new_string(x.game.c_str()));
		json_object_object_add(o, "titleID", json_object_new_string(x.titleID.c_str()));
		json_object_object_add(o, "start", json_object_new_double(x.start));
		json_object_object_add(o, "seconds", json_object_new_int(x.seconds));
		json_object_object_add(o, "rttMs", json_object_new_double(x.rttMs));
		json_object_object_add(o, "localMs", json_object_new_double(x.localMs));
		json_object_object_add(o, "mbps", json_object_new_double(x.mbps));
		json_object_array_add(root, o);
	}
	json_object_to_file_ext(historyPath().c_str(), root, JSON_C_TO_STRING_PLAIN);
	json_object_put(root);
}

std::vector<GameTotal> History::totals() const {
	std::map<std::string, GameTotal> by;
	for (auto &r : records) {
		if (r.game.empty()) continue;
		GameTotal &t = by[r.game];
		t.name = r.game;
		if (t.titleID.empty()) t.titleID = r.titleID;
		t.seconds += r.seconds;
		t.sessions++;
		t.last = std::max(t.last, r.start);
	}
	std::vector<GameTotal> out;
	for (auto &kv : by) out.push_back(kv.second);
	std::sort(out.begin(), out.end(), [](const GameTotal &a, const GameTotal &b) { return a.seconds > b.seconds; });
	return out;
}

// MARK: - Network probe

struct NetworkProbe::Impl {
	std::thread worker;
	std::mutex lock;
	std::string host, link;
	double ping = -1;
	WifiLink wifi;
	std::atomic<bool> stop{false};
};

NetworkProbe::~NetworkProbe() {
	shutdown();
	delete impl;
}

void NetworkProbe::shutdown() {
	if (!impl) return;
	impl->stop = true;
	if (impl->worker.joinable()) impl->worker.join();
}

void NetworkProbe::start() {
	impl = new Impl;
	impl->worker = std::thread([this] { run(); });
}

void NetworkProbe::setHost(const std::string &host) {
	if (!impl) return;
	std::lock_guard<std::mutex> g(impl->lock);
	impl->host = host;
}

void NetworkProbe::read(std::string &link, double &pingMs) {
	link.clear();
	pingMs = -1;
	if (!impl) return;
	std::lock_guard<std::mutex> g(impl->lock);
	link = impl->link;
	pingMs = impl->ping;
}

WifiLink NetworkProbe::wifi() {
	if (!impl) return {};
	std::lock_guard<std::mutex> g(impl->lock);
	return impl->wifi;
}

void NetworkProbe::run() {
	HANDLE icmp = IcmpCreateFile();
	double next = 0;
	while (!impl->stop) {
		SDL_Delay(200);
		double now = SDL_GetTicks() / 1000.0;
		if (now < next) continue;
		next = now + 3;
		{
			WifiLink w = Wifi::query();
			std::lock_guard<std::mutex> g(impl->lock);
			impl->wifi = w;
		}
		std::string host;
		{ std::lock_guard<std::mutex> g(impl->lock); host = impl->host; }
		in_addr addr{};
		if (host.empty() || inet_pton(AF_INET, host.c_str(), &addr) != 1) continue;

		// Which adapter reaches the console: Wi-Fi or cable.
		std::string link;
		DWORD index = 0;
		if (GetBestInterface(addr.S_un.S_addr, &index) == NO_ERROR) {
			ULONG size = 16384;
			std::vector<uint8_t> buf(size);
			auto *list = (IP_ADAPTER_ADDRESSES *)buf.data();
			const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
			ULONG got = GetAdaptersAddresses(AF_INET, flags, nullptr, list, &size);
			if (got == ERROR_BUFFER_OVERFLOW) {
				buf.resize(size);
				list = (IP_ADAPTER_ADDRESSES *)buf.data();
				got = GetAdaptersAddresses(AF_INET, flags, nullptr, list, &size);
			}
			if (got == NO_ERROR) for (auto *a = list; a; a = a->Next)
				if (a->IfIndex == index) link = a->IfType == IF_TYPE_IEEE80211 ? "Wi-Fi" : a->IfType == IF_TYPE_ETHERNET_CSMACD ? "Cabo" : "Rede";
		}
		// Round trip to the console (it answers ping when on or in rest mode with network on).
		double ping = -1;
		if (icmp != INVALID_HANDLE_VALUE) {
			char data[8] = "lanplay";
			unsigned char reply[sizeof(ICMP_ECHO_REPLY) + sizeof(data) + 8];
			LARGE_INTEGER f, a, b;
			QueryPerformanceFrequency(&f);
			QueryPerformanceCounter(&a);
			if (IcmpSendEcho(icmp, addr.S_un.S_addr, data, sizeof(data), nullptr, reply, sizeof(reply), 1000) > 0) {
				QueryPerformanceCounter(&b);
				ping = double(b.QuadPart - a.QuadPart) * 1000.0 / double(f.QuadPart);
			}
		}
		std::lock_guard<std::mutex> g(impl->lock);
		impl->link = link;
		impl->ping = ping;
	}
	if (icmp != INVALID_HANDLE_VALUE) IcmpCloseHandle(icmp);
}
