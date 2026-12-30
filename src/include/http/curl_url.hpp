#pragma once

#include "duckdb/common/string.hpp"
#include <curl/curl.h>

namespace duckdb {

class CURLURLHandle {
private:
	explicit CURLURLHandle(CURLU *handle_p);

public:
	CURLURLHandle();
	CURLURLHandle(const CURLURLHandle &other);
	~CURLURLHandle();

	CURLURLHandle &operator=(const CURLURLHandle &) = delete;

public:
	CURLU *Get() {
		return handle;
	}

private:
	CURLU *handle;
};

void SetCurlBaseURL(CURLURLHandle &url, const string &base_url);
void SetCurlRequestURL(CURLURLHandle &url, const string &request_url, const string &request_path);
bool SameCurlOrigin(CURLURLHandle &lhs, CURLURLHandle &rhs);

// Redirect parsing also permits spaces in absolute URLs.
CURLUcode ParseCurlRedirectURL(CURLURLHandle &url, const char *redirect_url);
CURLUcode ResolveCurlRedirectURL(CURLURLHandle &url, const char *effective_url, const char *location);

} // namespace duckdb
