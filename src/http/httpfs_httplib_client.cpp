#include "http/httpfs_client.hpp"
#include "http/http_state.hpp"
#include "http/url_handle.hpp"
#include "http/http_redirect.hpp"
#define CPPHTTPLIB_OPENSSL_SUPPORT
#include "httplib.hpp"

#include <cerrno>

namespace duckdb {

class HTTPFSClient : public HTTPClient {
private:
	struct InitializedConfig {
		explicit InitializedConfig(const HTTPFSParams &params)
		    : follow_location(params.follow_location), keep_alive(params.keep_alive),
		      verify_server_certificate(params.VerifyServerCertificate()), timeout(NumericCast<time_t>(params.timeout)),
		      timeout_usec(NumericCast<time_t>(params.timeout_usec)), proxy(params.http_proxy),
		      proxy_port(proxy.empty() ? -1 : NumericCast<int>(params.http_proxy_port)),
		      proxy_username(params.http_proxy_username),
		      proxy_password(proxy_username.empty() ? string() : params.http_proxy_password),
		      bearer_token(params.bearer_token), user_agent(params.user_agent) {
		}

		void Apply(duckdb_httplib_openssl::Client &client, bool connection_changed, bool at_origin = true) const {
			client.set_follow_location(false);
			// Initial and redirect targets are already encoded, preserve their escapes on the wire.
			client.set_path_encode(false);
			client.set_keep_alive(keep_alive);
			// Reinstalling unchanged trust or proxy settings would invalidate the pooled connection.
			if (connection_changed) {
				if (ca_bundle) {
					client.set_ca_cert_store(
					    duckdb_httplib_openssl::tls::create_ca_store(ca_bundle->data(), ca_bundle->size()));
				} else {
					client.set_ca_cert_path("");
				}
				client.set_proxy(proxy, proxy_port);
			}
			client.enable_server_certificate_verification(verify_server_certificate);
			client.set_write_timeout(timeout, timeout_usec);
			client.set_read_timeout(timeout, timeout_usec);
			client.set_connection_timeout(timeout, timeout_usec);
			client.set_decompress(false);
			client.set_bearer_token_auth(at_origin ? bearer_token.c_str() : "");
			client.set_proxy_basic_auth(proxy_username, proxy_password);
		}

		bool follow_location;
		bool keep_alive;
		bool verify_server_certificate;
		time_t timeout;
		time_t timeout_usec;
		string proxy;
		int32_t proxy_port;
		string proxy_username;
		string proxy_password;
		string bearer_token;
		string user_agent;
		shared_ptr<const string> ca_bundle;
	};

	class ResponseTransferState {
	private:
		enum class DeliveryState : uint8_t { AWAITING_HEADERS, BODY, STOPPED };

	public:
		ResponseTransferState(HTTPFSClient &client_p, BaseRequest &request_p)
		    : client(client_p), request(request_p), request_monotonic_start(TimePoint::Tick()) {
		}

	public:
		void SetRedirectContext(idx_t redirects_followed_p) {
			redirects_followed = redirects_followed_p;
			redirect_decision = HTTPRedirectDecision::DELIVER_RESPONSE;
		}

		bool HandleResponse(const duckdb_httplib_openssl::Response &response) {
			redirect_decision = DecideHTTPRedirect(NumericCast<uint16_t>(response.status),
			                                       !response.get_header_value("Location").empty(),
			                                       client.config->follow_location, redirects_followed);
			if (redirect_decision == HTTPRedirectDecision::FOLLOW) {
				return true;
			}
			delivery_state = request.OnResponseHeaders(client.TransformResponse(response)) ? DeliveryState::BODY
			                                                                               : DeliveryState::STOPPED;
			return delivery_state != DeliveryState::STOPPED;
		}

		bool HandleContent(const char *data, size_t data_length) {
			if (redirect_decision == HTTPRedirectDecision::FOLLOW) {
				return true;
			}
			RecordFirstByte();
			auto chunk_size = NumericCast<idx_t>(data_length);
			total_bytes += chunk_size;
			if (client.state) {
				client.state->RecordBytesReceived(chunk_size);
			}
			if (!request.OnResponseContent(const_data_ptr_cast(data), chunk_size)) {
				delivery_state = DeliveryState::STOPPED;
			}
			return delivery_state != DeliveryState::STOPPED;
		}

		bool ShouldFollowRedirect(bool completed, duckdb_httplib_openssl::Error error) const {
			return completed && error == duckdb_httplib_openssl::Error::Success &&
			       redirect_decision == HTTPRedirectDecision::FOLLOW;
		}

		unique_ptr<HTTPResponse> Finish(const duckdb_httplib_openssl::Response &result, bool completed,
		                                duckdb_httplib_openssl::Error error, int32_t os_errno) {
			request.bytes_received = total_bytes;
			const bool native_completion = completed && error == duckdb_httplib_openssl::Error::Success;
			if (!native_completion &&
			    !(delivery_state == DeliveryState::STOPPED && error == duckdb_httplib_openssl::Error::Canceled)) {
				if (error == duckdb_httplib_openssl::Error::Success) {
					error = duckdb_httplib_openssl::Error::Unknown;
				}
				return request.FinalizeResponse(client.ClassifyRequestError(error),
				                                HTTPFSUtil::DescribeRequestError(to_string(error), os_errno));
			}
			// Some native completion paths do not invoke the early response handler.
			if (native_completion && delivery_state == DeliveryState::AWAITING_HEADERS &&
			    redirect_decision != HTTPRedirectDecision::FOLLOW) {
				if (HandleResponse(result) && redirect_decision != HTTPRedirectDecision::FOLLOW &&
				    !result.body.empty()) {
					HandleContent(result.body.data(), result.body.size());
				}
			}
			request.bytes_received = total_bytes;
			auto response = request.FinalizeResponse();
			// Normalized consumer cancellation is not a completed native response.
			if (native_completion && redirect_decision != HTTPRedirectDecision::FOLLOW) {
				for (auto &entry : result.trailers) {
					response->headers.Append(entry.first, entry.second);
				}
			}
			return response;
		}

	private:
		void RecordFirstByte() {
			if (!first_chunk) {
				return;
			}
			first_chunk = false;
			request.have_time_to_fst_byte = true;
			const auto elapsed_nanos = TimePoint::ElapsedNanos(request_monotonic_start, TimePoint::Tick());
			request.time_to_fst_byte_sec = elapsed_nanos > 0 ? static_cast<double>(elapsed_nanos) / 1e9 : 0;
		}

	private:
		HTTPFSClient &client;
		BaseRequest &request;
		const TimePoint request_monotonic_start;
		idx_t total_bytes = 0;
		idx_t redirects_followed = 0;
		bool first_chunk = true;
		HTTPRedirectDecision redirect_decision = HTTPRedirectDecision::DELIVER_RESPONSE;
		DeliveryState delivery_state = DeliveryState::AWAITING_HEADERS;
	};

public:
	HTTPFSClient(HTTPFSParams &http_params, const string &proto_host_port) : HTTPClient(proto_host_port) {
		client = make_uniq<duckdb_httplib_openssl::Client>(proto_host_port);
		Initialize(http_params);
	}

public:
	void Initialize(HTTPParams &http_p) override {
		auto &http_params = http_p.Cast<HTTPFSParams>();
		http_params.PrepareTransportReuseDomain();
		const auto new_reuse_domain = http_params.GetTransportReuseDomain();
		const bool connection_changed =
		    !transport_reuse_domain.IsValid() || transport_reuse_domain.GetIndex() != new_reuse_domain;
		if (transport_reuse_domain.IsValid() && connection_changed) {
			client = make_uniq<duckdb_httplib_openssl::Client>(GetBaseUrl());
		}
		auto new_config = make_uniq<InitializedConfig>(http_params);
		if (connection_changed) {
			if (new_config->verify_server_certificate) {
				auto &http_util = http_params.http_util.Cast<HTTPFSUtil>();
				new_config->ca_bundle = http_util.GetCertificateBundleForURL(http_params.ca_cert_file, GetBaseUrl());
			}
		} else {
			new_config->ca_bundle = config->ca_bundle;
		}
		new_config->Apply(*client, connection_changed);
		config = std::move(new_config);
		state = http_params.state;
		transport_reuse_domain = new_reuse_domain;
	}

	bool CanReuse(const HTTPParams &http_p) const override {
		auto &http_params = http_p.Cast<HTTPFSParams>();
		return http_params.CanReuseTransport() && transport_reuse_domain.IsValid() &&
		       transport_reuse_domain.GetIndex() == http_params.GetTransportReuseDomain();
	}

	void Cleanup() override {
		state = nullptr;
		client->set_bearer_token_auth("");
		client->set_proxy_basic_auth("", "");
		client->set_ca_cert_path("");
		config->bearer_token.clear();
		config->proxy_username.clear();
		config->proxy_password.clear();
		config->user_agent.clear();
		// The native TLS store survives cleanup, retain its owned bundle too.
	}

	void AddUserAgentIfAvailable(HTTPHeaders &header_map) const {
		if (!config->user_agent.empty()) {
			header_map.InsertIfAbsent("User-Agent", config->user_agent);
		}
	}

	unique_ptr<HTTPResponse> Get(GetRequestInfo &info) override {
		duckdb_httplib_openssl::Request request;
		request.method = "GET";
		return ExecuteRequest(info, request);
	}

	unique_ptr<HTTPResponse> Put(PutRequestInfo &info) override {
		duckdb_httplib_openssl::Request request;
		request.method = "PUT";
		request.body.assign(const_char_ptr_cast(info.buffer_in), info.buffer_in_len);
		return ExecuteRequest(info, request, info.content_type);
	}

	unique_ptr<HTTPResponse> Head(HeadRequestInfo &info) override {
		duckdb_httplib_openssl::Request request;
		request.method = "HEAD";
		return ExecuteRequest(info, request);
	}

	unique_ptr<HTTPResponse> Delete(DeleteRequestInfo &info) override {
		duckdb_httplib_openssl::Request request;
		request.method = "DELETE";
		return ExecuteRequest(info, request);
	}

	unique_ptr<HTTPResponse> Options(OptionsRequestInfo &info) override {
		duckdb_httplib_openssl::Request request;
		request.method = "OPTIONS";
		return ExecuteRequest(info, request);
	}

	unique_ptr<HTTPResponse> Patch(PatchRequestInfo &info) override {
		duckdb_httplib_openssl::Request request;
		request.method = "PATCH";
		request.body.assign(const_char_ptr_cast(info.buffer_in), info.buffer_in_len);
		return ExecuteRequest(info, request, info.content_type);
	}

	unique_ptr<HTTPResponse> Post(PostRequestInfo &info) override {
		duckdb_httplib_openssl::Request request;
		request.method = info.send_post_as_get_request ? "GET" : "POST";
		request.body.assign(const_char_ptr_cast(info.buffer_in), info.buffer_in_len);
		return ExecuteRequest(info, request, "application/octet-stream");
	}

private:
	unique_ptr<HTTPResponse> ExecuteRequest(BaseRequest &info, duckdb_httplib_openssl::Request &original,
	                                        const string &fallback_content_type = string()) {
		info.bytes_received = 0;
		AddUserAgentIfAvailable(info.headers);
		original.headers = TransformHeaders(info.headers);
		// Retain the native default agent for HEAD, DELETE, OPTIONS, PUT and PATCH.
		if (info.type != RequestType::GET_REQUEST && info.type != RequestType::POST_REQUEST) {
			duckdb_httplib_openssl::detail::add_default_user_agent_header(original);
		}
		const bool has_body = HTTPRedirectHasBody(info.type);
		if (has_body && !fallback_content_type.empty() && !info.headers.HasHeader("Content-Type")) {
			original.headers.emplace("Content-Type", fallback_content_type);
		}
		if (state) {
			state->RecordRequest(info.type);
			if (has_body) {
				state->RecordBytesSent(original.body.size());
			}
		}
		URLHandle origin_url;
		origin_url.SetBaseURL(GetBaseUrl());
		// Initial requests use native encoding, redirects use CURLU's Location encoding instead.
		const auto initial_target = duckdb_httplib_openssl::detail::encode_request_target(info.path, true);
		origin_url.SetRequestURL(info.proto_host_port + initial_target, initial_target);
		const auto original_client_url = origin_url.GetAuthorityURL();
		URLHandle hop_url(origin_url);
		ResponseTransferState transfer(*this, info);
		bool as_get = false;
		for (idx_t hop = 0;; hop++) {
			const bool at_origin = origin_url.SameOrigin(hop_url);
			const auto client_url = hop_url.GetAuthorityURL();
			unique_ptr<duckdb_httplib_openssl::Client> hop_client;
			optional_ptr<duckdb_httplib_openssl::Client> active_client = client.get();
			// Other clients use the initialized settings, with bearer auth limited to the original origin.
			if (client_url != original_client_url) {
				hop_client = make_uniq<duckdb_httplib_openssl::Client>(client_url);
				config->Apply(*hop_client, true, at_origin);
				active_client = hop_client.get();
			}
			// Native send mutates Host, credentials and query parameters. Rebuild metadata for every hop.
			duckdb_httplib_openssl::Request request;
			request.method = as_get ? "GET" : original.method;
			request.headers = original.headers;
			if (!as_get) {
				request.body = std::move(original.body);
			}
			request.path = hop_url.GetRequestTarget();
			for (auto entry = request.headers.begin(); entry != request.headers.end();) {
				if (!KeepHTTPRedirectHeader(entry->first, at_origin)) {
					entry = request.headers.erase(entry);
				} else {
					++entry;
				}
			}
			// Consume intermediate responses without delivering their headers, bodies or trailers to the caller.
			transfer.SetRedirectContext(hop);
			request.response_handler = [&](const duckdb_httplib_openssl::Response &response) {
				return transfer.HandleResponse(response);
			};
			request.content_receiver = [&](const char *data, size_t size, uint64_t, uint64_t) {
				return transfer.HandleContent(data, size);
			};
			duckdb_httplib_openssl::Response response;
			auto error = duckdb_httplib_openssl::Error::Success;
			errno = 0;
			const auto completed = active_client->send(request, response, error);
			const auto os_errno = errno;
			// Do not follow a redirect after consumer STOP or an incomplete transfer.
			if (!transfer.ShouldFollowRedirect(completed, error)) {
				return transfer.Finish(response, completed, error, os_errno);
			}
			// Resolve relative locations against the current hop, not the original request URL.
			const auto effective_url = hop_url.GetPart(CURLUPART_URL);
			const auto result =
			    hop_url.ResolveRedirectURL(effective_url.c_str(), response.get_header_value("Location").c_str());
			if (result != CURLUE_OK) {
				return info.FinalizeResponse(HTTPRequestErrorType::UNKNOWN, curl_url_strerror(result));
			}
			// Once converted to GET, later hops must not restore the original method or body.
			as_get = as_get || HTTPRedirectSwitchesToGet(info.type, NumericCast<uint16_t>(response.status));
			if (!as_get) {
				// Native send leaves the buffered payload unchanged, retain it only for the next body hop.
				original.body = std::move(request.body);
			}
		}
	}

	static duckdb_httplib_openssl::Headers TransformHeaders(const HTTPHeaders &header_map) {
		duckdb_httplib_openssl::Headers headers;
		for (auto &entry : header_map) {
			headers.emplace(entry.first, HTTPFSHeaderValue::IsEmpty(entry.second) ? string() : entry.second);
		}
		return headers;
	}

	static unique_ptr<HTTPResponse> TransformResponse(const duckdb_httplib_openssl::Response &response) {
		auto status_code = HTTPUtil::ToStatusCode(response.status);
		auto result = make_uniq<HTTPResponse>(status_code);
		result->message = response.reason;
		for (auto &entry : response.headers) {
			result->headers.Append(entry.first, entry.second);
		}
		return result;
	}

	static HTTPRequestErrorType ClassifyRequestError(duckdb_httplib_openssl::Error error) {
		switch (error) {
		case duckdb_httplib_openssl::Error::Success:
			return HTTPRequestErrorType::NONE;
		case duckdb_httplib_openssl::Error::ConnectionTimeout:
		case duckdb_httplib_openssl::Error::Timeout:
			return HTTPRequestErrorType::TIMEOUT;
		case duckdb_httplib_openssl::Error::Connection:
		case duckdb_httplib_openssl::Error::ProxyConnection:
			return HTTPRequestErrorType::CONNECT;
		case duckdb_httplib_openssl::Error::SSLConnection:
		case duckdb_httplib_openssl::Error::SSLServerVerification:
		case duckdb_httplib_openssl::Error::SSLServerHostnameVerification:
			return HTTPRequestErrorType::TLS;
		case duckdb_httplib_openssl::Error::ConnectionClosed:
			return HTTPRequestErrorType::TRANSPORT;
		default:
			// Read also covers malformed responses and client-side limits.
			return HTTPRequestErrorType::UNKNOWN;
		}
	}

private:
	unique_ptr<duckdb_httplib_openssl::Client> client;
	unique_ptr<InitializedConfig> config;
	shared_ptr<HTTPState> state;
	//! Reuse domain used to configure the current connection.
	optional_idx transport_reuse_domain;
};

unique_ptr<HTTPClient> HTTPFSUtil::InitializeClient(HTTPParams &http_params, const string &proto_host_port) {
	auto &httpfs_params = http_params.Cast<HTTPFSParams>();
	httpfs_params.PrepareTransportReuseDomain();
	auto client = make_uniq<HTTPFSClient>(httpfs_params, proto_host_port);
	return std::move(client);
}

} // namespace duckdb
