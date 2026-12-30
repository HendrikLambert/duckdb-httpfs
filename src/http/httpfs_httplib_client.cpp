#include "http/httpfs_client.hpp"
#include "http/http_state.hpp"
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

		void Apply(duckdb_httplib_openssl::Client &client, bool connection_changed) const {
			client.set_follow_location(follow_location);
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
			client.set_bearer_token_auth(bearer_token.c_str());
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
		bool HandleResponse(const duckdb_httplib_openssl::Response &response) {
			delivery_state = request.OnResponseHeaders(client.TransformResponse(response)) ? DeliveryState::BODY
			                                                                               : DeliveryState::STOPPED;
			return delivery_state != DeliveryState::STOPPED;
		}

		bool HandleContent(const char *data, size_t data_length) {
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

		unique_ptr<HTTPResponse> Finish(duckdb_httplib_openssl::Result result) {
			const auto os_errno = errno;
			request.bytes_received = total_bytes;
			if (result.error() != duckdb_httplib_openssl::Error::Success &&
			    !(delivery_state == DeliveryState::STOPPED &&
			      result.error() == duckdb_httplib_openssl::Error::Canceled)) {
				return request.FinalizeResponse(client.ClassifyRequestError(result.error()),
				                                HTTPFSUtil::DescribeRequestError(to_string(result.error()), os_errno));
			}
			auto response = request.FinalizeResponse();
			// Normalized consumer cancellation is not a completed native response.
			if (result.error() == duckdb_httplib_openssl::Error::Success) {
				for (auto &entry : result->trailers) {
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
		bool first_chunk = true;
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
			// The bundle is read through the database's file system only for a verified HTTPS base URL.
			if (new_config->verify_server_certificate && HTTPFSUtil::IsSecureConnection(GetBaseUrl())) {
				new_config->ca_bundle =
				    http_params.http_util.Cast<HTTPFSUtil>().GetCertificateBundle(http_params.ca_cert_file);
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
		AddUserAgentIfAvailable(info.headers);
		if (state) {
			state->RecordRequest(RequestType::GET_REQUEST);
		}
		auto headers = TransformHeaders(info.headers);
		ResponseTransferState transfer(*this, info);
		auto result = client->Get(
		    info.path.c_str(), headers,
		    [&](const duckdb_httplib_openssl::Response &response) { return transfer.HandleResponse(response); },
		    [&](const char *data, size_t data_length) { return transfer.HandleContent(data, data_length); });
		return transfer.Finish(std::move(result));
	}
	unique_ptr<HTTPResponse> Put(PutRequestInfo &info) override {
		return SendBodyRequest(info, info.buffer_in, info.buffer_in_len, info.content_type, false);
	}

	unique_ptr<HTTPResponse> Head(HeadRequestInfo &info) override {
		RejectUnsupportedResponseCallbacks(info);
		AddUserAgentIfAvailable(info.headers);
		if (state) {
			state->RecordRequest(RequestType::HEAD_REQUEST);
		}
		auto headers = TransformHeaders(info.headers);
		return TransformBufferedResult(client->Head(info.path, headers));
	}

	unique_ptr<HTTPResponse> Delete(DeleteRequestInfo &info) override {
		RejectUnsupportedResponseCallbacks(info);
		AddUserAgentIfAvailable(info.headers);
		if (state) {
			state->RecordRequest(RequestType::DELETE_REQUEST);
		}
		auto headers = TransformHeaders(info.headers);
		return TransformBufferedResult(client->Delete(info.path, headers));
	}

	unique_ptr<HTTPResponse> Options(OptionsRequestInfo &info) override {
		RejectUnsupportedResponseCallbacks(info);
		if (state) {
			state->RecordRequest(RequestType::OPTIONS_REQUEST);
		}
		auto headers = TransformHeaders(info.headers);
		return TransformBufferedResult(client->Options(info.path, headers));
	}

	unique_ptr<HTTPResponse> Patch(PatchRequestInfo &info) override {
		// PatchRequestInfo borrows its body: buffer_in must stay alive until this synchronous request returns.
		return SendBodyRequest(info, info.buffer_in, info.buffer_in_len, info.content_type, true);
	}

	unique_ptr<HTTPResponse> Post(PostRequestInfo &info) override {
		RejectUnsupportedResponseCallbacks(info);
		AddUserAgentIfAvailable(info.headers);
		if (state) {
			state->RecordRequest(RequestType::POST_REQUEST);
			state->RecordBytesSent(info.buffer_in_len);
		}
		// We use a custom Request method here, because there is no Post call with a contentreceiver in httplib
		duckdb_httplib_openssl::Request req;
		if (info.send_post_as_get_request) {
			req.method = "GET";
		} else {
			req.method = "POST";
		}
		req.path = info.path;
		req.headers = TransformHeaders(info.headers);
		if (req.headers.find("Content-Type") == req.headers.end()) {
			req.headers.emplace("Content-Type", "application/octet-stream");
		}
		string response_body;
		req.content_receiver = [&](const char *data, size_t data_length, uint64_t /*offset*/,
		                           uint64_t /*total_length*/) {
			response_body.append(data, data_length);
			return true;
		};
		// First assign body, this is the body that will be uploaded
		req.body.assign(const_char_ptr_cast(info.buffer_in), info.buffer_in_len);
		auto transformed_req = TransformResult(client->send(req));
		transformed_req->body = std::move(response_body);
		if (state) {
			state->RecordBytesReceived(transformed_req->body.size());
		}
		return transformed_req;
	}

private:
	static void RejectUnsupportedResponseCallbacks(const BaseRequest &info) {
		if (info.response_headers_handler || info.response_content_handler) {
			throw NotImplementedException("HTTPFS response callbacks are not supported for %s requests",
			                              HTTPFSUtil::GetRequestMethod(info.type));
		}
	}

	// PUT/PATCH retain their method and body on 301/302/307/308. A 303 becomes a bodyless GET,
	// with content providers and selected body headers cleared. Caller-supplied Content-MD5,
	// x-amz-content-sha256 and x-amz-checksum-* headers are retained. Cross-origin redirects drop
	// Authorization, Proxy-Authorization and Cookie and do not inherit origin authentication settings.
	unique_ptr<HTTPResponse> SendBodyRequest(BaseRequest &info, const_data_ptr_t buffer_in, idx_t buffer_in_len,
	                                         const string &request_content_type, bool is_patch) {
		RejectUnsupportedResponseCallbacks(info);
		AddUserAgentIfAvailable(info.headers);
		if (state) {
			state->RecordRequest(info.type);
			state->RecordBytesSent(buffer_in_len);
		}
		auto headers = TransformHeaders(info.headers);
		auto body = const_char_ptr_cast(buffer_in);
		auto body_size = NumericCast<size_t>(buffer_in_len);
		// These overloads append Content-Type even when it is already in headers.
		auto content_type = info.headers.HasHeader("Content-Type") ? string() : request_content_type;
		auto result = is_patch ? client->Patch(info.path, headers, body, body_size, content_type)
		                       : client->Put(info.path, headers, body, body_size, content_type);
		return TransformBufferedResult(result);
	}

	static duckdb_httplib_openssl::Headers TransformHeaders(const HTTPHeaders &header_map) {
		duckdb_httplib_openssl::Headers headers;
		for (auto &entry : header_map) {
			headers.emplace(entry.first, HTTPFSHeaderValue::IsEmpty(entry.second) ? string() : entry.second);
		}
		// every request is sent right after its headers: a failed one then reads only its own errno
		errno = 0;
		return headers;
	}

	static unique_ptr<HTTPResponse> TransformResponse(const duckdb_httplib_openssl::Response &response) {
		auto status_code = HTTPUtil::ToStatusCode(response.status);
		auto result = make_uniq<HTTPResponse>(status_code);
		result->body = response.body;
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

	static unique_ptr<HTTPResponse> TransformResult(const duckdb_httplib_openssl::Result &res,
	                                                unique_ptr<HTTPResponse> response = nullptr) {
		const auto os_errno = errno;
		if (res.error() == duckdb_httplib_openssl::Error::Success) {
			D_ASSERT(!response);
			return TransformResponse(res.value());
		} else {
			if (!response) {
				response = make_uniq<HTTPResponse>(HTTPStatusCode::INVALID);
			}
			response->request_error_type = ClassifyRequestError(res.error());
			response->message = HTTPFSUtil::DescribeRequestError(to_string(res.error()), os_errno);
			return response;
		}
	}

	unique_ptr<HTTPResponse> TransformBufferedResult(const duckdb_httplib_openssl::Result &res) {
		auto response = TransformResult(res);
		if (state) {
			state->RecordBytesReceived(response->body.size());
		}
		return response;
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
