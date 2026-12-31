#include "http/url_handle.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/unique_ptr.hpp"

namespace duckdb {

URLHandle::URLHandle() : URLHandle(curl_url()) {
}

URLHandle::URLHandle(CURLU *handle_p) : handle(handle_p) {
	if (!handle) {
		throw InternalException("Failed to initialize CURL URL");
	}
}

URLHandle::URLHandle(const URLHandle &other) : URLHandle(curl_url_dup(other.handle)) {
}

URLHandle::~URLHandle() {
	curl_url_cleanup(handle);
}

void URLHandle::SetBaseURL(const string &base_url) {
	auto result = curl_url_set(handle, CURLUPART_URL, base_url.c_str(), 0);
	if (result != CURLUE_OK) {
		throw IOException("Failed to initialize curl URL: %s", curl_url_strerror(result));
	}
}

void URLHandle::SetRequestURL(const string &request_url, const string &request_path) {
	// A leading '//' is a network-path reference to the URL API, so set the complete URL in that case.
	const auto &url_part = StringUtil::StartsWith(request_path, "//") ? request_url : request_path;
	auto result = curl_url_set(handle, CURLUPART_URL, url_part.c_str(), CURLU_PATH_AS_IS);
	if (result != CURLUE_OK) {
		throw IOException("Failed to construct curl request URL: %s", curl_url_strerror(result));
	}
}

string URLHandle::GetPart(CURLUPart part, unsigned int flags) const {
	return ReadPart(part, flags, false);
}

string URLHandle::ReadPart(CURLUPart part, unsigned int flags, bool distinguish_out_of_memory) const {
	char *value = nullptr;
	const auto result = curl_url_get(handle, part, &value, flags);
	unique_ptr<char, decltype(&curl_free)> owned_value(value, curl_free);
	// Missing optional parts are empty, extraction failures must not make distinct origins compare equal.
	if ((part == CURLUPART_ZONEID && result == CURLUE_NO_ZONEID) ||
	    (part == CURLUPART_QUERY && result == CURLUE_NO_QUERY)) {
		return string();
	}
	if (distinguish_out_of_memory && result == CURLUE_OUT_OF_MEMORY) {
		throw OutOfMemoryException("Failed to read curl URL component");
	}
	if (result != CURLUE_OK || !owned_value) {
		throw IOException("Failed to read curl URL component: %s", curl_url_strerror(result));
	}
	return string(owned_value.get());
}

string URLHandle::GetAuthorityURL() const {
	URLHandle authority(*this);
	for (auto part : {CURLUPART_PATH, CURLUPART_QUERY, CURLUPART_FRAGMENT}) {
		const auto result = curl_url_set(authority.Get(), part, nullptr, 0);
		if (result != CURLUE_OK) {
			throw IOException("Failed to construct httplib client URL: %s", curl_url_strerror(result));
		}
	}
	// Keep userinfo and IPv6 zones for native validation, httplib does not support them.
	return authority.GetPart(CURLUPART_URL);
}

string URLHandle::GetRequestTarget() const {
	auto target = GetPart(CURLUPART_PATH);
	const auto query = GetPart(CURLUPART_QUERY);
	if (!query.empty()) {
		target += "?" + query;
	}
	return target;
}

// Include the IPv6 zone so link-local addresses on different interfaces are distinct origins.
bool URLHandle::SameOrigin(const URLHandle &other) const {
	return StringUtil::CIEquals(ReadPart(CURLUPART_SCHEME, 0, true), other.ReadPart(CURLUPART_SCHEME, 0, true)) &&
	       StringUtil::CIEquals(ReadPart(CURLUPART_HOST, 0, true), other.ReadPart(CURLUPART_HOST, 0, true)) &&
	       ReadPart(CURLUPART_ZONEID, 0, true) == other.ReadPart(CURLUPART_ZONEID, 0, true) &&
	       ReadPart(CURLUPART_PORT, CURLU_DEFAULT_PORT, true) ==
	           other.ReadPart(CURLUPART_PORT, CURLU_DEFAULT_PORT, true);
}

CURLUcode URLHandle::ParseRedirectURL(const char *redirect_url) {
	auto result =
	    curl_url_set(handle, CURLUPART_URL, redirect_url, CURLU_PATH_AS_IS | CURLU_ALLOW_SPACE | CURLU_URLENCODE);
	if (result != CURLUE_OK) {
		return result;
	}
	const auto scheme = ReadPart(CURLUPART_SCHEME, 0, true);
	if (!StringUtil::CIEquals(scheme, "http") && !StringUtil::CIEquals(scheme, "https")) {
		return CURLUE_UNSUPPORTED_SCHEME;
	}
	return CURLUE_OK;
}

CURLUcode URLHandle::ResolveRedirectURL(const char *effective_url, const char *location) {
	auto result = ParseRedirectURL(effective_url);
	if (result == CURLUE_OK) {
		result = ParseRedirectURL(location);
	}
	return result;
}

} // namespace duckdb
