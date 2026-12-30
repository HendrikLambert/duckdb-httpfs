#pragma once

#include "duckdb/common/typedefs.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/http/http_util.hpp"

namespace duckdb {

enum class HTTPRedirectDecision : uint8_t { DELIVER_RESPONSE, FOLLOW, LIMIT_REACHED };

// Location eligibility is determined by the provider's response-header semantics.
inline HTTPRedirectDecision DecideHTTPRedirect(uint16_t status, bool has_location, bool follow_location,
                                               idx_t redirects_followed) {
	if (!follow_location || !has_location ||
	    (status != 301 && status != 302 && status != 303 && status != 307 && status != 308)) {
		return HTTPRedirectDecision::DELIVER_RESPONSE;
	}
	static constexpr idx_t MAX_REDIRECTS = 20;
	return redirects_followed >= MAX_REDIRECTS ? HTTPRedirectDecision::LIMIT_REACHED : HTTPRedirectDecision::FOLLOW;
}

inline bool HTTPRedirectHasBody(RequestType type) {
	return type == RequestType::POST_REQUEST || type == RequestType::PUT_REQUEST || type == RequestType::PATCH_REQUEST;
}

// Use the original request type, including POST sent with a custom GET method.
inline bool HTTPRedirectSwitchesToGet(RequestType type, uint16_t status) {
	return HTTPRedirectHasBody(type) &&
	       (status == 303 || (type == RequestType::POST_REQUEST && (status == 301 || status == 302)));
}

inline bool KeepHTTPRedirectHeader(const string &name, bool at_original_origin) {
	// Like curl, scope these custom headers to the original origin, including a return there.
	return at_original_origin || !(StringUtil::CIEquals(name, "Authorization") ||
	                               StringUtil::CIEquals(name, "Cookie") || StringUtil::CIEquals(name, "Host"));
}

} // namespace duckdb
