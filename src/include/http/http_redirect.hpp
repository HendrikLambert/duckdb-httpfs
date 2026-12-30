#pragma once

#include "duckdb/common/typedefs.hpp"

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

} // namespace duckdb
