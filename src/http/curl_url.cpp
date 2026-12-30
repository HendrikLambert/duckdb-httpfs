#include "http/curl_url.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/unique_ptr.hpp"

namespace duckdb {

CURLURLHandle::CURLURLHandle() : CURLURLHandle(curl_url()) {
}

CURLURLHandle::CURLURLHandle(CURLU *handle_p) : handle(handle_p) {
	if (!handle) {
		throw InternalException("Failed to initialize CURL URL");
	}
}

CURLURLHandle::CURLURLHandle(const CURLURLHandle &other) : CURLURLHandle(curl_url_dup(other.handle)) {
}

CURLURLHandle::~CURLURLHandle() {
	curl_url_cleanup(handle);
}

void SetCurlBaseURL(CURLURLHandle &url, const string &base_url) {
	auto result = curl_url_set(url.Get(), CURLUPART_URL, base_url.c_str(), 0);
	if (result != CURLUE_OK) {
		throw IOException("Failed to initialize curl URL: %s", curl_url_strerror(result));
	}
}

void SetCurlRequestURL(CURLURLHandle &url, const string &request_url, const string &request_path) {
	// A leading '//' is a network-path reference to the URL API, so set the complete URL in that case.
	const auto &url_part = StringUtil::StartsWith(request_path, "//") ? request_url : request_path;
	auto result = curl_url_set(url.Get(), CURLUPART_URL, url_part.c_str(), CURLU_PATH_AS_IS);
	if (result != CURLUE_OK) {
		throw IOException("Failed to construct curl request URL: %s", curl_url_strerror(result));
	}
}

static string GetURLPart(CURLURLHandle &url, CURLUPart part, unsigned int flags = 0) {
	char *value = nullptr;
	const auto result = curl_url_get(url.Get(), part, &value, flags);
	unique_ptr<char, decltype(&curl_free)> owned_value(value, curl_free);
	// Only the zone is optional, extraction failures must not make distinct origins compare equal.
	if (part == CURLUPART_ZONEID && result == CURLUE_NO_ZONEID) {
		return string();
	}
	if (result == CURLUE_OUT_OF_MEMORY) {
		throw OutOfMemoryException("Failed to read curl URL component");
	}
	if (result != CURLUE_OK || !owned_value) {
		throw IOException("Failed to read curl URL component: %s", curl_url_strerror(result));
	}
	return string(owned_value.get());
}

// Include the IPv6 zone so link-local addresses on different interfaces are distinct origins.
bool SameCurlOrigin(CURLURLHandle &lhs, CURLURLHandle &rhs) {
	return StringUtil::CIEquals(GetURLPart(lhs, CURLUPART_SCHEME), GetURLPart(rhs, CURLUPART_SCHEME)) &&
	       StringUtil::CIEquals(GetURLPart(lhs, CURLUPART_HOST), GetURLPart(rhs, CURLUPART_HOST)) &&
	       GetURLPart(lhs, CURLUPART_ZONEID) == GetURLPart(rhs, CURLUPART_ZONEID) &&
	       GetURLPart(lhs, CURLUPART_PORT, CURLU_DEFAULT_PORT) == GetURLPart(rhs, CURLUPART_PORT, CURLU_DEFAULT_PORT);
}

CURLUcode ParseCurlRedirectURL(CURLURLHandle &url, const char *redirect_url) {
	auto result =
	    curl_url_set(url.Get(), CURLUPART_URL, redirect_url, CURLU_PATH_AS_IS | CURLU_ALLOW_SPACE | CURLU_URLENCODE);
	if (result != CURLUE_OK) {
		return result;
	}
	const auto scheme = GetURLPart(url, CURLUPART_SCHEME);
	if (!StringUtil::CIEquals(scheme, "http") && !StringUtil::CIEquals(scheme, "https")) {
		return CURLUE_UNSUPPORTED_SCHEME;
	}
	return CURLUE_OK;
}

CURLUcode ResolveCurlRedirectURL(CURLURLHandle &url, const char *effective_url, const char *location) {
	auto result = ParseCurlRedirectURL(url, effective_url);
	if (result == CURLUE_OK) {
		result = ParseCurlRedirectURL(url, location);
	}
	return result;
}

} // namespace duckdb
