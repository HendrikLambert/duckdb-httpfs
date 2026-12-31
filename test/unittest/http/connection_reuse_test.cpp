#include "catch.hpp"
#include "test_exception_matcher.hpp"

#include "http/http_test_helper.hpp"
#include "http/http_metadata_cache.hpp"
#include "http/url_handle.hpp"
#include "http/http_redirect.hpp"
#include "http/http_request_session.hpp"
#include "http/http_state.hpp"
#include "http/httpfs_client.hpp"
#include "http/httpfs_curl_client.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/http/http_transport_manager.hpp"

#define CPPHTTPLIB_OPENSSL_SUPPORT
#include "httplib.hpp"

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace duckdb {

namespace {

namespace httplib = duckdb_httplib_openssl;

enum class ClosingRedirectFraming : uint8_t {
	CONTENT_LENGTH,
	HTTP_1_0,
	CLOSE_DELIMITED,
	CHUNKED,
	INVALID_LENGTH,
	HTTP_1_0_TRUNCATED_KEEP_ALIVE
};

class ClosingRedirectServer {
public:
	ClosingRedirectServer(int32_t status, ClosingRedirectFraming framing, bool withhold_body = true,
	                      bool redirect_to_self = false,
	                      const std::function<string(const string &)> &location_factory = {}) {
		const string body = "redirect body";
		const bool truncated_keep_alive = framing == ClosingRedirectFraming::HTTP_1_0_TRUNCATED_KEEP_ALIVE;
		const string wire_body = truncated_keep_alive                         ? "short"
		                         : framing == ClosingRedirectFraming::CHUNKED ? "d\r\n" + body + "\r\n0\r\n\r\n"
		                                                                      : body;
		// The destination must run while the redirect body provider is blocked.
		server.new_task_queue = [] {
			return new httplib::ThreadPool(2);
		};
		// Replace httplib's normalized framing to exercise the exact response seen by curl.
		server.set_header_writer([=](httplib::Stream &stream, httplib::Headers &headers) {
			if (headers.find("X-Intermediate") == headers.end()) {
				return httplib::detail::write_headers(stream, headers);
			}
			auto &buffer = static_cast<httplib::detail::BufferStream &>(stream);
			buffer = httplib::detail::BufferStream();
			string response =
			    framing == ClosingRedirectFraming::HTTP_1_0 || truncated_keep_alive ? "HTTP/1.0 " : "HTTP/1.1 ";
			response += to_string(status) + " Redirect\r\nLocation: ";
			response += location + "\r\n";
			response += "X-Intermediate: redirect\r\n";
			if (truncated_keep_alive) {
				response += "Connection: keep-alive extra\r\n";
			} else if (framing != ClosingRedirectFraming::HTTP_1_0 &&
			           framing != ClosingRedirectFraming::CLOSE_DELIMITED) {
				response += "Connection: close\r\n";
			}
			if (framing == ClosingRedirectFraming::CHUNKED) {
				response += "Transfer-Encoding: chunked\r\n";
			} else if (framing == ClosingRedirectFraming::INVALID_LENGTH) {
				response += "Content-Length: invalid\r\n";
			} else if (framing != ClosingRedirectFraming::CLOSE_DELIMITED) {
				response += "Content-Length: " + to_string(body.size()) + "\r\n";
			}
			response += "\r\n";
			return stream.write(response.data(), response.size());
		});
		auto redirect = [=](const httplib::Request &request, httplib::Response &response) {
			{
				std::lock_guard<std::mutex> guard(lock);
				redirect_requests++;
				redirect_method = request.method;
				redirect_body = request.body;
				redirect_headers = request.headers;
			}
			response.status = status;
			response.set_header("X-Intermediate", "redirect");
			response.set_header("Connection", "close");
			response.set_content_provider(
			    wire_body.size(), "text/plain", [=](size_t offset, size_t length, httplib::DataSink &sink) {
				    {
					    std::unique_lock<std::mutex> guard(lock);
					    // The destination releases the body, timeout disconnects a client that waits for it.
					    bool released = true;
					    if (withhold_body) {
						    released = destination_reached.wait_for(guard, std::chrono::seconds(5),
						                                            [this] { return destination_seen || stopping; });
					    }
					    body_released = true;
					    if (!released || stopping) {
						    return false;
					    }
				    }
				    return sink.write(wire_body.data() + offset, length);
			    });
		};
		server.Get("/redirect", redirect);
		server.Post("/redirect", redirect);
		server.Put("/redirect", redirect);
		auto destination = [this](const httplib::Request &request, httplib::Response &response) {
			{
				std::lock_guard<std::mutex> guard(lock);
				destination_target = request.target;
				destination_method = request.method;
				destination_body = request.body;
				destination_headers = request.headers;
				destination_seen = true;
				destination_before_body = !body_released;
			}
			destination_reached.notify_all();
			response.set_content("destination body", "text/plain");
		};
		server.Get("/destination", destination);
		server.Post("/destination", destination);
		server.Put("/destination", destination);
		const auto port = server.bind_to_any_port("127.0.0.1");
		if (port <= 0) {
			throw IOException("Failed to bind closing redirect test server");
		}
		url = StringUtil::Format("http://127.0.0.1:%d/redirect", port);
		destination_url = StringUtil::Format("http://127.0.0.1:%d/destination", port);
		location =
		    location_factory ? location_factory(destination_url) : (redirect_to_self ? "/redirect" : "/destination");
		server_thread = std::thread([this] { server.listen_after_bind(); });
		server.wait_until_ready();
	}

	~ClosingRedirectServer() {
		{
			std::lock_guard<std::mutex> guard(lock);
			stopping = true;
		}
		destination_reached.notify_all();
		server.stop();
		server_thread.join();
	}

	const string &URL() const {
		return url;
	}

	const string &DestinationURL() const {
		return destination_url;
	}

	string DestinationTarget() {
		std::lock_guard<std::mutex> guard(lock);
		return destination_target;
	}

	string RedirectMethod() {
		std::lock_guard<std::mutex> guard(lock);
		return redirect_method;
	}

	string RedirectBody() {
		std::lock_guard<std::mutex> guard(lock);
		return redirect_body;
	}

	string DestinationMethod() {
		std::lock_guard<std::mutex> guard(lock);
		return destination_method;
	}

	string DestinationBody() {
		std::lock_guard<std::mutex> guard(lock);
		return destination_body;
	}

	httplib::Headers RedirectHeaders() {
		std::lock_guard<std::mutex> guard(lock);
		return redirect_headers;
	}

	httplib::Headers DestinationHeaders() {
		std::lock_guard<std::mutex> guard(lock);
		return destination_headers;
	}

	bool DestinationBeforeBody() {
		std::lock_guard<std::mutex> guard(lock);
		return destination_seen && destination_before_body;
	}

	bool DestinationSeen() {
		std::lock_guard<std::mutex> guard(lock);
		return destination_seen;
	}

	idx_t RedirectRequests() {
		std::lock_guard<std::mutex> guard(lock);
		return redirect_requests;
	}

private:
	httplib::Server server;
	std::thread server_thread;
	string url;
	string destination_url;
	string location;
	string destination_target;
	string redirect_method;
	string redirect_body;
	string destination_method;
	string destination_body;
	httplib::Headers redirect_headers;
	httplib::Headers destination_headers;
	std::mutex lock;
	std::condition_variable destination_reached;
	bool destination_seen = false;
	bool destination_before_body = false;
	bool body_released = false;
	bool stopping = false;
	idx_t redirect_requests = 0;
};

// Capture bytes without trusting Content-Length, so a bodyless GET with a stale length cannot block the fixture.
class RawBodyRedirectServer : public httplib::Server {
public:
	struct Request {
		string method;
		string target;
		HTTPHeaders headers;
		string body;
		bool headers_complete = false;
	};

	explicit RawBodyRedirectServer(int32_t status_p, const string &location_p = "/destination")
	    : status(status_p), location(location_p) {
		set_keep_alive_parking(false);
		const auto port = bind_to_any_port("127.0.0.1");
		if (port <= 0) {
			throw IOException("Failed to bind raw redirect test server");
		}
		url = StringUtil::Format("http://127.0.0.1:%d/redirect", port);
		server_thread = std::thread([this] { listen_after_bind(); });
		wait_until_ready();
	}

	~RawBodyRedirectServer() override {
		stop();
		server_thread.join();
	}

	const string &URL() const {
		return url;
	}

	string DestinationURL() const {
		return url.substr(0, url.rfind('/')) + "/destination";
	}

	vector<Request> Requests() {
		std::lock_guard<std::mutex> guard(lock);
		return requests;
	}

private:
	bool process_and_close_socket(socket_t socket) override {
		struct SocketGuard {
			socket_t socket;
			~SocketGuard() {
				httplib::detail::shutdown_socket(socket);
				httplib::detail::close_socket(socket);
			}
		} guard {socket};
		// Two seconds overall, with 120 ms idle after complete headers to observe the actual payload.
		httplib::detail::SocketStream stream(socket, 2, 0, 1, 0, 2000, std::chrono::steady_clock::now());
		string wire;
		idx_t boundary = string::npos;
		char buffer[4096];
		while (wire.size() < 65536) {
			const auto count = stream.read(buffer, sizeof(buffer));
			if (count <= 0) {
				break;
			}
			wire.append(buffer, static_cast<idx_t>(count));
			if (boundary == string::npos) {
				boundary = wire.find("\r\n\r\n");
				if (boundary != string::npos) {
					stream.set_read_timeout(0, 120000);
				}
			}
		}
		Request request;
		request.headers_complete = boundary != string::npos;
		if (request.headers_complete) {
			const auto lines = StringUtil::Split(wire.substr(0, boundary), "\r\n");
			const auto first_line = StringUtil::Split(lines[0], ' ');
			if (first_line.size() >= 2) {
				request.method = first_line[0];
				request.target = first_line[1];
			}
			for (idx_t i = 1; i < lines.size(); i++) {
				const auto colon = lines[i].find(':');
				if (colon != string::npos) {
					auto value = lines[i].substr(colon + 1);
					StringUtil::Trim(value);
					request.headers.Append(lines[i].substr(0, colon), value);
				}
			}
			request.body = wire.substr(boundary + 4);
		}
		const bool redirect = request.target == "/redirect";
		{
			std::lock_guard<std::mutex> lock_guard(lock);
			requests.push_back(std::move(request));
		}
		const string response = redirect ? "HTTP/1.1 " + to_string(status) + " Redirect\r\nLocation: " + location +
		                                       "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
		                                 : "HTTP/1.1 200 OK\r\nContent-Length: 4\r\nConnection: close\r\n\r\ndone";
		idx_t offset = 0;
		while (offset < response.size()) {
			const auto count = stream.write(response.data() + offset, response.size() - offset);
			if (count <= 0) {
				return false;
			}
			offset += static_cast<idx_t>(count);
		}
		return true;
	}

	int32_t status;
	string location;
	string url;
	std::thread server_thread;
	std::mutex lock;
	vector<Request> requests;
};

static string RunNativeRedirectPost(const string &url, const HTTPHeaders &headers, const string &payload,
                                    const string &bearer_token = string()) {
	unique_ptr<curl_slist, decltype(&curl_slist_free_all)> native_headers(nullptr, curl_slist_free_all);
	for (const auto &header : headers) {
		const auto line = header.first + (header.second.empty() ? ";" : ": " + header.second);
		auto appended = curl_slist_append(native_headers.get(), line.c_str());
		REQUIRE(appended);
		native_headers.release();
		native_headers.reset(appended);
	}
	string content;
	CURLHandle curl(false);
	curl.SetOption(CURLOPT_URL, url.c_str());
	curl.SetOption(CURLOPT_PROXY, "");
	curl.SetOption(CURLOPT_FOLLOWLOCATION, 1L);
	curl.SetOption(CURLOPT_MAXREDIRS, 20L);
	curl.SetOption(CURLOPT_TIMEOUT, 5L);
	curl.SetOption(CURLOPT_NOSIGNAL, 1L);
	curl.SetOption(CURLOPT_HTTPHEADER, native_headers.get());
	curl.SetOption(CURLOPT_POSTFIELDS, payload.c_str());
	curl.SetOption(CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(payload.size()));
	if (!bearer_token.empty()) {
		curl.SetOption(CURLOPT_XOAUTH2_BEARER, bearer_token.c_str());
		curl.SetOption(CURLOPT_HTTPAUTH, CURLAUTH_BEARER);
	}
	curl.SetOption(
	    CURLOPT_WRITEFUNCTION, +[](char *data, size_t size, size_t count, void *context) -> size_t {
		    static_cast<string *>(context)->append(data, size * count);
		    return size * count;
	    });
	curl.SetOption(CURLOPT_WRITEDATA, &content);
	REQUIRE(curl.Execute() == CURLE_OK);
	CHECK(curl.GetResponseCode() == 200);
	return content;
}

class RedirectChainServer {
public:
	explicit RedirectChainServer(const string &destination, idx_t count) {
		for (idx_t i = 0; i < count; i++) {
			const auto path = "/" + to_string(i);
			const auto location = i + 1 == count ? destination : "/" + to_string(i + 1);
			server.Get(path, [this, location](const httplib::Request &request, httplib::Response &response) {
				{
					std::lock_guard<std::mutex> guard(lock);
					paths.push_back(request.path);
				}
				response.status = 307;
				response.set_header("Location", location);
				response.set_header("X-Intermediate", "redirect");
			});
		}
		const auto port = server.bind_to_any_port("127.0.0.1");
		if (port <= 0) {
			throw IOException("Failed to bind redirect chain test server");
		}
		url = StringUtil::Format("http://127.0.0.1:%d/0", port);
		server_thread = std::thread([this] { server.listen_after_bind(); });
		server.wait_until_ready();
	}

	~RedirectChainServer() {
		server.stop();
		server_thread.join();
	}

	const string &URL() const {
		return url;
	}

	vector<string> Paths() {
		std::lock_guard<std::mutex> guard(lock);
		return paths;
	}

private:
	httplib::Server server;
	std::thread server_thread;
	string url;
	std::mutex lock;
	vector<string> paths;
};

static void WithRedirectRequest(const string &method, const string &url, const HTTPHeaders &headers,
                                HTTPFSParams &params, const string &payload,
                                const std::function<void(BaseRequest &)> &run) {
	if (method == "GET") {
		GetRequestInfo request(url, headers, params);
		run(request);
	} else if (method == "HEAD") {
		HeadRequestInfo request(url, headers, params);
		run(request);
	} else if (method == "DELETE") {
		DeleteRequestInfo request(url, headers, params);
		run(request);
	} else if (method == "OPTIONS") {
		OptionsRequestInfo request(url, headers, params);
		run(request);
	} else if (method == "PUT") {
		PutRequestInfo request(url, headers, params, const_data_ptr_cast(payload.data()), payload.size(), "text/plain");
		run(request);
	} else if (method == "PATCH") {
		PatchRequestInfo request(url, headers, params, const_data_ptr_cast(payload.data()), payload.size(),
		                         "text/plain");
		run(request);
	} else {
		REQUIRE((method == "POST" || method == "GET-with-body"));
		PostRequestInfo request(url, headers, params, const_data_ptr_cast(payload.data()), payload.size());
		request.send_post_as_get_request = method == "GET-with-body";
		run(request);
	}
}

static void RunCompletedErrorFollowup(const string &client_implementation) {
	MockS3ServerConfig config;
	config.failures.transient_head_failures = 1;
	config.failures.failure_is_request_timeout = false;
	MockS3Server server(std::move(config));

	DuckDB db(nullptr);
	Connection con(db);
	HTTPTestHelper::Configure(db, con, 0, client_implementation, true);

	HTTPTestHelper::RequireQueryOk(con, "BEGIN TRANSACTION");
	auto &fs = FileSystem::GetFileSystem(*con.context);
	auto handle = fs.OpenFile(server.HTTPPath(), FileFlags::FILE_FLAGS_READ | FileFlags::FILE_FLAGS_DIRECT_IO);
	REQUIRE(handle);
	HTTPTestHelper::RequireQueryOk(con, "COMMIT");

	auto observations = server.Observations();
	INFO(MockS3DescribeObservations(observations));
	REQUIRE(HTTPTestHelper::CountRequests(observations, "HEAD", 400) == 1);
	REQUIRE(HTTPTestHelper::CountRequests(observations, "GET", 206, "bytes=0-1") == 1);
}

static void RunCurlTerminalTransportErrorIsNotReused() {
	MockS3ServerConfig config;
	config.range.behavior = MockS3RangeBehavior::TRUNCATE_TRANSFER;
	config.range.behavior_requests = 1;
	config.failures.head_not_found_requests = 2;
	MockS3Server server(std::move(config));

	DuckDB db(nullptr);
	Connection con(db);
	HTTPTestHelper::Configure(db, con, 0, "curl", true);
	HTTPTestHelper::RequireQueryOk(con, "CALL enable_logging('HTTPFSInfo')");
	HTTPTestHelper::RequireQueryOk(con, "BEGIN TRANSACTION");

	auto session = db.instance->config.GetHTTPTransportManager().CreateSession(*con.context, server.HTTPPath());
	auto &params = session.Parameters();
	HTTPHeaders headers;
	headers.InsertIfAbsent("Range", "bytes=0-3");
	GetRequestInfo failed_request(server.HTTPPath(), headers, params, nullptr, nullptr);
	failed_request.error_policy = HTTPErrorPolicy::RETURN_ERRORS;
	auto failed_response = session.Request(failed_request);
	REQUIRE(failed_response);
	REQUIRE(failed_response->HasRequestError());
	CHECK(failed_response->request_error_type == HTTPRequestErrorType::TRANSPORT);

	HeadRequestInfo completed_error_request(server.HTTPPath(), HTTPHeaders(), params);
	completed_error_request.error_policy = HTTPErrorPolicy::RETURN_ERRORS;
	auto completed_error_response = session.Request(completed_error_request);
	REQUIRE(completed_error_response);
	REQUIRE_FALSE(completed_error_response->HasRequestError());
	REQUIRE(completed_error_response->status == HTTPStatusCode::NotFound_404);

	auto hits = con.Query("SELECT count(*) FROM duckdb_logs WHERE message LIKE '%connection_cache_hit%'");
	REQUIRE(hits);
	REQUIRE_FALSE(hits->HasError());
	REQUIRE(hits->Collection().GetValue(0, 0).GetValue<idx_t>() == 0);

	HeadRequestInfo reused_error_request(server.HTTPPath(), HTTPHeaders(), params);
	reused_error_request.error_policy = HTTPErrorPolicy::RETURN_ERRORS;
	auto reused_error_response = session.Request(reused_error_request);
	REQUIRE(reused_error_response);
	REQUIRE_FALSE(reused_error_response->HasRequestError());
	REQUIRE(reused_error_response->status == HTTPStatusCode::NotFound_404);

	hits = con.Query("SELECT count(*) FROM duckdb_logs WHERE message LIKE '%connection_cache_hit%'");
	REQUIRE(hits);
	REQUIRE_FALSE(hits->HasError());
	REQUIRE(hits->Collection().GetValue(0, 0).GetValue<idx_t>() == 1);
	HTTPTestHelper::RequireQueryOk(con, "COMMIT");
}

static void RunCurlExactEmptyResponseHeaderScenario() {
	MockS3ServerConfig config;
	config.metadata.exact_empty_response_headers = true;
	config.metadata.response_headers.emplace_back("X-Empty", "");
	MockS3Server server(std::move(config));

	HTTPFSCurlUtil http_util;
	HTTPFSParams params(http_util);
	auto client = http_util.InitializeClient(params, "http://" + server.Endpoint());
	HeadRequestInfo request(server.HTTPPath(), HTTPHeaders(), params);
	auto response = http_util.Request(request, client);
	REQUIRE(response);
	REQUIRE(response->Success());
	REQUIRE(response->headers.HasHeader("X-Empty"));
	REQUIRE(response->headers.GetHeaderValue("X-Empty").empty());
}

static void RunCurlRedirectedResponseHeaderScenario() {
	MockS3ServerConfig config;
	config.metadata.redirect_head = true;
	config.metadata.redirect_response_headers.emplace_back("X-Redirect-Only", "redirect");
	config.metadata.response_headers.emplace_back("X-Repeated", "first");
	config.metadata.response_headers.emplace_back("X-Repeated", "second");
	MockS3Server server(std::move(config));

	HTTPFSCurlUtil http_util;
	HTTPFSParams params(http_util);
	params.follow_location = true;
	auto client = http_util.InitializeClient(params, "http://" + server.Endpoint());
	HeadRequestInfo request(server.HTTPPath(), HTTPHeaders(), params);
	auto response = http_util.Request(request, client);
	REQUIRE(response);
	REQUIRE(response->Success());
	REQUIRE(response->headers.GetHeaderValues("X-Repeated") == vector<string> {"first", "second"});
	REQUIRE_FALSE(response->headers.HasHeader("X-Redirect-Only"));
}

static void RunCurlRequestHeaderScenario() {
	MockS3Server server {MockS3ServerConfig()};
	HTTPFSCurlUtil http_util;
	HTTPFSParams params(http_util);
	auto client = http_util.InitializeClient(params, "http://" + server.Endpoint());
	HTTPHeaders headers;
	headers.InsertIfAbsent("X-Empty", "");
	headers.InsertIfAbsent("X-Whitespace", " \t ");
	headers.InsertIfAbsent("X-Value", "value");
	HeadRequestInfo request(server.HTTPPath(), headers, params);
	auto response = http_util.Request(request, client);
	REQUIRE(response);
	REQUIRE(response->Success());

	auto observations = server.Observations();
	REQUIRE(observations.size() == 1);
	REQUIRE(MockS3HeaderValues(observations[0], "X-Empty") == vector<string> {""});
	REQUIRE(MockS3HeaderValues(observations[0], "X-Whitespace") == vector<string> {""});
	REQUIRE(MockS3HeaderValues(observations[0], "X-Value") == vector<string> {"value"});
}

static void RunHTTPStateCounterScenario(HTTPFSUtil &http_util) {
	MockS3ServerConfig config;
	config.http_response.object_put_body = "put response";
	config.http_response.object_delete_body = "delete response";
	config.http_response.options_body = "options response";
	MockS3Server server(std::move(config));
	auto state = make_shared_ptr<HTTPState>();
	HTTPFSParams params(http_util);
	params.state = state;
	auto client = http_util.InitializeClient(params, "http://" + server.Endpoint());
	const string put_body = "put";
	const string post_body = "post";

	HeadRequestInfo head(server.HTTPPath(), HTTPHeaders(), params);
	auto head_response = http_util.Request(head, client);
	REQUIRE(head_response);

	GetRequestInfo get(server.HTTPPath(), HTTPHeaders(), params, nullptr, nullptr);
	auto get_response = http_util.Request(get, client);
	REQUIRE(get_response);

	PutRequestInfo put(server.HTTPPath(), HTTPHeaders(), params, const_data_ptr_cast(put_body.data()), put_body.size(),
	                   "application/octet-stream");
	auto put_response = http_util.Request(put, client);
	REQUIRE(put_response);

	PostRequestInfo post(server.HTTPPath() + "?uploads=", HTTPHeaders(), params, const_data_ptr_cast(post_body.data()),
	                     post_body.size());
	auto post_response = http_util.Request(post, client);
	REQUIRE(post_response);

	DeleteRequestInfo delete_request(server.HTTPPath(), HTTPHeaders(), params);
	auto delete_response = http_util.Request(delete_request, client);
	REQUIRE(delete_response);

	OptionsRequestInfo options(server.HTTPPath(), HTTPHeaders(), params);
	auto options_response = http_util.Request(options, client);
	REQUIRE(options_response);

	auto counters = state->GetCounters();
	REQUIRE(counters.head_count == 1);
	REQUIRE(counters.get_count == 1);
	REQUIRE(counters.put_count == 1);
	REQUIRE(counters.post_count == 1);
	REQUIRE(counters.delete_count == 1);
	REQUIRE(counters.options_count == 1);
	REQUIRE(counters.total_bytes_sent == put_body.size() + post_body.size());
	REQUIRE(counters.total_bytes_received == head_response->body.size() + get_response->body.size() +
	                                             put_response->body.size() + post_response->body.size() +
	                                             delete_response->body.size() + options_response->body.size());
	REQUIRE_FALSE(state->IsEmpty());
	state->Reset();
	REQUIRE(state->IsEmpty());
}

static void RunCurlConnectionCachingPolicyScenario() {
	HTTPFSCurlUtil caching_enabled(true);
	HTTPFSCurlUtil caching_disabled(false);
	REQUIRE(caching_enabled.GetTransportReusePolicy() == HTTPTransportReusePolicy::SHARED);
	REQUIRE(caching_disabled.GetTransportReusePolicy() == HTTPTransportReusePolicy::EPHEMERAL);
}

static void RunConnectionCompatibilityScenario(HTTPFSUtil &http_util) {
	HTTPFSParams params(http_util);
	REQUIRE_FALSE(params.CanReuseTransport());
	REQUIRE_FALSE(HTTPFSConnectionConfig::Create(params).reuse_domain.IsValid());
	params.http_proxy = "proxy.test";
	params.http_proxy_port = 8080;
	params.http_proxy_username = "user";
	params.http_proxy_password = "password";
	params.override_verify_ssl = true;
	params.verify_ssl = true;
	REQUIRE(params.VerifyServerCertificate());
	auto client = http_util.InitializeClient(params, "http://localhost");
	REQUIRE(client->CanReuse(params));
	REQUIRE(params.GetTransportReuseDomain() != 0);

	HTTPFSParams equivalent(http_util);
	equivalent.http_proxy = params.http_proxy;
	equivalent.http_proxy_port = params.http_proxy_port;
	equivalent.http_proxy_username = params.http_proxy_username;
	equivalent.http_proxy_password = params.http_proxy_password;
	equivalent.override_verify_ssl = params.override_verify_ssl;
	equivalent.verify_ssl = params.verify_ssl;
	equivalent.RefreshTransportReuseDomain();
	REQUIRE(equivalent.GetTransportReuseDomain() == params.GetTransportReuseDomain());

	auto require_incompatible = [&](const std::function<void(HTTPFSParams &)> &modify) {
		auto changed = params;
		modify(changed);
		REQUIRE_FALSE(client->CanReuse(changed));
		REQUIRE_THROWS_WITH(client->Initialize(changed), Catch::Contains("transport parameters changed"));
	};
	require_incompatible([](HTTPFSParams &changed) { changed.http_proxy = "other-proxy.test"; });
	require_incompatible([](HTTPFSParams &changed) { changed.http_proxy_port = 8123; });
	require_incompatible([](HTTPFSParams &changed) { changed.http_proxy_username = "other-user"; });
	require_incompatible([](HTTPFSParams &changed) { changed.http_proxy_password = "other-password"; });
	require_incompatible([](HTTPFSParams &changed) { changed.http_proxy.clear(); });
	require_incompatible([](HTTPFSParams &changed) { changed.ca_cert_file = "/tmp/test-ca.pem"; });
	require_incompatible([](HTTPFSParams &changed) { changed.verify_ssl = false; });
	require_incompatible([](HTTPFSParams &changed) { changed.override_verify_ssl = false; });

	auto bearer_changed = params;
	bearer_changed.bearer_token = "token";
	bearer_changed.RefreshTransportReuseDomain();
	REQUIRE(bearer_changed.GetTransportReuseDomain() == params.GetTransportReuseDomain());
	REQUIRE(client->CanReuse(bearer_changed));

	auto ignored_backend_default = params;
	if (http_util.GetName() == "HTTPFS-Curl") {
		ignored_backend_default.enable_curl_server_cert_verification = false;
	} else {
		ignored_backend_default.enable_server_cert_verification = true;
	}
	ignored_backend_default.RefreshTransportReuseDomain();
	REQUIRE(ignored_backend_default.GetTransportReuseDomain() == params.GetTransportReuseDomain());

	HTTPFSParams backend_default(http_util);
	REQUIRE(backend_default.VerifyServerCertificate() == (http_util.GetName() == "HTTPFS-Curl"));
	backend_default.RefreshTransportReuseDomain();
	auto changed_backend_default = backend_default;
	if (http_util.GetName() == "HTTPFS-Curl") {
		changed_backend_default.enable_curl_server_cert_verification = false;
	} else {
		changed_backend_default.enable_server_cert_verification = true;
	}
	changed_backend_default.RefreshTransportReuseDomain();
	REQUIRE(changed_backend_default.VerifyServerCertificate() != backend_default.VerifyServerCertificate());
	REQUIRE(changed_backend_default.GetTransportReuseDomain() != backend_default.GetTransportReuseDomain());

	HTTPFSParams first_without_proxy(http_util);
	first_without_proxy.http_proxy_port = 1234;
	first_without_proxy.http_proxy_username = "ignored-user";
	first_without_proxy.http_proxy_password = "ignored-password";
	first_without_proxy.RefreshTransportReuseDomain();
	HTTPFSParams second_without_proxy(http_util);
	second_without_proxy.http_proxy_port = 5678;
	second_without_proxy.http_proxy_username = "other-ignored-user";
	second_without_proxy.http_proxy_password = "other-ignored-password";
	second_without_proxy.RefreshTransportReuseDomain();
	REQUIRE(first_without_proxy.GetTransportReuseDomain() == second_without_proxy.GetTransportReuseDomain());
}

static void RunTransportReuseDomainBoundScenario() {
	HTTPFSUtil http_util;
	for (idx_t domain = 0; domain < 256; domain++) {
		HTTPFSParams params(http_util);
		params.http_proxy = "proxy" + to_string(domain) + ".test";
		params.RefreshTransportReuseDomain();
		REQUIRE(params.CanReuseTransport());
	}
	HTTPFSParams overflow(http_util);
	overflow.http_proxy = "overflow-proxy.test";
	overflow.RefreshTransportReuseDomain();
	REQUIRE(overflow.GetTransportReuseDomain() != 0);
	REQUIRE_FALSE(overflow.CanReuseTransport());
	overflow.http_proxy = "changed-overflow-proxy.test";
	REQUIRE_THROWS_WITH(http_util.InitializeClient(overflow, "http://localhost"),
	                    Catch::Contains("transport parameters changed"));
}

static void RunRawParametersScenario() {
	HTTPFSUtil http_util;
	DuckDB db(nullptr);
	Context &context = db.instance->GetContext();
	for (idx_t domain = 0; domain < 300; domain++) {
		auto params = HTTPFSUtil::InitializeRawParameters(http_util, context, nullptr);
		params->http_proxy = "unused-proxy" + to_string(domain) + ".test";
		REQUIRE(params->GetTransportReuseDomain() == 0);
	}
	HTTPFSParams finalized(http_util);
	finalized.http_proxy = "first-finalized-proxy.test";
	finalized.RefreshTransportReuseDomain();
	REQUIRE(finalized.GetTransportReuseDomain() == 1);
}

static void RunSnapshotProviderDomainScenario() {
	HTTPFSUtil captured_provider;
	HTTPFSUtil current_provider;
	HTTPFSParams captured_params(captured_provider);
	captured_params.http_proxy = "stale-proxy.test";
	captured_params.RefreshTransportReuseDomain();
	HTTPFSParams refreshed_params(current_provider);
	refreshed_params.http_proxy = "fresh-proxy.test";
	refreshed_params.RefreshTransportReuseDomain();
	REQUIRE(captured_params.GetTransportReuseDomain() == refreshed_params.GetTransportReuseDomain());

	auto merged_params = captured_params;
	merged_params.http_proxy = refreshed_params.http_proxy;
	HTTPRequestSnapshot replacement(merged_params);
	HTTPFSParams expected(captured_provider);
	expected.http_proxy = refreshed_params.http_proxy;
	expected.RefreshTransportReuseDomain();
	REQUIRE(replacement.Params().GetTransportReuseDomain() == expected.GetTransportReuseDomain());
	REQUIRE(replacement.Params().GetTransportReuseDomain() != refreshed_params.GetTransportReuseDomain());
}

static void RunConnectionReuseScenario(const string &client_implementation) {
	MockS3Server server {MockS3ServerConfig()};
	DuckDB db(nullptr);
	Connection con(db);
	HTTPTestHelper::Configure(db, con, 0, client_implementation, true);
	HTTPTestHelper::RequireQueryOk(con, "BEGIN TRANSACTION");
	auto session = db.instance->config.GetHTTPTransportManager().CreateSession(*con.context, server.HTTPPath());
	auto &params = session.Parameters();

	for (idx_t i = 0; i < 2; i++) {
		HeadRequestInfo request(server.HTTPPath(), HTTPHeaders(), params);
		auto response = session.Request(request);
		REQUIRE(response);
		REQUIRE(response->Success());
	}

	auto observations = server.Observations();
	auto ports = HTTPTestHelper::RequestPorts(observations, "HEAD", 200);
	INFO(MockS3DescribeObservations(observations));
	REQUIRE(ports.size() == 2);
	REQUIRE(ports[0] != 0);
	REQUIRE(ports[0] == ports[1]);
	HTTPTestHelper::RequireQueryOk(con, "COMMIT");
}

} // namespace

TEST_CASE("HTTP request sessions allow follow-up requests after completed errors", "[httpfs][request-session]") {
	SECTION("httplib allows a follow-up request") {
		RunCompletedErrorFollowup("httplib");
	}
	SECTION("curl allows a follow-up request") {
		RunCompletedErrorFollowup("curl");
	}
}

TEST_CASE("Curl terminal transport errors are not reused", "[httpfs][request-session]") {
	RunCurlTerminalTransportErrorIsNotReused();
}

TEST_CASE("HTTP GET callbacks distinguish completed errors from failed transfers", "[httpfs][get-completion]") {
	const auto use_curl = GENERATE(false, true);
	const auto truncate = GENERATE(false, true);
	const idx_t retries = GENERATE(0, 1);
	HTTPFSUtil httplib_util;
	HTTPFSCurlUtil curl_util;
	HTTPFSUtil &http_util = use_curl ? curl_util : httplib_util;
	CAPTURE(http_util.GetName(), truncate, retries);

	MockS3ServerConfig config;
	config.failures.transient_get_failures = 1;
	config.failures.failure_is_request_timeout = false;
	config.failures.truncate_failure_transfer = truncate;
	const auto object_data = config.object.data;
	MockS3Server server(std::move(config));

	HTTPFSParams params(http_util);
	params.retries = retries;
	params.retry_wait_ms = 0;
	params.timeout = 5;
	idx_t response_calls = 0;
	idx_t content_calls = 0;
	HTTPStatusCode callback_status = HTTPStatusCode::INVALID;
	string callback_body;
	string content;
	GetRequestInfo request(
	    server.HTTPPath(), HTTPHeaders(), params,
	    [&](const HTTPResponse &response) {
		    response_calls++;
		    callback_status = response.status;
		    callback_body = response.body;
		    CHECK(callback_body.empty());
		    return response.Success() ? HTTPResponseAction::CONTINUE : HTTPResponseAction::BUFFER_BOUNDED;
	    },
	    [&](const_data_ptr_t data, idx_t size) {
		    content_calls++;
		    content.append(const_char_ptr_cast(data), size);
		    return HTTPResponseAction::CONTINUE;
	    });
	request.error_policy = HTTPErrorPolicy::RETURN_ERRORS;
	auto response = http_util.Request(request);
	REQUIRE(response);
	const bool retried = truncate && retries > 0;
	const bool failed_transfer = truncate && !retried;
	CHECK(response->HasRequestError() == failed_transfer);
	CHECK(response->status == (retried ? HTTPStatusCode::OK_200 : HTTPStatusCode::BadRequest_400));
	CHECK(response->Success() == retried);
	CHECK(response_calls == (retried ? 2 : 1));
	CHECK(content == (retried ? object_data : string()));
	CHECK(server.Observations().size() == (retried ? 2 : 1));
	if (failed_transfer) {
		CHECK(response->request_error_type ==
		      (use_curl ? HTTPRequestErrorType::TRANSPORT : HTTPRequestErrorType::UNKNOWN));
		CHECK_FALSE(response->message.empty());
		CHECK(response->HasHeader("Content-Length"));
		CHECK(response->body == "<");
	} else {
		CHECK(callback_status == response->status);
		if (!retried) {
			CHECK(StringUtil::Contains(response->body, "InvalidRequest"));
		}
	}
	if (!retried) {
		CHECK(content_calls == 0);
	}
}

TEST_CASE("HTTP GET delivers range headers before content and buffers requests without callbacks",
          "[httpfs][get-completion]") {
	const auto use_curl = GENERATE(false, true);
	HTTPFSUtil httplib_util;
	HTTPFSCurlUtil curl_util;
	HTTPFSUtil &http_util = use_curl ? curl_util : httplib_util;
	CAPTURE(http_util.GetName());
	MockS3ServerConfig config;
	config.object.data += string(65536, 'x');
	MockS3Server server(std::move(config));
	HTTPFSParams params(http_util);
	params.retries = 0;
	params.timeout = 5;
	auto client = http_util.InitializeClient(params, "http://" + server.Endpoint());
	HTTPHeaders headers;
	headers.Set("Range", "bytes=0-3");
	idx_t response_calls = 0;
	optional_ptr<const HTTPResponse> delivered_response;
	string diagnostic;
	string content;
	GetRequestInfo request(
	    server.HTTPPath(), headers, params,
	    [&](const HTTPResponse &response) {
		    response_calls++;
		    CHECK(response.status == HTTPStatusCode::PartialContent_206);
		    delivered_response = &response;
		    diagnostic = response.message;
		    CHECK(response.GetHeaderValue("Content-Range") == "bytes 0-3/" + to_string(server.ObjectData().size()));
		    CHECK(content.empty());
		    CHECK(response.body.empty());
		    return HTTPResponseAction::CONTINUE;
	    },
	    [&](const_data_ptr_t data, idx_t size) {
		    CHECK(response_calls == 1);
		    content.append(const_char_ptr_cast(data), size);
		    return HTTPResponseAction::CONTINUE;
	    });
	auto response = http_util.Request(request, client);
	REQUIRE(response);
	REQUIRE(response->Success());
	CHECK(response_calls == 1);
	CHECK(content == server.ObjectData().substr(0, 4));
	CHECK(response->body.empty());
	CHECK(delivered_response.get() == response.get());
	CHECK_FALSE(diagnostic.empty());
	CHECK(response->message == diagnostic);
	CHECK(response->GetDiagnostic() == diagnostic);

	GetRequestInfo buffered(server.HTTPPath(), HTTPHeaders(), params, nullptr, nullptr);
	response = http_util.Request(buffered, client);
	REQUIRE(response);
	REQUIRE(response->Success());
	CHECK(response->body == server.ObjectData());
	CHECK(response_calls == 1);

	GetRequestInfo response_only(server.HTTPPath(), HTTPHeaders(), params, [&](const HTTPResponse &response) {
		response_calls++;
		CHECK(response.body.empty());
		return HTTPResponseAction::CONTINUE;
	});
	response = http_util.Request(response_only, client);
	REQUIRE(response->Success());
	CHECK(response->body == server.ObjectData());
	CHECK(response_calls == 2);
}

TEST_CASE("HTTP GET consumer stops and exceptions do not retry and allow client reuse", "[httpfs][get-completion]") {
	const auto use_curl = GENERATE(false, true);
	HTTPFSUtil httplib_util;
	HTTPFSCurlUtil curl_util;
	HTTPFSUtil &http_util = use_curl ? curl_util : httplib_util;
	CAPTURE(http_util.GetName());
	bool stop_in_body = false;
	bool throw_in_callback = false;
	SECTION("Header STOP") {
	}
	SECTION("Content STOP") {
		stop_in_body = true;
	}
	SECTION("Header exception") {
		throw_in_callback = true;
	}
	SECTION("Content exception") {
		stop_in_body = true;
		throw_in_callback = true;
	}
	MockS3ServerConfig config;
	config.auth.refresh_target = MockS3RefreshTarget::FULL_GET;
	config.auth.stale_authorization = "Bearer rejected";
	config.auth.stale_status = 503;
	MockS3Server server(std::move(config));
	HTTPFSParams params(http_util);
	params.retries = 1;
	params.retry_wait_ms = 0;
	params.timeout = 5;
	auto client = http_util.InitializeClient(params, "http://" + server.Endpoint());
	auto stop = [&]() -> HTTPResponseAction {
		if (throw_in_callback) {
			throw IOException("consumer callback failed");
		}
		return HTTPResponseAction::STOP;
	};
	idx_t response_calls = 0;
	idx_t content_calls = 0;
	HTTPHeaders headers;
	headers.Set("Authorization", "Bearer rejected");
	GetRequestInfo request(
	    server.HTTPPath(), headers, params,
	    [&](const HTTPResponse &response) {
		    response_calls++;
		    CHECK(response.body.empty());
		    return stop_in_body ? HTTPResponseAction::CONTINUE : stop();
	    },
	    [&](const_data_ptr_t, idx_t) {
		    content_calls++;
		    return stop();
	    });
	request.error_policy = HTTPErrorPolicy::RETURN_ERRORS;
	if (throw_in_callback) {
		REQUIRE_THROWS_WITH(http_util.Request(request, client), Catch::Contains("consumer callback failed"));
	} else {
		auto response = http_util.Request(request, client);
		REQUIRE(response);
		CHECK_FALSE(response->HasRequestError());
		CHECK(response->status == HTTPStatusCode::ServiceUnavailable_503);
		CHECK(response->body.empty());
	}
	CHECK(response_calls == 1);
	CHECK(content_calls == (stop_in_body ? 1 : 0));
	if (use_curl) {
		CHECK(request.bytes_received > 0);
	}
	CHECK(server.Observations().size() == 1);
	GetRequestInfo followup(server.HTTPPath(), HTTPHeaders(), params);
	auto response = http_util.Request(followup, client);
	REQUIRE(response->Success());
	CHECK(response->body == server.ObjectData());
	CHECK(server.Observations().size() == 2);
}

TEST_CASE("HTTP GET consumers choose whether error bodies stream or buffer", "[httpfs][get-completion]") {
	const auto use_curl = GENERATE(false, true);
	HTTPFSUtil httplib_util;
	HTTPFSCurlUtil curl_util;
	HTTPFSUtil &http_util = use_curl ? curl_util : httplib_util;
	CAPTURE(http_util.GetName());
	HTTPResponseAction header_action = HTTPResponseAction::CONTINUE;
	HTTPResponseAction content_action = HTTPResponseAction::CONTINUE;
	SECTION("CONTINUE streams error bodies") {
	}
	SECTION("Header BUFFER bypasses the content callback") {
		header_action = HTTPResponseAction::BUFFER;
	}
	SECTION("Content BUFFER retains its current chunk and the rest") {
		content_action = HTTPResponseAction::BUFFER;
	}
	SECTION("BUFFER_BOUNDED consumes the complete transfer") {
		header_action = HTTPResponseAction::BUFFER_BOUNDED;
	}
	MockS3ServerConfig config;
	config.auth.refresh_target = MockS3RefreshTarget::FULL_GET;
	config.auth.stale_authorization = "Bearer rejected";
	config.auth.stale_status = 401;
	config.auth.stale_error_code = string(65536 + 100, 'x');
	const auto expected =
	    "<Error><Code>" + config.auth.stale_error_code + "</Code><Message>stale credentials</Message></Error>";
	MockS3Server server(std::move(config));
	HTTPFSParams params(http_util);
	params.retries = 0;
	params.timeout = 5;
	auto client = http_util.InitializeClient(params, "http://" + server.Endpoint());
	HTTPHeaders headers;
	headers.Set("Authorization", "Bearer rejected");
	idx_t response_calls = 0;
	idx_t content_calls = 0;
	string content;
	GetRequestInfo request(
	    server.HTTPPath(), headers, params,
	    [&](const HTTPResponse &response) {
		    response_calls++;
		    CHECK(response.status == HTTPStatusCode::Unauthorized_401);
		    CHECK(response.body.empty());
		    return header_action;
	    },
	    [&](const_data_ptr_t data, idx_t size) {
		    CHECK(response_calls == 1);
		    content_calls++;
		    if (content_action == HTTPResponseAction::CONTINUE) {
			    content.append(const_char_ptr_cast(data), size);
		    }
		    return content_action;
	    });
	request.error_policy = HTTPErrorPolicy::RETURN_ERRORS;
	auto response = http_util.Request(request, client);
	REQUIRE(response);
	CHECK_FALSE(response->HasRequestError());
	CHECK(response_calls == 1);
	CHECK(request.bytes_received == expected.size());
	CHECK(response->status == HTTPStatusCode::Unauthorized_401);
	const bool buffered =
	    header_action != HTTPResponseAction::CONTINUE || content_action != HTTPResponseAction::CONTINUE;
	const auto retained = header_action == HTTPResponseAction::BUFFER_BOUNDED ? expected.substr(0, 65536) : expected;
	CHECK(response->body == (buffered ? retained : string()));
	CHECK(content == (buffered ? string() : expected));
	if (header_action != HTTPResponseAction::CONTINUE) {
		CHECK(content_calls == 0);
	}
	GetRequestInfo followup(server.HTTPPath(), HTTPHeaders(), params);
	REQUIRE(http_util.Request(followup, client)->Success());
	CHECK(server.Observations().size() == 2);
}

TEST_CASE("HTTP GET delivers final 204 headers once", "[httpfs][get-completion]") {
	const auto use_curl = GENERATE(false, true);
	HTTPFSUtil httplib_util;
	HTTPFSCurlUtil curl_util;
	HTTPFSUtil &http_util = use_curl ? curl_util : httplib_util;
	CAPTURE(http_util.GetName());
	MockS3ServerConfig config;
	config.auth.refresh_target = MockS3RefreshTarget::FULL_GET;
	config.auth.stale_authorization = "Bearer no-content";
	config.auth.stale_status = 204;
	MockS3Server server(std::move(config));
	HTTPFSParams params(http_util);
	params.retries = 0;
	params.timeout = 5;
	HTTPHeaders headers;
	headers.Set("Authorization", "Bearer no-content");
	idx_t response_calls = 0;
	idx_t content_calls = 0;
	GetRequestInfo request(
	    server.HTTPPath(), headers, params,
	    [&](const HTTPResponse &response) {
		    response_calls++;
		    CHECK(response.status == HTTPStatusCode::NoContent_204);
		    CHECK(response.body.empty());
		    return HTTPResponseAction::CONTINUE;
	    },
	    [&](const_data_ptr_t, idx_t) {
		    content_calls++;
		    return HTTPResponseAction::CONTINUE;
	    });
	auto response = http_util.Request(request);
	REQUIRE(response->Success());
	CHECK(response->status == HTTPStatusCode::NoContent_204);
	CHECK(response_calls == 1);
	CHECK(content_calls == 0);
	CHECK(response->body.empty());
}

TEST_CASE("Curl terminal GET redirects deliver headers and the complete body",
          "[httpfs][curl][get-response-delivery]") {
	const auto redirect_case = GENERATE(0, 1, 2);
	CAPTURE(redirect_case);
	MockS3ServerConfig config;
	config.auth.refresh_target = MockS3RefreshTarget::FULL_GET;
	config.auth.stale_authorization = "Bearer terminal-redirect";
	config.auth.stale_status = 302;
	if (redirect_case == 0) {
		config.auth.response_headers.emplace_back("Location", "/must-not-follow");
	} else if (redirect_case == 2) {
		config.auth.response_headers.emplace_back("Location", "");
	}
	const auto expected =
	    "<Error><Code>" + config.auth.stale_error_code + "</Code><Message>stale credentials</Message></Error>";
	MockS3Server server(std::move(config));
	HTTPFSCurlUtil http_util;
	HTTPFSParams params(http_util);
	params.retries = 0;
	params.timeout = 5;
	params.follow_location = redirect_case != 0;
	HTTPHeaders headers;
	headers.Set("Authorization", "Bearer terminal-redirect");
	idx_t response_calls = 0;
	optional_ptr<const HTTPResponse> callback_response;
	string content;
	GetRequestInfo request(
	    server.HTTPPath(), headers, params,
	    [&](const HTTPResponse &response) {
		    response_calls++;
		    callback_response = &response;
		    CHECK(response.status == HTTPStatusCode::Found_302);
		    CHECK(response.GetHeaderValue("Content-Length") == to_string(expected.size()));
		    CHECK(response.HasHeader("Location") == (redirect_case != 1));
		    if (redirect_case == 2) {
			    CHECK(response.GetHeaderValue("Location").empty());
		    }
		    CHECK(response.body.empty());
		    CHECK(content.empty());
		    return HTTPResponseAction::CONTINUE;
	    },
	    [&](const_data_ptr_t data, idx_t size) {
		    CHECK(response_calls == 1);
		    content.append(const_char_ptr_cast(data), size);
		    return HTTPResponseAction::CONTINUE;
	    });
	request.error_policy = HTTPErrorPolicy::RETURN_ERRORS;
	auto response = http_util.Request(request);
	REQUIRE(response);
	CHECK_FALSE(response->HasRequestError());
	CHECK(response->status == HTTPStatusCode::Found_302);
	CHECK(response_calls == 1);
	CHECK(callback_response.get() == response.get());
	CHECK(content == expected);
	CHECK(response->body.empty());
	CHECK(request.bytes_received == expected.size());
	auto observations = server.Observations();
	REQUIRE(observations.size() == 1);
	CHECK(observations[0].method == "GET");
	CHECK(observations[0].status == 302);
}

TEST_CASE("Curl GET delivers only the followed response to core", "[httpfs][curl][get-response-delivery]") {
	const auto change_request_params = GENERATE(false, true);
	CAPTURE(change_request_params);
	const auto redirect_status = 302;
	MockS3ServerConfig target_config;
	target_config.full_get.response_headers.emplace_back("X-Final", "final");
	MockS3Server target(std::move(target_config));
	MockS3ServerConfig config;
	config.auth.refresh_target = MockS3RefreshTarget::FULL_GET;
	config.auth.stale_authorization = "Bearer redirect";
	config.auth.stale_status = redirect_status;
	config.auth.response_headers.emplace_back("Location", "");
	config.auth.response_headers.emplace_back("Location", target.HTTPPath());
	config.auth.response_headers.emplace_back("X-Intermediate", "intermediate");
	MockS3Server server(std::move(config));
	HTTPFSCurlUtil http_util;
	HTTPFSParams params(http_util);
	params.retries = 0;
	params.timeout = 5;
	params.follow_location = true;
	HTTPHeaders headers;
	headers.Set("Authorization", "Bearer redirect");
	idx_t response_calls = 0;
	optional_ptr<const HTTPResponse> callback_response;
	GetRequestInfo request(server.HTTPPath(), headers, params, [&](const HTTPResponse &response) {
		response_calls++;
		callback_response = &response;
		CHECK(response.status == HTTPStatusCode::OK_200);
		CHECK(response.GetHeaderValue("X-Final") == "final");
		CHECK_FALSE(response.HasHeader("X-Intermediate"));
		CHECK(response.body.empty());
		return HTTPResponseAction::CONTINUE;
	});
	request.error_policy = HTTPErrorPolicy::RETURN_ERRORS;
	auto client = http_util.InitializeClient(params, request.proto_host_port);
	if (change_request_params) {
		// A supplied client retains its configured follow policy.
		params.follow_location = false;
	}
	auto response = http_util.Request(request, client);
	REQUIRE(response);
	CHECK_FALSE(response->HasRequestError());
	CHECK(response->status == HTTPStatusCode::OK_200);
	CHECK(response_calls == 1);
	CHECK(callback_response.get() == response.get());
	CHECK(response->body == target.ObjectData());
	CHECK(request.bytes_received == target.ObjectData().size());
	auto redirects = server.Observations();
	REQUIRE(redirects.size() == 1);
	CHECK(redirects[0].method == "GET");
	CHECK(redirects[0].status == redirect_status);
	auto final_requests = target.Observations();
	REQUIRE(final_requests.size() == 1);
	CHECK(final_requests[0].method == "GET");
	CHECK(final_requests[0].status == 200);
}

TEST_CASE("Curl failed GET redirects do not publish intermediate headers", "[httpfs][curl][get-response-delivery]") {
	const string location = GENERATE("unsupported-httpfs-test://invalid.test/file", "http://[invalid-ipv6]/file");
	CAPTURE(location);
	MockS3ServerConfig config;
	config.auth.refresh_target = MockS3RefreshTarget::FULL_GET;
	config.auth.stale_authorization = "Bearer redirect";
	config.auth.stale_status = 302;
	config.auth.response_headers.emplace_back("Location", location);
	MockS3Server server(std::move(config));
	HTTPFSCurlUtil http_util;
	HTTPFSParams params(http_util);
	params.retries = 1;
	params.retry_wait_ms = 0;
	params.timeout = 5;
	params.follow_location = true;
	HTTPHeaders headers;
	headers.Set("Authorization", "Bearer redirect");
	idx_t response_calls = 0;
	idx_t content_calls = 0;
	GetRequestInfo request(
	    server.HTTPPath(), headers, params,
	    [&](const HTTPResponse &) {
		    response_calls++;
		    return HTTPResponseAction::CONTINUE;
	    },
	    [&](const_data_ptr_t, idx_t) {
		    content_calls++;
		    return HTTPResponseAction::CONTINUE;
	    });
	request.error_policy = HTTPErrorPolicy::RETURN_ERRORS;
	auto response = http_util.Request(request);
	REQUIRE(response);
	CHECK(response->HasRequestError());
	CHECK(response_calls == 0);
	CHECK(content_calls == 0);
	CHECK(response->body.empty());
	auto observations = server.Observations();
	REQUIRE(observations.size() == 2);
	for (const auto &observation : observations) {
		CHECK(observation.method == "GET");
		CHECK(observation.status == 302);
	}
}

TEST_CASE("Curl bodyless GET 304 is terminal even with Location", "[httpfs][curl][get-response-delivery]") {
	const auto has_location = GENERATE(false, true);
	CAPTURE(has_location);
	MockS3Server target {MockS3ServerConfig()};
	MockS3ServerConfig config;
	config.auth.refresh_target = MockS3RefreshTarget::FULL_GET;
	config.auth.stale_authorization = "Bearer not-modified";
	config.auth.stale_status = 304;
	if (has_location) {
		config.auth.response_headers = {{"Location", ""}, {"Location", target.HTTPPath()}};
	}
	MockS3Server server(std::move(config));
	HTTPFSCurlUtil http_util;
	HTTPFSParams params(http_util);
	params.retries = 0;
	params.timeout = 5;
	params.follow_location = true;
	HTTPHeaders headers;
	headers.Set("Authorization", "Bearer not-modified");
	idx_t response_calls = 0;
	idx_t content_calls = 0;
	optional_ptr<const HTTPResponse> callback_response;
	GetRequestInfo request(
	    server.HTTPPath(), headers, params,
	    [&](const HTTPResponse &response) {
		    response_calls++;
		    callback_response = &response;
		    CHECK(response.status == HTTPStatusCode::NotModified_304);
		    CHECK(response.HasHeader("Location") == has_location);
		    CHECK(response.body.empty());
		    return HTTPResponseAction::CONTINUE;
	    },
	    [&](const_data_ptr_t, idx_t) {
		    content_calls++;
		    return HTTPResponseAction::CONTINUE;
	    });
	request.error_policy = HTTPErrorPolicy::RETURN_ERRORS;
	auto response = http_util.Request(request);
	REQUIRE(response);
	CHECK_FALSE(response->HasRequestError());
	CHECK(response->status == HTTPStatusCode::NotModified_304);
	CHECK(response_calls == 1);
	CHECK(callback_response.get() == response.get());
	CHECK(content_calls == 0);
	CHECK(response->body.empty());
	CHECK(request.bytes_received == 0);
	auto observations = server.Observations();
	REQUIRE(observations.size() == 1);
	CHECK(observations[0].method == "GET");
	CHECK(observations[0].status == 304);
	CHECK(target.Observations().empty());
}

TEST_CASE("Curl HEAD and bodyless DELETE deliver final headers once", "[httpfs][curl][response-delivery]") {
	const auto use_delete = GENERATE(false, true);
	CAPTURE(use_delete);
	MockS3Server server {MockS3ServerConfig()};
	HTTPFSCurlUtil http_util;
	HTTPFSParams params(http_util);
	params.retries = 0;
	params.timeout = 5;
	HeadRequestInfo head(server.HTTPPath(), HTTPHeaders(), params);
	DeleteRequestInfo delete_request(server.HTTPPath(), HTTPHeaders(), params);
	BaseRequest &request = use_delete ? static_cast<BaseRequest &>(delete_request) : static_cast<BaseRequest &>(head);
	const auto expected_status = use_delete ? HTTPStatusCode::NoContent_204 : HTTPStatusCode::OK_200;
	idx_t response_calls = 0;
	idx_t content_calls = 0;
	optional_ptr<const HTTPResponse> callback_response;
	request.response_headers_handler = [&](const HTTPResponse &response) {
		response_calls++;
		callback_response = &response;
		CHECK(response.status == expected_status);
		CHECK(response.body.empty());
		if (!use_delete) {
			CHECK(response.GetHeaderValue("Content-Length") == to_string(server.ObjectData().size()));
		}
		return HTTPResponseAction::CONTINUE;
	};
	request.response_content_handler = [&](const_data_ptr_t, idx_t) {
		content_calls++;
		return HTTPResponseAction::CONTINUE;
	};
	auto response = http_util.Request(request);
	REQUIRE(response);
	CHECK_FALSE(response->HasRequestError());
	CHECK(response->status == expected_status);
	CHECK(response_calls == 1);
	CHECK(callback_response.get() == response.get());
	CHECK(content_calls == 0);
	CHECK(response->body.empty());
	CHECK(request.bytes_received == 0);
	auto observations = server.Observations();
	REQUIRE(observations.size() == 1);
	CHECK(observations[0].method == (use_delete ? "DELETE" : "HEAD"));
	CHECK(observations[0].status == (use_delete ? 204 : 200));
	CHECK(observations[0].body_size == 0);
}

TEST_CASE("Curl DELETE and OPTIONS deliver headers before streamed or buffered bodies",
          "[httpfs][curl][response-delivery]") {
	const auto use_delete = GENERATE(false, true);
	const auto stream = GENERATE(false, true);
	CAPTURE(use_delete, stream);
	MockS3ServerConfig config;
	config.http_response.object_delete_body = "delete response";
	config.http_response.options_body = "options response";
	const auto expected = use_delete ? config.http_response.object_delete_body : config.http_response.options_body;
	MockS3Server server(std::move(config));
	HTTPFSCurlUtil http_util;
	HTTPFSParams params(http_util);
	params.retries = 0;
	params.timeout = 5;
	DeleteRequestInfo delete_request(server.HTTPPath(), HTTPHeaders(), params);
	OptionsRequestInfo options(server.HTTPPath(), HTTPHeaders(), params);
	BaseRequest &request =
	    use_delete ? static_cast<BaseRequest &>(delete_request) : static_cast<BaseRequest &>(options);
	idx_t response_calls = 0;
	optional_ptr<const HTTPResponse> callback_response;
	string content;
	request.response_headers_handler = [&](const HTTPResponse &response) {
		response_calls++;
		callback_response = &response;
		CHECK(response.status == HTTPStatusCode::OK_200);
		CHECK(response.GetHeaderValue("Content-Length") == to_string(expected.size()));
		CHECK(response.body.empty());
		CHECK(content.empty());
		return HTTPResponseAction::CONTINUE;
	};
	if (stream) {
		request.response_content_handler = [&](const_data_ptr_t data, idx_t size) {
			CHECK(response_calls == 1);
			content.append(const_char_ptr_cast(data), size);
			return HTTPResponseAction::CONTINUE;
		};
	}
	auto response = http_util.Request(request);
	REQUIRE(response);
	CHECK_FALSE(response->HasRequestError());
	CHECK(response->status == HTTPStatusCode::OK_200);
	CHECK(response_calls == 1);
	CHECK(callback_response.get() == response.get());
	CHECK(content == (stream ? expected : string()));
	CHECK(response->body == (stream ? string() : expected));
	CHECK(request.bytes_received == expected.size());
	auto observations = server.Observations();
	REQUIRE(observations.size() == 1);
	CHECK(observations[0].method == (use_delete ? "DELETE" : "OPTIONS"));
	CHECK(observations[0].status == 200);
	CHECK(observations[0].body_size == 0);
}

TEST_CASE("Curl GET DELETE and OPTIONS preserve trailers on the delivered response",
          "[httpfs][curl][response-trailers]") {
	const string method = GENERATE("GET", "DELETE", "OPTIONS");
	CAPTURE(method);
	MockS3ServerConfig config;
	const string expected = "chunked response body";
	const vector<pair<string, string>> trailers = {
	    {"X-Trailer-Only", "trailer"}, {"X-Repeated", "first"}, {"X-Repeated", "second"}};
	config.object.data = expected;
	config.full_get.chunked = true;
	config.full_get.response_headers.emplace_back("X-Repeated", "initial");
	config.full_get.response_trailers = trailers;
	config.http_response.object_delete_body = expected;
	config.http_response.options_body = expected;
	config.http_response.response_trailers = trailers;
	MockS3Server server(std::move(config));
	HTTPFSCurlUtil http_util;
	HTTPFSParams params(http_util);
	params.retries = 0;
	params.timeout = 5;
	GetRequestInfo get(server.HTTPPath(), HTTPHeaders(), params);
	DeleteRequestInfo delete_request(server.HTTPPath(), HTTPHeaders(), params);
	OptionsRequestInfo options(server.HTTPPath(), HTTPHeaders(), params);
	BaseRequest &request = method == "GET"      ? static_cast<BaseRequest &>(get)
	                       : method == "DELETE" ? static_cast<BaseRequest &>(delete_request)
	                                            : static_cast<BaseRequest &>(options);
	idx_t response_calls = 0;
	optional_ptr<const HTTPResponse> callback_response;
	HTTPHeaders initial_headers;
	vector<string> repeated = method == "GET" ? vector<string> {"initial"} : vector<string> {};
	request.response_headers_handler = [&](const HTTPResponse &response) {
		response_calls++;
		callback_response = &response;
		CHECK(response.status == HTTPStatusCode::OK_200);
		CHECK(response.body.empty());
		CHECK_FALSE(response.HasHeader("X-Trailer-Only"));
		CHECK_FALSE(response.HasHeader("__RESPONSE_STATUS__"));
		if (repeated.empty()) {
			CHECK_FALSE(response.HasHeader("X-Repeated"));
		} else {
			CHECK(response.headers.GetHeaderValues("X-Repeated") == repeated);
		}
		CHECK(response.GetHeaderValue("Transfer-Encoding") == "chunked");
		CHECK(response.GetHeaderValue("Trailer") == "X-Trailer-Only, X-Repeated");
		CHECK(response.GetHeaderValue("Content-Type") == "application/octet-stream");
		initial_headers = response.headers;
		return HTTPResponseAction::CONTINUE;
	};
	auto response = http_util.Request(request);
	REQUIRE(response);
	REQUIRE(response->Success());
	CHECK(response_calls == 1);
	CHECK(callback_response.get() == response.get());
	CHECK(response->body == expected);
	CHECK(request.bytes_received == expected.size());
	REQUIRE(response->HasHeader("X-Trailer-Only"));
	CHECK(response->headers.GetHeaderValues("X-Trailer-Only") == vector<string> {"trailer"});
	repeated.emplace_back("first");
	repeated.emplace_back("second");
	CHECK(response->headers.GetHeaderValues("X-Repeated") == repeated);
	CHECK_FALSE(response->HasHeader("__RESPONSE_STATUS__"));
	for (const auto &header : initial_headers) {
		if (!StringUtil::CIEquals(header.first, "X-Repeated")) {
			CHECK(response->headers.GetHeaderValues(header.first) == initial_headers.GetHeaderValues(header.first));
		}
	}
	auto observations = server.Observations();
	REQUIRE(observations.size() == 1);
	CHECK(observations[0].method == method);
	CHECK(observations[0].status == 200);
	CHECK(observations[0].body_size == 0);
}

TEST_CASE("Curl completed DELETE responses merge trailers after headers delivery",
          "[httpfs][curl][response-trailers]") {
	const auto status = GENERATE(200, 503);
	const auto has_body = GENERATE(false, true);
	CAPTURE(status, has_body);
	MockS3ServerConfig config;
	const string expected = has_body ? "response body" : "";
	config.http_response.object_delete_status = status;
	config.http_response.object_delete_body = expected;
	config.http_response.response_trailers = {{"X-Trailer-Only", "trailer"}};
	MockS3Server server(std::move(config));
	HTTPFSCurlUtil http_util;
	HTTPFSParams params(http_util);
	params.retries = 0;
	params.timeout = 5;
	DeleteRequestInfo request(server.HTTPPath(), HTTPHeaders(), params);
	request.error_policy = HTTPErrorPolicy::RETURN_ERRORS;
	idx_t response_calls = 0;
	idx_t content_calls = 0;
	optional_ptr<const HTTPResponse> callback_response;
	string content;
	request.response_headers_handler = [&](const HTTPResponse &response) {
		response_calls++;
		callback_response = &response;
		CHECK(response.status == HTTPUtil::ToStatusCode(status));
		CHECK_FALSE(response.HasHeader("X-Trailer-Only"));
		return HTTPResponseAction::CONTINUE;
	};
	request.response_content_handler = [&](const_data_ptr_t data, idx_t size) {
		CHECK(response_calls == 1);
		content_calls++;
		content.append(const_char_ptr_cast(data), size);
		return HTTPResponseAction::CONTINUE;
	};
	auto response = http_util.Request(request);
	REQUIRE(response);
	CHECK_FALSE(response->HasRequestError());
	CHECK(response->status == HTTPUtil::ToStatusCode(status));
	CHECK(response_calls == 1);
	CHECK(callback_response.get() == response.get());
	CHECK((content_calls > 0) == has_body);
	CHECK(content == expected);
	CHECK(response->body.empty());
	REQUIRE(response->HasHeader("X-Trailer-Only"));
	CHECK(response->headers.GetHeaderValues("X-Trailer-Only") == vector<string> {"trailer"});
	auto observations = server.Observations();
	REQUIRE(observations.size() == 1);
	CHECK(observations[0].method == "DELETE");
	CHECK(observations[0].status == status);
}

TEST_CASE("Curl direct clients restore upload callbacks after HEAD OPTIONS and DELETE",
          "[httpfs][curl][direct-client-reuse]") {
	const string method = GENERATE("HEAD", "OPTIONS", "DELETE");
	CAPTURE(method);
	MockS3ServerConfig config;
	const string put_response_body = "put response";
	const string first_response_body = "first response";
	config.http_response.object_put_body = put_response_body;
	config.http_response.response_trailers = {{"X-Trailer-Only", "trailer"}};
	config.http_response.object_delete_body = first_response_body;
	config.http_response.options_body = first_response_body;
	MockS3Server server(std::move(config));
	HTTPFSCurlUtil http_util;
	HTTPFSParams params(http_util);
	params.retries = 0;
	params.timeout = 5;
	auto client = http_util.InitializeClient(params, "http://" + server.Endpoint());
	HeadRequestInfo head(server.HTTPPath(), HTTPHeaders(), params);
	OptionsRequestInfo options(server.HTTPPath(), HTTPHeaders(), params);
	DeleteRequestInfo delete_request(server.HTTPPath(), HTTPHeaders(), params);
	BaseRequest &request = method == "HEAD"      ? static_cast<BaseRequest &>(head)
	                       : method == "OPTIONS" ? static_cast<BaseRequest &>(options)
	                                             : static_cast<BaseRequest &>(delete_request);
	idx_t response_calls = 0;
	string content;
	request.response_headers_handler = [&](const HTTPResponse &response) {
		response_calls++;
		CHECK(response.body.empty());
		return HTTPResponseAction::CONTINUE;
	};
	request.response_content_handler = [&](const_data_ptr_t data, idx_t size) {
		CHECK(response_calls == 1);
		content.append(const_char_ptr_cast(data), size);
		return HTTPResponseAction::CONTINUE;
	};
	auto response = http_util.Request(request, client);
	REQUIRE(response);
	REQUIRE(response->Success());
	CHECK(response_calls == 1);
	CHECK(response->body.empty());
	CHECK(content == (method == "HEAD" ? string() : first_response_body));

	const string upload_body = "followup upload";
	PutRequestInfo put(server.HTTPPath(), HTTPHeaders(), params, const_data_ptr_cast(upload_body.data()),
	                   upload_body.size(), "application/octet-stream");
	auto put_response = http_util.Request(put, client);
	REQUIRE(put_response);
	REQUIRE(put_response->Success());
	CHECK(put_response->body == put_response_body);
	CHECK(put_response->headers.GetHeaderValues("ETag") == vector<string> {"\"httpfs-refresh-test-upload-etag\""});
	CHECK(put_response->GetHeaderValue("Transfer-Encoding") == "chunked");
	REQUIRE(put_response->HasHeader("X-Trailer-Only"));
	CHECK(put_response->headers.GetHeaderValues("X-Trailer-Only") == vector<string> {"trailer"});
	CHECK(response_calls == 1);
	CHECK(content == (method == "HEAD" ? string() : first_response_body));
	CHECK(server.UploadedObject() == upload_body);
	auto observations = server.Observations();
	REQUIRE(observations.size() == 2);
	CHECK(observations[0].method == method);
	CHECK(observations[0].status == 200);
	CHECK(observations[0].body_size == 0);
	CHECK(observations[1].method == "PUT");
	CHECK(observations[1].status == 200);
	CHECK(observations[1].body_size == upload_body.size());
	CHECK(observations[1].body_digest == MockS3DigestBody(upload_body));
}

TEST_CASE("Curl POST delivers headers before streamed or buffered bodies", "[httpfs][curl][post-response-delivery]") {
	const auto send_post_as_get_request = GENERATE(false, true);
	const auto stream = GENERATE(false, true);
	CAPTURE(send_post_as_get_request, stream);
	MockS3ServerConfig config;
	const string post_body = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
	                         "<InitiateMultipartUploadResult><UploadId>" +
	                         config.upload.upload_id + "</UploadId></InitiateMultipartUploadResult>";
	MockS3Server server(std::move(config));
	const string expected = send_post_as_get_request ? server.ObjectData() : post_body;
	HTTPFSCurlUtil http_util;
	HTTPFSParams params(http_util);
	params.retries = 0;
	params.timeout = 5;
	auto client = http_util.InitializeClient(params, "http://" + server.Endpoint());
	const string payload = "initial post payload";
	PostRequestInfo request(server.HTTPPath() + (send_post_as_get_request ? "" : "?uploads="), HTTPHeaders(), params,
	                        const_data_ptr_cast(payload.data()), payload.size());
	request.send_post_as_get_request = send_post_as_get_request;
	idx_t response_calls = 0;
	optional_ptr<const HTTPResponse> callback_response;
	string content;
	request.response_headers_handler = [&](const HTTPResponse &response) {
		response_calls++;
		callback_response = &response;
		CHECK(response.status == HTTPStatusCode::OK_200);
		CHECK(response.url == request.url);
		CHECK(response.GetHeaderValue("Content-Type") ==
		      (send_post_as_get_request ? "application/octet-stream" : "application/xml"));
		CHECK(response.GetHeaderValue("Content-Length") == to_string(expected.size()));
		CHECK(response.body.empty());
		CHECK(content.empty());
		return HTTPResponseAction::CONTINUE;
	};
	if (stream) {
		request.response_content_handler = [&](const_data_ptr_t data, idx_t size) {
			CHECK(response_calls == 1);
			content.append(const_char_ptr_cast(data), size);
			return HTTPResponseAction::CONTINUE;
		};
	}
	auto response = http_util.Request(request, client);
	REQUIRE(response);
	REQUIRE(response->Success());
	CHECK(response_calls == 1);
	CHECK(callback_response.get() == response.get());
	CHECK(content == (stream ? expected : string()));
	CHECK(response->body == (stream ? string() : expected));
	CHECK(request.bytes_received == expected.size());

	const string followup_payload = "longer followup post payload";
	PostRequestInfo followup(server.HTTPPath() + "?uploads=", HTTPHeaders(), params,
	                         const_data_ptr_cast(followup_payload.data()), followup_payload.size());
	auto followup_response = http_util.Request(followup, client);
	REQUIRE(followup_response);
	REQUIRE(followup_response->Success());
	CHECK(followup_response->body == post_body);
	CHECK(followup.bytes_received == post_body.size());
	CHECK(response_calls == 1);
	CHECK(content == (stream ? expected : string()));
	auto observations = server.Observations();
	INFO(MockS3DescribeObservations(observations));
	REQUIRE(observations.size() == 2);
	CHECK(observations[0].method == (send_post_as_get_request ? "GET" : "POST"));
	CHECK(observations[0].status == 200);
	CHECK(observations[0].target == request.path);
	CHECK(observations[0].body_size == payload.size());
	CHECK(observations[0].body_digest == MockS3DigestBody(payload));
	CHECK(observations[1].method == "POST");
	CHECK(observations[1].status == 200);
	CHECK(observations[1].target == followup.path);
	CHECK(observations[1].body_size == followup_payload.size());
	CHECK(observations[1].body_digest == MockS3DigestBody(followup_payload));
}

TEST_CASE("HTTP POST consumer stops and exceptions restore direct client callbacks",
          "[httpfs][post-response-delivery]") {
	const auto use_curl = GENERATE(false, true);
	const auto throw_in_callback = GENERATE(false, true);
	CAPTURE(throw_in_callback);
	MockS3ServerConfig config;
	config.http_response.object_put_body = "followup put response";
	const auto put_body = config.http_response.object_put_body;
	const string expected = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
	                        "<InitiateMultipartUploadResult><UploadId>" +
	                        config.upload.upload_id + "</UploadId></InitiateMultipartUploadResult>";
	MockS3Server server(std::move(config));
	HTTPFSUtil httplib_util;
	HTTPFSCurlUtil curl_util;
	HTTPFSUtil &http_util = use_curl ? curl_util : httplib_util;
	CAPTURE(http_util.GetName());
	HTTPFSParams params(http_util);
	params.retries = 1;
	params.retry_wait_ms = 0;
	params.timeout = 5;
	auto client = http_util.InitializeClient(params, "http://" + server.Endpoint());
	const string payload = "post before consumer exception";
	PostRequestInfo request(server.HTTPPath() + "?uploads=", HTTPHeaders(), params, const_data_ptr_cast(payload.data()),
	                        payload.size());
	idx_t response_calls = 0;
	idx_t content_calls = 0;
	request.response_headers_handler = [&](const HTTPResponse &response) {
		response_calls++;
		CHECK(response.status == HTTPStatusCode::OK_200);
		CHECK(response.body.empty());
		return HTTPResponseAction::CONTINUE;
	};
	request.response_content_handler = [&](const_data_ptr_t, idx_t) -> HTTPResponseAction {
		CHECK(response_calls == 1);
		content_calls++;
		if (throw_in_callback) {
			throw IOException("post consumer callback failed");
		}
		return HTTPResponseAction::STOP;
	};
	if (throw_in_callback) {
		REQUIRE_THROWS_WITH(http_util.Request(request, client), Catch::Contains("post consumer callback failed"));
	} else {
		auto response = http_util.Request(request, client);
		REQUIRE(response);
		CHECK_FALSE(response->HasRequestError());
		CHECK(response->Success());
		CHECK(response->body.empty());
	}
	CHECK(response_calls == 1);
	CHECK(content_calls == 1);
	CHECK(request.bytes_received > 0);
	auto observations = server.Observations();
	REQUIRE(observations.size() == 1);
	CHECK(observations[0].method == "POST");
	CHECK(observations[0].status == 200);
	CHECK(observations[0].body_size == payload.size());
	CHECK(observations[0].body_digest == MockS3DigestBody(payload));

	const string upload_body = "upload after post exception";
	PutRequestInfo followup(server.HTTPPath(), HTTPHeaders(), params, const_data_ptr_cast(upload_body.data()),
	                        upload_body.size(), "application/octet-stream");
	auto response = http_util.Request(followup, client);
	REQUIRE(response);
	REQUIRE(response->Success());
	CHECK(response->body == put_body);
	CHECK(server.UploadedObject() == upload_body);

	// Reusing the request must clear stopped delivery and any deferred exception.
	request.response_headers_handler = nullptr;
	request.response_content_handler = nullptr;
	auto post_response = http_util.Request(request, client);
	REQUIRE(post_response);
	REQUIRE(post_response->Success());
	CHECK(post_response->body == expected);
	CHECK(request.bytes_received == expected.size());
	CHECK(response_calls == 1);
	CHECK(content_calls == 1);
	observations = server.Observations();
	INFO(MockS3DescribeObservations(observations));
	REQUIRE(observations.size() == 3);
	CHECK(observations[1].method == "PUT");
	CHECK(observations[1].status == 200);
	CHECK(observations[1].body_size == upload_body.size());
	CHECK(observations[1].body_digest == MockS3DigestBody(upload_body));
	CHECK(observations[2].method == "POST");
	CHECK(observations[2].status == 200);
	CHECK(observations[2].body_size == payload.size());
	CHECK(observations[2].body_digest == MockS3DigestBody(payload));
}

TEST_CASE("Curl POST preserves partial delivery errors and supports request reuse",
          "[httpfs][curl][post-response-delivery]") {
	MockS3ServerConfig config;
	config.failures.transient_post_failures = 1;
	config.failures.truncate_failure_transfer = true;
	const string expected = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
	                        "<InitiateMultipartUploadResult><UploadId>" +
	                        config.upload.upload_id + "</UploadId></InitiateMultipartUploadResult>";
	MockS3Server server(std::move(config));
	HTTPFSCurlUtil http_util;
	HTTPFSParams params(http_util);
	params.retries = 0;
	params.timeout = 5;
	auto client = http_util.InitializeClient(params, "http://" + server.Endpoint());
	const string payload = "post with truncated response";
	PostRequestInfo request(server.HTTPPath() + "?uploads=", HTTPHeaders(), params, const_data_ptr_cast(payload.data()),
	                        payload.size());
	request.error_policy = HTTPErrorPolicy::RETURN_ERRORS;
	idx_t response_calls = 0;
	optional_ptr<const HTTPResponse> callback_response;
	string content;
	request.response_headers_handler = [&](const HTTPResponse &response) {
		response_calls++;
		callback_response = &response;
		CHECK(response.body.empty());
		return HTTPResponseAction::CONTINUE;
	};
	request.response_content_handler = [&](const_data_ptr_t data, idx_t size) {
		CHECK(callback_response.get() != nullptr);
		content.append(const_char_ptr_cast(data), size);
		return HTTPResponseAction::CONTINUE;
	};
	auto response = http_util.Request(request, client);
	REQUIRE(response);
	REQUIRE(response->HasRequestError());
	CHECK(response->request_error_type == HTTPRequestErrorType::TRANSPORT);
	CHECK(response->status == HTTPStatusCode::BadRequest_400);
	CHECK(response_calls == 1);
	CHECK(callback_response.get() == response.get());
	CHECK(response->HasHeader("Content-Length"));
	CHECK(response->body.empty());
	CHECK(content == "<");
	CHECK(request.bytes_received == content.size());

	content.clear();
	callback_response = nullptr;
	response = http_util.Request(request, client);
	REQUIRE(response);
	REQUIRE(response->Success());
	CHECK_FALSE(response->HasRequestError());
	CHECK(response_calls == 2);
	CHECK(callback_response.get() == response.get());
	CHECK(response->body.empty());
	CHECK(content == expected);
	CHECK(request.bytes_received == expected.size());
	auto observations = server.Observations();
	REQUIRE(observations.size() == 2);
	CHECK(observations[0].status == 400);
	CHECK(observations[1].status == 200);
	for (const auto &observation : observations) {
		CHECK(observation.method == "POST");
		CHECK(observation.body_size == payload.size());
		CHECK(observation.body_digest == MockS3DigestBody(payload));
	}
}

TEST_CASE("HTTP shared redirects preserve method policy and original request delivery",
          "[httpfs][shared-redirect-loop][redirect-method-policy]") {
	const auto use_curl = GENERATE(false, true);
	const string method = GENERATE("GET", "HEAD", "DELETE", "OPTIONS", "POST", "GET-with-body", "PUT", "PATCH");
	const auto status = GENERATE(301, 302, 303, 307, 308);
	const auto explicit_content_type = GENERATE(false, true);
	CAPTURE(method, status, explicit_content_type);
	const bool post = method == "POST" || method == "GET-with-body";
	const bool has_body = post || method == "PUT" || method == "PATCH";
	const bool drops_body = has_body && (status == 303 || (post && (status == 301 || status == 302)));
	const string wire_method = method == "GET-with-body" ? "GET" : method;
	const string final_method = drops_body ? "GET" : wire_method;
	const string payload = "redirected request body";
	MockS3ServerConfig target_config;
	const string post_response = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
	                             "<InitiateMultipartUploadResult><UploadId>" +
	                             target_config.upload.upload_id + "</UploadId></InitiateMultipartUploadResult>";
	const string expected = final_method == "HEAD" ? "" : final_method == "POST" ? post_response : "terminal body";
	target_config.object.data = "terminal body";
	target_config.http_response.object_put_body = "terminal body";
	target_config.http_response.object_delete_body = "terminal body";
	target_config.http_response.options_body = "terminal body";
	target_config.full_get.chunked = true;
	target_config.full_get.response_trailers = {{"X-Terminal-Trailer", "trailer"}};
	target_config.http_response.response_trailers = target_config.full_get.response_trailers;
	MockS3Server target(std::move(target_config));
	MockS3ServerConfig config;
	config.auth.bucket_key_ids[config.object.bucket] = {"redirect-only"};
	config.auth.stale_status = status;
	config.auth.response_headers = {{"Location", target.HTTPPath() + "?uploads="}, {"X-Intermediate", "redirect"}};
	config.http_response.options_body = "unused";
	MockS3Server server(std::move(config));
	HTTPFSUtil httplib_util;
	HTTPFSCurlUtil curl_util;
	HTTPFSUtil &http_util = use_curl ? curl_util : httplib_util;
	CAPTURE(http_util.GetName());
	HTTPFSParams params(http_util);
	params.retries = 0;
	params.timeout = 5;
	params.follow_location = true;
	HTTPHeaders headers;
	headers.Set("X-Keep", "caller header");
	if (has_body) {
		// Stale lengths and opaque checksum headers are covered by the raw fixture, not the S3 parser.
		if (!drops_body) {
			headers.Set("cOnTeNt-LeNgTh", to_string(payload.size()));
		}
		if (explicit_content_type) {
			headers.Set("cOnTeNt-TyPe", "application/caller");
		}
	}
	params.state = make_shared_ptr<HTTPState>();
	auto client = http_util.InitializeClient(params, "http://" + server.Endpoint());
	params.follow_location = false;
	const auto url = server.HTTPPath() + "?uploads=";
	WithRedirectRequest(method, url, headers, params, payload, [&](BaseRequest &request) {
		const auto original_type = request.type;
		const auto original_path = request.path;
		request.error_policy = HTTPErrorPolicy::RETURN_ERRORS;
		idx_t response_calls = 0;
		optional_ptr<const HTTPResponse> callback_response;
		string content;
		request.response_content_handler = [](const_data_ptr_t, idx_t) {
			FAIL("The original request's updated content callback must be used");
			return HTTPResponseAction::STOP;
		};
		request.response_headers_handler = [&](const HTTPResponse &response) {
			response_calls++;
			callback_response = &response;
			CHECK(response.status == HTTPStatusCode::OK_200);
			CHECK(response.url == url);
			CHECK_FALSE(response.HasHeader("X-Intermediate"));
			CHECK_FALSE(response.HasHeader("X-Terminal-Trailer"));
			CHECK(response.body.empty());
			CHECK(content.empty());
			// Delivery must keep using the caller's request, including callback changes made here.
			request.response_content_handler = [&](const_data_ptr_t data, idx_t size) {
				CHECK(response_calls == 1);
				content.append(const_char_ptr_cast(data), size);
				return HTTPResponseAction::CONTINUE;
			};
			return HTTPResponseAction::CONTINUE;
		};
		auto response = http_util.Request(request, client);
		REQUIRE(response);
		CHECK_FALSE(response->HasRequestError());
		CHECK(response->status == HTTPStatusCode::OK_200);
		CHECK(response_calls == 1);
		CHECK(callback_response.get() == response.get());
		CHECK(response->url == url);
		CHECK(response->body.empty());
		if (final_method != "HEAD" && final_method != "POST") {
			CHECK(response->GetHeaderValue("X-Terminal-Trailer") == "trailer");
		}
		CHECK(content == expected);
		CHECK(request.bytes_received == expected.size());
		CHECK(params.state->GetCounters().total_bytes_received == expected.size());
		CHECK(request.type == original_type);
		CHECK(request.url == url);
		CHECK(request.path == original_path);
		CHECK(request.request_body_length == (has_body ? payload.size() : 0));
		CHECK(request.headers.HasHeader("Content-Type") == (has_body && explicit_content_type));
		for (const auto &header : headers) {
			CHECK(request.headers.GetHeaderValue(header.first) == header.second);
		}
	});
	auto redirects = server.Observations();
	auto followed = target.Observations();
	INFO(MockS3DescribeObservations(redirects));
	INFO(MockS3DescribeObservations(followed));
	REQUIRE(redirects.size() == 1);
	CHECK(redirects[0].status == status);
	CHECK(redirects[0].method == wire_method);
	CHECK(redirects[0].body_digest == MockS3DigestBody(has_body ? payload : string()));
	REQUIRE(followed.size() == 1);
	CHECK(followed[0].status == 200);
	CHECK(followed[0].method == final_method);
	CHECK(followed[0].body_digest == MockS3DigestBody(has_body && !drops_body ? payload : string()));
	if (has_body) {
		const string content_type = explicit_content_type ? "application/caller"
		                            : post                ? "application/octet-stream"
		                                                  : "text/plain";
		CHECK(MockS3HeaderValues(redirects[0], "Content-Type") == vector<string> {content_type});
		CHECK(MockS3HeaderValues(followed[0], "Content-Type") == vector<string> {content_type});
	}
	for (const auto &header : headers) {
		CHECK(MockS3HeaderValues(redirects[0], header.first) == vector<string> {header.second});
		CHECK(MockS3HeaderValues(followed[0], header.first) == vector<string> {header.second});
	}
}

TEST_CASE("Curl redirects retain caller body headers without sending a discarded payload",
          "[.][httpfs][curl][shared-redirect-loop][redirect-body-headers][redirect-native-control]") {
	const auto status = GENERATE(301, 302, 303, 307, 308);
	const auto native_follow = GENERATE(false, true);
	const auto cross_origin = GENERATE(false, true);
	CAPTURE(status, native_follow, cross_origin);
	unique_ptr<RawBodyRedirectServer> target;
	if (cross_origin) {
		target = make_uniq<RawBodyRedirectServer>(status);
	}
	RawBodyRedirectServer server(status, target ? target->DestinationURL() : "/destination");
	const string payload = "caller body";
	HTTPHeaders headers;
	headers.Set("cOnTeNt-LeNgTh", to_string(payload.size()));
	headers.Set("cOnTeNt-TyPe", "application/caller");
	headers.Set("Content-MD5", "caller-md5");
	headers.Set("x-amz-content-sha256", "caller-sha256");
	headers.Set("X-Amz-Checksum-Crc32", "caller-checksum");
	headers.Set("Proxy-Authorization", "Basic caller-proxy");
	headers.Set("X-Keep", "caller header");
	// No Expect handshake, the capture window measures payload bytes rather than an upload delay.
	headers.Set("Expect", "");
	if (native_follow) {
		CHECK(RunNativeRedirectPost(server.URL(), headers, payload) == "done");
	} else {
		HTTPFSCurlUtil http_util;
		HTTPFSParams params(http_util);
		params.retries = 0;
		params.timeout = 5;
		params.follow_location = true;
		auto client = http_util.InitializeClient(params, server.URL());
		PostRequestInfo request(server.URL(), headers, params, const_data_ptr_cast(payload.data()), payload.size());
		const auto original_path = request.path;
		auto response = http_util.Request(request, client);
		REQUIRE(response);
		REQUIRE(response->Success());
		CHECK(response->body == "done");
		CHECK(request.type == RequestType::POST_REQUEST);
		CHECK(request.url == server.URL());
		CHECK(request.path == original_path);
		CHECK(request.buffer_in == const_data_ptr_cast(payload.data()));
		CHECK(request.buffer_in_len == payload.size());
		for (const auto &header : headers) {
			CHECK(request.headers.GetHeaderValue(header.first) == header.second);
		}
	}
	auto requests = server.Requests();
	if (cross_origin) {
		REQUIRE(requests.size() == 1);
		const auto followed = target->Requests();
		REQUIRE(followed.size() == 1);
		requests.push_back(followed[0]);
	}
	REQUIRE(requests.size() == 2);
	CHECK(requests[0].method == "POST");
	CHECK(requests[0].target == "/redirect");
	CHECK(requests[0].body == payload);
	const bool drops_body = status == 301 || status == 302 || status == 303;
	CHECK(requests[1].method == (drops_body ? "GET" : "POST"));
	CHECK(requests[1].target == "/destination");
	CHECK(requests[1].body == (drops_body ? string() : payload));
	for (const auto &request : requests) {
		CHECK(request.headers_complete);
		CHECK_FALSE(request.headers.HasHeader("Transfer-Encoding"));
		for (const auto &header : headers) {
			CHECK(request.headers.GetHeaderValues(header.first) == vector<string> {header.second});
		}
	}
}

TEST_CASE("Curl shared redirects drain intermediate bodies before following",
          "[httpfs][curl][shared-redirect-loop][redirect-drain]") {
	const string method = GENERATE("GET", "DELETE", "OPTIONS", "POST", "GET-with-body", "PUT", "PATCH");
	CAPTURE(method);
	MockS3Server target {MockS3ServerConfig()};
	MockS3ServerConfig config;
	config.auth.bucket_key_ids[config.object.bucket] = {"redirect-only"};
	config.auth.stale_status = 307;
	config.auth.response_headers = {{"Location", target.HTTPPath()}, {"X-Intermediate", "redirect"}};
	config.auth.truncate_transfer = true;
	config.http_response.options_body = "unused";
	MockS3Server server(std::move(config));
	HTTPFSCurlUtil http_util;
	HTTPFSParams params(http_util);
	params.retries = 0;
	params.timeout = 5;
	params.follow_location = true;
	auto client = http_util.InitializeClient(params, "http://" + server.Endpoint());
	WithRedirectRequest(method, server.HTTPPath(), {}, params, "payload", [&](BaseRequest &request) {
		request.error_policy = HTTPErrorPolicy::RETURN_ERRORS;
		idx_t response_calls = 0;
		idx_t content_calls = 0;
		request.response_headers_handler = [&](const HTTPResponse &) {
			response_calls++;
			return HTTPResponseAction::CONTINUE;
		};
		request.response_content_handler = [&](const_data_ptr_t, idx_t) {
			content_calls++;
			return HTTPResponseAction::CONTINUE;
		};
		auto response = http_util.Request(request, client);
		REQUIRE(response);
		REQUIRE(response->HasRequestError());
		CHECK(response->request_error_type == HTTPRequestErrorType::TRANSPORT);
		CHECK(response_calls == 0);
		CHECK(content_calls == 0);
		CHECK(response->body.empty());
		CHECK(request.bytes_received == 0);
	});
	auto observations = server.Observations();
	REQUIRE(observations.size() == 1);
	CHECK(observations[0].status == 307);
	CHECK(target.Observations().empty());
}

TEST_CASE("Curl closing redirects reach the destination before the intermediate body",
          "[httpfs][curl][shared-redirect-loop][redirect-close-body]") {
	const auto status = GENERATE(302, 307);
	const auto framing = GENERATE(ClosingRedirectFraming::CONTENT_LENGTH, ClosingRedirectFraming::HTTP_1_0,
	                              ClosingRedirectFraming::CLOSE_DELIMITED, ClosingRedirectFraming::CHUNKED);
	const bool native_follow = GENERATE(true, false);
	CAPTURE(status, framing, native_follow);
	ClosingRedirectServer server(status, framing);
	string content;
	if (native_follow) {
		CURLHandle curl(false);
		curl.SetOption(CURLOPT_URL, server.URL().c_str());
		curl.SetOption(CURLOPT_FOLLOWLOCATION, 1L);
		curl.SetOption(CURLOPT_TIMEOUT, 10L);
		curl.SetOption(CURLOPT_NOSIGNAL, 1L);
		curl.SetOption(
		    CURLOPT_WRITEFUNCTION, +[](char *data, size_t size, size_t count, void *context) -> size_t {
			    static_cast<string *>(context)->append(data, size * count);
			    return size * count;
		    });
		curl.SetOption(CURLOPT_WRITEDATA, &content);
		CHECK(curl.Execute() == CURLE_OK);
		CHECK(curl.GetResponseCode() == 200);
	} else {
		HTTPFSCurlUtil http_util;
		HTTPFSParams params(http_util);
		params.retries = 0;
		params.timeout = 10;
		params.follow_location = true;
		GetRequestInfo request(server.URL(), HTTPHeaders(), params);
		request.error_policy = HTTPErrorPolicy::RETURN_ERRORS;
		idx_t response_calls = 0;
		request.response_headers_handler = [&](const HTTPResponse &response) {
			response_calls++;
			CHECK(response.status == HTTPStatusCode::OK_200);
			CHECK_FALSE(response.HasHeader("X-Intermediate"));
			CHECK(content.empty());
			return HTTPResponseAction::CONTINUE;
		};
		request.response_content_handler = [&](const_data_ptr_t data, idx_t size) {
			CHECK(response_calls == 1);
			content.append(const_char_ptr_cast(data), size);
			return HTTPResponseAction::CONTINUE;
		};
		auto response = http_util.Request(request);
		REQUIRE(response);
		CHECK_FALSE(response->HasRequestError());
		CHECK(response->status == HTTPStatusCode::OK_200);
		CHECK(response_calls == 1);
		CHECK(response->body.empty());
		CHECK(request.bytes_received == string("destination body").size());
	}
	CHECK(content == "destination body");
	CHECK(server.RedirectRequests() == 1);
	CHECK(server.DestinationBeforeBody());
}

TEST_CASE("Curl HTTP 1.0 keep-alive redirects fail on truncated bodies before following",
          "[httpfs][curl][shared-redirect-loop][redirect-keep-alive-drain]") {
	const auto status = GENERATE(302, 307);
	const bool native_follow = GENERATE(true, false);
	CAPTURE(status, native_follow);
	ClosingRedirectServer server(status, ClosingRedirectFraming::HTTP_1_0_TRUNCATED_KEEP_ALIVE, false);
	if (native_follow) {
		CURLHandle curl(false);
		curl.SetOption(CURLOPT_URL, server.URL().c_str());
		curl.SetOption(CURLOPT_FOLLOWLOCATION, 1L);
		curl.SetOption(CURLOPT_TIMEOUT, 10L);
		curl.SetOption(CURLOPT_NOSIGNAL, 1L);
		curl.SetOption(
		    CURLOPT_WRITEFUNCTION, +[](char *, size_t size, size_t count, void *) -> size_t { return size * count; });
		CHECK(curl.Execute() == CURLE_PARTIAL_FILE);
		CHECK(curl.GetResponseCode() == status);
	} else {
		HTTPFSCurlUtil http_util;
		HTTPFSParams params(http_util);
		params.retries = 0;
		params.timeout = 10;
		params.follow_location = true;
		GetRequestInfo request(server.URL(), HTTPHeaders(), params);
		request.error_policy = HTTPErrorPolicy::RETURN_ERRORS;
		idx_t response_calls = 0;
		idx_t content_calls = 0;
		request.response_headers_handler = [&](const HTTPResponse &) {
			response_calls++;
			return HTTPResponseAction::CONTINUE;
		};
		request.response_content_handler = [&](const_data_ptr_t, idx_t) {
			content_calls++;
			return HTTPResponseAction::CONTINUE;
		};
		auto response = http_util.Request(request);
		REQUIRE(response);
		CHECK(response->HasRequestError());
		CHECK(response->request_error_type == HTTPRequestErrorType::TRANSPORT);
		CHECK_FALSE(response->message.empty());
		CHECK(response_calls == 0);
		CHECK(content_calls == 0);
		CHECK(response->body.empty());
	}
	CHECK(server.RedirectRequests() == 1);
	CHECK_FALSE(server.DestinationSeen());
}

TEST_CASE("Curl closing upload redirects preserve or drop the body before the intermediate body arrives",
          "[httpfs][curl][shared-redirect-loop][redirect-close-upload]") {
	const auto status = GENERATE(307, 302);
	const string method = status == 307 ? "PUT" : "POST";
	const string payload = "small upload payload";
	CAPTURE(status, method);
	ClosingRedirectServer server(status, ClosingRedirectFraming::CONTENT_LENGTH);
	HTTPFSCurlUtil http_util;
	HTTPFSParams params(http_util);
	params.retries = 0;
	params.timeout = 10;
	params.follow_location = true;
	auto client = http_util.InitializeClient(params, server.URL());
	WithRedirectRequest(method, server.URL(), {}, params, payload, [&](BaseRequest &request) {
		request.error_policy = HTTPErrorPolicy::RETURN_ERRORS;
		auto response = http_util.Request(request, client);
		REQUIRE(response);
		CHECK_FALSE(response->HasRequestError());
		CHECK(response->status == HTTPStatusCode::OK_200);
		CHECK(response->body == "destination body");
		CHECK_FALSE(response->HasHeader("X-Intermediate"));
	});
	CHECK(server.RedirectRequests() == 1);
	CHECK(server.RedirectMethod() == method);
	CHECK(server.RedirectBody() == payload);
	CHECK(server.DestinationBeforeBody());
	CHECK(server.DestinationMethod() == (status == 307 ? "PUT" : "GET"));
	CHECK(server.DestinationBody() == (status == 307 ? payload : string()));

	GetRequestInfo followup(server.DestinationURL(), HTTPHeaders(), params);
	auto response = http_util.Request(followup, client);
	REQUIRE(response);
	CHECK(response->Success());
	CHECK(response->body == "destination body");
	CHECK(server.DestinationMethod() == "GET");
	CHECK(server.DestinationBody().empty());
}

TEST_CASE("Curl closing redirects resolve absolute Location targets and remain reusable",
          "[httpfs][curl][shared-redirect-loop][redirect-close-target]") {
	const bool malformed = GENERATE(false, true);
	CAPTURE(malformed);
	ClosingRedirectServer server(
	    302, ClosingRedirectFraming::CONTENT_LENGTH, true, false, [=](const string &destination_url) {
		    return malformed ? "http://[invalid-ipv6]/destination" : destination_url + "?versionId=a%2fb%20c%25 d";
	    });
	HTTPFSCurlUtil http_util;
	HTTPFSParams params(http_util);
	params.retries = 0;
	params.timeout = 10;
	params.follow_location = true;
	auto client = http_util.InitializeClient(params, server.URL());
	optional_ptr<HTTPClient> supplied_client = client.get();
	GetRequestInfo request(server.URL(), HTTPHeaders(), params);
	request.error_policy = HTTPErrorPolicy::RETURN_ERRORS;
	auto response = http_util.Request(request, client);
	REQUIRE(response);
	CHECK(server.RedirectRequests() == 1);
	if (malformed) {
		CHECK(response->HasRequestError());
		CHECK_FALSE(response->message.empty());
		CHECK(response->body.empty());
		CHECK(request.bytes_received == 0);
		CHECK_FALSE(server.DestinationSeen());
	} else {
		CHECK_FALSE(response->HasRequestError());
		CHECK(response->status == HTTPStatusCode::OK_200);
		CHECK(response->body == "destination body");
		CHECK(server.DestinationBeforeBody());
		const auto target = server.DestinationTarget();
		CHECK(
		    (target == "/destination?versionId=a%2Fb%20c%25%20d" || target == "/destination?versionId=a%2Fb%20c%25+d"));
	}
	CHECK(client.get() == supplied_client.get());
	GetRequestInfo followup(server.DestinationURL(), HTTPHeaders(), params);
	response = http_util.Request(followup, client);
	REQUIRE(response);
	CHECK_FALSE(response->HasRequestError());
	CHECK(response->status == HTTPStatusCode::OK_200);
	CHECK(response->body == "destination body");
	CHECK(server.DestinationTarget() == "/destination");
	CHECK(client.get() == supplied_client.get());
}

TEST_CASE("Curl closing terminal redirects retain their complete bodies",
          "[httpfs][curl][shared-redirect-loop][redirect-close-terminal]") {
	const auto status = GENERATE(302, 307);
	const auto framing = GENERATE(ClosingRedirectFraming::CONTENT_LENGTH, ClosingRedirectFraming::HTTP_1_0,
	                              ClosingRedirectFraming::CLOSE_DELIMITED, ClosingRedirectFraming::CHUNKED);
	const bool follow = GENERATE(false, true);
	CAPTURE(status, framing, follow);
	ClosingRedirectServer server(status, framing, false, true);
	HTTPFSCurlUtil http_util;
	HTTPFSParams params(http_util);
	params.retries = 0;
	params.timeout = 10;
	params.follow_location = follow;
	GetRequestInfo request(server.URL(), HTTPHeaders(), params);
	request.error_policy = HTTPErrorPolicy::RETURN_ERRORS;
	idx_t response_calls = 0;
	request.response_headers_handler = [&](const HTTPResponse &response) {
		response_calls++;
		CHECK(response.status == static_cast<HTTPStatusCode>(status));
		CHECK(response.HasHeader("Location"));
		return HTTPResponseAction::CONTINUE;
	};
	auto response = http_util.Request(request);
	REQUIRE(response);
	CHECK_FALSE(response->HasRequestError());
	CHECK(response->status == static_cast<HTTPStatusCode>(status));
	CHECK(response_calls == 1);
	CHECK(response->body == "redirect body");
	CHECK(request.bytes_received == response->body.size());
	CHECK(server.RedirectRequests() == (follow ? 21 : 1));
	CHECK_FALSE(server.DestinationSeen());
}

TEST_CASE("Curl closing redirects do not bypass malformed Content-Length",
          "[httpfs][curl][shared-redirect-loop][redirect-close-framing]") {
	const auto status = GENERATE(302, 307);
	CAPTURE(status);
	ClosingRedirectServer server(status, ClosingRedirectFraming::INVALID_LENGTH);
	HTTPFSCurlUtil http_util;
	HTTPFSParams params(http_util);
	params.retries = 0;
	params.timeout = 10;
	params.follow_location = true;
	GetRequestInfo request(server.URL(), HTTPHeaders(), params);
	request.error_policy = HTTPErrorPolicy::RETURN_ERRORS;
	idx_t response_calls = 0;
	idx_t content_calls = 0;
	request.response_headers_handler = [&](const HTTPResponse &) {
		response_calls++;
		return HTTPResponseAction::CONTINUE;
	};
	request.response_content_handler = [&](const_data_ptr_t, idx_t) {
		content_calls++;
		return HTTPResponseAction::CONTINUE;
	};
	auto response = http_util.Request(request);
	REQUIRE(response);
	CHECK(response->HasRequestError());
	CHECK_FALSE(response->message.empty());
	CHECK(response_calls == 0);
	CHECK(content_calls == 0);
	CHECK(response->body.empty());
	CHECK(request.bytes_received == 0);
	CHECK(server.RedirectRequests() == 1);
	CHECK_FALSE(server.DestinationSeen());
}

TEST_CASE("HTTP shared redirects withhold origin credentials off origin and restore bearer on direct reuse",
          "[httpfs][shared-redirect-loop][redirect-credentials][redirect-host]") {
	const auto use_curl = GENERATE(false, true);
	enum class Failure { NONE, MALFORMED_LOCATION, CALLBACK_EXCEPTION };
	const auto explicit_authorization = GENERATE(false, true);
	const auto failure = GENERATE(Failure::NONE, Failure::MALFORMED_LOCATION, Failure::CALLBACK_EXCEPTION);
	const bool malformed_redirect = failure == Failure::MALFORMED_LOCATION;
	CAPTURE(explicit_authorization, failure);
	MockS3ObjectConfig final_object;
	final_object.bucket = "final-bucket";
	MockS3ServerConfig target_config;
	target_config.extra_objects.push_back(final_object);
	target_config.auth.bucket_key_ids[target_config.object.bucket] = {"redirect-only"};
	target_config.auth.stale_status = 307;
	const auto location =
	    malformed_redirect ? "http://[invalid-ipv6]/file" : "/" + final_object.bucket + "/" + final_object.key;
	target_config.auth.response_headers = {{"Location", location}};
	MockS3Server target(std::move(target_config));
	MockS3ObjectConfig followup_object;
	followup_object.bucket = "followup-bucket";
	MockS3ServerConfig config;
	config.extra_objects.push_back(followup_object);
	config.auth.bucket_key_ids[config.object.bucket] = {"redirect-only"};
	config.auth.stale_status = 307;
	config.auth.response_headers = {{"Location", target.HTTPPath()}};
	MockS3Server server(std::move(config));
	HTTPFSUtil httplib_util;
	HTTPFSCurlUtil curl_util;
	HTTPFSUtil &http_util = use_curl ? curl_util : httplib_util;
	CAPTURE(http_util.GetName());
	HTTPFSParams params(http_util);
	params.retries = 0;
	params.timeout = 5;
	params.follow_location = true;
	params.bearer_token = "configured-token";
	auto client = http_util.InitializeClient(params, "http://" + server.Endpoint());
	optional_ptr<HTTPClient> supplied_client = client.get();
	HTTPHeaders headers;
	if (explicit_authorization) {
		headers.Set("Authorization", "Bearer caller-token");
	}
	headers.Set("Proxy-Authorization", "Basic caller-proxy");
	headers.Set("Cookie", "caller-cookie=1");
	headers.Set("X-Keep", "caller header");
	const string original_host = "caller-vhost.test";
	headers.Set("Host", original_host);
	GetRequestInfo request(server.HTTPPath(), headers, params);
	request.error_policy = HTTPErrorPolicy::RETURN_ERRORS;
	unique_ptr<HTTPResponse> response;
	if (failure == Failure::CALLBACK_EXCEPTION) {
		request.response_headers_handler = [](const HTTPResponse &) -> HTTPResponseAction {
			throw IOException("redirect consumer failed");
		};
		REQUIRE_THROWS_WITH(http_util.Request(request, client), Catch::Contains("redirect consumer failed"));
	} else {
		response = http_util.Request(request, client);
		REQUIRE(response);
		if (malformed_redirect) {
			CHECK(response->HasRequestError());
			CHECK(response->body.empty());
			CHECK(request.bytes_received == 0);
		} else {
			REQUIRE(response->Success());
			CHECK(response->body == final_object.data);
		}
	}
	CHECK(client.get() == supplied_client.get());
	auto redirects = server.Observations();
	REQUIRE(redirects.size() == 1);
	CHECK(redirects[0].authorization == (explicit_authorization ? "Bearer caller-token" : "Bearer configured-token"));
	CHECK(MockS3HeaderValues(redirects[0], "Host") == vector<string> {original_host});
	CHECK(MockS3HeaderValues(redirects[0], "Cookie") == vector<string> {"caller-cookie=1"});
	CHECK(MockS3HeaderValues(redirects[0], "Proxy-Authorization") == vector<string> {"Basic caller-proxy"});
	auto followed = target.Observations();
	REQUIRE(followed.size() == (malformed_redirect ? 1 : 2));
	CHECK(followed[0].status == 307);
	if (!malformed_redirect) {
		CHECK(followed[1].status == 200);
	}
	for (const auto &observation : followed) {
		for (const auto *name : {"Authorization", "Cookie"}) {
			CHECK(MockS3HeaderValues(observation, name).empty());
		}
		CHECK(MockS3HeaderValues(observation, "Proxy-Authorization") == vector<string> {"Basic caller-proxy"});
		CHECK(MockS3HeaderValues(observation, "X-Keep") == vector<string> {"caller header"});
		CHECK(MockS3HeaderValues(observation, "Host") == vector<string> {target.Endpoint()});
	}
	const auto followup_url = "http://" + server.Endpoint() + "/" + followup_object.bucket + "/" + followup_object.key;
	HTTPHeaders followup_headers;
	followup_headers.Set("Host", request.headers.GetHeaderValue("Host"));
	GetRequestInfo followup(followup_url, followup_headers, params);
	response = http_util.Request(followup, client);
	REQUIRE(response);
	REQUIRE(response->Success());
	CHECK(response->body == followup_object.data);
	CHECK(client.get() == supplied_client.get());
	redirects = server.Observations();
	REQUIRE(redirects.size() == 2);
	CHECK(redirects[1].authorization == "Bearer configured-token");
	CHECK(MockS3HeaderValues(redirects[1], "Host") == vector<string> {original_host});
	CHECK(MockS3HeaderValues(redirects[1], "Proxy-Authorization").empty());
	CHECK(MockS3HeaderValues(redirects[1], "Cookie").empty());
	for (const auto &header : headers) {
		CHECK(request.headers.GetHeaderValue(header.first) == header.second);
	}
}

TEST_CASE("HTTP redirects restore origin credentials and Host without restoring the dropped body",
          "[httpfs][shared-redirect-loop][redirect-credentials][redirect-host][redirect-native-control]") {
	const auto explicit_authorization = GENERATE(false, true);
	const auto cross_origin = GENERATE(false, true);
	const string backend = GENERATE("httplib", "curl", "native curl");
	const bool native_follow = backend == "native curl";
	const auto explicit_content_type = GENERATE(false, true);
	const auto status = GENERATE(302, 303);
	const string content_type = explicit_content_type ? "application/caller" : "application/octet-stream";
	CAPTURE(explicit_authorization, cross_origin, backend, explicit_content_type, status);
	unique_ptr<MockS3Server> target;
	ClosingRedirectServer server(status, ClosingRedirectFraming::CONTENT_LENGTH, false, false,
	                             [&](const string &destination) {
		                             if (!cross_origin) {
			                             return destination;
		                             }
		                             MockS3ServerConfig config;
		                             config.full_get.status = 307;
		                             config.full_get.response_headers = {{"Location", destination}};
		                             target = make_uniq<MockS3Server>(std::move(config));
		                             return target->HTTPPath();
	                             });
	HTTPFSUtil httplib_util;
	HTTPFSCurlUtil curl_util;
	HTTPFSUtil &http_util = backend == "httplib" ? httplib_util : curl_util;
	HTTPFSParams params(http_util);
	params.retries = 0;
	params.timeout = 5;
	params.follow_location = true;
	params.bearer_token = "configured-token";
	params.extra_headers["X-Extra"] = "configured header";
	params.extra_headers["X-Keep"] = "must not replace caller";
	params.extra_headers["X-Empty"] = "";
	HTTPHeaders headers;
	if (explicit_authorization) {
		headers.Set("Authorization", "Bearer caller-token");
	}
	headers.Set("Proxy-Authorization", "Basic caller-proxy");
	headers.Set("Cookie", "caller-cookie=1");
	headers.Set("Host", "caller-vhost.test");
	headers.Set("X-Keep", "caller header");
	if (explicit_content_type) {
		headers.Set("Content-Type", content_type);
	}
	headers.Append("X-Repeated", "first");
	headers.Append("X-Repeated", "second");
	const string payload = "body before redirect";
	unique_ptr<HTTPClient> client;
	if (native_follow) {
		auto native_headers = headers;
		// Match the adapter's installed fallback, rather than curl's form default.
		native_headers.InsertIfAbsent("Content-Type", content_type);
		for (const auto &header : params.extra_headers) {
			native_headers.InsertIfAbsent(header.first, header.second);
		}
		CHECK(RunNativeRedirectPost(server.URL(), native_headers, payload, params.bearer_token) == "destination body");
	} else {
		client = http_util.InitializeClient(params, server.URL());
		PostRequestInfo request(server.URL(), headers, params, const_data_ptr_cast(payload.data()), payload.size());
		const auto original_path = request.path;
		auto response = http_util.Request(request, client);
		REQUIRE(response);
		REQUIRE(response->Success());
		CHECK(response->body == "destination body");
		CHECK(request.type == RequestType::POST_REQUEST);
		CHECK(request.url == server.URL());
		CHECK(request.path == original_path);
		CHECK(request.buffer_in == const_data_ptr_cast(payload.data()));
		CHECK(request.buffer_in_len == payload.size());
		CHECK(request.headers.HasHeader("Content-Type") == explicit_content_type);
		for (const auto &header : headers) {
			CHECK(request.headers.GetHeaderValues(header.first) == headers.GetHeaderValues(header.first));
		}
	}
	CHECK(server.RedirectRequests() == 1);
	CHECK(server.DestinationTarget() == "/destination");
	CHECK(server.RedirectMethod() == "POST");
	CHECK(server.RedirectBody() == payload);
	CHECK(server.DestinationMethod() == "GET");
	CHECK(server.DestinationBody().empty());
	const auto initial = server.RedirectHeaders();
	const auto returned = server.DestinationHeaders();
	REQUIRE(initial.count("Authorization") == 1);
	CHECK(initial.find("Authorization")->second ==
	      (explicit_authorization ? "Bearer caller-token" : "Bearer configured-token"));
	for (const auto *name : {"Host", "Cookie", "Proxy-Authorization", "X-Keep"}) {
		REQUIRE(initial.count(name) == 1);
		CHECK(initial.find(name)->second == headers.GetHeaderValue(name));
	}
	if (cross_origin) {
		auto followed = target->Observations();
		REQUIRE(followed.size() == 1);
		CHECK(followed[0].status == 307);
		CHECK(followed[0].method == "GET");
		CHECK(followed[0].body_size == 0);
		for (const auto *name : {"Authorization", "Cookie", "Content-Length"}) {
			CHECK(MockS3HeaderValues(followed[0], name).empty());
		}
		CHECK(MockS3HeaderValues(followed[0], "Proxy-Authorization") == vector<string> {"Basic caller-proxy"});
		CHECK(MockS3HeaderValues(followed[0], "Content-Type") == vector<string> {content_type});
		CHECK(MockS3HeaderValues(followed[0], "Host") == vector<string> {target->Endpoint()});
		CHECK(MockS3HeaderValues(followed[0], "X-Keep") == vector<string> {"caller header"});
		CHECK(MockS3HeaderValues(followed[0], "X-Extra") == vector<string> {"configured header"});
		CHECK(MockS3HeaderValues(followed[0], "X-Empty") == vector<string> {""});
		CHECK(MockS3HeaderValues(followed[0], "X-Repeated") == vector<string> {"first", "second"});
	}
	REQUIRE(returned.count("Authorization") == 1);
	CHECK(returned.find("Authorization")->second ==
	      (explicit_authorization ? "Bearer caller-token" : "Bearer configured-token"));
	CHECK(returned.count("Content-Length") == 0);
	for (const auto *name : {"X-Extra", "X-Empty", "X-Repeated"}) {
		const vector<string> expected = string(name) == "X-Repeated" ? vector<string> {"first", "second"}
		                                                             : vector<string> {params.extra_headers.at(name)};
		for (const auto &observed : {initial, returned}) {
			vector<string> values;
			const auto range = observed.equal_range(name);
			for (auto entry = range.first; entry != range.second; ++entry) {
				values.push_back(entry->second);
			}
			CHECK(values == expected);
		}
	}
	for (const auto &observed : {initial, returned}) {
		REQUIRE(observed.count("Content-Type") == 1);
		CHECK(observed.find("Content-Type")->second == content_type);
	}
	for (const auto *name : {"Host", "Cookie", "Proxy-Authorization", "X-Keep"}) {
		REQUIRE(returned.count(name) == 1);
		CHECK(returned.find(name)->second == headers.GetHeaderValue(name));
	}
	if (!native_follow) {
		optional_ptr<HTTPClient> supplied_client = client.get();
		GetRequestInfo followup(server.DestinationURL(), {}, params);
		auto response = http_util.Request(followup, client);
		REQUIRE(response);
		REQUIRE(response->Success());
		CHECK(response->body == "destination body");
		CHECK(client.get() == supplied_client.get());
		CHECK(server.DestinationMethod() == "GET");
		CHECK(server.DestinationBody().empty());
		const auto reused = server.DestinationHeaders();
		REQUIRE(reused.count("Authorization") == 1);
		CHECK(reused.find("Authorization")->second == "Bearer configured-token");
		REQUIRE(reused.count("Host") == 1);
		CHECK(reused.find("Host")->second != "caller-vhost.test");
		for (const auto *name : {"Cookie", "Proxy-Authorization", "Content-Type", "Content-Length"}) {
			CHECK(reused.count(name) == 0);
		}
	}
}

TEST_CASE("Httplib initial targets retain native path and query encoding", "[httpfs][httplib-initial-encoding]") {
	const auto network_path = GENERATE(false, true);
	const auto with_query = GENERATE(false, true);
	CAPTURE(network_path, with_query);
	MockS3ServerConfig config;
	config.object.bucket = network_path ? "" : "initial";
	config.object.key = "a b";
	MockS3Server server(std::move(config));
	HTTPFSUtil http_util;
	HTTPFSParams params(http_util);
	params.retries = 0;
	params.timeout = 5;
	auto client = http_util.InitializeClient(params, "http://" + server.Endpoint());
	const string query = with_query ? "?flag&flag=&dup=1&dup=1&value=a%2fb%20c%25 d" : "";
	GetRequestInfo request(server.HTTPPath() + query + "#not-on-wire", {}, params);
	auto response = client->Request(request);
	REQUIRE(response);
	REQUIRE(response->Success());
	CHECK(response->body == server.ObjectData());
	auto observations = server.Observations();
	REQUIRE(observations.size() == 1);
	const string expected_path = network_path ? "//a%20b" : "/initial/a%20b";
	const string expected_query = with_query ? "?flag&flag=&dup=1&dup=1&value=a/b+c%25+d" : "";
	CHECK(observations[0].target == expected_path + expected_query);
}

TEST_CASE("Httplib reused requests clear received bytes before malformed redirects",
          "[httpfs][httplib-redirect-reuse]") {
	MockS3ServerConfig config;
	config.auth.stale_authorization = "Bearer redirect";
	config.auth.refresh_target = MockS3RefreshTarget::FULL_GET;
	config.auth.stale_status = 307;
	config.auth.response_headers = {{"Location", "http://[invalid-ipv6]/file"}};
	MockS3Server server(std::move(config));
	HTTPFSUtil http_util;
	HTTPFSParams params(http_util);
	params.retries = 0;
	params.timeout = 5;
	params.follow_location = true;
	auto client = http_util.InitializeClient(params, "http://" + server.Endpoint());
	GetRequestInfo request(server.HTTPPath(), {}, params);
	auto response = client->Request(request);
	REQUIRE(response);
	REQUIRE(response->Success());
	REQUIRE(request.bytes_received == server.ObjectData().size());
	request.headers.Set("Authorization", "Bearer redirect");
	response = client->Request(request);
	REQUIRE(response);
	CHECK(response->HasRequestError());
	CHECK(response->body.empty());
	CHECK(request.bytes_received == 0);
	auto observations = server.Observations();
	REQUIRE(observations.size() == 2);
	CHECK(observations[0].status == 200);
	CHECK(observations[1].status == 307);
}

TEST_CASE("HTTP shared redirects encode spaces in absolute Location queries",
          "[httpfs][shared-redirect-loop][redirect-query-space]") {
	const auto use_curl = GENERATE(false, true);
	const auto escaped_query = GENERATE(false, true);
	const string query = escaped_query ? "a%2fb%20c%25 d" : "a b";
	const string encoded_prefix = escaped_query ? "a%2Fb%20c%25" : "a";
	const string suffix = escaped_query ? "d" : "b";
	CAPTURE(escaped_query);
	MockS3ServerConfig target_config;
	MockS3Server target(std::move(target_config));
	MockS3ServerConfig config;
	config.full_get.status = 302;
	config.full_get.response_headers = {{"Location", target.HTTPPath() + "?versionId=" + query}};
	MockS3Server server(std::move(config));
	HTTPFSUtil httplib_util;
	HTTPFSCurlUtil curl_util;
	HTTPFSUtil &http_util = use_curl ? curl_util : httplib_util;
	CAPTURE(http_util.GetName());
	HTTPFSParams params(http_util);
	params.retries = 0;
	params.timeout = 5;
	params.follow_location = true;
	auto client = http_util.InitializeClient(params, "http://" + server.Endpoint());
	GetRequestInfo request(server.HTTPPath(), {}, params);
	request.error_policy = HTTPErrorPolicy::RETURN_ERRORS;
	auto response = http_util.Request(request, client);
	REQUIRE(response);
	CHECK(response->Success());
	CHECK(response->body == target.ObjectData());
	auto redirects = server.Observations();
	INFO(MockS3DescribeObservations(redirects));
	REQUIRE(redirects.size() == 1);
	CHECK(redirects[0].status == 302);
	auto followed = target.Observations();
	INFO(MockS3DescribeObservations(followed));
	REQUIRE(followed.size() == 1);
	CHECK(followed[0].method == "GET");
	CHECK(followed[0].status == 200);
	CHECK(followed[0].version_id == (escaped_query ? "a/b c% d" : "a b"));
	const auto target_prefix = followed[0].path + "?versionId=" + encoded_prefix;
	CHECK((followed[0].target == target_prefix + "%20" + suffix || followed[0].target == target_prefix + "+" + suffix));
}

TEST_CASE("Curl PUT and PATCH deliver only final headers before streamed or buffered bodies",
          "[httpfs][curl][put-patch-response-delivery][put-patch-redirect-callbacks]") {
	const auto use_patch = GENERATE(false, true);
	const auto stream = GENERATE(false, true);
	struct Scenario {
		int32_t status;
		bool follow_location;
	};
	const auto scenario = GENERATE(Scenario {200, true}, Scenario {302, true}, Scenario {303, true},
	                               Scenario {307, true}, Scenario {307, false});
	const auto status = scenario.status;
	CAPTURE(use_patch, stream, status, scenario.follow_location);
	MockS3ServerConfig config;
	const bool follows = scenario.follow_location && (status == 303 || status == 307);
	const auto expected_status = HTTPUtil::ToStatusCode(follows ? 200 : status);
	const string expected =
	    expected_status == HTTPStatusCode::OK_200
	        ? "final response body"
	        : "<Error><Code>" + config.auth.stale_error_code + "</Code><Message>stale credentials</Message></Error>";
	MockS3ServerConfig target_config;
	target_config.object.data = expected;
	target_config.http_response.object_put_body = expected;
	MockS3Server target(std::move(target_config));
	config.http_response.object_put_body = expected;
	if (status != 200) {
		config.auth.bucket_key_ids[config.object.bucket] = {"redirect-only"};
		config.auth.stale_status = status;
		if (status == 302) {
			config.auth.response_headers = {{"Location", " \t "}};
		} else {
			config.auth.response_headers = {{"Location", target.HTTPPath()},
			                                {follows ? "X-Intermediate" : "X-Original", "redirect"}};
		}
	}
	MockS3Server server(std::move(config));
	HTTPFSCurlUtil http_util;
	HTTPFSParams params(http_util);
	params.retries = 0;
	params.timeout = 5;
	params.follow_location = scenario.follow_location;
	auto client = http_util.InitializeClient(params, "http://" + server.Endpoint());
	const string payload = "upload payload";
	PutRequestInfo put(server.HTTPPath(), {}, params, const_data_ptr_cast(payload.data()), payload.size(),
	                   "text/plain");
	PatchRequestInfo patch(server.HTTPPath(), {}, params, const_data_ptr_cast(payload.data()), payload.size(),
	                       "text/plain");
	BaseRequest &request = use_patch ? static_cast<BaseRequest &>(patch) : static_cast<BaseRequest &>(put);
	request.error_policy = HTTPErrorPolicy::RETURN_ERRORS;
	idx_t response_calls = 0;
	optional_ptr<const HTTPResponse> callback_response;
	string content;
	request.response_headers_handler = [&](const HTTPResponse &response) {
		response_calls++;
		callback_response = &response;
		CHECK(response.status == expected_status);
		CHECK(response.GetHeaderValue("Content-Length") == to_string(expected.size()));
		CHECK_FALSE(response.HasHeader("X-Intermediate"));
		if (!scenario.follow_location) {
			CHECK(response.url == request.url);
			CHECK(response.GetHeaderValue("Location") == target.HTTPPath());
			CHECK(response.GetHeaderValue("X-Original") == "redirect");
		}
		CHECK(response.body.empty());
		CHECK(content.empty());
		return HTTPResponseAction::CONTINUE;
	};
	if (stream) {
		request.response_content_handler = [&](const_data_ptr_t data, idx_t size) {
			CHECK(response_calls == 1);
			content.append(const_char_ptr_cast(data), size);
			return HTTPResponseAction::CONTINUE;
		};
	}
	auto response = http_util.Request(request, client);
	REQUIRE(response);
	CHECK(response->Success() == (expected_status == HTTPStatusCode::OK_200));
	CHECK(response->status == expected_status);
	if (!scenario.follow_location) {
		CHECK(response->url == request.url);
	}
	CHECK_FALSE(response->HasRequestError());
	CHECK(response_calls == 1);
	CHECK(callback_response.get() == response.get());
	CHECK(content == (stream ? expected : string()));
	CHECK(response->body == (stream ? string() : expected));
	CHECK(request.bytes_received == expected.size());
	auto observations = server.Observations();
	INFO(MockS3DescribeObservations(observations));
	REQUIRE(observations.size() == 1);
	CHECK(observations[0].method == (use_patch ? "PATCH" : "PUT"));
	CHECK(observations[0].status == status);
	CHECK(observations[0].body_digest == MockS3DigestBody(payload));
	auto followed = target.Observations();
	REQUIRE(followed.size() == (follows ? 1 : 0));
	if (follows) {
		CHECK(followed[0].method == (status == 303 ? "GET" : (use_patch ? "PATCH" : "PUT")));
		CHECK(followed[0].body_digest == MockS3DigestBody(status == 303 ? string() : payload));
	}
}

TEST_CASE("Curl PUT and PATCH redirect connection failures allow direct client reuse",
          "[httpfs][curl][put-patch-response-delivery][put-patch-redirect-callbacks]") {
	const auto use_patch = GENERATE(false, true);
	CAPTURE(use_patch);
	MockS3ServerConfig config;
	config.auth.bucket_key_ids[config.object.bucket] = {"redirect-only"};
	config.auth.stale_status = 307;
	// Port zero is accepted by curl's URL parser but cannot accept a TCP connection.
	config.auth.response_headers = {{"Location", "http://127.0.0.1:0/redirect-target"}, {"X-Intermediate", "redirect"}};
	MockS3ObjectConfig followup_object;
	followup_object.bucket = "followup-bucket";
	followup_object.data = "get after failed redirect";
	config.extra_objects.push_back(followup_object);
	MockS3Server server(std::move(config));
	HTTPFSCurlUtil http_util;
	HTTPFSParams params(http_util);
	params.retries = 0;
	params.timeout = 5;
	params.follow_location = true;
	auto client = http_util.InitializeClient(params, "http://" + server.Endpoint());
	optional_ptr<HTTPClient> supplied_client = client.get();
	const string payload = "upload before failed redirect";
	PutRequestInfo put(server.HTTPPath(), {}, params, const_data_ptr_cast(payload.data()), payload.size(),
	                   "text/plain");
	PatchRequestInfo patch(server.HTTPPath(), {}, params, const_data_ptr_cast(payload.data()), payload.size(),
	                       "text/plain");
	BaseRequest &request = use_patch ? static_cast<BaseRequest &>(patch) : static_cast<BaseRequest &>(put);
	request.error_policy = HTTPErrorPolicy::RETURN_ERRORS;
	idx_t response_calls = 0;
	idx_t content_calls = 0;
	request.response_headers_handler = [&](const HTTPResponse &) {
		response_calls++;
		return HTTPResponseAction::CONTINUE;
	};
	request.response_content_handler = [&](const_data_ptr_t, idx_t) {
		content_calls++;
		return HTTPResponseAction::CONTINUE;
	};
	auto failed_response = http_util.Request(request, client);
	CHECK(client.get() == supplied_client.get());
	REQUIRE(failed_response);
	REQUIRE(failed_response->HasRequestError());
	CHECK(failed_response->request_error_type == HTTPRequestErrorType::CONNECT);
	CHECK_FALSE(failed_response->message.empty());
	CHECK(response_calls == 0);
	CHECK(content_calls == 0);
	CHECK(failed_response->body.empty());
	CHECK(request.bytes_received == 0);
	auto observations = server.Observations();
	INFO(MockS3DescribeObservations(observations));
	REQUIRE(observations.size() == 1);
	CHECK(observations[0].method == (use_patch ? "PATCH" : "PUT"));
	CHECK(observations[0].status == 307);
	CHECK(observations[0].body_digest == MockS3DigestBody(payload));

	const auto followup_url = "http://" + server.Endpoint() + "/" + followup_object.bucket + "/" + followup_object.key;
	GetRequestInfo followup(followup_url, {}, params);
	auto response = http_util.Request(followup, client);
	CHECK(client.get() == supplied_client.get());
	REQUIRE(response);
	REQUIRE(response->Success());
	CHECK_FALSE(response->HasRequestError());
	CHECK(response->body == followup_object.data);
	CHECK(followup.bytes_received == followup_object.data.size());
	CHECK(response_calls == 0);
	CHECK(content_calls == 0);
	REQUIRE(failed_response->HasRequestError());
	CHECK(failed_response->request_error_type == HTTPRequestErrorType::CONNECT);
	observations = server.Observations();
	REQUIRE(observations.size() == 2);
	CHECK(observations[1].method == "GET");
	CHECK(observations[1].target == followup.path);
	CHECK(observations[1].status == 200);
	CHECK(observations[1].body_size == 0);
}

TEST_CASE("Curl PUT and PATCH follow curl's informational Location handling",
          "[httpfs][curl][put-patch-informational-location]") {
	const auto use_patch = GENERATE(false, true);
	const auto final_status = 302;
	CAPTURE(use_patch);
	const auto version = curl_version_info(CURLVERSION_NOW);
	const bool follows = version && version->version_num >= CURL_VERSION_BITS(8, 17, 0);
	const auto expected_status = HTTPUtil::ToStatusCode(final_status);
	const string expected = follows ? "terminal upload response" : "abc";
	MockS3ServerConfig target_config;
	target_config.upload.object_put.status = final_status;
	target_config.http_response.object_put_body = "terminal upload response";
	MockS3Server target(std::move(target_config));
	MockS3ServerConfig config;
	// Curl 8.17 and newer retain this Location for the 302, older versions ignore it.
	config.http_response.early_hints_location = target.HTTPPath();
	config.upload.object_put.status = 302;
	config.upload.object_put.etag = MockS3ETagBehavior::OMIT;
	config.http_response.object_put_body = "abc";
	MockS3Server server(std::move(config));
	HTTPFSCurlUtil http_util;
	HTTPFSParams params(http_util);
	params.retries = 0;
	params.timeout = 5;
	params.follow_location = true;
	const string payload = "redirected upload";
	PutRequestInfo put(server.HTTPPath(), {}, params, const_data_ptr_cast(payload.data()), payload.size(),
	                   "text/plain");
	PatchRequestInfo patch(server.HTTPPath(), {}, params, const_data_ptr_cast(payload.data()), payload.size(),
	                       "text/plain");
	BaseRequest &request = use_patch ? static_cast<BaseRequest &>(patch) : static_cast<BaseRequest &>(put);
	request.error_policy = HTTPErrorPolicy::RETURN_ERRORS;
	idx_t response_calls = 0;
	optional_ptr<const HTTPResponse> callback_response;
	string content;
	request.response_headers_handler = [&](const HTTPResponse &response) {
		response_calls++;
		callback_response = &response;
		CHECK(response.status == expected_status);
		CHECK(response.GetHeaderValue("Content-Length") == to_string(expected.size()));
		CHECK(response.HasHeader("ETag") == follows);
		CHECK_FALSE(response.HasHeader("Location"));
		CHECK(response.body.empty());
		CHECK(content.empty());
		return HTTPResponseAction::CONTINUE;
	};
	request.response_content_handler = [&](const_data_ptr_t data, idx_t size) {
		CHECK(response_calls == 1);
		content.append(const_char_ptr_cast(data), size);
		return HTTPResponseAction::CONTINUE;
	};
	auto response = http_util.Request(request);
	REQUIRE(response);
	CHECK_FALSE(response->Success());
	CHECK_FALSE(response->HasRequestError());
	CHECK(response->status == expected_status);
	CHECK(response_calls == 1);
	CHECK(callback_response.get() == response.get());
	CHECK_FALSE(response->HasHeader("Location"));
	CHECK(response->GetHeaderValue("Content-Length") == to_string(expected.size()));
	CHECK(response->HasHeader("ETag") == follows);
	CHECK(content == expected);
	CHECK(response->body.empty());
	CHECK(request.bytes_received == expected.size());
	auto observations = server.Observations();
	auto followed = target.Observations();
	INFO(MockS3DescribeObservations(observations));
	INFO(MockS3DescribeObservations(followed));
	REQUIRE(observations.size() == 1);
	CHECK(observations[0].method == (use_patch ? "PATCH" : "PUT"));
	CHECK(observations[0].status == 302);
	CHECK(observations[0].body_digest == MockS3DigestBody(payload));
	REQUIRE(followed.size() == (follows ? 1 : 0));
	if (follows) {
		CHECK(followed[0].method == (use_patch ? "PATCH" : "PUT"));
		CHECK(followed[0].status == final_status);
		CHECK(followed[0].body_digest == MockS3DigestBody(payload));
	}
}

TEST_CASE("HTTP PUT and PATCH consumer stops and exceptions allow direct client reuse",
          "[httpfs][put-patch-response-delivery]") {
	const auto use_curl = GENERATE(false, true);
	const auto use_patch = GENERATE(false, true);
	const auto stop_in_body = GENERATE(false, true);
	const auto throw_in_callback = GENERATE(false, true);
	CAPTURE(use_patch, stop_in_body, throw_in_callback);
	MockS3ServerConfig config;
	config.upload.object_put.status = 503;
	config.http_response.object_put_body = "retryable upload response";
	MockS3Server server(std::move(config));
	HTTPFSUtil httplib_util;
	HTTPFSCurlUtil curl_util;
	HTTPFSUtil &http_util = use_curl ? curl_util : httplib_util;
	CAPTURE(http_util.GetName());
	HTTPFSParams params(http_util);
	params.retries = 1;
	params.retry_wait_ms = 0;
	params.timeout = 5;
	params.follow_location = true;
	auto client = http_util.InitializeClient(params, "http://" + server.Endpoint());
	const string payload = "upload before consumer stop";
	PutRequestInfo put(server.HTTPPath(), {}, params, const_data_ptr_cast(payload.data()), payload.size(),
	                   "text/plain");
	PatchRequestInfo patch(server.HTTPPath(), {}, params, const_data_ptr_cast(payload.data()), payload.size(),
	                       "text/plain");
	BaseRequest &request = use_patch ? static_cast<BaseRequest &>(patch) : static_cast<BaseRequest &>(put);
	request.error_policy = HTTPErrorPolicy::RETURN_ERRORS;
	idx_t response_calls = 0;
	idx_t content_calls = 0;
	optional_ptr<const HTTPResponse> callback_response;
	auto stop = [&]() -> HTTPResponseAction {
		if (throw_in_callback) {
			throw IOException("upload consumer callback failed");
		}
		return HTTPResponseAction::STOP;
	};
	request.response_headers_handler = [&](const HTTPResponse &response) {
		response_calls++;
		callback_response = &response;
		CHECK(response.status == HTTPStatusCode::ServiceUnavailable_503);
		CHECK(response.body.empty());
		return stop_in_body ? HTTPResponseAction::CONTINUE : stop();
	};
	request.response_content_handler = [&](const_data_ptr_t, idx_t) {
		CHECK(response_calls == 1);
		content_calls++;
		return stop();
	};
	if (throw_in_callback) {
		REQUIRE_THROWS_WITH(http_util.Request(request, client), Catch::Contains("upload consumer callback failed"));
	} else {
		auto response = http_util.Request(request, client);
		REQUIRE(response);
		CHECK_FALSE(response->HasRequestError());
		CHECK(response->status == HTTPStatusCode::ServiceUnavailable_503);
		CHECK(callback_response.get() == response.get());
		CHECK(response->body.empty());
	}
	CHECK(response_calls == 1);
	CHECK(content_calls == (stop_in_body ? 1 : 0));
	CHECK(server.Observations().size() == 1);
	GetRequestInfo followup(server.HTTPPath(), {}, params);
	auto response = http_util.Request(followup, client);
	REQUIRE(response);
	REQUIRE(response->Success());
	CHECK(response->body == server.ObjectData());
	CHECK(response_calls == 1);
	CHECK(content_calls == (stop_in_body ? 1 : 0));
	CHECK(server.Observations().size() == 2);
}

TEST_CASE("HTTP redirect header policy scopes origin credentials and preserves caller metadata",
          "[httpfs][redirect-policy]") {
	for (const auto *name : {"aUtHoRiZaTiOn", "cOoKiE", "hOsT"}) {
		CAPTURE(name);
		CHECK(KeepHTTPRedirectHeader(name, true));
		CHECK_FALSE(KeepHTTPRedirectHeader(name, false));
	}
	for (const auto *name :
	     {"cOnTeNt-LeNgTh", "Content-Type", "Content-MD5", "x-amz-content-sha256", "X-AmZ-ChEcKsUm-Crc32",
	      "Proxy-Authorization", "X-Keep", "Content-Encoding", "Authorization-Info", "X-Amz-Meta-Checksum"}) {
		CAPTURE(name);
		CHECK(KeepHTTPRedirectHeader(name, true));
		CHECK(KeepHTTPRedirectHeader(name, false));
	}
}

TEST_CASE("Curl URL origins compare scheme host effective port and IPv6 zone", "[httpfs][curl][curl-url]") {
	struct OriginCase {
		const char *left;
		const char *right;
		bool same;
	};
	const OriginCase cases[] = {{"HTTP://EXAMPLE.test/a", "http://example.test:80/b?x=1", true},
	                            {"https://example.test/a", "https://EXAMPLE.test:443/b", true},
	                            {"http://example.test/", "https://example.test:80/", false},
	                            {"http://example.test/", "http://other.test/", false},
	                            {"https://example.test/", "https://example.test:444/", false},
	                            {"http://[fe80::1%25eth0]/a", "http://[fe80::1%25eth0]:80/b", true},
	                            {"http://[fe80::1%25eth0]/", "http://[fe80::1%25eth1]/", false}};
	for (const auto &entry : cases) {
		CAPTURE(entry.left, entry.right);
		URLHandle left;
		URLHandle right;
		left.SetBaseURL(entry.left);
		right.SetBaseURL(entry.right);
		CHECK(left.SameOrigin(right) == entry.same);
		CHECK(right.SameOrigin(left) == entry.same);
	}
	URLHandle missing;
	REQUIRE_THROWS_WITH(missing.SameOrigin(missing), Catch::Contains("Failed to read curl URL component"));
	REQUIRE_THROWS_WITH(missing.GetPart(CURLUPART_HOST), Catch::Contains("Failed to read curl URL component"));
}

TEST_CASE("Curl URL helpers preserve initial network paths and resolve redirects", "[httpfs][curl][curl-url]") {
	URLHandle initial;
	initial.SetBaseURL("http://origin.test");
	CHECK(initial.GetPart(CURLUPART_QUERY).empty());
	CHECK(initial.GetPart(CURLUPART_ZONEID).empty());
	CHECK(initial.GetRequestTarget() == "/");
	const string path = "//other.test/a/../b?value=a%2fb%20c%25";
	initial.SetRequestURL("http://origin.test" + path, path);
	CHECK(initial.GetPart(CURLUPART_URL) == "http://origin.test" + path);
	CHECK(initial.GetRequestTarget() == path);
	CHECK(initial.GetAuthorityURL() == "http://origin.test/");

	URLHandle redirected;
	REQUIRE(redirected.ResolveRedirectURL("http://origin.test/start", "//other.test/destination") == CURLUE_OK);
	CHECK(redirected.GetPart(CURLUPART_URL) == "http://other.test/destination");
	CHECK_FALSE(initial.SameOrigin(redirected));
	REQUIRE(redirected.ResolveRedirectURL("http://origin.test/dir/start?old=1", "next?value=a%2fb%20c%25 d") ==
	        CURLUE_OK);
	const auto resolved = redirected.GetPart(CURLUPART_URL);
	CHECK((resolved == "http://origin.test/dir/next?value=a%2Fb%20c%25%20d" ||
	       resolved == "http://origin.test/dir/next?value=a%2Fb%20c%25+d"));
	CHECK(initial.SameOrigin(redirected));
	// CURLU encodes relative paths even without the redirect flags.
	initial.SetRequestURL("http://origin.test/a b", "/a b");
	CHECK(initial.GetPart(CURLUPART_URL) == "http://origin.test/a%20b");
	REQUIRE_THROWS_WITH(initial.SetRequestURL("http://origin.test//a b", "//a b"),
	                    Catch::Contains("Failed to construct curl request URL"));
	REQUIRE(redirected.ParseRedirectURL("http://origin.test//a b") == CURLUE_OK);
	CHECK(redirected.GetPart(CURLUPART_URL) == "http://origin.test//a%20b");
	CHECK(redirected.ParseRedirectURL("file:///tmp/redirect") == CURLUE_UNSUPPORTED_SCHEME);
	CHECK(redirected.ParseRedirectURL("http://[invalid-ipv6]/file") != CURLUE_OK);

	URLHandle scoped;
	scoped.SetBaseURL("http://user:pass@[fe80::1%25eth0]:8080/path?query=1#fragment");
	CHECK(scoped.GetAuthorityURL() == "http://user:pass@[fe80::1%25eth0]:8080/");
	CHECK(scoped.GetRequestTarget() == "/path?query=1");
	CHECK(scoped.GetPart(CURLUPART_FRAGMENT) == "fragment");
}

TEST_CASE("HTTP redirect decisions apply the limit only to eligible redirects", "[httpfs][redirect-policy]") {
	const auto status = GENERATE(301, 302, 303, 307, 308);
	CAPTURE(status);
	CHECK(DecideHTTPRedirect(status, true, true, 0) == HTTPRedirectDecision::FOLLOW);
	CHECK(DecideHTTPRedirect(status, true, true, 19) == HTTPRedirectDecision::FOLLOW);
	CHECK(DecideHTTPRedirect(status, true, true, 20) == HTTPRedirectDecision::LIMIT_REACHED);
	CHECK(DecideHTTPRedirect(status, true, true, 21) == HTTPRedirectDecision::LIMIT_REACHED);
	for (idx_t count : {0, 20, 21}) {
		CAPTURE(count);
		CHECK(DecideHTTPRedirect(status, true, false, count) == HTTPRedirectDecision::DELIVER_RESPONSE);
		CHECK(DecideHTTPRedirect(status, false, true, count) == HTTPRedirectDecision::DELIVER_RESPONSE);
		CHECK(DecideHTTPRedirect(status, false, false, count) == HTTPRedirectDecision::DELIVER_RESPONSE);
	}
}

TEST_CASE("HTTP redirect decisions deliver nonredirect statuses at any hop count", "[httpfs][redirect-policy]") {
	const auto status = GENERATE(100, 200, 204, 300, 304, 305, 306, 400, 503);
	CAPTURE(status);
	for (idx_t count : {0, 19, 20, 21}) {
		CAPTURE(count);
		CHECK(DecideHTTPRedirect(status, true, true, count) == HTTPRedirectDecision::DELIVER_RESPONSE);
	}
}

TEST_CASE("Curl terminal delivery preserves completion and consumer STOP at the redirect limit",
          "[httpfs][curl][shared-redirect-loop][redirect-limit]") {
	MockS3ServerConfig config;
	bool stop_in_headers = false;
	bool truncated = false;
	config.full_get.response_headers = {{"Location", "/must-not-follow"}, {"X-Terminal", "terminal"}};
	SECTION("200 with Location") {
		config.full_get.status = 200;
	}
	SECTION("304 with Location") {
		config.full_get.status = 304;
	}
	SECTION("307 without Location") {
		config.full_get.status = 307;
		config.full_get.response_headers.erase(config.full_get.response_headers.begin());
	}
	SECTION("Truncated terminal redirect") {
		config.full_get.status = 307;
		truncated = true;
	}
	SECTION("Header STOP on the terminal redirect") {
		config.full_get.status = 307;
		stop_in_headers = true;
	}
	const auto status = config.full_get.status;
	const bool bodyless = status == 304;
	config.full_get.chunked = !bodyless;
	config.full_get.truncate_chunked = truncated;
	config.full_get.response_trailers = {{"X-Terminal-Trailer", "trailer"}};
	MockS3Server terminal(std::move(config));
	RedirectChainServer redirects(terminal.HTTPPath(), 20);
	HTTPFSCurlUtil http_util;
	HTTPFSParams params(http_util);
	params.retries = stop_in_headers ? 1 : 0;
	params.retry_wait_ms = 0;
	params.timeout = 5;
	params.follow_location = true;
	GetRequestInfo request(redirects.URL(), {}, params);
	request.error_policy = HTTPErrorPolicy::RETURN_ERRORS;
	idx_t response_calls = 0;
	idx_t content_calls = 0;
	optional_ptr<const HTTPResponse> callback_response;
	string content;
	request.response_headers_handler = [&](const HTTPResponse &response) {
		response_calls++;
		callback_response = &response;
		CHECK(response.status == HTTPUtil::ToStatusCode(status));
		CHECK(response.url == request.url);
		CHECK(response.GetHeaderValue("X-Terminal") == "terminal");
		CHECK_FALSE(response.HasHeader("X-Intermediate"));
		CHECK_FALSE(response.HasHeader("X-Terminal-Trailer"));
		CHECK(response.body.empty());
		CHECK(content.empty());
		return stop_in_headers ? HTTPResponseAction::STOP : HTTPResponseAction::CONTINUE;
	};
	request.response_content_handler = [&](const_data_ptr_t data, idx_t size) {
		CHECK(response_calls == 1);
		content_calls++;
		content.append(const_char_ptr_cast(data), size);
		return HTTPResponseAction::CONTINUE;
	};
	auto response = http_util.Request(request);
	REQUIRE(response);
	CHECK(response->status == HTTPUtil::ToStatusCode(status));
	CHECK(response->HasRequestError() == truncated);
	CHECK(response->stopped_by_callback == stop_in_headers);
	if (truncated) {
		CHECK(response->request_error_type == HTTPRequestErrorType::TRANSPORT);
	}
	CHECK(response_calls == 1);
	CHECK(callback_response.get() == response.get());
	CHECK(response->body.empty());
	CHECK(content == (bodyless || stop_in_headers ? string() : terminal.ObjectData()));
	CHECK((content_calls == 0) == (bodyless || stop_in_headers));
	if (!stop_in_headers) {
		CHECK(request.bytes_received == content.size());
	}
	if (!bodyless && !stop_in_headers && !truncated) {
		CHECK(response->GetHeaderValue("X-Terminal-Trailer") == "trailer");
	} else {
		CHECK_FALSE(response->HasHeader("X-Terminal-Trailer"));
	}
	auto paths = redirects.Paths();
	REQUIRE(paths.size() == 20);
	for (idx_t i = 0; i < paths.size(); i++) {
		CHECK(paths[i] == "/" + to_string(i));
	}
	auto observations = terminal.Observations();
	REQUIRE(observations.size() == 1);
	CHECK(observations[0].method == "GET");
	CHECK(observations[0].status == status);
}

TEST_CASE("HTTP shared redirects deliver the terminal response after twenty follows",
          "[httpfs][shared-redirect-loop][redirect-limit]") {
	const auto use_curl = GENERATE(false, true);
	const string method = GENERATE("GET", "HEAD", "DELETE", "OPTIONS", "POST", "GET-with-body", "PUT", "PATCH");
	CAPTURE(method);
	MockS3ServerConfig config;
	config.auth.bucket_key_ids[config.object.bucket] = {"redirect-only"};
	config.auth.stale_status = 307;
	config.auth.response_headers = {{"Location", "/" + config.object.bucket + "/" + config.object.key}};
	config.http_response.options_body = "unused";
	const auto expected = method == "HEAD" ? string()
	                                       : "<Error><Code>" + config.auth.stale_error_code +
	                                             "</Code><Message>stale credentials</Message></Error>";
	MockS3Server server(std::move(config));
	HTTPFSUtil httplib_util;
	HTTPFSCurlUtil curl_util;
	HTTPFSUtil &http_util = use_curl ? curl_util : httplib_util;
	CAPTURE(http_util.GetName());
	HTTPFSParams params(http_util);
	params.retries = 0;
	params.timeout = 5;
	params.follow_location = true;
	const string payload = "redirected upload";
	const bool has_body = method == "POST" || method == "GET-with-body" || method == "PUT" || method == "PATCH";
	WithRedirectRequest(method, server.HTTPPath(), {}, params, payload, [&](BaseRequest &request) {
		request.error_policy = HTTPErrorPolicy::RETURN_ERRORS;
		idx_t response_calls = 0;
		optional_ptr<const HTTPResponse> callback_response;
		string content;
		request.response_headers_handler = [&](const HTTPResponse &response) {
			response_calls++;
			callback_response = &response;
			CHECK(response.status == HTTPStatusCode::TemporaryRedirect_307);
			CHECK(response.url == request.url);
			CHECK(response.HasHeader("Location"));
			CHECK(response.body.empty());
			CHECK(content.empty());
			return HTTPResponseAction::CONTINUE;
		};
		request.response_content_handler = [&](const_data_ptr_t data, idx_t size) {
			CHECK(response_calls == 1);
			content.append(const_char_ptr_cast(data), size);
			return HTTPResponseAction::CONTINUE;
		};
		auto response = http_util.Request(request);
		REQUIRE(response);
		CHECK_FALSE(response->HasRequestError());
		CHECK(response->status == HTTPStatusCode::TemporaryRedirect_307);
		CHECK(response_calls == 1);
		CHECK(callback_response.get() == response.get());
		CHECK(content == expected);
		CHECK(response->body.empty());
		CHECK(request.bytes_received == expected.size());
	});
	auto observations = server.Observations();
	REQUIRE(observations.size() == 21);
	for (const auto &observation : observations) {
		CHECK(observation.method == (method == "GET-with-body" ? "GET" : method));
		CHECK(observation.status == 307);
		CHECK(observation.body_digest == MockS3DigestBody(has_body ? payload : string()));
	}
}

TEST_CASE("HTTPFS dispatch supports response callbacks for every method", "[httpfs][all-method-callbacks]") {
	const auto use_curl = GENERATE(false, true);
	const auto headers_only = GENERATE(false, true);
	const auto direct = GENERATE(false, true);
	const idx_t method = GENERATE(0, 1, 2, 3, 4, 5, 6);
	HTTPFSUtil httplib_util;
	HTTPFSCurlUtil curl_util;
	HTTPFSUtil &http_util = use_curl ? curl_util : httplib_util;
	MockS3ServerConfig config;
	config.object.data = "get response";
	config.http_response.object_put_body = "upload response";
	config.http_response.object_delete_body = "delete response";
	config.http_response.options_body = "options body";
	const string post_body = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
	                         "<InitiateMultipartUploadResult><UploadId>" +
	                         config.upload.upload_id + "</UploadId></InitiateMultipartUploadResult>";
	const vector<string> expected_bodies = {"",
	                                        post_body,
	                                        config.http_response.object_put_body,
	                                        config.http_response.object_put_body,
	                                        config.http_response.object_delete_body,
	                                        config.http_response.options_body,
	                                        config.object.data};
	const auto &expected_body = expected_bodies[method];
	MockS3Server server(std::move(config));
	HTTPFSParams params(http_util);
	params.retries = 2;
	params.retry_wait_ms = 0;
	params.timeout = 5;
	params.state = make_shared_ptr<HTTPState>();
	auto client = http_util.InitializeClient(params, "http://" + server.Endpoint());
	const string payload = "request body";
	auto data = const_data_ptr_cast(payload.data());
	HeadRequestInfo head(server.HTTPPath(), {}, params);
	PostRequestInfo post(server.HTTPPath() + "?uploads", {}, params, data, payload.size());
	PutRequestInfo put(server.HTTPPath(), {}, params, data, payload.size(), "text/plain");
	PatchRequestInfo patch(server.HTTPPath(), {}, params, data, payload.size(), "text/plain");
	DeleteRequestInfo remove(server.HTTPPath(), {}, params);
	OptionsRequestInfo options(server.HTTPPath(), {}, params);
	PostRequestInfo post_as_get(server.HTTPPath(), {}, params, data, payload.size());
	post_as_get.send_post_as_get_request = true;
	vector<reference<BaseRequest>> requests = {head, post, put, patch, remove, options, post_as_get};
	auto &request = requests[method].get();
	request.error_policy = HTTPErrorPolicy::RETURN_ERRORS;
	CAPTURE(http_util.GetName(), headers_only, direct, method);
	auto send = [&]() {
		return direct ? client->Request(request) : http_util.Request(request, client);
	};
	// Prove this method reaches a working route before testing callback support.
	auto buffered = send();
	REQUIRE(buffered);
	REQUIRE(buffered->Success());
	REQUIRE(buffered->status == HTTPStatusCode::OK_200);
	REQUIRE(buffered->body == expected_body);
	REQUIRE(server.Observations().size() == 1);
	const string wire_method = method == 6 ? "GET" : HTTPFSUtil::GetRequestMethod(request.type);
	CHECK(server.Observations()[0].method == wire_method);
	params.state->Reset();
	idx_t callback_calls = 0;
	optional_ptr<const HTTPResponse> callback_response;
	string content;
	if (headers_only) {
		request.response_headers_handler = [&](const HTTPResponse &response) {
			callback_calls++;
			callback_response = &response;
			CHECK(response.status == HTTPStatusCode::OK_200);
			CHECK(response.body.empty());
			return HTTPResponseAction::CONTINUE;
		};
	} else {
		request.response_content_handler = [&](const_data_ptr_t data, idx_t size) {
			callback_calls++;
			content.append(const_char_ptr_cast(data), size);
			return HTTPResponseAction::CONTINUE;
		};
	}
	{
		auto response = send();
		REQUIRE(response);
		REQUIRE(response->Success());
		CHECK(response->status == HTTPStatusCode::OK_200);
		CHECK(response->body == (headers_only ? expected_body : string()));
		CHECK(content == (headers_only ? string() : expected_body));
		if (headers_only) {
			CHECK(callback_calls == 1);
			CHECK(callback_response.get() == response.get());
		} else {
			CHECK((callback_calls > 0) == (method != 0));
		}
		CHECK(server.Observations().size() == 2);
		CHECK(server.Observations().back().method == wire_method);
		CHECK_FALSE(params.state->GetCounters().IsEmpty());
		CHECK(params.state->GetCounters().total_bytes_received == expected_body.size());
	}
	const auto delivered_calls = callback_calls;
	request.response_headers_handler = nullptr;
	request.response_content_handler = nullptr;
	auto followup = send();
	REQUIRE(followup);
	REQUIRE(followup->Success());
	CHECK(followup->body == expected_body);
	CHECK(callback_calls == delivered_calls);
	CHECK(server.Observations().size() == 3);
	CHECK(server.Observations().back().method == wire_method);
}

TEST_CASE("HTTP GET preserves trailers on the delivered response", "[httpfs][response-trailers]") {
	const auto use_curl = GENERATE(false, true);
	const auto has_body = GENERATE(false, true);
	const auto stream = GENERATE(false, true);
	const auto http_error = GENERATE(false, true);
	HTTPFSUtil httplib_util;
	HTTPFSCurlUtil curl_util;
	HTTPFSUtil &http_util = use_curl ? curl_util : httplib_util;
	CAPTURE(http_util.GetName(), has_body, stream, http_error);
	MockS3ServerConfig config;
	config.object.data = has_body ? "chunked response body" : "";
	config.full_get.status = http_error ? 400 : 200;
	config.full_get.chunked = true;
	config.full_get.response_headers.emplace_back("X-Repeated", "initial");
	config.full_get.response_trailers = {
	    {"X-Trailer-Only", "trailer"}, {"X-Repeated", "first"}, {"X-Repeated", "second"}};
	if (use_curl) {
		config.full_get.response_trailers.emplace_back("__RESPONSE_STATUS__", "private");
	}
	MockS3Server server(std::move(config));
	HTTPFSParams params(http_util);
	params.retries = 0;
	params.timeout = 5;
	params.state = make_shared_ptr<HTTPState>();
	GetRequestInfo request(server.HTTPPath(), HTTPHeaders(), params);
	request.error_policy = HTTPErrorPolicy::RETURN_ERRORS;
	const auto expected_status = http_error ? HTTPStatusCode::BadRequest_400 : HTTPStatusCode::OK_200;
	idx_t response_calls = 0;
	optional_ptr<const HTTPResponse> callback_response;
	request.response_headers_handler = [&](const HTTPResponse &response) {
		response_calls++;
		callback_response = &response;
		CHECK(response.status == expected_status);
		CHECK(response.body.empty());
		CHECK_FALSE(response.HasHeader("X-Trailer-Only"));
		CHECK_FALSE(response.HasHeader("__RESPONSE_STATUS__"));
		CHECK(response.headers.GetHeaderValues("X-Repeated") == vector<string> {"initial"});
		CHECK(response.GetHeaderValue("Transfer-Encoding") == "chunked");
		return HTTPResponseAction::CONTINUE;
	};
	string content;
	if (stream) {
		request.response_content_handler = [&](const_data_ptr_t data, idx_t size) {
			CHECK(response_calls == 1);
			CHECK_FALSE(callback_response->HasHeader("X-Trailer-Only"));
			content.append(const_char_ptr_cast(data), size);
			return HTTPResponseAction::CONTINUE;
		};
	}
	auto response = http_util.Request(request);
	REQUIRE(response);
	CHECK_FALSE(response->HasRequestError());
	CHECK(response->status == expected_status);
	CHECK(response->Success() == !http_error);
	CHECK(response_calls == 1);
	CHECK(callback_response.get() == response.get());
	CHECK(response->body == (stream ? string() : server.ObjectData()));
	CHECK(content == (stream ? server.ObjectData() : string()));
	CHECK(request.bytes_received == server.ObjectData().size());
	CHECK(params.state->GetCounters().total_bytes_received == server.ObjectData().size());
	CHECK(server.Observations().size() == 1);
	CHECK(response->GetHeaderValue("Transfer-Encoding") == "chunked");
	CHECK(response->headers.GetHeaderValues("X-Trailer-Only") == vector<string> {"trailer"});
	CHECK(response->headers.GetHeaderValues("X-Repeated") == vector<string> {"initial", "first", "second"});
	CHECK_FALSE(response->HasHeader("__RESPONSE_STATUS__"));
}

TEST_CASE("HTTP GET stopped or incomplete transfers do not publish trailers", "[httpfs][response-trailers]") {
	const auto use_curl = GENERATE(false, true);
	HTTPFSUtil httplib_util;
	HTTPFSCurlUtil curl_util;
	HTTPFSUtil &http_util = use_curl ? curl_util : httplib_util;
	CAPTURE(http_util.GetName());
	bool stop_in_headers = false;
	bool stop_in_content = false;
	MockS3ServerConfig config;
	SECTION("Header STOP aborts the native transfer") {
		stop_in_headers = true;
	}
	SECTION("Content STOP aborts the native transfer") {
		stop_in_content = true;
	}
	SECTION("Missing terminating chunk fails the native transfer") {
		config.full_get.truncate_chunked = true;
	}
	config.full_get.chunked = true;
	config.full_get.response_trailers = {{"X-Trailer-Only", "trailer"}};
	MockS3Server server(std::move(config));
	HTTPFSParams params(http_util);
	params.retries = 0;
	params.timeout = 5;
	GetRequestInfo request(server.HTTPPath(), HTTPHeaders(), params);
	request.error_policy = HTTPErrorPolicy::RETURN_ERRORS;
	idx_t content_calls = 0;
	request.response_headers_handler = [&](const HTTPResponse &) {
		return stop_in_headers ? HTTPResponseAction::STOP : HTTPResponseAction::CONTINUE;
	};
	request.response_content_handler = [&](const_data_ptr_t, idx_t) {
		content_calls++;
		return stop_in_content ? HTTPResponseAction::STOP : HTTPResponseAction::CONTINUE;
	};
	auto response = http_util.Request(request);
	REQUIRE(response);
	CHECK(response->status == HTTPStatusCode::OK_200);
	CHECK_FALSE(response->HasHeader("X-Trailer-Only"));
	if (stop_in_headers || stop_in_content) {
		CHECK_FALSE(response->HasRequestError());
		CHECK(content_calls == (stop_in_content ? 1 : 0));
	} else {
		CHECK(response->request_error_type ==
		      (use_curl ? HTTPRequestErrorType::TRANSPORT : HTTPRequestErrorType::UNKNOWN));
		CHECK(content_calls > 0);
	}
}

TEST_CASE("Curl GET deferred header STOP retains completed trailers", "[httpfs][curl][response-trailers]") {
	MockS3ServerConfig config;
	config.object.data.clear();
	// A 302 without Location completes without following another response.
	config.full_get.status = 302;
	config.full_get.chunked = true;
	config.full_get.response_trailers = {{"X-Trailer-Only", "trailer"}};
	MockS3Server server(std::move(config));
	HTTPFSCurlUtil http_util;
	HTTPFSParams params(http_util);
	params.retries = 0;
	params.timeout = 5;
	GetRequestInfo request(server.HTTPPath(), HTTPHeaders(), params);
	request.error_policy = HTTPErrorPolicy::RETURN_ERRORS;
	bool stopped = false;
	request.response_headers_handler = [&](const HTTPResponse &response) {
		stopped = true;
		CHECK(response.status == HTTPStatusCode::Found_302);
		CHECK_FALSE(response.HasHeader("X-Trailer-Only"));
		return HTTPResponseAction::STOP;
	};
	auto response = http_util.Request(request);
	REQUIRE(response);
	CHECK_FALSE(response->HasRequestError());
	CHECK(stopped);
	CHECK(response->status == HTTPStatusCode::Found_302);
	CHECK(response->GetHeaderValue("X-Trailer-Only") == "trailer");
}

TEST_CASE("HTTP GET trailers exclude followed intermediate responses", "[httpfs][response-trailers]") {
	const auto use_curl = GENERATE(false, true);
	HTTPFSUtil httplib_util;
	HTTPFSCurlUtil curl_util;
	HTTPFSUtil &http_util = use_curl ? curl_util : httplib_util;
	CAPTURE(http_util.GetName());
	MockS3ServerConfig final_config;
	final_config.full_get.chunked = true;
	final_config.full_get.response_headers = {{"X-Selected", "final"}};
	final_config.full_get.response_trailers = {{"X-Trailer-Only", "final"}};
	MockS3Server final_server(std::move(final_config));
	MockS3ServerConfig redirect_config;
	redirect_config.object.data.clear();
	redirect_config.full_get.status = 302;
	redirect_config.full_get.chunked = true;
	redirect_config.full_get.response_headers = {{"Location", final_server.HTTPPath()}, {"X-Redirect-Only", "initial"}};
	redirect_config.full_get.response_trailers = {{"X-Redirect-Trailer", "redirect"}};
	MockS3Server redirect_server(std::move(redirect_config));
	HTTPFSParams params(http_util);
	params.retries = 0;
	params.timeout = 5;
	params.follow_location = true;
	GetRequestInfo request(redirect_server.HTTPPath(), HTTPHeaders(), params);
	request.response_headers_handler = [&](const HTTPResponse &response) {
		CHECK(response.GetHeaderValue("X-Selected") == "final");
		CHECK_FALSE(response.HasHeader("X-Redirect-Only"));
		CHECK_FALSE(response.HasHeader("X-Redirect-Trailer"));
		CHECK_FALSE(response.HasHeader("X-Trailer-Only"));
		return HTTPResponseAction::CONTINUE;
	};
	auto response = http_util.Request(request);
	REQUIRE(response);
	REQUIRE(response->Success());
	CHECK(response->GetHeaderValue("X-Selected") == "final");
	CHECK(response->GetHeaderValue("X-Trailer-Only") == "final");
	CHECK_FALSE(response->HasHeader("X-Redirect-Only"));
	CHECK_FALSE(response->HasHeader("X-Redirect-Trailer"));
}

TEST_CASE("Curl buffered OPTIONS retains trailers", "[httpfs][curl][response-trailers]") {
	MockS3ServerConfig config;
	config.http_response.options_body = "options body";
	config.http_response.response_trailers = {{"X-Trailer-Only", "trailer"}};
	MockS3Server server(std::move(config));
	HTTPFSCurlUtil http_util;
	HTTPFSParams params(http_util);
	params.retries = 0;
	params.timeout = 5;
	OptionsRequestInfo options(server.HTTPPath(), HTTPHeaders(), params);
	auto response = http_util.Request(options);
	REQUIRE(response);
	REQUIRE(response->Success());
	CHECK(response->body == "options body");
	CHECK(response->GetHeaderValue("X-Trailer-Only") == "trailer");
}

TEST_CASE("Curl response headers accept exact empty fields", "[httpfs][curl][headers]") {
	RunCurlExactEmptyResponseHeaderScenario();
}

TEST_CASE("Curl response headers preserve repeated fields from the final redirect", "[httpfs][curl][headers]") {
	RunCurlRedirectedResponseHeaderScenario();
}

TEST_CASE("Curl request headers preserve empty field values", "[httpfs][curl][headers]") {
	RunCurlRequestHeaderScenario();
}

TEST_CASE("HTTP clients send session headers once", "[httpfs][headers]") {
	for (const auto &backend : {"curl", "httplib"}) {
		DYNAMIC_SECTION(backend) {
			MockS3Server server {MockS3ServerConfig()};
			DuckDB db(nullptr);
			Connection con(db);
			HTTPTestHelper::Configure(db, con, 0, backend);
			HTTPTestHelper::RequireQueryOk(con,
			                               "SET extra_http_headers=MAP {'X-Session': 'session', 'X-Both': 'session'}");
			HTTPTestHelper::RequireQueryOk(con, "BEGIN TRANSACTION");
			auto session = db.instance->config.GetHTTPTransportManager().CreateSession(*con.context, server.HTTPPath());
			auto &params = session.Parameters();
			HTTPHeaders headers;
			headers.Append("X-Both", "first");
			headers.Append("x-both", "second");
			HeadRequestInfo request(server.HTTPPath(), headers, params);
			REQUIRE(session.Request(request)->Success());

			headers.Set("X-Both", "replacement");
			HeadRequestInfo replacement(server.HTTPPath(), headers, params);
			REQUIRE(session.Request(replacement)->Success());

			auto observations = server.Observations();
			REQUIRE(observations.size() == 2);
			for (const auto &observation : observations) {
				REQUIRE(MockS3HeaderValues(observation, "X-Session") == vector<string> {"session"});
			}
			REQUIRE(MockS3HeaderValues(observations[0], "X-Both") == vector<string> {"first", "second"});
			REQUIRE(MockS3HeaderValues(observations[1], "X-Both") == vector<string> {"replacement"});
			HTTPTestHelper::RequireQueryOk(con, "ROLLBACK");
		}
	}
}

TEST_CASE("HTTP CA read failures propagate for HTTPS but remain best effort for HTTP", "[httpfs][httplib-config]") {
	const auto use_curl = GENERATE(false, true);
	DuckDB db(nullptr);
	HTTPFSUtil httplib_util(db.instance.get());
	HTTPFSCurlUtil curl_util(true, db.instance.get());
	HTTPFSUtil &http_util = use_curl ? curl_util : httplib_util;
	CAPTURE(http_util.GetName());
	MockS3Server server {MockS3ServerConfig()};
	HTTPFSParams params(http_util);
	params.override_verify_ssl = true;
	params.verify_ssl = true;
	params.ca_cert_file = "httpfs-missing-ca-bundle.pem";
	params.follow_location = false;
	auto client = http_util.InitializeClient(params, "http://" + server.Endpoint());
	params.follow_location = true;
	REQUIRE(client->CanReuse(params));
	client->Initialize(params);
	GetRequestInfo request(server.HTTPPath(), {}, params);
	auto response = client->Request(request);
	REQUIRE(response);
	CHECK(response->Success());
	CHECK(response->body == server.ObjectData());
	CHECK_THROWS_WITH(http_util.InitializeClient(params, "https://" + server.Endpoint()),
	                  Catch::Contains("httpfs-missing-ca-bundle.pem"));
}

TEST_CASE("Httplib requests retain initialized authentication and user agent", "[httpfs][httplib-config]") {
	for (bool direct : {true, false}) {
		for (bool destroy_source : {false, true}) {
			DYNAMIC_SECTION("direct=" << direct << " destroy_source=" << destroy_source) {
				MockS3Server server {MockS3ServerConfig()};
				HTTPFSUtil http_util;
				auto source = make_uniq<HTTPFSParams>(http_util);
				source->bearer_token = "initialized-token";
				source->user_agent = "initialized-agent";
				source->state = make_shared_ptr<HTTPState>();
				weak_ptr<HTTPState> initialized_state(source->state);
				auto client = http_util.InitializeClient(*source, "http://" + server.Endpoint());
				source->state.reset();
				source->bearer_token = "mutated-token";
				source->user_agent = "mutated-agent";
				HTTPFSParams replacement(http_util);
				replacement.user_agent = "request-agent";
				if (destroy_source) {
					source.reset();
				}
				REQUIRE_FALSE(initialized_state.expired());
				auto &params = source ? *source : replacement;
				GetRequestInfo get(server.HTTPPath(), {}, params);
				HeadRequestInfo head(server.HTTPPath(), {}, params);
				for (auto &request : {reference<BaseRequest>(get), reference<BaseRequest>(head)}) {
					// An existing client bypasses initialization on both paths.
					auto response = direct ? client->Request(request) : http_util.Request(request, client);
					REQUIRE(response);
					REQUIRE(response->Success());
				}
				auto observations = server.Observations();
				REQUIRE(observations.size() == 2);
				for (auto &observation : observations) {
					REQUIRE(MockS3HeaderValues(observation, "Authorization") ==
					        vector<string> {"Bearer initialized-token"});
					REQUIRE(MockS3HeaderValues(observation, "User-Agent") == vector<string> {"initialized-agent"});
				}
				REQUIRE(observations[0].remote_port != 0);
				REQUIRE(observations[0].remote_port == observations[1].remote_port);
				auto counters = initialized_state.lock()->GetCounters();
				REQUIRE(counters.get_count == 1);
				REQUIRE(counters.head_count == 1);
				client->Cleanup();
				REQUIRE(initialized_state.expired());
			}
		}
	}
}

TEST_CASE("Httplib initialization refreshes and clears request settings without reconnecting",
          "[httpfs][httplib-config][connection-cache]") {
	MockS3Server server {MockS3ServerConfig()};
	HTTPFSUtil http_util;
	HTTPFSParams params(http_util);
	params.bearer_token = "first-token";
	params.user_agent = "first-agent";
	auto client = http_util.InitializeClient(params, "http://" + server.Endpoint());
	auto request = [&](const HTTPHeaders &headers = {}) {
		HeadRequestInfo info(server.HTTPPath(), headers, params);
		auto response = client->Request(info);
		REQUIRE(response);
		REQUIRE(response->Success());
	};
	request();
	params.bearer_token = "second-token";
	params.user_agent = "second-agent";
	REQUIRE(client->CanReuse(params));
	client->Initialize(params);
	request();
	HTTPHeaders headers;
	headers.InsertIfAbsent("User-Agent", "caller-agent");
	request(headers);
	params.bearer_token.clear();
	params.user_agent.clear();
	client->Initialize(params);
	request();
	params.bearer_token = "cleanup-token";
	params.user_agent = "cleanup-agent";
	client->Initialize(params);
	request();
	client->Cleanup();
	request();
	client->Initialize(params);
	request();
	auto observations = server.Observations();
	REQUIRE(observations.size() == 7);
	const vector<string> tokens {"first-token",  "second-token", "second-token", "", "cleanup-token", "",
	                             "cleanup-token"};
	const vector<string> agents {"first-agent",  "second-agent", "caller-agent", "", "cleanup-agent", "",
	                             "cleanup-agent"};
	REQUIRE(observations[0].remote_port != 0);
	for (idx_t i = 0; i < observations.size(); i++) {
		auto &observation = observations[i];
		REQUIRE(observation.remote_port == observations[0].remote_port);
		REQUIRE(MockS3HeaderValues(observation, "Authorization") ==
		        (tokens[i].empty() ? vector<string> {} : vector<string> {"Bearer " + tokens[i]}));
		auto user_agents = MockS3HeaderValues(observation, "User-Agent");
		if (agents[i].empty()) {
			// With no configured agent, httplib supplies its native default.
			REQUIRE(user_agents.size() == 1);
			REQUIRE(StringUtil::StartsWith(user_agents[0], "cpp-httplib/"));
		} else {
			REQUIRE(user_agents == vector<string> {agents[i]});
		}
	}
}

TEST_CASE("HTTP PUT respects explicit Content-Type and retains the fallback", "[httpfs][headers][content-type]") {
	const auto empty_fallback = GENERATE(false, true);
	HTTPFSUtil httplib_util;
	HTTPFSCurlUtil curl_util;
	for (auto &http_util : {reference<HTTPFSUtil>(httplib_util), reference<HTTPFSUtil>(curl_util)}) {
		if (empty_fallback && &http_util.get() == &curl_util) {
			continue;
		}
		for (bool explicit_header : {false, true}) {
			DYNAMIC_SECTION(http_util.get().GetName()
			                << " explicit=" << explicit_header << " empty=" << empty_fallback) {
				MockS3Server server {MockS3ServerConfig()};
				HTTPFSParams params(http_util);
				auto client = http_util.get().InitializeClient(params, "http://" + server.Endpoint());
				const string fallback_type = empty_fallback ? "" : "application/octet-stream";
				HTTPHeaders headers;
				if (explicit_header) {
					headers.InsertIfAbsent("cOnTeNt-TyPe", "application/xml");
				}
				const string body = "payload";
				PutRequestInfo request(server.HTTPPath(), headers, params, const_data_ptr_cast(body.data()),
				                       body.size(), fallback_type);
				auto response = http_util.get().Request(request, client);
				REQUIRE(response);
				REQUIRE(response->Success());
				auto observations = server.Observations();
				REQUIRE(observations.size() == 1);
				const string expected_type = explicit_header  ? "application/xml"
				                             : empty_fallback ? "text/plain"
				                                              : fallback_type;
				REQUIRE(MockS3HeaderValues(observations[0], "Content-Type") == vector<string> {expected_type});
			}
		}
	}
}

TEST_CASE("Curl pooled bodyless requests do not inherit upload state", "[httpfs][connection-cache]") {
	for (bool put_first : {false, true}) {
		for (bool use_delete : {false, true}) {
			CAPTURE(put_first, use_delete);
			MockS3ServerConfig config;
			const string put_response_body = "put response";
			config.http_response.object_put_body = put_response_body;
			config.http_response.options_body = "options response";
			MockS3Server server(std::move(config));
			DuckDB db(nullptr);
			Connection con(db);
			HTTPTestHelper::Configure(db, con, 0, "curl", true);
			HTTPTestHelper::RequireQueryOk(con, "SET http_timeout=2");
			HTTPTestHelper::RequireQueryOk(con, "BEGIN TRANSACTION");
			auto session = DBConfig::GetConfig(*db.instance)
			                   .GetHTTPTransportManager()
			                   .CreateSession(*con.context, server.HTTPPath());
			auto &params = session.Parameters();
			if (put_first) {
				const string body = "payload";
				const string content_type = "application/octet-stream";
				PutRequestInfo request(server.HTTPPath(), {}, params, const_data_ptr_cast(body.data()), body.size(),
				                       content_type);
				REQUIRE(session.Request(request)->Success());
			} else {
				HeadRequestInfo request(server.HTTPPath(), {}, params);
				REQUIRE(session.Request(request)->Success());
			}
			if (use_delete) {
				DeleteRequestInfo request(server.HTTPPath(), {}, params);
				REQUIRE(session.Request(request)->Success());
			} else {
				OptionsRequestInfo request(server.HTTPPath(), {}, params);
				REQUIRE(session.Request(request)->Success());
			}
			auto observations = server.Observations();
			REQUIRE(observations.size() == 2);
			REQUIRE(observations[0].remote_port != 0);
			REQUIRE(observations[1].remote_port == observations[0].remote_port);
			REQUIRE(observations[1].method == (use_delete ? "DELETE" : "OPTIONS"));
			REQUIRE(observations[1].body_size == 0);
			for (const auto *header : {"Transfer-Encoding", "Content-Type", "Expect"}) {
				REQUIRE(MockS3HeaderValues(observations[1], header).empty());
			}
			const string followup_body = "followup upload";
			PutRequestInfo followup(server.HTTPPath(), {}, params, const_data_ptr_cast(followup_body.data()),
			                        followup_body.size(), "application/octet-stream");
			auto followup_response = session.Request(followup);
			REQUIRE(followup_response);
			REQUIRE(followup_response->Success());
			REQUIRE(followup_response->body == put_response_body);
			observations = server.Observations();
			REQUIRE(observations.size() == 3);
			REQUIRE(observations[2].remote_port == observations[0].remote_port);
			REQUIRE(observations[2].method == "PUT");
			REQUIRE(observations[2].status == 200);
			REQUIRE(observations[2].body_size == followup_body.size());
			HTTPTestHelper::RequireQueryOk(con, "ROLLBACK");
		}
	}
}

TEST_CASE("HTTP clients record request and byte counters", "[httpfs][http-state]") {
	SECTION("httplib") {
		HTTPFSUtil http_util;
		RunHTTPStateCounterScenario(http_util);
	}
	SECTION("curl") {
		HTTPFSCurlUtil http_util;
		RunHTTPStateCounterScenario(http_util);
	}
}

TEST_CASE("Curl connection caching selects the manager reuse policy", "[httpfs][connection-cache]") {
	RunCurlConnectionCachingPolicyScenario();

	SECTION("httplib checks connection configuration") {
		HTTPFSUtil http_util;
		RunConnectionCompatibilityScenario(http_util);
	}
	SECTION("curl checks connection configuration") {
		HTTPFSCurlUtil http_util;
		RunConnectionCompatibilityScenario(http_util);
	}
	SECTION("exact connection domain retention is bounded") {
		RunTransportReuseDomainBoundScenario();
	}
	SECTION("raw parameter reads do not publish connection domains") {
		RunRawParametersScenario();
	}
	SECTION("request snapshots use their captured provider's domain") {
		RunSnapshotProviderDomainScenario();
	}
	SECTION("httplib reuses its session connection") {
		RunConnectionReuseScenario("httplib");
	}
	SECTION("curl reuses its shared connection") {
		RunConnectionReuseScenario("curl");
	}
}

TEST_CASE("HTTP clients isolate request credentials across connections",
          "[httpfs][connection-cache][request-session]") {
	for (const auto &backend : {"curl", "httplib"}) {
		DYNAMIC_SECTION(backend) {
			MockS3Server server {MockS3ServerConfig()};
			DuckDB db(nullptr);
			Connection first(db);
			Connection second(db);
			HTTPTestHelper::Configure(db, first, 0, backend, true);
			HTTPTestHelper::RequireQueryOk(first, "BEGIN TRANSACTION");
			HTTPTestHelper::RequireQueryOk(second, "BEGIN TRANSACTION");
			auto &manager = db.instance->config.GetHTTPTransportManager();
			auto first_session = manager.CreateSession(*first.context, server.HTTPPath());
			auto second_session = manager.CreateSession(*second.context, server.HTTPPath());
			auto &first_params = first_session.Parameters().Cast<HTTPFSParams>();
			auto &second_params = second_session.Parameters().Cast<HTTPFSParams>();
			first_params.bearer_token = "first-token";
			first_params.user_agent = "first-agent";
			first_params.extra_headers["X-Connection"] = "first";
			second_params.bearer_token = "second-token";
			second_params.user_agent = "second-agent";
			second_params.extra_headers["X-Connection"] = "second";
			REQUIRE(first_params.GetTransportReuseDomain() == second_params.GetTransportReuseDomain());
			auto request = [&](HTTPTransportManager::Session &session) {
				HTTPRequestSnapshot snapshot(session.Parameters().Cast<HTTPFSParams>());
				auto request_state = snapshot.CreateRequest();
				HeadRequestInfo info(server.HTTPPath(), request_state.headers, *request_state.params);
				auto response = session.Request(info);
				REQUIRE(response);
				REQUIRE(response->Success());
			};
			request(first_session);
			request(second_session);
			second_params.bearer_token.clear();
			second_params.user_agent.clear();
			second_params.extra_headers.clear();
			request(second_session);
			request(first_session);
			auto observations = server.Observations();
			REQUIRE(observations.size() == 4);
			REQUIRE(MockS3HeaderValues(observations[0], "Authorization") == vector<string> {"Bearer first-token"});
			REQUIRE(MockS3HeaderValues(observations[1], "Authorization") == vector<string> {"Bearer second-token"});
			REQUIRE(MockS3HeaderValues(observations[2], "Authorization").empty());
			REQUIRE(MockS3HeaderValues(observations[3], "Authorization") == vector<string> {"Bearer first-token"});
			REQUIRE(MockS3HeaderValues(observations[0], "User-Agent") == vector<string> {"first-agent"});
			REQUIRE(MockS3HeaderValues(observations[1], "User-Agent") == vector<string> {"second-agent"});
			REQUIRE(MockS3HeaderValues(observations[2], "User-Agent") != vector<string> {"second-agent"});
			REQUIRE(MockS3HeaderValues(observations[3], "User-Agent") == vector<string> {"first-agent"});
			REQUIRE(MockS3HeaderValues(observations[0], "X-Connection") == vector<string> {"first"});
			REQUIRE(MockS3HeaderValues(observations[1], "X-Connection") == vector<string> {"second"});
			REQUIRE(MockS3HeaderValues(observations[2], "X-Connection").empty());
			REQUIRE(MockS3HeaderValues(observations[3], "X-Connection") == vector<string> {"first"});
			auto ports = HTTPTestHelper::RequestPorts(observations, "HEAD", 200);
			REQUIRE(ports.size() == 4);
			REQUIRE(ports[0] != 0);
			REQUIRE(ports[0] == ports[3]);
			REQUIRE(ports[1] == ports[2]);
			REQUIRE((ports[0] == ports[1]) == (string(backend) == "curl"));
			HTTPTestHelper::RequireQueryOk(first, "ROLLBACK");
			HTTPTestHelper::RequireQueryOk(second, "ROLLBACK");
		}
	}
}

TEST_CASE("HTTP metadata cache mode controls query-end clearing", "[httpfs][metadata-cache]") {
	DuckDB db(nullptr);
	Connection con(db);
	HTTPMetadataCacheEntry entry;
	entry.length = 42;
	entry.last_modified = timestamp_t(0);
	HTTPMetadataCacheEntry result;

	HTTPMetadataCache global_cache(HTTPMetadataCacheMode::GLOBAL);
	global_cache.Insert("global", entry);
	global_cache.QueryEnd(*con.context);
	REQUIRE(global_cache.Find("global", result));
	global_cache.Clear();
	REQUIRE_FALSE(global_cache.Find("global", result));

	HTTPMetadataCache query_cache(HTTPMetadataCacheMode::QUERY_LOCAL);
	query_cache.Insert("query", entry);
	query_cache.QueryEnd(*con.context);
	REQUIRE_FALSE(query_cache.Find("query", result));
}

} // namespace duckdb
