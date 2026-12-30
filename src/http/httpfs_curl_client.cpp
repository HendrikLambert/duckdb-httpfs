#include "http/httpfs_client.hpp"
#include "http/http_state.hpp"
#include "http/http_redirect.hpp"
#include "duckdb/common/thread_annotation/thread_annotation.hpp"
#include "duckdb/logging/logger.hpp"

#define CPPHTTPLIB_OPENSSL_SUPPORT

#include <curl/curl.h>
#include <mutex>
#include "duckdb/common/exception/http_exception.hpp"

#ifndef __EMSCRIPTEN__
#include "http/httpfs_curl_client.hpp"
#endif

namespace duckdb {

struct CURLResponseHeaders {
	HTTPHeaders headers;
	HTTPHeaders trailers;

public:
	void AddHeader(string name, string value) {
		auto &fields = past_initial_header_block ? trailers : headers;
		fields.Append(std::move(name), std::move(value));
	}

	void EndInitialHeaders() {
		past_initial_header_block = true;
	}

	bool InitialHeadersComplete() const {
		return past_initial_header_block;
	}

private:
	//! The closing blank line of the initial header block has been received.
	bool past_initial_header_block = false;
};

static size_t RequestHeaderCallback(void *contents, size_t size, size_t nmemb, void *userp) {
	auto total_size = size * nmemb;
	string header(char_ptr_cast(contents), total_size);
	auto &header_collection = *static_cast<vector<CURLResponseHeaders> *>(userp);

	// Trim trailing \r\n
	if (!header.empty() && header.back() == '\n') {
		header.pop_back();
		if (!header.empty() && header.back() == '\r') {
			header.pop_back();
		}
	}

	// Each status line starts a separate response, including redirects and informational responses.
	if (header.rfind("HTTP/", 0) == 0) {
		header_collection.emplace_back();
		header_collection.back().AddHeader("__RESPONSE_STATUS__", std::move(header));
		return total_size;
	}
	if (header.empty()) {
		if (!header_collection.empty()) {
			header_collection.back().EndInitialHeaders();
		}
		return total_size;
	}

	idx_t colon_pos = header.find(':');

	if (colon_pos != string::npos) {
		if (header_collection.empty()) {
			header_collection.emplace_back();
		}
		auto name = header.substr(0, colon_pos);
		auto value = header.substr(colon_pos + 1);
		if (!value.empty() && value.front() == ' ') {
			value.erase(0, 1);
		}
		header_collection.back().AddHeader(std::move(name), std::move(value));
	}
	// TODO: log headers that don't follow the header format

	return total_size;
}

// How long a shared DNS entry may be reused. Object stores such as S3 answer with a rotating set of
// front-end addresses, and every client and every retry reuses whichever address the shared cache holds.
// Curl's default of 60 seconds keeps a stalled request on the same address for the whole minute, while a
// burst of parallel requests still resolves a host only once at this bound.
static constexpr long SHARED_DNS_CACHE_TIMEOUT_SECONDS = 5;

static std::mutex &GetCurlShareLock(curl_lock_data data) {
	static std::mutex share_locks[CURL_LOCK_DATA_LAST];
	return share_locks[data];
}

// curl acquires and releases share locks in separate callbacks.
static void CurlShareLock(CURL *, curl_lock_data data, curl_lock_access, void *) DUCKDB_NO_THREAD_SAFETY_ANALYSIS {
	GetCurlShareLock(data).lock();
}

static void CurlShareUnlock(CURL *, curl_lock_data data, void *) DUCKDB_NO_THREAD_SAFETY_ANALYSIS {
	GetCurlShareLock(data).unlock();
}

// Share DNS entries across curl clients.
static CURLSH *GetCurlDNSShare() {
	static CURLSH *share = [] {
		auto sh = curl_share_init();
		if (!sh) {
			throw OutOfMemoryException("Failed to initialize curl DNS sharing");
		}
		auto check_result = [sh](CURLSHcode result) {
			if (result != CURLSHE_OK) {
				curl_share_setopt(sh, CURLSHOPT_LOCKFUNC, nullptr);
				curl_share_setopt(sh, CURLSHOPT_UNLOCKFUNC, nullptr);
				curl_share_cleanup(sh);
				throw IOException("Failed to configure curl DNS sharing (%s)", curl_share_strerror(result));
			}
		};
		check_result(curl_share_setopt(sh, CURLSHOPT_SHARE, CURL_LOCK_DATA_DNS));
		check_result(curl_share_setopt(sh, CURLSHOPT_LOCKFUNC, CurlShareLock));
		check_result(curl_share_setopt(sh, CURLSHOPT_UNLOCKFUNC, CurlShareUnlock));
		return sh;
	}();
	return share;
}

long GetCurlMinTLSVersion() {       // NOLINT(google-runtime-int): curl option values are long
#if LIBCURL_VERSION_NUM >= 0x073600 // 7.54.0: CURL_SSLVERSION_MAX_DEFAULT available
	return CURL_SSLVERSION_TLSv1_2 | CURL_SSLVERSION_MAX_DEFAULT;
#else
	return CURL_SSLVERSION_TLSv1_2;
#endif
}

CURLHandle::CURLHandle() {
	curl = curl_easy_init();
	if (!curl) {
		throw InternalException("Failed to initialize curl");
	}
	// Avoid changing signal handlers during concurrent requests.
	SetOption(CURLOPT_NOSIGNAL, 1L);
}

CURLHandle::CURLHandle(bool use_native_ca) : CURLHandle() {
	SetOption(CURLOPT_SHARE, GetCurlDNSShare());
	SetOption(CURLOPT_DNS_CACHE_TIMEOUT, SHARED_DNS_CACHE_TIMEOUT_SECONDS);
	SetOption(CURLOPT_MAXCONNECTS, 1L);
	// Client authentication must be explicit, not selected automatically from the OS certificate store.
	SetOption(CURLOPT_SSL_OPTIONS, use_native_ca ? CURLSSLOPT_NATIVE_CA : 0L);
	SetOption(CURLOPT_PATH_AS_IS, 1L);
	// The default curl/OpenSSL floor still permits TLS 1.0/1.1, so pin a 1.2 minimum.
	SetOption(CURLOPT_SSLVERSION, GetCurlMinTLSVersion());
#if LIBCURL_VERSION_NUM >= 0x073400 // 7.52.0: CURLOPT_PROXY_SSLVERSION available
	SetOption(CURLOPT_PROXY_SSLVERSION, GetCurlMinTLSVersion());
#endif
	// only the protocols httpfs speaks, whatever the library was built with
	SetOption(CURLOPT_PROTOCOLS_STR, "http,https");
	SetOption(CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
}

CURLHandle::~CURLHandle() {
	curl_easy_cleanup(curl);
}

uint16_t CURLHandle::GetResponseCode() {
	long response_code = 0; // NOLINT(google-runtime-int): required by curl_easy_getinfo
	auto result = curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response_code);
	if (result != CURLE_OK) {
		throw IOException("Failed to read curl response status: %s", curl_easy_strerror(result));
	}
	return NumericCast<uint16_t>(response_code);
}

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

static bool CurlRetainsInformationalLocation() {
	// Since 8.17, curl also accepts Location on informational responses.
	static const bool retains_location = [] {
		auto version = curl_version_info(CURLVERSION_NOW);
		return version && version->version_num >= CURL_VERSION_BITS(8, 17, 0);
	}();
	return retains_location;
}

// A redirect that drops the body must also drop these body headers.
static bool IsBodyHeader(const string &name) {
	return StringUtil::CIEquals(name, "Content-Length") || StringUtil::CIEquals(name, "Content-Type") ||
	       StringUtil::CIEquals(name, "Content-MD5") || StringUtil::CIEquals(name, "x-amz-content-sha256") ||
	       StringUtil::CIStartsWith(name, "x-amz-checksum-");
}

// Headers that carry credentials; a redirect to another origin must not receive them.
static bool IsCredentialHeader(const string &name) {
	return StringUtil::CIEquals(name, "Authorization") || StringUtil::CIEquals(name, "Proxy-Authorization") ||
	       StringUtil::CIEquals(name, "Cookie");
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
static bool SameOrigin(CURLURLHandle &lhs, CURLURLHandle &rhs) {
	return StringUtil::CIEquals(GetURLPart(lhs, CURLUPART_SCHEME), GetURLPart(rhs, CURLUPART_SCHEME)) &&
	       StringUtil::CIEquals(GetURLPart(lhs, CURLUPART_HOST), GetURLPart(rhs, CURLUPART_HOST)) &&
	       GetURLPart(lhs, CURLUPART_ZONEID) == GetURLPart(rhs, CURLUPART_ZONEID) &&
	       GetURLPart(lhs, CURLUPART_PORT, CURLU_DEFAULT_PORT) == GetURLPart(rhs, CURLUPART_PORT, CURLU_DEFAULT_PORT);
}

static CURLcode ParseRedirectURL(CURLURLHandle &url, const char *redirect_url) {
	auto result =
	    curl_url_set(url.Get(), CURLUPART_URL, redirect_url, CURLU_PATH_AS_IS | CURLU_ALLOW_SPACE | CURLU_URLENCODE);
	if (result != CURLUE_OK) {
		// Return URL failures through core's retry and error policy, like failed transfers.
		return result == CURLUE_UNSUPPORTED_SCHEME ? CURLE_UNSUPPORTED_PROTOCOL
		       : result == CURLUE_OUT_OF_MEMORY    ? CURLE_OUT_OF_MEMORY
		                                           : CURLE_URL_MALFORMAT;
	}
	const auto scheme = GetURLPart(url, CURLUPART_SCHEME);
	if (!StringUtil::CIEquals(scheme, "http") && !StringUtil::CIEquals(scheme, "https")) {
		return CURLE_UNSUPPORTED_PROTOCOL;
	}
	return CURLE_OK;
}

static bool TryReadCurlHeaderToken(CURL *curl, const char *name, const char *token, bool &found) {
	found = false;
	for (idx_t index = 0;; index++) {
		curl_header *header = nullptr;
		const auto result = curl_easy_header(curl, name, index, CURLH_HEADER, -1, &header);
		if (result == CURLHE_MISSING && index == 0) {
			return true;
		}
		if (result != CURLHE_OK || !header || !header->value) {
			return false;
		}
		for (const auto &value : StringUtil::Split(header->value, ',')) {
			const auto first = value.find_first_not_of(" \t");
			if (first != string::npos) {
				const auto last = value.find_last_not_of(" \t");
				found = found || StringUtil::CIEquals(value.substr(first, last - first + 1), token);
			}
		}
		if (index + 1 == header->amount) {
			return true;
		}
	}
}

struct CURLGlobalState {
	annotated_mutex lock;
	idx_t client_count DUCKDB_GUARDED_BY(lock) = 0;
};

static CURLGlobalState &GetCURLGlobalState() {
	static CURLGlobalState state;
	return state;
}

class HTTPFSCurlClient : public HTTPClient {
private:
	struct ClientConfigurator {
		static void Configure(HTTPFSCurlClient &client, HTTPFSParams &params) {
			client.state = params.state;
			InitializeHandle(client, params);
			ConfigureCredentials(client, params);
			ConfigureConnection(client, params);
			ConfigureRequestDefaults(client, params);
			ConfigureProxy(client, params);
		}

	private:
		static void InitializeHandle(HTTPFSCurlClient &client, const HTTPFSParams &params) {
			const auto reuse_domain = params.GetTransportReuseDomain();
			if (client.curl && client.transport_reuse_domain.IsValid() &&
			    client.transport_reuse_domain.GetIndex() == reuse_domain) {
				return;
			}
			HTTPFSCurlClient::InitCurlGlobal();
			client.curl = make_uniq<CURLHandle>(params.ca_cert_file.empty());
			client.transport_reuse_domain = reuse_domain;
			client.ca_cert_bundle.reset();
			if (!params.VerifyServerCertificate()) {
				return;
			}
			auto &http_util = params.http_util.Cast<HTTPFSUtil>();
			if (HTTPFSUtil::IsSecureConnection(client.GetBaseUrl())) {
				client.ca_cert_bundle = http_util.GetCertificateBundle(params.ca_cert_file);
				return;
			}
			// an http request can be redirected to https, which needs the bundle - but a plain http request does not
			try {
				client.ca_cert_bundle = http_util.GetCertificateBundle(params.ca_cert_file);
			} catch (std::exception &) {
				client.ca_cert_bundle.reset();
			}
		}

		static void ConfigureCredentials(HTTPFSCurlClient &client, const HTTPFSParams &params) {
			client.bearer_token = params.bearer_token;
			client.RestoreCredentialOptions();
			// the bundle is handed over as bytes: the library never opens a file itself
			client.curl->SetOption(CURLOPT_CAINFO, nullptr);
			if (client.ca_cert_bundle) {
				curl_blob blob;
				blob.data = reinterpret_cast<void *>(const_cast<char *>(client.ca_cert_bundle->data()));
				blob.len = client.ca_cert_bundle->size();
				blob.flags = CURL_BLOB_NOCOPY;
				client.curl->SetOption(CURLOPT_CAINFO_BLOB, &blob);
			} else {
				client.curl->SetOption(CURLOPT_CAINFO_BLOB, nullptr);
			}
		}

		static void ConfigureConnection(HTTPFSCurlClient &client, const HTTPFSParams &params) {
			client.curl->SetOption(CURLOPT_FORBID_REUSE, params.keep_alive ? 0L : 1L);
			const bool verify_ssl = params.VerifyServerCertificate();
			client.curl->SetOption(CURLOPT_SSL_VERIFYPEER, verify_ssl ? 1L : 0L);
			client.curl->SetOption(CURLOPT_SSL_VERIFYHOST, verify_ssl ? 2L : 0L);
		}

		static void ConfigureRequestDefaults(HTTPFSCurlClient &client, const HTTPFSParams &params) {
			client.curl->SetOption(CURLOPT_CONNECTTIMEOUT, params.timeout);
			client.curl->SetOption(CURLOPT_TIMEOUT, 0L);
			client.curl->SetOption(CURLOPT_LOW_SPEED_LIMIT, 1024L);
			client.curl->SetOption(CURLOPT_LOW_SPEED_TIME, params.timeout);
			client.curl->SetOption(CURLOPT_ACCEPT_ENCODING, nullptr);
			client.follow_location = params.follow_location;
			client.curl->SetOption(CURLOPT_FOLLOWLOCATION, 0L);
			client.curl->SetOption(CURLOPT_SUPPRESS_CONNECT_HEADERS, 1L);
		}

		static void ConfigureProxy(HTTPFSCurlClient &client, const HTTPFSParams &params) {
			client.curl->SetOption(CURLOPT_PROXY, nullptr);
			client.curl->SetOption(CURLOPT_PROXYUSERNAME, nullptr);
			client.curl->SetOption(CURLOPT_PROXYPASSWORD, nullptr);
			if (params.http_proxy.empty()) {
				return;
			}
			client.curl->SetOption(CURLOPT_PROXY,
			                       StringUtil::Format("%s:%d", params.http_proxy, params.http_proxy_port).c_str());
			if (!params.http_proxy_username.empty()) {
				client.curl->SetOption(CURLOPT_PROXYUSERNAME, params.http_proxy_username.c_str());
				client.curl->SetOption(CURLOPT_PROXYPASSWORD, params.http_proxy_password.c_str());
			}
		}
	};

	class ResponseTransferState {
	private:
		// Tracks callback delivery and consumer STOP.
		enum class DeliveryState : uint8_t { AWAITING_HEADERS, BODY, STOPPED };

		// Tracks whether the explicit redirect loop must withhold a response from core.
		enum class RedirectState : uint8_t {
			//! Following is disabled.
			DISABLED,
			//! An eligible redirect exhausted the hop budget, deliver this response normally.
			LIMIT_REACHED,
			//! Inspect the next header block without carrying a Location from the previous one.
			CHECK_RESPONSE,
			//! A preceding 1xx supplied Location, which a later 3xx may use without its own.
			//! Matches curl's Location handling since 8.17.
			HAVE_INFORMATIONAL_LOCATION,
			//! Drain this intermediate response without publishing it to core.
			DISCARD_RESPONSE,
			//! The closing header callback aborted an intermediate response on a closing connection.
			STOPPED_EARLY
		};

	public:
		ResponseTransferState(HTTPFSCurlClient &client_p, BaseRequest &request_p)
		    : client(client_p), request(request_p) {
			try {
				client.curl->SetOption(CURLOPT_HEADERFUNCTION, HeaderCallback);
				client.curl->SetOption(CURLOPT_HEADERDATA, this);
				client.curl->SetOption(CURLOPT_WRITEFUNCTION, WriteCallback);
				client.curl->SetOption(CURLOPT_WRITEDATA, this);
			} catch (...) {
				// Discard a handle that may retain callbacks to this incomplete transfer.
				client.curl.reset();
				throw;
			}
		}

		~ResponseTransferState() {
			try {
				// Every perform installs transfer callbacks before using the handle again.
				client.curl->SetOption(CURLOPT_HEADERFUNCTION, nullptr);
				client.curl->SetOption(CURLOPT_HEADERDATA, nullptr);
				client.curl->SetOption(CURLOPT_WRITEFUNCTION, nullptr);
				client.curl->SetOption(CURLOPT_WRITEDATA, nullptr);
			} catch (...) {
				// Cleanup must not throw or leave callbacks pointing to this destroyed transfer.
				client.curl.reset();
			}
		}

	public:
		void SetRedirectContext(idx_t redirects_followed_p) {
			redirects_followed = redirects_followed_p;
			redirect_state = client.follow_location ? RedirectState::CHECK_RESPONSE : RedirectState::DISABLED;
		}

		bool ShouldFollowRedirect(CURLcode result) const {
			return !parsing_error && ((result == CURLE_OK && redirect_state == RedirectState::DISCARD_RESPONSE) ||
			                          (result == CURLE_WRITE_ERROR && redirect_state == RedirectState::STOPPED_EARLY));
		}

		bool ResolveRedirectURL(CURLURLHandle &url, CURLcode &result) {
			if (redirect_state != RedirectState::STOPPED_EARLY) {
				char *redirect_url = nullptr;
				if (curl_easy_getinfo(*client.curl, CURLINFO_REDIRECT_URL, &redirect_url) != CURLE_OK ||
				    !redirect_url) {
					return false;
				}
				result = ParseRedirectURL(url, redirect_url);
				return result == CURLE_OK;
			}

			// Header aborts leave REDIRECT_URL unset. Resolve curl's retained Location against the effective URL.
			curl_header *header = nullptr;
			if (curl_easy_header(*client.curl, "Location", 0, CURLH_HEADER, -1, &header) != CURLHE_OK || !header ||
			    !header->value || !header->value[0] || header->amount != 1) {
				return false;
			}
			const string location = header->value;
			char *effective_url = nullptr;
			if (curl_easy_getinfo(*client.curl, CURLINFO_EFFECTIVE_URL, &effective_url) != CURLE_OK || !effective_url) {
				return false;
			}
			// Keep lookup failures as transfer errors, never turn an aborted 3xx into terminal success.
			result = ParseRedirectURL(url, effective_url);
			if (result == CURLE_OK) {
				result = ParseRedirectURL(url, location.c_str());
			}
			return result == CURLE_OK;
		}

		unique_ptr<HTTPResponse> Finish(CURLcode result) {
			response_code = client.curl->GetResponseCode();
			RecordMetrics();
			if (parsing_error) {
				std::rethrow_exception(parsing_error);
			}
			if (result == CURLE_OK && delivery_state == DeliveryState::AWAITING_HEADERS && response_code != 0) {
				StartResponse();
			}
			// Normalize intentional STOP for core without treating an aborted native transfer as complete.
			const auto error_result =
			    delivery_state == DeliveryState::STOPPED && result == CURLE_WRITE_ERROR ? CURLE_OK : result;
			auto response = request.FinalizeResponse(client.ClassifyRequestError(error_result, response_code),
			                                         client.GetRequestErrorMessage(error_result, response_code));
			// A followed intermediate response must not contribute trailers to the returned response.
			if (result == CURLE_OK && selected_response.IsValid() &&
			    selected_response.GetIndex() + 1 == header_collection.size()) {
				AppendResponseTrailers(*response, selected_response.GetIndex());
			}
			if (delivery_state == DeliveryState::AWAITING_HEADERS) {
				// Preserve a received status even if the transfer failed before completing its headers.
				response->status = HTTPUtil::ToStatusCode(response_code);
			}
			return response;
		}

	private:
		static size_t HeaderCallback(void *contents, size_t size, size_t nmemb, void *userp) {
			auto &state = *static_cast<ResponseTransferState *>(userp);
			try {
				auto &headers = state.header_collection;
				const bool initial_end = state.IsEndOfHeaders(contents, size * nmemb) && !headers.empty() &&
				                         !headers.back().InitialHeadersComplete();
				const auto total_size = RequestHeaderCallback(contents, size, nmemb, static_cast<void *>(&headers));
				if (total_size != 0 && initial_end && state.delivery_state == DeliveryState::AWAITING_HEADERS) {
					state.UpdateRedirectState();
					if (state.CanStopRedirectEarly()) {
						state.redirect_state = RedirectState::STOPPED_EARLY;
						return 0;
					}
					if (state.redirect_state != RedirectState::DISCARD_RESPONSE && state.CanDeliverHeadersEarly()) {
						state.StartResponse();
					}
				}
				return state.delivery_state == DeliveryState::STOPPED ? 0 : total_size;
			} catch (...) {
				state.parsing_error = std::current_exception();
				return 0;
			}
		}

		static size_t WriteCallback(void *contents, size_t size, size_t nmemb, void *userp) {
			auto &state = *static_cast<ResponseTransferState *>(userp);
			const auto total_size = size * nmemb;
			try {
				return state.Write(contents, total_size);
			} catch (...) {
				state.parsing_error = std::current_exception();
				return 0;
			}
		}

		static bool IsEndOfHeaders(void *contents, idx_t size) {
			auto header = const_char_ptr_cast(contents);
			return (size == 2 && header[0] == '\r' && header[1] == '\n') || (size == 1 && header[0] == '\n');
		}

		size_t Write(void *contents, idx_t size) {
			if (size == 0 || redirect_state == RedirectState::DISCARD_RESPONSE) {
				// Drain intermediate responses without buffering or counting them as delivered content.
				return size;
			}
			// Count received bytes even if the pending headers stop content delivery.
			bytes_received += size;
			if (delivery_state == DeliveryState::AWAITING_HEADERS) {
				StartResponse();
			}
			if (delivery_state != DeliveryState::BODY) {
				return delivery_state == DeliveryState::STOPPED ? 0 : size;
			}
			if (!request.OnResponseContent(const_data_ptr_cast(contents), size)) {
				delivery_state = DeliveryState::STOPPED;
			}
			return delivery_state == DeliveryState::STOPPED ? 0 : size;
		}

		void UpdateRedirectState() {
			if (redirect_state == RedirectState::DISABLED) {
				return;
			}
			const auto status = client.curl->GetResponseCode();
			// Only informational blocks carry Location forward, a native resend starts fresh.
			bool has_location = redirect_state == RedirectState::HAVE_INFORMATIONAL_LOCATION;

			// Only initial Location fields qualify, a trailer must not turn a terminal response into a redirect.
			for (const auto &header : header_collection.back().headers) {
				if (!StringUtil::CIEquals(header.first, "Location")) {
					continue;
				}
				const auto first = header.second.find_first_not_of(" \t");
				const auto end = header.second.find_first_of("\r\n");
				if (first != string::npos && (end == string::npos || first < end)) {
					has_location = true;
					break;
				}
			}

			if (has_location && status >= 100 && status < 200 && CurlRetainsInformationalLocation()) {
				redirect_state = RedirectState::HAVE_INFORMATIONAL_LOCATION;
				return;
			}
			switch (DecideHTTPRedirect(status, has_location, client.follow_location, redirects_followed)) {
			case HTTPRedirectDecision::FOLLOW:
				redirect_state = RedirectState::DISCARD_RESPONSE;
				break;
			case HTTPRedirectDecision::LIMIT_REACHED:
				redirect_state = RedirectState::LIMIT_REACHED;
				break;
			case HTTPRedirectDecision::DELIVER_RESPONSE:
				redirect_state = RedirectState::CHECK_RESPONSE;
				break;
			}
		}

		bool CanDeliverHeadersEarly() {
			// Range readers need successful headers before body data.
			// Curl may handle other responses internally, so wait for content or successful completion.
			auto status = client.curl->GetResponseCode();
			return status >= 200 && status < 300;
		}

		// A conservative HTTP/1.x subset, curl does not expose its native connection-close flag.
		bool CanStopRedirectEarly() {
			if (redirect_state != RedirectState::DISCARD_RESPONSE || request.type == RequestType::HEAD_REQUEST ||
			    header_collection.empty() || !header_collection.back().InitialHeadersComplete()) {
				return false;
			}
			long version = 0; // NOLINT(google-runtime-int): required by curl_easy_getinfo
			curl_off_t content_length = 0;
			if (curl_easy_getinfo(*client.curl, CURLINFO_HTTP_VERSION, &version) != CURLE_OK ||
			    (version != CURL_HTTP_VERSION_1_0 && version != CURL_HTTP_VERSION_1_1) ||
			    curl_easy_getinfo(*client.curl, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &content_length) != CURLE_OK ||
			    content_length == 0) {
				return false;
			}
			// Curl accounts for the final blank line after this callback. Leave large headers to that native check.
			// This is an optimization cap, not a response acceptance limit or a public curl guarantee.
			long header_size = 0; // NOLINT(google-runtime-int): required by curl_easy_getinfo
			if (curl_easy_getinfo(*client.curl, CURLINFO_HEADER_SIZE, &header_size) != CURLE_OK || header_size < 0 ||
			    header_size >= 64 * 1024) {
				return false;
			}

			curl_header *header = nullptr;
			// Proxy connection overrides and informational Location retention need curl's normal completion path.
			if (curl_easy_header(*client.curl, "Proxy-Connection", 0, CURLH_HEADER, -1, &header) != CURLHE_MISSING ||
			    (CurlRetainsInformationalLocation() &&
			     curl_easy_header(*client.curl, "Location", 0, CURLH_1XX, -1, &header) != CURLHE_MISSING)) {
				return false;
			}
			// Multiple Location fields can differ from curl's retained redirect target, so drain those too.
			if (curl_easy_header(*client.curl, "Location", 0, CURLH_HEADER, -1, &header) != CURLHE_OK || !header ||
			    !header->value || !header->value[0] || header->amount != 1) {
				return false;
			}
			char *effective_url = nullptr;
			if (curl_easy_getinfo(*client.curl, CURLINFO_EFFECTIVE_URL, &effective_url) != CURLE_OK || !effective_url) {
				return false;
			}

			if (version == CURL_HTTP_VERSION_1_0) {
				// Curl accepts some malformed keep-alive fields, leave explicit policies other than plain close to it.
				const auto result = curl_easy_header(*client.curl, "Connection", 0, CURLH_HEADER, -1, &header);
				return result == CURLHE_MISSING || (result == CURLHE_OK && header && header->amount == 1 &&
				                                    header->value && StringUtil::CIEquals(header->value, "close"));
			}
			bool close = false;
			bool chunked = false;
			if (!TryReadCurlHeaderToken(*client.curl, "Connection", "close", close) ||
			    !TryReadCurlHeaderToken(*client.curl, "Transfer-Encoding", "chunked", chunked)) {
				return false;
			}
			// FORBID_REUSE is not curl's native connection-close state and must not enable this optimization.
			return close || (content_length < 0 && !chunked);
		}

		void StartResponse() {
			response_code = client.curl->GetResponseCode();
			if (!header_collection.empty()) {
				selected_response = header_collection.size() - 1;
			}
			delivery_state =
			    request.OnResponseHeaders(CreateResponseMetadata()) ? DeliveryState::BODY : DeliveryState::STOPPED;
		}

		unique_ptr<HTTPResponse> CreateResponseMetadata() {
			auto status_code = HTTPUtil::ToStatusCode(response_code);
			auto response = make_uniq<HTTPResponse>(status_code);
			response->message = HTTPUtil::GetStatusMessage(status_code);
			if (!header_collection.empty()) {
				response->headers = header_collection.back().headers;
				// We should not return __RESPONSE_STATUS__ to the user. It's only there for debugging.
				response->headers.RemoveAll("__RESPONSE_STATUS__");
			}
			return response;
		}

		void AppendResponseTrailers(HTTPResponse &response, idx_t response_index) {
			// Keep trailers combined with headers for existing consumers.
			for (const auto &header : header_collection[response_index].trailers) {
				if (!StringUtil::CIEquals(header.first, "__RESPONSE_STATUS__")) {
					response.headers.Append(header.first, header.second);
				}
			}
		}

		void RecordMetrics() {
			request.bytes_received = bytes_received;
			double starttransfer_seconds = 0;
			if (curl_easy_getinfo(*client.curl, CURLINFO_STARTTRANSFER_TIME, &starttransfer_seconds) == CURLE_OK &&
			    starttransfer_seconds > 0) {
				request.have_time_to_fst_byte = true;
				request.time_to_fst_byte_sec = starttransfer_seconds;
			}

			if (client.state) {
				client.state->RecordBytesReceived(bytes_received);
			}
		}

	private:
		HTTPFSCurlClient &client;
		BaseRequest &request;
		uint16_t response_code = 0;
		vector<CURLResponseHeaders> header_collection;
		//! Retain metadata parsing failures until curl unwinds, core owns consumer exceptions.
		std::exception_ptr parsing_error;
		idx_t bytes_received = 0;
		//! The header block delivered to core, not a later block from a followed response.
		optional_idx selected_response;
		idx_t redirects_followed = 0;
		RedirectState redirect_state = RedirectState::DISABLED;
		DeliveryState delivery_state = DeliveryState::AWAITING_HEADERS;
	};

public:
	HTTPFSCurlClient(HTTPFSParams &http_params, const string &proto_host_port) : HTTPClient(proto_host_port) {
		auto result = curl_url_set(curl_base_url.Get(), CURLUPART_URL, proto_host_port.c_str(), 0);
		if (result != CURLUE_OK) {
			throw IOException("Failed to initialize curl URL: %s", curl_url_strerror(result));
		}
		Initialize(http_params);
	}
	~HTTPFSCurlClient() override {
		DestroyCurlGlobal();
	}

public:
	void Initialize(HTTPParams &http_p) override {
		auto &http_params = http_p.Cast<HTTPFSParams>();
		http_params.PrepareTransportReuseDomain();
		if (CanReuse(http_params) &&
		    http_params.http_util.GetTransportReusePolicy() == HTTPTransportReusePolicy::SHARED && http_params.logger &&
		    http_params.logger->ShouldLog(HTTPFSInfoLogType::NAME, HTTPFSInfoLogType::LEVEL)) {
			http_params.logger->WriteLog(HTTPFSInfoLogType::NAME, HTTPFSInfoLogType::LEVEL,
			                             HTTPFSInfoLogType::ConstructLogMessage("connection_cache_hit", GetBaseUrl()));
		}
		ClientConfigurator::Configure(*this, http_params);
	}

	bool CanReuse(const HTTPParams &http_p) const override {
		auto &http_params = http_p.Cast<HTTPFSParams>();
		return curl && http_params.CanReuseTransport() && transport_reuse_domain.IsValid() &&
		       transport_reuse_domain.GetIndex() == http_params.GetTransportReuseDomain();
	}
	static void AddUserAgentIfAvailable(HTTPFSParams &http_params, HTTPHeaders &header_map) {
		if (!http_params.user_agent.empty()) {
			header_map.InsertIfAbsent("User-Agent", http_params.user_agent);
		}
	}

	unique_ptr<HTTPResponse> Get(GetRequestInfo &info) override {
		AddUserAgentIfAvailable(info.params.Cast<HTTPFSParams>(), info.headers);
		EnsureReady();
		if (state) {
			state->RecordRequest(RequestType::GET_REQUEST);
		}

		auto curl_headers = TransformHeadersCurl(info.headers);

		{
			CURLURLHandle url(curl_base_url);
			SetRequestURL(url, info.url, info.path);
			RequestOptionsGuard request_options(*this);
			curl->SetOption(CURLOPT_NOBODY, 0L);
			curl->SetOption(CURLOPT_HTTPGET, 1L);
			curl->SetOption(CURLOPT_URL, nullptr);
			curl->SetOption(CURLOPT_CURLU, url.Get());
			curl->SetOption(CURLOPT_HTTPHEADER, curl_headers.Get());
			return ExecuteRequest(info, url);
		}
	}

	unique_ptr<HTTPResponse> Put(PutRequestInfo &info) override {
		return SendBodyRequest("PUT", info, info.buffer_in, info.buffer_in_len, info.content_type);
	}

	unique_ptr<HTTPResponse> Head(HeadRequestInfo &info) override {
		AddUserAgentIfAvailable(info.params.Cast<HTTPFSParams>(), info.headers);
		EnsureReady();
		if (state) {
			state->RecordRequest(RequestType::HEAD_REQUEST);
		}

		auto curl_headers = TransformHeadersCurl(info.headers);
		// transform parameters

		{
			CURLURLHandle url(curl_base_url);
			SetRequestURL(url, info.url, info.path);
			RequestOptionsGuard request_options(*this);
			// Perform HEAD request instead of GET
			curl->SetOption(CURLOPT_NOBODY, 1L);
			curl->SetOption(CURLOPT_HTTPGET, 0L);

			curl->SetOption(CURLOPT_URL, nullptr);
			curl->SetOption(CURLOPT_CURLU, url.Get());

			// Add headers if any
			curl->SetOption(CURLOPT_HTTPHEADER, curl_headers.Get());

			return ExecuteRequest(info, url);
		}
	}

	unique_ptr<HTTPResponse> Delete(DeleteRequestInfo &info) override {
		AddUserAgentIfAvailable(info.params.Cast<HTTPFSParams>(), info.headers);
		EnsureReady();
		if (state) {
			state->RecordRequest(RequestType::DELETE_REQUEST);
		}
		auto curl_headers = TransformHeadersCurl(info.headers);
		// transform parameters

		{
			CURLURLHandle url(curl_base_url);
			SetRequestURL(url, info.url, info.path);
			RequestOptionsGuard request_options(*this);

			curl->SetOption(CURLOPT_URL, nullptr);
			curl->SetOption(CURLOPT_CURLU, url.Get());

			// Set DELETE request method
			curl->SetOption(CURLOPT_CUSTOMREQUEST, "DELETE");

			// Add headers if any
			curl->SetOption(CURLOPT_HTTPHEADER, curl_headers.Get());

			return ExecuteRequest(info, url);
		}
	}

	unique_ptr<HTTPResponse> Options(OptionsRequestInfo &info) override {
		EnsureReady();
		if (state) {
			state->RecordRequest(RequestType::OPTIONS_REQUEST);
		}
		auto curl_headers = TransformHeadersCurl(info.headers);

		{
			CURLURLHandle url(curl_base_url);
			SetRequestURL(url, info.url, info.path);
			RequestOptionsGuard request_options(*this);

			curl->SetOption(CURLOPT_URL, nullptr);
			curl->SetOption(CURLOPT_CURLU, url.Get());
			curl->SetOption(CURLOPT_CUSTOMREQUEST, "OPTIONS");

			curl->SetOption(CURLOPT_HTTPHEADER, curl_headers.Get());

			return ExecuteRequest(info, url);
		}
	}

	unique_ptr<HTTPResponse> Patch(PatchRequestInfo &info) override {
		// PatchRequestInfo borrows its body: buffer_in must stay alive until this synchronous request returns.
		return SendBodyRequest("PATCH", info, info.buffer_in, info.buffer_in_len, info.content_type);
	}

	unique_ptr<HTTPResponse> Post(PostRequestInfo &info) override {
		AddUserAgentIfAvailable(info.params.Cast<HTTPFSParams>(), info.headers);
		EnsureReady();
		if (state) {
			state->RecordRequest(RequestType::POST_REQUEST);
			state->RecordBytesSent(info.buffer_in_len);
		}

		auto curl_headers = TransformHeadersCurl(info.headers);
		if (!info.headers.HasHeader("Content-Type")) {
			const string content_type = "Content-Type: application/octet-stream";
			curl_headers.Add(content_type.c_str());
		}
		// transform parameters

		{
			CURLURLHandle url(curl_base_url);
			SetRequestURL(url, info.url, info.path);
			RequestOptionsGuard request_options(*this);

			curl->SetOption(CURLOPT_URL, nullptr);
			curl->SetOption(CURLOPT_CURLU, url.Get());
			if (info.send_post_as_get_request) {
				curl->SetOption(CURLOPT_CUSTOMREQUEST, "GET");
			} else {
				curl->SetOption(CURLOPT_POST, 1L);
			}
			// Set POST body
			curl->SetOption(CURLOPT_POSTFIELDS, const_char_ptr_cast(info.buffer_in));
			curl->SetOption(CURLOPT_POSTFIELDSIZE_LARGE, NumericCast<curl_off_t>(info.buffer_in_len));

			// Add headers if any
			curl->SetOption(CURLOPT_HTTPHEADER, curl_headers.Get());

			return ExecuteRequest(info, url, "application/octet-stream");
		}
	}

	void Cleanup() override {
		state = nullptr;
		try {
			if (curl) {
				curl->SetOption(CURLOPT_CURLU, nullptr);
				curl->SetOption(CURLOPT_URL, nullptr);
				curl->SetOption(CURLOPT_HTTPHEADER, nullptr);
				curl->SetOption(CURLOPT_POSTFIELDS, nullptr);
				curl->SetOption(CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(0));
				curl->SetOption(CURLOPT_CUSTOMREQUEST, nullptr);
				// Clearing POSTFIELDS selects POST, so restore a bodyless default before reuse.
				curl->SetOption(CURLOPT_HTTPGET, 1L);
				curl->SetOption(CURLOPT_HEADERFUNCTION, nullptr);
				curl->SetOption(CURLOPT_HEADERDATA, nullptr);
				curl->SetOption(CURLOPT_WRITEFUNCTION, nullptr);
				curl->SetOption(CURLOPT_WRITEDATA, nullptr);
				curl->SetOption(CURLOPT_XOAUTH2_BEARER, nullptr);
				curl->SetOption(CURLOPT_HTTPAUTH, CURLAUTH_NONE);
				curl->SetOption(CURLOPT_CAINFO, nullptr);
				curl->SetOption(CURLOPT_CAINFO_BLOB, nullptr);
				curl->SetOption(CURLOPT_PROXY, nullptr);
				curl->SetOption(CURLOPT_PROXYUSERNAME, nullptr);
				curl->SetOption(CURLOPT_PROXYPASSWORD, nullptr);
			}
		} catch (...) {
			curl.reset();
			throw;
		}
	}

private:
	// Release borrowed request data and restore authentication even when a request throws.
	class RequestOptionsGuard {
	public:
		explicit RequestOptionsGuard(HTTPFSCurlClient &client_p) : client(client_p) {
		}
		~RequestOptionsGuard() {
			if (!client.curl) {
				return;
			}
			try {
				client.curl->SetOption(CURLOPT_CURLU, nullptr);
				client.curl->SetOption(CURLOPT_URL, nullptr);
				client.curl->SetOption(CURLOPT_CUSTOMREQUEST, nullptr);
				client.curl->SetOption(CURLOPT_POSTFIELDS, nullptr);
				client.curl->SetOption(CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(0));
				client.curl->SetOption(CURLOPT_HTTPHEADER, nullptr);
				client.curl->SetOption(CURLOPT_POST, 0L);
				// Clearing POSTFIELDS selects POST, so restore a bodyless default before reuse.
				client.curl->SetOption(CURLOPT_HTTPGET, 1L);
				client.RestoreCredentialOptions();
			} catch (...) {
				// Cleanup must not throw, a handle with lingering options cannot be pooled.
				client.curl.reset();
			}
		}

	private:
		HTTPFSCurlClient &client;
	};

	// Shared PUT/PATCH mechanics; the verb-specific entry points stay explicit.
	unique_ptr<HTTPResponse> SendBodyRequest(const char *verb, BaseRequest &info, const_data_ptr_t buffer_in,
	                                         idx_t buffer_in_len, const string &content_type) {
		auto &params = info.params.Cast<HTTPFSParams>();
		AddUserAgentIfAvailable(params, info.headers);
		EnsureReady();
		if (state) {
			state->RecordRequest(info.type);
			state->RecordBytesSent(buffer_in_len);
		}

		auto curl_headers = TransformHeadersCurl(info.headers);
		if (!info.headers.HasHeader("Content-Type")) {
			curl_headers.Add("Content-Type: " + content_type);
		}

		{
			CURLURLHandle url(curl_base_url);
			SetRequestURL(url, info.url, info.path);
			RequestOptionsGuard request_options(*this);

			curl->SetOption(CURLOPT_URL, nullptr);
			curl->SetOption(CURLOPT_CURLU, url.Get());
			curl->SetOption(CURLOPT_CUSTOMREQUEST, verb);
			// The body is borrowed from the caller until the request returns.
			curl->SetOption(CURLOPT_POSTFIELDS, const_char_ptr_cast(buffer_in));
			curl->SetOption(CURLOPT_POSTFIELDSIZE_LARGE, NumericCast<curl_off_t>(buffer_in_len));
			curl->SetOption(CURLOPT_HTTPHEADER, curl_headers.Get());

			return ExecuteRequest(info, url, content_type);
		}
	}

	// Follow redirects here so every method uses the same status, header and origin policy.
	// Curl still owns authentication resends and 417 handling within each transfer.
	unique_ptr<HTTPResponse> ExecuteRequest(BaseRequest &info, CURLURLHandle &origin_url,
	                                        const string &content_type = string()) {
		unique_ptr<CURLURLHandle> hop_url;
		CURLRequestHeaders hop_headers;
		// Detach callbacks before cleanup can discard the handle, then release borrowed hop data.
		RequestOptionsGuard request_options(*this);
		ResponseTransferState transfer(*this, info);
		const bool is_post = info.type == RequestType::POST_REQUEST;
		const bool has_body =
		    is_post || info.type == RequestType::PUT_REQUEST || info.type == RequestType::PATCH_REQUEST;
		bool as_get = false;
		bool cross_origin = false;
		bool at_origin = true;
		CURLcode res;
		for (idx_t hop = 0;; hop++) {
			transfer.SetRedirectContext(hop);
			res = curl->Execute();
			if (!transfer.ShouldFollowRedirect(res)) {
				break;
			}
			const auto response_code = curl->GetResponseCode();
			const bool switch_to_get =
			    has_body && (response_code == 303 || (is_post && (response_code == 301 || response_code == 302)));
			auto next_url = make_uniq<CURLURLHandle>();
			if (!transfer.ResolveRedirectURL(*next_url, res)) {
				break;
			}
			// Once stripped, HTTP credentials stay absent even on a return to the original origin.
			const bool next_at_origin = SameOrigin(origin_url, *next_url);
			const bool next_cross_origin = cross_origin || !next_at_origin;
			const bool next_as_get = as_get || switch_to_get;
			if (next_cross_origin && !cross_origin) {
				// bearer auth is handle state, not a replayed header: silence it for the remaining hops
				curl->SetOption(CURLOPT_XOAUTH2_BEARER, nullptr);
				curl->SetOption(CURLOPT_HTTPAUTH, CURLAUTH_NONE);
			}
			if (next_as_get && !as_get) {
				curl->SetOption(CURLOPT_CUSTOMREQUEST, nullptr);
				curl->SetOption(CURLOPT_POSTFIELDS, nullptr);
				curl->SetOption(CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(0));
				// Clearing POSTFIELDS selects POST, so pick GET explicitly.
				curl->SetOption(CURLOPT_HTTPGET, 1L);
			}
			if (next_as_get != as_get || next_cross_origin != cross_origin || next_at_origin != at_origin) {
				CURLRequestHeaders next_headers;
				for (auto &entry : info.headers) {
					if (next_as_get && IsBodyHeader(entry.first)) {
						continue;
					}
					if (next_cross_origin && IsCredentialHeader(entry.first)) {
						continue;
					}
					// A custom Host only applies at the original origin, including a return there.
					if (!next_at_origin && StringUtil::CIEquals(entry.first, "Host")) {
						continue;
					}
					next_headers.Add(entry.first, entry.second);
				}
				if (has_body && !next_as_get && !info.headers.HasHeader("Content-Type")) {
					next_headers.Add("Content-Type: " + content_type);
				}
				curl->SetOption(CURLOPT_HTTPHEADER, next_headers.Get());
				hop_headers = std::move(next_headers);
			}
			as_get = next_as_get;
			cross_origin = next_cross_origin;
			at_origin = next_at_origin;
			// install the next hop before the move below frees the previous hop's handle, which the
			// option still references until then
			curl->SetOption(CURLOPT_CURLU, next_url->Get());
			hop_url = std::move(next_url);
		}
		return transfer.Finish(res);
	}

	// Restore the configured bearer options for direct reuse after a cross-origin redirect.
	void RestoreCredentialOptions() {
		if (bearer_token.empty()) {
			curl->SetOption(CURLOPT_XOAUTH2_BEARER, nullptr);
			curl->SetOption(CURLOPT_HTTPAUTH, CURLAUTH_NONE);
		} else {
			curl->SetOption(CURLOPT_XOAUTH2_BEARER, bearer_token.c_str());
			curl->SetOption(CURLOPT_HTTPAUTH, CURLAUTH_BEARER);
		}
	}

	static void SetRequestURL(CURLURLHandle &url, const string &request_url, const string &request_path) {
		// A leading '//' is a network-path reference to the URL API, so set the complete URL in that case.
		const auto &url_part = StringUtil::StartsWith(request_path, "//") ? request_url : request_path;
		auto result = curl_url_set(url.Get(), CURLUPART_URL, url_part.c_str(), CURLU_PATH_AS_IS);
		if (result != CURLUE_OK) {
			throw IOException("Failed to construct curl request URL: %s", curl_url_strerror(result));
		}
	}

	static CURLRequestHeaders TransformHeadersCurl(const HTTPHeaders &header_map) {
		CURLRequestHeaders curl_headers;
		for (auto &entry : header_map) {
			curl_headers.Add(entry.first, entry.second);
		}
		return curl_headers;
	}

	void EnsureReady() const {
		if (!curl) {
			throw IOException("Curl client must be reinitialized after failed callback configuration");
		}
	}

	static HTTPRequestErrorType ClassifyRequestError(CURLcode error, uint16_t response_code) {
		switch (error) {
		case CURLE_OK:
			return response_code == 0 ? HTTPRequestErrorType::TRANSPORT : HTTPRequestErrorType::NONE;
		case CURLE_OPERATION_TIMEDOUT:
			return HTTPRequestErrorType::TIMEOUT;
		case CURLE_COULDNT_RESOLVE_PROXY:
		case CURLE_COULDNT_RESOLVE_HOST:
		case CURLE_COULDNT_CONNECT:
			return HTTPRequestErrorType::CONNECT;
		case CURLE_SSL_CONNECT_ERROR:
		case CURLE_PEER_FAILED_VERIFICATION:
		case CURLE_SSL_ISSUER_ERROR:
		case CURLE_SSL_PINNEDPUBKEYNOTMATCH:
		case CURLE_SSL_INVALIDCERTSTATUS:
		case CURLE_SSL_CLIENTCERT:
			return HTTPRequestErrorType::TLS;
		case CURLE_SEND_ERROR:
		case CURLE_RECV_ERROR:
		case CURLE_GOT_NOTHING:
		case CURLE_PARTIAL_FILE:
			return HTTPRequestErrorType::TRANSPORT;
		default:
			return HTTPRequestErrorType::UNKNOWN;
		}
	}

	string GetRequestErrorMessage(CURLcode res, uint16_t response_code) {
		if (res != CURLcode::CURLE_OK) {
			long os_errno = 0; // NOLINT(google-runtime-int): required by curl_easy_getinfo
			curl_easy_getinfo(*curl, CURLINFO_OS_ERRNO, &os_errno);
			if (os_errno == 0) {
				os_errno = curl->GetExecuteErrno();
			}
			return HTTPFSUtil::DescribeRequestError(curl_easy_strerror(res), static_cast<int>(os_errno));
		}
		if (response_code == 0) {
			// curl reported success without a status line: the connection ended before a response arrived
			return HTTPFSUtil::DescribeRequestError("the connection ended before a response arrived");
		}
		return {};
	}

	static void InitCurlGlobal() {
		auto &state = GetCURLGlobalState();
		annotated_lock_guard<annotated_mutex> lock(state.lock);
		if (state.client_count == 0) {
			auto result = curl_global_init(CURL_GLOBAL_DEFAULT);
			if (result != CURLE_OK) {
				throw IOException("Failed to initialize curl: %s", curl_easy_strerror(result));
			}
		}
		++state.client_count;
	}

	static void DestroyCurlGlobal() {
		// TODO: when to call curl_global_cleanup()
		// calling it on client destruction causes SSL errors when verification is on (due to many requests).
		// if (state.client_count == 0) {
		// 	throw InternalException("Destroying Httpfs client that did not initialize CURL");
		// }
		// --state.client_count;
		// if (state.client_count == 0) {
		// 	curl_global_cleanup();
		// }
	}

private:
	unique_ptr<CURLHandle> curl;
	optional_ptr<HTTPState> state;
	CURLURLHandle curl_base_url;
	//! Reuse domain used to configure the current connection.
	optional_idx transport_reuse_domain;
	//! Kept alive for as long as the handle refers to it
	shared_ptr<const string> ca_cert_bundle;
	//! Configuration snapshots also apply to requests made without reinitializing the client.
	bool follow_location = false;
	string bearer_token;
};

unique_ptr<HTTPClient> HTTPFSCurlUtil::InitializeClient(HTTPParams &http_params, const string &proto_host_port) {
	auto &httpfs_params = http_params.Cast<HTTPFSParams>();
	httpfs_params.PrepareTransportReuseDomain();
	if (connection_caching_enabled && http_params.logger &&
	    http_params.logger->ShouldLog(HTTPFSInfoLogType::NAME, HTTPFSInfoLogType::LEVEL)) {
		http_params.logger->WriteLog(HTTPFSInfoLogType::NAME, HTTPFSInfoLogType::LEVEL,
		                             HTTPFSInfoLogType::ConstructLogMessage("connection_cache_miss", proto_host_port));
	}
	auto client = make_uniq<HTTPFSCurlClient>(httpfs_params, proto_host_port);
	return std::move(client);
}

HTTPFSCurlUtil::HTTPFSCurlUtil(bool connection_caching_enabled_p, optional_ptr<DatabaseInstance> db_p)
    : HTTPFSUtil(db_p), connection_caching_enabled(connection_caching_enabled_p) {
}

bool HTTPFSCurlUtil::GetDefaultVerifySSL(const HTTPFSParams &params) const {
	return params.enable_curl_server_cert_verification;
}

HTTPTransportReusePolicy HTTPFSCurlUtil::GetTransportReusePolicy() const {
	return connection_caching_enabled ? HTTPTransportReusePolicy::SHARED : HTTPTransportReusePolicy::EPHEMERAL;
}

string HTTPFSCurlUtil::GetName() const {
	return "HTTPFS-Curl";
}

} // namespace duckdb
