// Runs the real libcurl transport against a loopback HTTP server.

#include "kalshi/http_client.hpp"
#include "kalshi/retry.hpp"
#include "kalshi/websocket.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <future>
#include <gtest/gtest.h>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "support/loopback_server.hpp"
#include "test_signer_fixture.hpp"

namespace {

using namespace std::chrono_literals;
using kalshi::test::http_response;
using kalshi::test::LoopbackServer;
using kalshi::test::RecordedRequest;

class NoProxyEnvironment : public testing::Environment {
	void SetUp() override {
#ifdef _WIN32
		(void)::_putenv_s("NO_PROXY", "127.0.0.1");
		(void)::_putenv_s("no_proxy", "127.0.0.1");
#else
		(void)::setenv("NO_PROXY", "127.0.0.1", 1);
		(void)::setenv("no_proxy", "127.0.0.1", 1);
#endif
	}
};
[[maybe_unused]] testing::Environment* const kNoProxy =
	testing::AddGlobalTestEnvironment(new NoProxyEnvironment);

kalshi::ClientConfig config_for(const LoopbackServer& server) {
	kalshi::ClientConfig config;
	config.base_url = server.base_url();
	config.timeout = 10s;
	config.connect_timeout = 5s;
	return config;
}

} // namespace

TEST(HttpClientLoopback, UnsignedGetSendsIdentityAndNoCredentials) {
	const LoopbackServer server(http_response(200, R"({"ok":true})"));
	const kalshi::HttpClient client(config_for(server));

	const kalshi::Result<kalshi::HttpResponse> response = client.get("/markets?limit=1");

	ASSERT_TRUE(response.has_value()) << response.error().message;
	EXPECT_EQ(response->status_code, 200);
	EXPECT_EQ(response->body, R"({"ok":true})");
	RecordedRequest request = server.last();
	EXPECT_EQ(request.method, "GET");
	EXPECT_EQ(request.target, "/trade-api/v2/markets?limit=1");
	EXPECT_TRUE(request.headers["user-agent"].starts_with("kalshi-cpp/"));
	EXPECT_FALSE(request.headers["accept-encoding"].empty());
	EXPECT_FALSE(request.headers.contains("kalshi-access-key"));
	EXPECT_FALSE(request.headers.contains("content-type"));
}

TEST(HttpClientLoopback, GetsReuseTheConnectionButWritesStartAFreshOne) {
	for (const kalshi::HttpMethod method :
		 {kalshi::HttpMethod::POST, kalshi::HttpMethod::PUT, kalshi::HttpMethod::DEL}) {
		SCOPED_TRACE(kalshi::to_string(method));
		const LoopbackServer server(
			"HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: keep-alive\r\n\r\n{}");
		const kalshi::HttpClient client(config_for(server));

		ASSERT_TRUE(client.get("/markets").has_value());
		EXPECT_EQ(server.last().target, "/trade-api/v2/markets");
		EXPECT_EQ(server.last().connection_id, 1U);
		ASSERT_TRUE(client.get("/markets/KXTEST").has_value());
		EXPECT_EQ(server.last().target, "/trade-api/v2/markets/KXTEST");
		EXPECT_EQ(server.last().connection_id, 1U);

		// A reused socket would let libcurl replay a write after a lost response.
		const kalshi::Result<kalshi::HttpResponse> result =
			client.request(method, "/portfolio/orders", "{}");
		ASSERT_TRUE(result.has_value()) << result.error().message;
		const RecordedRequest write = server.last();
		EXPECT_EQ(write.method, kalshi::to_string(method));
		EXPECT_EQ(write.connection_id, 2U);
	}
}

TEST(HttpClientLoopback, SignedEmptyPostSendsAnExplicitEmptyBody) {
	const LoopbackServer server(http_response(201, R"({"subaccount_number":2})"));
	const kalshi::HttpClient client(kalshi::test::make_signer("key-id"), config_for(server));

	const kalshi::Result<kalshi::HttpResponse> response = client.post("/portfolio/subaccounts");

	ASSERT_TRUE(response.has_value()) << response.error().message;
	EXPECT_EQ(response->status_code, 201);
	RecordedRequest request = server.last();
	EXPECT_EQ(request.method, "POST");
	EXPECT_EQ(request.headers["content-length"], "0");
	EXPECT_EQ(request.headers["content-type"], "application/json");
	EXPECT_EQ(request.headers["kalshi-access-key"], "key-id");
	EXPECT_FALSE(request.headers["kalshi-access-signature"].empty());
	EXPECT_FALSE(request.headers["kalshi-access-timestamp"].empty());
	EXPECT_TRUE(request.body.empty());
}

TEST(HttpClientLoopback, SignaturesCoverTheMethodAndThePathFromTheHostRootWithoutTheQuery) {
	const LoopbackServer server(http_response(200, "{}"));
	const kalshi::HttpClient client(kalshi::test::make_signer("key-id"), config_for(server));
	const std::string& key = kalshi::test::private_key_pem();

	struct Call {
		kalshi::HttpMethod method;
		std::string endpoint;
		std::string body;
		std::string signed_path;
	};
	for (const Call& call :
		 {Call{kalshi::HttpMethod::GET, "/portfolio/orders?limit=5&status=resting", "",
			   "/trade-api/v2/portfolio/orders"},
		  Call{kalshi::HttpMethod::POST, "/portfolio/orders", R"({"ticker":"KXA"})",
			   "/trade-api/v2/portfolio/orders"},
		  Call{kalshi::HttpMethod::PUT, "/portfolio/order_groups/g-1/limit", "{}",
			   "/trade-api/v2/portfolio/order_groups/g-1/limit"},
		  Call{kalshi::HttpMethod::DEL, "/portfolio/orders/o-1?subaccount=2", "",
			   "/trade-api/v2/portfolio/orders/o-1"}}) {
		ASSERT_TRUE(client.request(call.method, call.endpoint, call.body).has_value());
		RecordedRequest request = server.last();
		const std::string method{kalshi::to_string(call.method)};
		ASSERT_EQ(request.method, method);
		// What the server saw, which is what it verifies the signature against.
		EXPECT_EQ(request.target, "/trade-api/v2" + call.endpoint);
		ASSERT_EQ(request.target.substr(0, request.target.find('?')), call.signed_path);
		const std::string& timestamp = request.headers["kalshi-access-timestamp"];
		const std::string& signature = request.headers["kalshi-access-signature"];
		EXPECT_EQ(timestamp.size(), 13U); // milliseconds
		EXPECT_TRUE(
			kalshi::test::signature_verifies(key, timestamp + method + call.signed_path, signature))
			<< method << ' ' << call.endpoint;
		// Not over the endpoint alone, the query string, or another method.
		EXPECT_FALSE(kalshi::test::signature_verifies(
			key, timestamp + method + call.endpoint.substr(0, call.endpoint.find('?')), signature));
		EXPECT_FALSE(kalshi::test::signature_verifies(
			key, timestamp + method + call.signed_path + "?", signature));
		EXPECT_FALSE(kalshi::test::signature_verifies(
			key, timestamp + (method == "GET" ? "POST" : "GET") + call.signed_path, signature));
	}
}

TEST(HttpClientLoopback, DeleteCarriesItsJsonBody) {
	const LoopbackServer server(http_response(200, "{}"));
	const kalshi::HttpClient client(config_for(server));

	const std::string body = R"({"orders":[{"order_id":"a"}]})";
	ASSERT_TRUE(client.del("/portfolio/events/orders/batched", body).has_value());

	RecordedRequest request = server.last();
	EXPECT_EQ(request.method, "DELETE");
	EXPECT_EQ(request.body, body);
}

TEST(HttpClientLoopback, ErrorStatusesComeBackAsResponsesWithHeaders) {
	const LoopbackServer server(http_response(404, R"({"error":{"code":"not_found"}})",
											  "X-Request-Id: abc123\r\nX-Blank:   \r\n"));
	const kalshi::HttpClient client(config_for(server));

	const kalshi::Result<kalshi::HttpResponse> response = client.get("/markets/NOPE");

	ASSERT_TRUE(response.has_value());
	EXPECT_EQ(response->status_code, 404);
	EXPECT_EQ(response->header("x-request-id"), "abc123");
	EXPECT_EQ(response->header("X-REQUEST-ID"), "abc123");
	EXPECT_EQ(response->header("x-blank"), "");
	EXPECT_FALSE(response->header("missing").has_value());
}

TEST(HttpClientLoopback, SlowServersTimeOutAsNetworkErrors) {
	const LoopbackServer server("");
	kalshi::ClientConfig config = config_for(server);
	config.timeout = 300ms;
	const kalshi::HttpClient client(config);

	const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
	const kalshi::Result<kalshi::HttpResponse> response = client.get("/markets");

	ASSERT_FALSE(response.has_value());
	EXPECT_EQ(response.error().code, kalshi::ErrorCode::NetworkError);
	EXPECT_LT(std::chrono::steady_clock::now() - start, 2s);
}

TEST(HttpClientLoopback, RefusedConnectionsAreNetworkErrors) {
	kalshi::ClientConfig config;
	config.base_url = "http://127.0.0.1:1/trade-api/v2";
	config.connect_timeout = 1s;
	const kalshi::HttpClient client(config);

	const kalshi::Result<kalshi::HttpResponse> response = client.get("/markets");

	ASSERT_FALSE(response.has_value());
	EXPECT_EQ(response.error().code, kalshi::ErrorCode::NetworkError);
}

TEST(HttpClientLoopback, ResponseLimitAppliesToKnownAndChunkedBodies) {
	for (const std::string& response :
		 {http_response(200, "12345"),
		  std::string("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nConnection: "
					  "close\r\n\r\n5\r\n12345\r\n0\r\n\r\n")}) {
		const LoopbackServer server(response);
		kalshi::ClientConfig config = config_for(server);
		config.max_response_bytes = 4;
		const kalshi::HttpClient client(config);
		const kalshi::Result<kalshi::HttpResponse> result = client.get("/markets");
		ASSERT_FALSE(result);
		// The server received the request and answered, so this is not a
		// rejection before sending, which InvalidRequest would claim.
		EXPECT_EQ(result.error().code, kalshi::ErrorCode::ParseError);
		EXPECT_EQ(result.error().http_status, 200);
		EXPECT_EQ(server.last().method, "GET");
	}
}

TEST(HttpClientLoopback, AnOversizedReplyToAWriteSaysTheRequestWasSent) {
	const LoopbackServer server(http_response(201, R"({"order_id":"o-1"})"));
	kalshi::ClientConfig config = config_for(server);
	config.max_response_bytes = 4;
	const kalshi::HttpClient client(config);

	const kalshi::Result<kalshi::HttpResponse> result =
		client.post("/portfolio/orders", R"({"ticker":"KXA"})");

	// The order was placed. Neither "rejected before sending" nor a code that
	// a retry policy repeats may come back.
	ASSERT_FALSE(result);
	EXPECT_EQ(server.last().method, "POST");
	EXPECT_EQ(result.error().code, kalshi::ErrorCode::ParseError);
	EXPECT_EQ(result.error().http_status, 201);
	EXPECT_NE(result.error().message.find("was sent"), std::string::npos) << result.error().message;
	kalshi::RetryPolicy retry_everything;
	retry_everything.retry_writes = true;
	EXPECT_FALSE(kalshi::should_retry(kalshi::HttpMethod::POST, result.error(), retry_everything));
	EXPECT_FALSE(kalshi::should_retry(kalshi::HttpMethod::GET, result.error(), retry_everything));
}

TEST(HttpClientLoopback, ExactResponseLimitAndUnlimitedBodiesSucceed) {
	const LoopbackServer server(http_response(200, "12345"));
	for (const std::size_t limit : {5U, 0U}) {
		kalshi::ClientConfig config = config_for(server);
		config.max_response_bytes = limit;
		const kalshi::HttpClient client(config);
		const kalshi::Result<kalshi::HttpResponse> result = client.get("/markets");
		ASSERT_TRUE(result);
		EXPECT_EQ(result->body, "12345");
	}
}

TEST(HttpClientLoopback, RejectsNonHttpProtocols) {
	kalshi::ClientConfig config;
	config.base_url = "file:///etc";
	const kalshi::HttpClient client(config);
	const kalshi::Result<kalshi::HttpResponse> result = client.get("/hosts");
	ASSERT_FALSE(result);
	EXPECT_EQ(result.error().code, kalshi::ErrorCode::InvalidRequest);
}

TEST(HttpClientLoopback, HttpSchemesAreCaseInsensitive) {
	const LoopbackServer server(http_response(200, "{}"));
	for (const std::string_view scheme : {"HTTP", "hTtP"}) {
		kalshi::ClientConfig config = config_for(server);
		config.base_url.replace(0, 4, scheme);
		const kalshi::HttpClient client(config);
		const kalshi::Result<kalshi::HttpResponse> result = client.get("/markets");
		ASSERT_TRUE(result);
		EXPECT_EQ(result->status_code, 200);
	}
}

TEST(HttpClientLoopback, BaseUrlsWithAQueryOrFragmentAreRejectedBeforeSending) {
	const LoopbackServer server(http_response(200, "{}"));
	for (const std::string_view suffix : {"?x=1", "#frag", "?x=/y#z", "/?x=1", "?", "#"}) {
		kalshi::ClientConfig config = config_for(server);
		config.base_url += suffix;
		const kalshi::HttpClient client(kalshi::test::make_signer(), config);
		const kalshi::Result<kalshi::HttpResponse> result = client.get("/markets");
		ASSERT_FALSE(result) << suffix;
		EXPECT_EQ(result.error().code, kalshi::ErrorCode::InvalidRequest) << suffix;
	}
	EXPECT_TRUE(server.last().method.empty()) << "a request reached the server";
}

TEST(HttpClientLoopback, BaseUrlsWithoutAHostAreRejectedBeforeSending) {
	// Each has an authority, but nothing left of it once the user information
	// and the port are gone. libcurl would refuse them as malformed URLs.
	for (const std::string_view base_url :
		 {"https://:443/trade-api/v2", "https://@/trade-api/v2", "https://user@/trade-api/v2",
		  "https://user:secret@:443/trade-api/v2", "http://:1234/trade-api/v2",
		  "https://[]:443/trade-api/v2", "https://[::1/trade-api/v2", "https://@@/trade-api/v2"}) {
		kalshi::ClientConfig config;
		config.base_url = base_url;
		const kalshi::HttpClient client(config);
		const kalshi::Result<kalshi::HttpResponse> result = client.get("/markets");
		ASSERT_FALSE(result) << base_url;
		EXPECT_EQ(result.error().code, kalshi::ErrorCode::InvalidRequest)
			<< base_url << ": " << result.error().message;
	}
}

// libcurl removes dot segments before sending, and newer versions decode %2e
// first, so the server would get another path than the one signed (#95).
TEST(HttpClientLoopback, DotSegmentsAreRejectedBeforeSending) {
	const LoopbackServer server(http_response(200, "{}"));
	struct Case {
		std::string_view base_suffix;
		std::string_view endpoint;
	};
	for (const Case& test : {
			 Case{"", "/markets/../events"},
			 Case{"", "/a/b/./c"},
			 Case{"", "/markets/.."},
			 Case{"", "/markets/."},
			 Case{"", "markets/../events"},
			 Case{"", "/markets/%2e%2e/events"},
			 Case{"", "/markets/.%2E/events"},
			 Case{"", "/markets/%2e/events"},
			 Case{"", "/markets/../events?limit=1"},
			 Case{"/../v2", "/markets"},
			 Case{"/./x", "/markets"},
			 Case{"/..", "/markets"},
			 Case{"/%2E%2E", "/markets"},
		 }) {
		kalshi::ClientConfig config = config_for(server);
		config.base_url += test.base_suffix;
		const kalshi::HttpClient client(kalshi::test::make_signer(), config);
		const kalshi::Result<kalshi::HttpResponse> result = client.get(std::string{test.endpoint});
		ASSERT_FALSE(result) << config.base_url << " + " << test.endpoint;
		EXPECT_EQ(result.error().code, kalshi::ErrorCode::InvalidRequest)
			<< config.base_url << " + " << test.endpoint;
	}
	EXPECT_TRUE(server.last().method.empty()) << "a request reached the server";
}

// libcurl may rewrite a path as it parses it, and each version differently:
// 8.22 uppercases percent escapes, 8.18 does not. Whatever it sends must be
// what was signed, and no segment may be dropped on the way.
TEST(HttpClientLoopback, PathsAreSignedAsLibcurlSendsThem) {
	const LoopbackServer server(http_response(200, "{}"));
	const kalshi::HttpClient client(kalshi::test::make_signer(), config_for(server));
	const std::string& key = kalshi::test::private_key_pem();
	const auto lower = [](std::string text) {
		std::transform(text.begin(), text.end(), text.begin(), [](unsigned char character) {
			return static_cast<char>(std::tolower(character));
		});
		return text;
	};
	for (const std::string_view endpoint :
		 {"/markets", "/markets/.../x", "/markets/..foo", "/markets/foo..", "/markets/.hidden",
		  "/markets/%2e%2e%2e", "/markets/%2E%2E%2E", "/markets/a%2fb", "/markets/a%2Fb",
		  "/markets/%7euser", "/markets/%41", "/markets/caf%c3%a9", "/markets?cursor=../x",
		  "/markets?cursor=/./x&next=..&y=%2e"}) {
		ASSERT_TRUE(client.get(std::string{endpoint}).has_value()) << endpoint;
		RecordedRequest request = server.last();
		// Percent escapes may change case, but nothing else.
		EXPECT_EQ(lower(request.target), lower("/trade-api/v2" + std::string{endpoint}));
		const std::string sent_path = request.target.substr(0, request.target.find('?'));
		EXPECT_TRUE(kalshi::test::signature_verifies(
			key, request.headers["kalshi-access-timestamp"] + "GET" + sent_path,
			request.headers["kalshi-access-signature"]))
			<< endpoint << " was sent as " << request.target;
	}
}

// libcurl 7.84 and later percent-encode path bytes above 0x7f as they send
// them; earlier versions send them raw. The client reads the path back the
// way its libcurl sends it, so the signature covers the bytes on the wire.
TEST(HttpClientLoopback, RawHighBytesInPathsAreSignedAsSent) {
	const LoopbackServer server(http_response(200, "{}"));
	const kalshi::HttpClient client(kalshi::test::make_signer(), config_for(server));
	const std::string& key = kalshi::test::private_key_pem();
	for (const std::string_view endpoint : {"/markets/caf\xc3\xa9", "/markets/\xe2\x82\xac/x"}) {
		ASSERT_TRUE(client.get(std::string{endpoint}).has_value()) << endpoint;
		const RecordedRequest request = server.last();
		const std::string sent_path = request.target.substr(0, request.target.find('?'));
		EXPECT_TRUE(kalshi::test::signature_verifies(
			key, request.headers.at("kalshi-access-timestamp") + "GET" + sent_path,
			request.headers.at("kalshi-access-signature")))
			<< endpoint << " was sent as " << request.target;
	}
}

// libwebsockets writes the handshake path into the request line as given, so
// a WebSocket URL with dot segments is signed over exactly what is sent. This
// raw server sees the request line before any parser could normalize it.
TEST(WsHandshakeTarget, DotSegmentsAreSentAsGivenAndSigned) {
	const std::string& key = kalshi::test::private_key_pem();
	for (const std::string_view path :
		 {"/trade-api/ws/../v2", "/trade-api/./ws/v2", "/trade-api/ws/%2e%2e/v2"}) {
		const LoopbackServer server(http_response(400, "{}"));
		const std::string base = server.base_url();
		kalshi::WsConfig config;
		config.url = "ws://" +
					 base.substr(std::string_view{"http://"}.size(),
								 base.find("/trade-api") - std::string_view{"http://"}.size()) +
					 std::string{path};
		config.auto_reconnect = false;
		config.connect_timeout = 2s;
		kalshi::WebSocketClient ws(kalshi::test::make_signer(), config);
		EXPECT_FALSE(ws.connect().has_value()) << "the server refuses every handshake";
		RecordedRequest request = server.last();
		ASSERT_EQ(request.target, path);
		if (request.headers["kalshi-access-signature"].empty()) {
			GTEST_SKIP() << "libwebsockets was built without custom header support";
		}
		EXPECT_TRUE(kalshi::test::signature_verifies(
			key, request.headers["kalshi-access-timestamp"] + "GET" + std::string{path},
			request.headers["kalshi-access-signature"]))
			<< path;
	}
}

TEST(HttpClientLoopback, EndpointsCannotSupplyTheSchemeOrHost) {
	// Each of these joins into a valid URL for the server, but the signed path
	// would come from a base that names no host.
	const LoopbackServer server(http_response(200, "{}"));
	const std::string authority = server.base_url().substr(std::string_view{"http://"}.size());
	struct Split {
		std::string base_url;
		std::string endpoint;
	};
	for (const Split& split :
		 {Split{"", "http://" + authority + "/markets"},
		  Split{"http:", "//" + authority + "/markets"}, Split{"http://", authority + "/markets"},
		  Split{"http:///", authority + "/markets"}}) {
		kalshi::ClientConfig config = config_for(server);
		config.base_url = split.base_url;
		const kalshi::HttpClient client(kalshi::test::make_signer(), config);
		const kalshi::Result<kalshi::HttpResponse> result = client.get(split.endpoint);
		ASSERT_FALSE(result) << split.base_url;
		EXPECT_EQ(result.error().code, kalshi::ErrorCode::InvalidRequest) << split.base_url;
	}
	EXPECT_TRUE(server.last().method.empty()) << "a request reached the server";
}

TEST(HttpClientLoopback, NonPositiveTimeoutsAreRejectedInsteadOfDisablingTheTimeout) {
	struct Timeouts {
		std::chrono::milliseconds timeout;
		std::chrono::milliseconds connect_timeout;
	};
	for (const Timeouts& timeouts :
		 {Timeouts{0ms, 1s}, Timeouts{-1ms, 1s}, Timeouts{std::chrono::milliseconds::min(), 1s},
		  Timeouts{2s, 0ms}, Timeouts{2s, -1ms}}) {
		// Never answers, so only a timeout or a rejection ends the request.
		std::optional<LoopbackServer> server{std::in_place, ""};
		kalshi::ClientConfig config = config_for(*server);
		config.timeout = timeouts.timeout;
		config.connect_timeout = timeouts.connect_timeout;
		const kalshi::HttpClient client(config);

		std::future<kalshi::Result<kalshi::HttpResponse>> pending =
			std::async(std::launch::async, [&client] { return client.get("/markets"); });
		EXPECT_EQ(pending.wait_for(3s), std::future_status::ready)
			<< "still in flight with timeout " << timeouts.timeout.count()
			<< " ms and connect_timeout " << timeouts.connect_timeout.count() << " ms";
		const bool sent = !server->last().method.empty();
		server.reset(); // closes the connection, which ends a request that has no timeout
		const kalshi::Result<kalshi::HttpResponse> result = pending.get();

		ASSERT_FALSE(result);
		EXPECT_EQ(result.error().code, kalshi::ErrorCode::InvalidRequest) << result.error().message;
		EXPECT_FALSE(sent) << "the request was sent";
	}
}

TEST(HttpClientLoopback, EmptyWriteBodiesSendZeroContentLength) {
	const LoopbackServer server(http_response(200, "{}"));
	const kalshi::HttpClient client(config_for(server));
	for (const kalshi::HttpMethod method :
		 {kalshi::HttpMethod::POST, kalshi::HttpMethod::PUT, kalshi::HttpMethod::DEL}) {
		const kalshi::Result<kalshi::HttpResponse> result =
			client.request(method, "/portfolio/orders", std::string_view{});
		ASSERT_TRUE(result) << result.error().message;
		EXPECT_EQ(result->status_code, 200);
		const RecordedRequest request = server.last();
		EXPECT_EQ(request.method, kalshi::to_string(method));
		ASSERT_TRUE(request.headers.contains("content-length")) << request.method;
		EXPECT_EQ(request.headers.at("content-length"), "0") << request.method;
		EXPECT_TRUE(request.body.empty());
	}
}

TEST(HttpClientLoopback, ConcurrentSignedRequestsSerializeCleanly) {
	const LoopbackServer server(http_response(200, "{}"));
	const kalshi::HttpClient client(kalshi::test::make_signer(), config_for(server));
	std::vector<std::future<kalshi::Result<kalshi::HttpResponse>>> futures;
	futures.reserve(4);
	for (int i = 0; i < 4; ++i) {
		futures.push_back(std::async(std::launch::async, [&client, i] {
			return client.get("/markets/" + std::to_string(i));
		}));
	}
	for (std::future<kalshi::Result<kalshi::HttpResponse>>& future : futures) {
		const kalshi::Result<kalshi::HttpResponse> result = future.get();
		ASSERT_TRUE(result) << result.error().message;
		EXPECT_EQ(result->status_code, 200);
	}
}

TEST(HttpClientLoopback, RejectsNulBytesInUrlAndDoesNotFollowRedirectsOrKeepInterimHeaders) {
	const LoopbackServer server(http_response(200, "{}"));
	const kalshi::HttpClient client(config_for(server));
	const kalshi::Result<kalshi::HttpResponse> nul_endpoint =
		client.get(std::string_view{"/markets\0/extra", 15});
	ASSERT_FALSE(nul_endpoint);
	EXPECT_EQ(nul_endpoint.error().code, kalshi::ErrorCode::InvalidRequest);

	const LoopbackServer redirect_server(
		"HTTP/1.1 302 Found\r\nLocation: http://127.0.0.1:1/steal\r\nContent-Length: 0\r\n"
		"Connection: close\r\n\r\n");
	const kalshi::HttpClient redirect_client(kalshi::test::make_signer(),
											 config_for(redirect_server));
	const kalshi::Result<kalshi::HttpResponse> redirected = redirect_client.get("/markets");
	ASSERT_TRUE(redirected) << redirected.error().message;
	EXPECT_EQ(redirected->status_code, 302);

	const LoopbackServer interim_server(
		"HTTP/1.1 100 Continue\r\nX-Interim: stale\r\n\r\n"
		"HTTP/1.1 200 OK\r\nX-Final: kept\r\nContent-Length: 2\r\nConnection: close\r\n\r\n{}");
	const kalshi::HttpClient interim_client(config_for(interim_server));
	const kalshi::Result<kalshi::HttpResponse> final_resp = interim_client.get("/markets");
	ASSERT_TRUE(final_resp) << final_resp.error().message;
	EXPECT_EQ(final_resp->status_code, 200);
	bool saw_interim = false;
	bool saw_final = false;
	for (const std::pair<std::string, std::string>& header : final_resp->headers) {
		if (header.first == "X-Interim" || header.first == "x-interim") {
			saw_interim = true;
		}
		if ((header.first == "X-Final" || header.first == "x-final") && header.second == "kept") {
			saw_final = true;
		}
	}
	EXPECT_FALSE(saw_interim);
	EXPECT_TRUE(saw_final);
}
