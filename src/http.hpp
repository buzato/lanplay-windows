#pragma once
// Small blocking HTTPS helper over libcurl (Schannel: Windows' own TLS and certificates).
// Call from worker threads only.
#include <string>
#include <vector>

struct HttpResponse {
	long status = 0;          // 0 when the request did not complete
	std::string body;
	std::string location;     // the Location header (redirects are not followed)
	std::string error;
};

HttpResponse httpGet(const std::string &url, const std::vector<std::string> &headers = {});
HttpResponse httpPost(const std::string &url, const std::string &body, const std::vector<std::string> &headers = {});
std::string urlEncode(const std::string &text);
