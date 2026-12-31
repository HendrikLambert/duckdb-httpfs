#pragma once

#include "duckdb/common/string.hpp"
#include <curl/curl.h>

namespace duckdb {

class URLHandle {
private:
	explicit URLHandle(CURLU *handle_p);

public:
	URLHandle();
	URLHandle(const URLHandle &other);
	~URLHandle();

	URLHandle &operator=(const URLHandle &) = delete;

public:
	CURLU *Get() {
		return handle;
	}

	void SetBaseURL(const string &base_url);
	void SetRequestURL(const string &request_url, const string &request_path);
	bool SameOrigin(const URLHandle &other) const;

	// Only query and zone may be absent, all other component failures throw.
	string GetPart(CURLUPart part, unsigned int flags = 0) const;
	// Full URL with path, query and fragment cleared, retaining userinfo and IPv6 zones.
	string GetAuthorityURL() const;
	string GetRequestTarget() const;

	// Redirect parsing also permits spaces in absolute URLs.
	CURLUcode ParseRedirectURL(const char *redirect_url);
	CURLUcode ResolveRedirectURL(const char *effective_url, const char *location);

private:
	// Origin checks and redirect validation distinguish OOM from other extraction failures.
	string ReadPart(CURLUPart part, unsigned int flags, bool distinguish_out_of_memory) const;

	CURLU *handle;
};

} // namespace duckdb
