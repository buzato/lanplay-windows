#include "http.hpp"

#include <curl/curl.h>

static size_t onBody(char *data, size_t size, size_t count, void *user) {
	static_cast<std::string *>(user)->append(data, size * count);
	return size * count;
}

static size_t onHeader(char *data, size_t size, size_t count, void *user) {
	std::string line(data, size * count);
	if (line.size() > 9 && (line.compare(0, 9, "Location:") == 0 || line.compare(0, 9, "location:") == 0)) {
		std::string v = line.substr(9);
		while (!v.empty() && (v.front() == ' ')) v.erase(v.begin());
		while (!v.empty() && (v.back() == '\r' || v.back() == '\n')) v.pop_back();
		*static_cast<std::string *>(user) = v;
	}
	return size * count;
}

static HttpResponse perform(const std::string &url, const std::string *post, const std::vector<std::string> &headers) {
	HttpResponse r;
	CURL *c = curl_easy_init();
	if (!c) { r.error = "curl"; return r; }
	curl_slist *list = nullptr;
	for (auto &h : headers) list = curl_slist_append(list, h.c_str());
	curl_easy_setopt(c, CURLOPT_URL, url.c_str());
	curl_easy_setopt(c, CURLOPT_HTTPHEADER, list);
	curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, onBody);
	curl_easy_setopt(c, CURLOPT_WRITEDATA, &r.body);
	curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, onHeader);
	curl_easy_setopt(c, CURLOPT_HEADERDATA, &r.location);
	curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 10L);
	curl_easy_setopt(c, CURLOPT_TIMEOUT, 20L);
	curl_easy_setopt(c, CURLOPT_USERAGENT, "Mozilla/5.0 LANPlay");
	if (post) {
		curl_easy_setopt(c, CURLOPT_POST, 1L);
		curl_easy_setopt(c, CURLOPT_POSTFIELDS, post->c_str());
		curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE, long(post->size()));
	}
	CURLcode code = curl_easy_perform(c);
	if (code == CURLE_OK) curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &r.status);
	else r.error = curl_easy_strerror(code);
	curl_slist_free_all(list);
	curl_easy_cleanup(c);
	return r;
}

HttpResponse httpGet(const std::string &url, const std::vector<std::string> &headers) {
	return perform(url, nullptr, headers);
}

HttpResponse httpPost(const std::string &url, const std::string &body, const std::vector<std::string> &headers) {
	return perform(url, &body, headers);
}

std::string urlEncode(const std::string &text) {
	std::string out;
	char b[4];
	for (unsigned char ch : text) {
		if (isalnum(ch) || ch == '-' || ch == '_' || ch == '.' || ch == '~') out += char(ch);
		else { snprintf(b, sizeof(b), "%%%02X", ch); out += b; }
	}
	return out;
}
