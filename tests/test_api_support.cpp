// The plumbing every generated operation shares: encoding, error mapping, JSON
// adapters, and request validation.

#include "kalshi/api.hpp"

#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <gtest/gtest.h>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "support.hpp"
#include "support/recording_transport.hpp"
#include "validate.hpp"

namespace raw_json_test_types {

struct RawJsonContainers {
	std::string label;
	std::optional<std::vector<kalshi::RawJson>> events;
	std::map<std::string, kalshi::RawJson> by_key;
	std::map<std::string, kalshi::Market> markets_by_key;
};

} // namespace raw_json_test_types

namespace {

kalshi::HttpResponse response(int status, std::string body) {
	return kalshi::HttpResponse{status, std::move(body), {}};
}

template <class T>
concept QueryAccepts = requires(kalshi::detail::Query& query, T value) { query.add("k", value); };

} // namespace

TEST(ApiSupport, QueryEncodesValuesAndSkipsUnsetOnes) {
	kalshi::detail::Query query("/markets");
	query.add("limit", std::optional<std::int64_t>{100});
	query.add("cursor", std::optional<std::string>{"a b+c/=&"});
	query.add("event_ticker", std::optional<std::string>{});
	query.add("status", std::optional<kalshi::GetMarketsStatus>{kalshi::GetMarketsStatus::Open});
	query.add("with_nested_markets", std::optional<bool>{true});
	query.add("tickers", std::vector<std::string>{"A", "B C"});
	query.add("unknown_enum", kalshi::GetMarketsStatus::Unknown);

	EXPECT_EQ(std::move(query).str(), "/markets?limit=100&cursor=a%20b%2Bc%2F%3D%26&status=open"
									  "&with_nested_markets=true&tickers=A&tickers=B%20C");
}

// A `+` in a query string decodes as a space, so an exponent's sign is escaped.
TEST(ApiSupport, QueryEscapesTheSignOfAnExponent) {
	kalshi::detail::Query query("/x");
	query.add("big", 1e20);
	query.add("small", 2.5e-7);
	query.add("plain", 40.7128);
	EXPECT_EQ(std::move(query).str(), "/x?big=1e%2B20&small=2.5e-07&plain=40.7128");
}

// A pointer converts to bool by a standard conversion, which beats the
// user-defined conversion to std::string_view, so a string literal once sent
// `key=true` (#130).
TEST(ApiSupport, QuerySendsStringLiteralsAndCharPointersAsText) {
	const char* pointer = "a b&c=d";
	kalshi::detail::Query query("/markets");
	query.add("literal", "a b&c=d");
	query.add("pointer", pointer);
	query.add("flag", true);
	query.add("off", false);

	EXPECT_EQ(std::move(query).str(),
			  "/markets?literal=a%20b%26c%3Dd&pointer=a%20b%26c%3Dd&flag=true&off=false");
	// Only a real bool reaches the bool overload; other pointers do not compile.
	static_assert(QueryAccepts<bool>);
	static_assert(!QueryAccepts<const int*>);
	static_assert(!QueryAccepts<std::nullptr_t>);
}

TEST(ApiSupport, PathParametersArePercentEncodedAndMustBeNonEmpty) {
	const kalshi::Result<std::string> path = kalshi::detail::expand_path(
		"/series/{series_ticker}/markets/{ticker}", {"KX HIGH", "A/B?c"});
	ASSERT_TRUE(path.has_value());
	EXPECT_EQ(*path, "/series/KX%20HIGH/markets/A%2FB%3Fc");

	const kalshi::Result<std::string> empty =
		kalshi::detail::expand_path("/markets/{ticker}", {""});
	ASSERT_FALSE(empty.has_value());
	EXPECT_EQ(empty.error().code, kalshi::ErrorCode::InvalidRequest);
	EXPECT_NE(empty.error().message.find("ticker"), std::string::npos);
}

TEST(ApiSupport, DotSegmentPathParametersAreRejected) {
	// libcurl removes "." and ".." segments before sending, so these values
	// would reach a different route than the one that was asked for and signed.
	for (const std::string_view value : {".", ".."}) {
		const kalshi::Result<std::string> path =
			kalshi::detail::expand_path("/markets/{ticker}", {value});
		ASSERT_FALSE(path.has_value()) << value;
		EXPECT_EQ(path.error().code, kalshi::ErrorCode::InvalidRequest) << value;
		EXPECT_NE(path.error().message.find("ticker"), std::string::npos) << value;
	}
	EXPECT_FALSE(kalshi::detail::expand_path("/series/{series}/markets/{ticker}", {"KXA", ".."}));
	EXPECT_FALSE(kalshi::detail::expand_path("/series/{series}/markets/{ticker}", {".", "KXA"}));

	// Only a whole segment of dots is a dot segment, and an encoded dot in a
	// value is escaped again, so the server decodes it back to the same text.
	EXPECT_EQ(kalshi::detail::expand_path("/markets/{ticker}", {"..."}).value_or(""),
			  "/markets/...");
	EXPECT_EQ(kalshi::detail::expand_path("/markets/{ticker}", {".KXA"}).value_or(""),
			  "/markets/.KXA");
	EXPECT_EQ(kalshi::detail::expand_path("/markets/{ticker}", {"KXA.."}).value_or(""),
			  "/markets/KXA..");
	EXPECT_EQ(kalshi::detail::expand_path("/markets/{ticker}", {"%2E"}).value_or(""),
			  "/markets/%252E");
	EXPECT_EQ(kalshi::detail::expand_path("/markets/{ticker}", {"%2e%2E"}).value_or(""),
			  "/markets/%252e%252E");
	EXPECT_EQ(kalshi::detail::expand_path("/markets/{ticker}", {"../x"}).value_or(""),
			  "/markets/..%2Fx");
}

TEST(ApiSupport, EmptyOrDotSegmentPathParametersNeverReachTheTransport) {
	const std::shared_ptr<kalshi::test::RecordingTransport> transport =
		std::make_shared<kalshi::test::RecordingTransport>();
	// What GET /markets answers; it parsed as a Market with an empty ticker.
	transport->response_body = R"({"markets":[],"cursor":""})";
	kalshi::KalshiClient client{transport};

	for (const char* ticker : {"", "."}) {
		const kalshi::Result<kalshi::Market> market = client.get_market(ticker);
		ASSERT_FALSE(market.has_value()) << ticker;
		EXPECT_EQ(market.error().code, kalshi::ErrorCode::InvalidRequest);
	}
	const kalshi::Result<kalshi::Order> order = client.get_order("..");
	ASSERT_FALSE(order.has_value());
	EXPECT_EQ(order.error().code, kalshi::ErrorCode::InvalidRequest);
	EXPECT_EQ(transport->calls, 0);
}

TEST(ApiSupport, HttpStatusesMapToErrorCodes) {
	const struct {
		int status;
		kalshi::ErrorCode code;
	} cases[] = {{400, kalshi::ErrorCode::InvalidRequest},
				 {401, kalshi::ErrorCode::AuthenticationError},
				 {403, kalshi::ErrorCode::AuthenticationError},
				 {404, kalshi::ErrorCode::NotFound},
				 {405, kalshi::ErrorCode::InvalidRequest},
				 {408, kalshi::ErrorCode::NetworkError},
				 {409, kalshi::ErrorCode::InvalidRequest},
				 {413, kalshi::ErrorCode::InvalidRequest},
				 {422, kalshi::ErrorCode::InvalidRequest},
				 {429, kalshi::ErrorCode::RateLimited},
				 {500, kalshi::ErrorCode::ServerError},
				 {503, kalshi::ErrorCode::ServerError},
				 {302, kalshi::ErrorCode::Unknown}};
	for (const auto& test : cases) { // auto-ok: anonymous struct
		const kalshi::Error error = kalshi::detail::http_error(response(test.status, ""), "op");
		EXPECT_EQ(error.code, test.code) << test.status;
		EXPECT_EQ(error.http_status, test.status);
	}
}

TEST(ApiSupport, ErrorBodiesKeepKalshisCodeAndMessage) {
	const kalshi::Error nested = kalshi::detail::http_error(
		response(
			404,
			R"({"error":{"code":"market_not_found","message":"Market not found","details":"KXNOPE"}})"),
		"get_market");
	EXPECT_EQ(nested.api_code, "market_not_found");
	EXPECT_EQ(nested.message,
			  "get_market failed with HTTP 404 [market_not_found]: Market not found (KXNOPE)");

	const kalshi::Error plain = kalshi::detail::http_error(
		response(429, R"({"error":"too many requests"})"), "get_markets");
	EXPECT_EQ(plain.code, kalshi::ErrorCode::RateLimited);
	EXPECT_EQ(plain.message, "get_markets failed with HTTP 429: too many requests");

	const kalshi::Error bare = kalshi::detail::http_error(
		response(400, R"({"code":"invalid_parameters","message":"price is invalid"})"),
		"create_order");
	EXPECT_EQ(bare.api_code, "invalid_parameters");

	const kalshi::Error text =
		kalshi::detail::http_error(response(502, "Bad Gateway"), "get_event");
	EXPECT_EQ(text.message, "get_event failed with HTTP 502: Bad Gateway");
}

TEST(ApiSupport, ErrorsCarryTheServersRetryDelay) {
	const auto with_header = [](int status, std::string name, std::string value) {
		kalshi::HttpResponse answer = response(status, "{}");
		answer.headers.emplace_back(std::move(name), std::move(value));
		return kalshi::detail::http_error(answer, "op").retry_after;
	};
	EXPECT_EQ(with_header(429, "retry-after", "7"), std::chrono::seconds{7});
	EXPECT_EQ(with_header(429, "Retry-After", "0"), std::chrono::seconds{0});
	EXPECT_EQ(with_header(429, "Retry-After", "2147483647"), std::chrono::seconds{2147483647});
	EXPECT_EQ(with_header(429, "Retry-After", "2147483648"), std::nullopt);
	EXPECT_EQ(with_header(429, "Retry-After", "-1"), std::nullopt);
	EXPECT_EQ(with_header(429, "Retry-After", "Wed, 21 Oct 2026 07:28:00 GMT"), std::nullopt);
	EXPECT_EQ(with_header(429, "Retry-After", "5s"), std::nullopt);
	EXPECT_EQ(kalshi::detail::http_error(response(429, "{}"), "op").retry_after, std::nullopt);

	// A 409 that pauses quoting says how long in X-Retry-After.
	kalshi::HttpResponse paused =
		response(409, R"({"error":{"code":"quote_timed_out","message":"Quoting is paused"}})");
	paused.headers.emplace_back("X-Retry-After", "30");
	const kalshi::Error quote = kalshi::detail::http_error(paused, "create_quote");
	EXPECT_EQ(quote.api_code, "quote_timed_out");
	EXPECT_EQ(quote.retry_after, std::chrono::seconds{30});

	// Retry-After wins when both are sent, even when it can't be read.
	kalshi::HttpResponse both = paused;
	both.headers.emplace_back("Retry-After", "4");
	EXPECT_EQ(kalshi::detail::http_error(both, "create_quote").retry_after,
			  std::chrono::seconds{4});
	paused.headers.emplace_back("Retry-After", "Wed, 21 Oct 2026 07:28:00 GMT");
	EXPECT_EQ(kalshi::detail::http_error(paused, "create_quote").retry_after, std::nullopt);
}

TEST(ApiSupport, UnexpectedBodiesAreParseErrors) {
	const kalshi::Result<kalshi::GetBalanceResponse> decoded =
		kalshi::detail::decode<kalshi::GetBalanceResponse>(
			response(200, R"({"balance":"secret-looking text"})"));
	ASSERT_FALSE(decoded.has_value());
	EXPECT_EQ(decoded.error().code, kalshi::ErrorCode::ParseError);
	// Bodies can hold secrets, such as a newly generated private key.
	EXPECT_EQ(decoded.error().message.find("secret"), std::string::npos) << decoded.error().message;
}

TEST(ApiSupport, MalformedJsonIsNotRepairedByNullFallback) {
	for (const std::string& body : {std::string{"{\"balance\":0} garbage"},
									std::string{"{\"balance\":null,,\"portfolio_value\":0}"},
									std::string{"{\"balance\":0}\0{}", 16}}) {
		const kalshi::Result<kalshi::GetBalanceResponse> decoded =
			kalshi::detail::decode<kalshi::GetBalanceResponse>(response(200, body));
		ASSERT_FALSE(decoded.has_value()) << body;
		EXPECT_EQ(decoded.error().code, kalshi::ErrorCode::ParseError);
	}
}

TEST(ApiSupport, UnknownEnumValuesAndFieldsDoNotFailParsing) {
	const kalshi::Result<kalshi::CancelOrderV2Response> decoded =
		kalshi::detail::decode<kalshi::CancelOrderV2Response>(response(
			200, R"({"order_id":"o1","reduced_by":"1.00","ts_ms":5,"new_field":{"x":[1]}})"));
	ASSERT_TRUE(decoded.has_value());
	EXPECT_EQ(decoded->order_id, "o1");

	kalshi::Market market;
	constexpr glz::opts options{.error_on_unknown_keys = false};
	ASSERT_FALSE(glz::read<options>(market, std::string(R"({"status":"brand_new_status"})")));
	EXPECT_EQ(market.status, kalshi::MarketStatus::Unknown);
}

TEST(ApiSupport, NullMembersAreDroppedWhereverTheyAppear) {
	using kalshi::detail::strip_null_members;
	EXPECT_EQ(strip_null_members(R"({"a":null,"b":1,"c":null})"), R"({"b":1})");
	EXPECT_EQ(strip_null_members(R"({ "a" : null , "b" : [null, 1, {"x": null}] , "c": "null" })"),
			  R"({"b":[null,1,{}],"c":"null"})");
	EXPECT_EQ(strip_null_members(R"({"s":"a \" : null, b","n":null})"),
			  R"({"s":"a \" : null, b"})");
	EXPECT_EQ(strip_null_members(R"({"map":{"AI":null,"X":["a"]},"t":true,"f":false,"z":0})"),
			  R"({"map":{"X":["a"]},"t":true,"f":false,"z":0})");
	EXPECT_EQ(strip_null_members("[null,{\"a\":null}]"), "[null,{}]");
}

TEST(ApiSupport, CombosKeepHowManyLegsMayMiss) {
	const kalshi::Result<kalshi::RFQ> rfq = kalshi::detail::decode<kalshi::RFQ>(
		response(200, R"({"id":"r1","mve_collection_ticker":"KXMVE","allowed_leg_misses":1})"));
	ASSERT_TRUE(rfq.has_value()) << rfq.error().message;
	EXPECT_EQ(rfq->allowed_leg_misses, 1);

	const kalshi::Result<kalshi::Market> market = kalshi::detail::decode<kalshi::Market>(
		response(200, R"({"ticker":"KXMVE-A","mve_collection_ticker":"KXMVE"})"));
	ASSERT_TRUE(market.has_value()) << market.error().message;
	EXPECT_EQ(market->allowed_leg_misses, std::nullopt);

	kalshi::CreateQuoteRequest quote;
	quote.rfq_id = "r1";
	quote.yes_bid = "0.40";
	quote.no_bid = "0.50";
	quote.rest_remainder = false;
	quote.allowed_leg_misses = 1;
	EXPECT_NE(kalshi::detail::encode(quote).find(R"("allowed_leg_misses":1)"), std::string::npos);
	ASSERT_TRUE(kalshi::detail::validate(quote).has_value());
	quote.allowed_leg_misses = -1;
	const kalshi::Result<void> negative = kalshi::detail::validate(quote);
	ASSERT_FALSE(negative.has_value());
	EXPECT_EQ(negative.error().code, kalshi::ErrorCode::InvalidRequest);
}

TEST(ApiSupport, NullsForNonNullableFieldsReadAsEmpty) {
	// Kalshi sends null for fields its spec marks as required arrays.
	const kalshi::Result<kalshi::GetEventMetadataResponse> metadata =
		kalshi::detail::decode<kalshi::GetEventMetadataResponse>(response(
			200, R"({"image_url":"x.webp","market_details":null,"settlement_sources":[]})"));
	ASSERT_TRUE(metadata.has_value()) << metadata.error().message;
	EXPECT_TRUE(metadata->market_details.empty());
	EXPECT_EQ(metadata->image_url, "x.webp");
}

TEST(ApiSupport, WellFormedBodiesKeepNullsInsideRawJson) {
	const kalshi::Result<kalshi::Market> market = kalshi::detail::decode<kalshi::Market>(
		response(200, R"({"ticker":"A","custom_strike":{"a":null}})"));
	ASSERT_TRUE(market.has_value()) << market.error().message;
	ASSERT_TRUE(market->custom_strike.has_value());
	EXPECT_EQ(market->custom_strike->text, R"({"a":null})");
}

TEST(ApiSupport, RawJsonRoundTripsVerbatim) {
	kalshi::Market market;
	constexpr glz::opts options{.error_on_unknown_keys = false};
	const std::string json = R"({"custom_strike":{"city":"NYC","levels":[1,2.5,null]}})";
	ASSERT_FALSE(glz::read<options>(market, json));
	ASSERT_TRUE(market.custom_strike.has_value());
	EXPECT_EQ(market.custom_strike->text, R"({"city":"NYC","levels":[1,2.5,null]})");

	std::string encoded_field;
	ASSERT_FALSE(glz::write_json(*market.custom_strike, encoded_field));
	EXPECT_EQ(encoded_field, R"({"city":"NYC","levels":[1,2.5,null]})");

	std::string encoded_market;
	ASSERT_FALSE(glz::write_json(market, encoded_market));
	kalshi::Market reparsed;
	ASSERT_FALSE(glz::read<options>(reparsed, encoded_market));
	ASSERT_TRUE(reparsed.custom_strike.has_value());
	EXPECT_EQ(reparsed.custom_strike->text, R"({"city":"NYC","levels":[1,2.5,null]})");
}

TEST(ApiSupport, DecodeRetryPreservesNullsInsideRawJsonFields) {
	// Issue #204: a null on a non-nullable sibling triggers strip_null_members(),
	// which must strip the sibling null while keeping RawJson subtrees verbatim.
	const kalshi::Result<kalshi::Market> market = kalshi::detail::decode<kalshi::Market>(response(
		200,
		R"({"ticker":null,"custom_strike":{"a":null,"b":1,"c":{"d":null},"arr":[null,{"e":null}]}})"));
	ASSERT_TRUE(market.has_value()) << market.error().message;
	EXPECT_TRUE(market->ticker.empty());
	ASSERT_TRUE(market->custom_strike.has_value());
	EXPECT_EQ(market->custom_strike->text,
			  R"({"a":null,"b":1,"c":{"d":null},"arr":[null,{"e":null}]})");

	// A null at the optional RawJson field itself still reads as absent.
	const kalshi::Result<kalshi::Market> null_strike = kalshi::detail::decode<kalshi::Market>(
		response(200, R"({"ticker":null,"custom_strike":null})"));
	ASSERT_TRUE(null_strike.has_value()) << null_strike.error().message;
	EXPECT_FALSE(null_strike->custom_strike.has_value());

	// Non-optional RawJson keeps inner nulls verbatim, and reads as empty when itself null.
	const kalshi::Result<kalshi::Milestone> milestone = kalshi::detail::decode<kalshi::Milestone>(
		response(200, R"({"id":null,"details":{"k":null,"nested":{"m":null}}})"));
	ASSERT_TRUE(milestone.has_value()) << milestone.error().message;
	EXPECT_TRUE(milestone->id.empty());
	EXPECT_EQ(milestone->details.text, R"({"k":null,"nested":{"m":null}})");

	const kalshi::Result<kalshi::Milestone> null_milestone =
		kalshi::detail::decode<kalshi::Milestone>(response(200, R"({"id":null,"details":null})"));
	ASSERT_TRUE(null_milestone.has_value()) << null_milestone.error().message;
	EXPECT_TRUE(null_milestone->details.text.empty());
}

TEST(ApiSupport, DecodeRetryDistinguishesStructVectorsFromRawJsonVectorsAndMaps) {
	// GetEventsResponse::events is std::vector<EventData>, NOT RawJson: nulls on
	// EventData / Market fields inside events must still be stripped, while
	// product_metadata, custom_strike, and milestone details keep inner nulls.
	const kalshi::Result<kalshi::GetEventsResponse> events = kalshi::detail::decode<
		kalshi::GetEventsResponse>(response(
		200,
		R"({"cursor":null,"events":[{"event_ticker":"E1","title":null,"product_metadata":{"p":null},"markets":[{"ticker":null,"custom_strike":{"s":null}}]}],"milestones":[{"id":null,"details":{"d":null}}]})"));
	ASSERT_TRUE(events.has_value()) << events.error().message;
	EXPECT_TRUE(events->cursor.empty());
	ASSERT_EQ(events->events.size(), 1U);
	EXPECT_EQ(events->events[0].event_ticker, "E1");
	EXPECT_TRUE(events->events[0].title.empty());
	ASSERT_TRUE(events->events[0].product_metadata.has_value());
	EXPECT_EQ(events->events[0].product_metadata->text, R"({"p":null})");
	ASSERT_TRUE(events->events[0].markets.has_value());
	ASSERT_EQ(events->events[0].markets->size(), 1U);
	EXPECT_TRUE((*events->events[0].markets)[0].ticker.empty());
	ASSERT_TRUE((*events->events[0].markets)[0].custom_strike.has_value());
	EXPECT_EQ((*events->events[0].markets)[0].custom_strike->text, R"({"s":null})");
	ASSERT_TRUE(events->milestones.has_value());
	ASSERT_EQ(events->milestones->size(), 1U);
	EXPECT_EQ((*events->milestones)[0].details.text, R"({"d":null})");

	// PlayByPlayPeriodsItem::events is std::optional<std::vector<RawJson>>.
	const std::span<const std::string_view> game_paths =
		kalshi::detail::raw_json_paths<kalshi::GetGameStatsResponse>();
	ASSERT_EQ(game_paths.size(), 1U);
	EXPECT_EQ(game_paths[0], "pbp.periods.events");

	// Containers with std::vector<RawJson>, std::map<std::string, RawJson>, and
	// std::map<std::string, Market> preserve RawJson leaves while stripping non-RawJson nulls.
	const kalshi::Result<raw_json_test_types::RawJsonContainers> containers = kalshi::detail::decode<
		raw_json_test_types::RawJsonContainers>(response(
		200,
		R"({"label":null,"events":[{"x":null,"deep":{"y":null}},{"z":1}],"by_key":{"k1":{"a":null},"k2":[null,{"b":null}]},"markets_by_key":{"M1":{"ticker":null,"custom_strike":{"c":null}}}} )"));
	ASSERT_TRUE(containers.has_value()) << containers.error().message;
	EXPECT_TRUE(containers->label.empty());
	ASSERT_TRUE(containers->events.has_value());
	ASSERT_EQ(containers->events->size(), 2U);
	EXPECT_EQ((*containers->events)[0].text, R"({"x":null,"deep":{"y":null}})");
	EXPECT_EQ((*containers->events)[1].text, R"({"z":1})");
	ASSERT_EQ(containers->by_key.size(), 2U);
	EXPECT_EQ(containers->by_key.at("k1").text, R"({"a":null})");
	EXPECT_EQ(containers->by_key.at("k2").text, R"([null,{"b":null}])");
	ASSERT_EQ(containers->markets_by_key.size(), 1U);
	EXPECT_TRUE(containers->markets_by_key.at("M1").ticker.empty());
	ASSERT_TRUE(containers->markets_by_key.at("M1").custom_strike.has_value());
	EXPECT_EQ(containers->markets_by_key.at("M1").custom_strike->text, R"({"c":null})");
}

TEST(ApiSupport, MalformedJsonInsideRawJsonIsStillRejectedOnRetry) {
	for (const std::string_view bad :
		 {std::string_view{R"({"a":})"}, std::string_view{R"([1,])"}, std::string_view{R"(01)"},
		  std::string_view{R"(1.)"}, std::string_view{R"(NaN)"}, std::string_view{R"("\x")"},
		  std::string_view{R"(tru)"}}) {
		for (const std::string_view ticker :
			 {std::string_view{R"("A")"}, std::string_view{R"(null)"}}) {
			const std::string body = R"({"ticker":)" + std::string{ticker} +
									 R"(,"custom_strike":)" + std::string{bad} + "}";
			const kalshi::Result<kalshi::Market> decoded =
				kalshi::detail::decode<kalshi::Market>(response(200, body));
			ASSERT_FALSE(decoded.has_value()) << body;
			EXPECT_EQ(decoded.error().code, kalshi::ErrorCode::ParseError) << body;
		}
	}
}

TEST(ApiSupport, StripNullMembersPreservePathsHandlesNestingAndLiteralDots) {
	constexpr std::array<std::string_view, 1> kPaths{"a.b"};
	// A root key literally containing a dot must not match the two-segment path "a.b".
	EXPECT_EQ(kalshi::detail::strip_null_members(
				  R"({"a.b":{"x":null},"a":{"b":{"y":null},"c":null}})", kPaths),
			  R"({"a.b":{},"a":{"b":{"y":null}}})");

	// Escaped keys decode to their logical name for path matching.
	constexpr std::array<std::string_view, 1> kStrike{"custom_strike"};
	EXPECT_EQ(kalshi::detail::strip_null_members(
				  R"({"ticker":null,"\u0063ustom_strike":{"a": null, "b": 2}})", kStrike),
			  R"({"\u0063ustom_strike":{"a": null, "b": 2}})");

	// Deep nesting inside a preserved subtree stays iterative and does not overflow the stack.
	constexpr std::size_t kDepth = 5000;
	std::string deep;
	deep.reserve(kDepth * 6 + 64);
	deep.append(R"({"drop":null,"a":{"b":)");
	for (std::size_t k = 0; k < kDepth; ++k) {
		deep.append(R"({"x":)");
	}
	deep.append("null");
	for (std::size_t k = 0; k < kDepth; ++k) {
		deep.push_back('}');
	}
	deep.append("}}");
	const std::string stripped = kalshi::detail::strip_null_members(deep, kPaths);
	EXPECT_EQ(stripped.find("drop"), std::string::npos);
	EXPECT_NE(stripped.find("null"), std::string::npos);
}

TEST(ApiSupport, EncodedBodiesOmitUnsetOptionalsAndKeepSpecOrder) {
	kalshi::CreateOrderV2Request order;
	order.ticker = "KXTEST";
	order.side = kalshi::BookSide::Ask;
	order.count = "1.00";
	order.price = "0.4200";
	order.time_in_force = kalshi::TimeInForce::FillOrKill;
	order.self_trade_prevention_type = kalshi::SelfTradePreventionType::Maker;
	order.post_only = false;

	EXPECT_EQ(
		kalshi::detail::encode(order),
		R"({"ticker":"KXTEST","side":"ask","count":"1.00","price":"0.4200",)"
		R"("time_in_force":"fill_or_kill","post_only":false,"self_trade_prevention_type":"maker"})");
}

TEST(ApiSupport, ValidationRejectsMissingEnumsAndMalformedDecimals) {
	kalshi::CreateOrderV2Request order;
	order.ticker = "KXTEST";
	order.side = kalshi::BookSide::Bid;
	order.count = "1.00";
	order.price = "0.42";
	order.time_in_force = kalshi::TimeInForce::GoodTillCanceled;
	order.self_trade_prevention_type = kalshi::SelfTradePreventionType::TakerAtCross;
	EXPECT_TRUE(kalshi::detail::validate(order).has_value());

	kalshi::CreateOrderV2Request bad_price = order;
	bad_price.price = "42c";
	EXPECT_FALSE(kalshi::detail::validate(bad_price).has_value());

	kalshi::CreateOrderV2Request no_side = order;
	no_side.side = kalshi::BookSide::Unknown;
	const kalshi::Result<void> missing = kalshi::detail::validate(no_side);
	ASSERT_FALSE(missing.has_value());
	EXPECT_EQ(missing.error().message, "CreateOrderV2Request.side is required");

	kalshi::BatchCreateOrdersV2Request batch;
	batch.orders = {order, bad_price};
	EXPECT_FALSE(kalshi::detail::validate(batch).has_value());
}

// minLength and maxLength count characters, not UTF-8 bytes.
TEST(ApiSupport, ValidationCountsCharactersNotBytes) {
	std::string thirty;
	for (int i = 0; i < 30; ++i) {
		thirty += "\xE6\x9D\xB1"; // U+6771, three bytes
	}
	EXPECT_TRUE(kalshi::detail::validate(kalshi::SearchConcertsParams{.q = thirty}));
	EXPECT_FALSE(kalshi::detail::validate(kalshi::SearchConcertsParams{.q = "\xC3\xA9"})); // U+00E9
	EXPECT_TRUE(kalshi::detail::validate(kalshi::SearchConcertsParams{.q = "\xC3\xA9t"}));

	// Like Go's utf8.RuneCountInString, each byte of invalid UTF-8 counts as one.
	const std::string stray = "ab" + std::string(78, '\x80');
	EXPECT_TRUE(kalshi::detail::validate(kalshi::SearchConcertsParams{.q = stray}));
	EXPECT_FALSE(kalshi::detail::validate(kalshi::SearchConcertsParams{.q = stray + "\x80"}));
	EXPECT_EQ(kalshi::detail::utf8_length("\xC0\x80"), 2U);			 // overlong
	EXPECT_EQ(kalshi::detail::utf8_length("\xED\xA0\x80"), 3U);		 // surrogate
	EXPECT_EQ(kalshi::detail::utf8_length("\xE6\x9D"), 2U);			 // truncated
	EXPECT_EQ(kalshi::detail::utf8_length("\xF0\x9F\x98\x80x"), 2U); // U+1F600, then x
}

// FixedPointCount: "Requests accept 0-2 decimal places ... the minimum granularity
// is 0.01 contracts."
TEST(ApiSupport, ValidationRejectsCountsWithMoreThanTwoDecimalPlaces) {
	kalshi::CreateOrderV2Request order;
	order.ticker = "KXTEST";
	order.side = kalshi::BookSide::Bid;
	order.price = "0.42";
	order.time_in_force = kalshi::TimeInForce::GoodTillCanceled;
	order.self_trade_prevention_type = kalshi::SelfTradePreventionType::TakerAtCross;
	for (const std::string_view count : {"10", "10.0", "10.00", "2.55", "-1.50"}) {
		order.count = std::string{count};
		EXPECT_TRUE(kalshi::detail::validate(order).has_value()) << count;
	}
	for (const std::string_view count : {"2.555", "0.001", "10.000"}) {
		order.count = std::string{count};
		const kalshi::Result<void> result = kalshi::detail::validate(order);
		ASSERT_FALSE(result.has_value()) << count;
		EXPECT_EQ(result.error().message,
				  "CreateOrderV2Request.count has more than 2 decimal places");
	}

	EXPECT_FALSE(kalshi::detail::validate(kalshi::DecreaseOrderV2Request{.reduce_by = "1.005"}));
	EXPECT_FALSE(kalshi::detail::validate(kalshi::DecreaseOrderV2Request{.reduce_to = "5.555"}));
	EXPECT_FALSE(
		kalshi::detail::validate(kalshi::CreateOrderGroupRequest{.contracts_limit_fp = "5.555"}));
	EXPECT_TRUE(
		kalshi::detail::validate(kalshi::CreateOrderGroupRequest{.contracts_limit_fp = "5.00"}));

	// Dollar fields keep their looser rule: the spec says only that "most" accept 2-4
	// places, so no field's limit is certain.
	order.count = "1";
	for (const std::string_view price : {"0.5", "0.56", "0.5600", "0.560000"}) {
		order.price = std::string{price};
		EXPECT_TRUE(kalshi::detail::validate(order).has_value()) << price;
	}
}

TEST(ApiSupport, NullTransportUsesTheDefaultHttpClient) {
	const kalshi::KalshiClient client{std::shared_ptr<const kalshi::HttpTransport>{}};
	EXPECT_NE(dynamic_cast<const kalshi::HttpClient*>(&client.transport()), nullptr);
}

TEST(ApiSupport, ExitSlippageValidatesUnitDependentBounds) {
	for (const kalshi::Unit unit : {kalshi::Unit::Bps, kalshi::Unit::Cents}) {
		EXPECT_TRUE(kalshi::detail::validate(kalshi::EventContractExitSlippage{unit, 0}));
		EXPECT_TRUE(kalshi::detail::validate(kalshi::EventContractExitSlippage{unit, 99}));
		EXPECT_FALSE(kalshi::detail::validate(kalshi::EventContractExitSlippage{unit, -1}));
		EXPECT_FALSE(kalshi::detail::validate(kalshi::EventContractExitSlippage{unit, 10000}));
	}
	EXPECT_TRUE(
		kalshi::detail::validate(kalshi::EventContractExitSlippage{kalshi::Unit::Bps, 9999}));
	EXPECT_FALSE(
		kalshi::detail::validate(kalshi::EventContractExitSlippage{kalshi::Unit::Cents, 100}));
	EXPECT_FALSE(
		kalshi::detail::validate(kalshi::EventContractExitSlippage{kalshi::Unit::Unknown, 1}));
}

TEST(ApiSupport, ExitTriggerRequiresAtLeastOneLeg) {
	kalshi::SetEventContractExitTriggerRequest request;
	EXPECT_FALSE(kalshi::detail::validate(request));
	request.slippage = kalshi::EventContractExitSlippage{kalshi::Unit::Bps, 1};
	EXPECT_FALSE(kalshi::detail::validate(request));
	request.stop_loss_price = "0.20";
	EXPECT_TRUE(kalshi::detail::validate(request));
	request.stop_loss_price.reset();
	request.take_profit_price = "0.80";
	EXPECT_TRUE(kalshi::detail::validate(request));
}

TEST(ApiSupport, ValidExitTriggerUpdateUsesPutAndEncodesTicker) {
	const std::shared_ptr<kalshi::test::RecordingTransport> transport =
		std::make_shared<kalshi::test::RecordingTransport>();
	kalshi::KalshiClient client(transport);
	const kalshi::Result<kalshi::EventContractExitTrigger> result =
		client.set_event_contract_exit_trigger("A/B", {.stop_loss_price = "0.20"},
											   {.subaccount = 1});
	ASSERT_TRUE(result);
	EXPECT_EQ(transport->calls, 1);
	EXPECT_EQ(transport->method, kalshi::HttpMethod::PUT);
	EXPECT_EQ(transport->target, "/portfolio/positions/A%2FB/exit_trigger?subaccount=1");
	EXPECT_EQ(transport->body, R"({"stop_loss_price":"0.20"})");
}

TEST(ApiSupport, ValidOrderWithExitTriggerUsesPost) {
	const std::shared_ptr<kalshi::test::RecordingTransport> transport =
		std::make_shared<kalshi::test::RecordingTransport>();
	kalshi::KalshiClient client(transport);
	kalshi::CreateOrderWithExitTriggerRequest request;
	request.ticker = "A";
	request.side = kalshi::BookSide::Bid;
	request.count = "1.00";
	request.price = "0.50";
	request.time_in_force = kalshi::TimeInForce::GoodTillCanceled;
	request.self_trade_prevention_type = kalshi::SelfTradePreventionType::TakerAtCross;
	request.exit_trigger.stop_loss_price = "0.20";
	const kalshi::Result<kalshi::CreateOrderV2Response> result =
		client.create_order_with_exit_trigger(request);
	ASSERT_TRUE(result);
	EXPECT_EQ(transport->calls, 1);
	EXPECT_EQ(transport->method, kalshi::HttpMethod::POST);
	EXPECT_EQ(transport->target, "/portfolio/events/orders/with_exit_trigger");
	EXPECT_NE(transport->body.find(R"("exit_trigger":{"stop_loss_price":"0.20"})"),
			  std::string::npos);
}

TEST(ApiSupport, AMovedFromClientFailsWithoutTouchingTheTransport) {
	const std::shared_ptr<kalshi::test::RecordingTransport> transport =
		std::make_shared<kalshi::test::RecordingTransport>();
	kalshi::KalshiClient client(transport);
	kalshi::KalshiClient moved(std::move(client));
	ASSERT_TRUE(moved.get_balance({}).has_value());
	EXPECT_EQ(transport->calls, 1);

	// NOLINTBEGIN(bugprone-use-after-move): moved-from must stay safe
	const kalshi::Result<kalshi::GetBalanceResponse> balance = client.get_balance({});
	ASSERT_FALSE(balance.has_value());
	EXPECT_EQ(balance.error().code, kalshi::ErrorCode::NetworkError);
	EXPECT_NE(balance.error().message.find("moved-from"), std::string::npos);
	const kalshi::Result<kalshi::HttpResponse> direct = client.transport().get("/markets");
	// NOLINTEND(bugprone-use-after-move)
	ASSERT_FALSE(direct.has_value());
	EXPECT_EQ(direct.error().code, kalshi::ErrorCode::NetworkError);
	EXPECT_EQ(transport->calls, 1);
}

TEST(ApiSupport, ValidationEnforcesDecreaseAndRfqBatchProseRules) {
	// DecreaseOrderV2Request: exactly one of reduce_by or reduce_to.
	EXPECT_FALSE(kalshi::detail::validate(kalshi::DecreaseOrderV2Request{}));
	EXPECT_FALSE(kalshi::detail::validate(
		kalshi::DecreaseOrderV2Request{.reduce_by = "1.00", .reduce_to = "2.00"}));
	EXPECT_TRUE(kalshi::detail::validate(kalshi::DecreaseOrderV2Request{.reduce_by = "1.00"}));
	EXPECT_TRUE(kalshi::detail::validate(kalshi::DecreaseOrderV2Request{.reduce_to = "2.00"}));

	// CreateRFQBatchChild: exactly one of market_ticker or selected_markets; at most one size.
	EXPECT_FALSE(kalshi::detail::validate(kalshi::CreateRFQBatchChild{}));
	kalshi::CreateRFQBatchChild both_markets;
	both_markets.market_ticker = "KXA";
	both_markets.selected_markets = {kalshi::TickerPair{.market_ticker = "M", .event_ticker = "E"}};
	EXPECT_FALSE(kalshi::detail::validate(both_markets));
	EXPECT_FALSE(kalshi::detail::validate(kalshi::CreateRFQBatchChild{
		.market_ticker = "KXA", .contracts_fp = "1.00", .target_cost_dollars = "5.00"}));
	kalshi::CreateRFQBatchChild too_many_legs;
	too_many_legs.selected_markets =
		std::vector<kalshi::TickerPair>(7, {.market_ticker = "M", .event_ticker = "E"});
	EXPECT_FALSE(kalshi::detail::validate(too_many_legs));
	EXPECT_TRUE(kalshi::detail::validate(kalshi::CreateRFQBatchChild{.market_ticker = "KXA"}));

	// CreateRFQBatchRequest: min 2 children, at most one batch size, sized children, rest_remainder
	// false, and mve_collection_ticker when selected_markets is used.
	kalshi::CreateRFQBatchRequest batch;
	EXPECT_FALSE(kalshi::detail::validate(batch)); // 0 children
	batch.children = {{.market_ticker = "KXA"}};
	EXPECT_FALSE(kalshi::detail::validate(batch)); // 1 child
	batch.children = {{.market_ticker = "KXA"}, {.market_ticker = "KXB"}};
	EXPECT_FALSE(kalshi::detail::validate(batch)); // unsized
	batch.contracts_fp = "2.00";
	EXPECT_TRUE(kalshi::detail::validate(batch));
	batch.target_cost_dollars = "10.00";
	EXPECT_FALSE(kalshi::detail::validate(batch)); // both batch sizes
	batch.target_cost_dollars.reset();
	batch.rest_remainder = true;
	EXPECT_FALSE(kalshi::detail::validate(batch)); // rest_remainder must be false
	batch.rest_remainder = false;
	EXPECT_TRUE(kalshi::detail::validate(batch));

	// Every child setting its own size works without a batch size, as long as
	// every child is sized the same way.
	kalshi::CreateRFQBatchRequest child_sized;
	child_sized.children = {{.market_ticker = "KXA", .contracts_fp = "1.00"},
							{.market_ticker = "KXB", .contracts_fp = "2.00"}};
	EXPECT_TRUE(kalshi::detail::validate(child_sized));
	child_sized.children[1] = {.market_ticker = "KXB", .target_cost_dollars = "5.00"};
	EXPECT_FALSE(kalshi::detail::validate(child_sized));

	// selected_markets requires mve_collection_ticker.
	kalshi::CreateRFQBatchRequest with_legs;
	with_legs.contracts_fp = "1.00";
	kalshi::CreateRFQBatchChild leg_child;
	leg_child.selected_markets = std::vector<kalshi::TickerPair>{
		{.market_ticker = "M1", .event_ticker = "E", .side = kalshi::Side::Yes}};
	with_legs.children = {leg_child, {.market_ticker = "KXB"}};
	EXPECT_FALSE(kalshi::detail::validate(with_legs));
	with_legs.mve_collection_ticker = "COLL-1";
	EXPECT_TRUE(kalshi::detail::validate(with_legs));
}

TEST(ApiSupport, ValidationEnforcesOrderPlacementAndBlockTradeConstraints) {
	kalshi::CreateOrderV2Request order;
	order.ticker = "KXTEST";
	order.side = kalshi::BookSide::Bid;
	order.count = "1.00";
	order.price = "0.5000";
	order.time_in_force = kalshi::TimeInForce::GoodTillCanceled;
	order.self_trade_prevention_type = kalshi::SelfTradePreventionType::TakerAtCross;
	order.client_order_id = std::string(58, 'a') + "_-:=+/";
	EXPECT_TRUE(kalshi::detail::validate(order));

	// client_order_id length and charset
	kalshi::CreateOrderV2Request bad_id = order;
	bad_id.client_order_id = std::string(65, 'a');
	EXPECT_FALSE(kalshi::detail::validate(bad_id));
	bad_id.client_order_id = "abc!def";
	EXPECT_FALSE(kalshi::detail::validate(bad_id));

	// IOC + expiration_time
	kalshi::CreateOrderV2Request ioc_exp = order;
	ioc_exp.time_in_force = kalshi::TimeInForce::ImmediateOrCancel;
	ioc_exp.expiration_time = 1800000000;
	EXPECT_FALSE(kalshi::detail::validate(ioc_exp));

	// reduce_only requires IOC
	kalshi::CreateOrderV2Request reduce_gtc = order;
	reduce_gtc.reduce_only = true;
	EXPECT_FALSE(kalshi::detail::validate(reduce_gtc));
	reduce_gtc.time_in_force = kalshi::TimeInForce::ImmediateOrCancel;
	EXPECT_TRUE(kalshi::detail::validate(reduce_gtc));

	// AmendOrderV2Request expiration_time >= 0
	kalshi::AmendOrderV2Request amend;
	amend.ticker = "KXTEST";
	amend.side = kalshi::BookSide::Bid;
	amend.price = "0.5000";
	amend.count = "1.00";
	amend.expiration_time = 0;
	EXPECT_TRUE(kalshi::detail::validate(amend));
	amend.expiration_time = -1;
	EXPECT_FALSE(kalshi::detail::validate(amend));

	// ProposeBlockTradeRequest positive price/count and mutual exclusion
	kalshi::ProposeBlockTradeRequest block;
	block.buyer_user_id = "u1";
	block.seller_user_id = "u2";
	block.market_ticker = "KXTEST";
	block.price_centi_cents = 5600;
	block.centicount = 1000;
	block.maker_side = kalshi::Side::Yes;
	block.expiration_ts = "2027-01-01T00:00:00Z";
	EXPECT_TRUE(kalshi::detail::validate(block));

	kalshi::ProposeBlockTradeRequest bad_block = block;
	bad_block.price_centi_cents = 0;
	EXPECT_FALSE(kalshi::detail::validate(bad_block));
	bad_block = block;
	bad_block.centicount = 0;
	EXPECT_FALSE(kalshi::detail::validate(bad_block));
	bad_block = block;
	bad_block.buyer_subtrader_id = "sub1";
	bad_block.buyer_subaccount = 1;
	EXPECT_FALSE(kalshi::detail::validate(bad_block));
}

TEST(ApiSupport, ValidationEnforcesQueryParameterRules) {
	// GetMarketsParams: timestamp groups, status compatibility, and limit bounds
	EXPECT_TRUE(kalshi::detail::validate(kalshi::GetMarketsParams{
		.min_created_ts = 1700000000, .status = kalshi::GetMarketsStatus::Open}));
	EXPECT_TRUE(kalshi::detail::validate(kalshi::GetMarketsParams{
		.min_created_ts = 1700000000, .status = kalshi::GetMarketsStatus::Paused}));
	EXPECT_FALSE(kalshi::detail::validate(kalshi::GetMarketsParams{
		.min_created_ts = 1700000000, .status = kalshi::GetMarketsStatus::Closed}));
	EXPECT_FALSE(kalshi::detail::validate(
		kalshi::GetMarketsParams{.min_created_ts = 1700000000, .min_close_ts = 1700000000}));
	EXPECT_FALSE(kalshi::detail::validate(kalshi::GetMarketsParams{
		.min_updated_ts = 1700000000, .status = kalshi::GetMarketsStatus::Open}));
	EXPECT_FALSE(kalshi::detail::validate(
		kalshi::GetMarketsParams{.series_ticker = "KX", .min_updated_ts = 1700000000}));
	EXPECT_TRUE(kalshi::detail::validate(
		kalshi::GetMarketsParams{.series_ticker = "KX",
								 .min_updated_ts = 1700000000,
								 .mve_filter = kalshi::GetMarketsMveFilter::Exclude}));
	EXPECT_FALSE(kalshi::detail::validate(kalshi::GetMarketsParams{.limit = 1001}));

	// GetEventsParams: limit [1, 200]
	EXPECT_TRUE(kalshi::detail::validate(kalshi::GetEventsParams{.limit = 200}));
	EXPECT_FALSE(kalshi::detail::validate(kalshi::GetEventsParams{.limit = 0}));
	EXPECT_FALSE(kalshi::detail::validate(kalshi::GetEventsParams{.limit = 500}));

	// GetWeatherIndexParams: last_sec mutually exclusive with from/to
	EXPECT_TRUE(kalshi::detail::validate(kalshi::GetWeatherIndexParams{.last_sec = 3600}));
	EXPECT_FALSE(kalshi::detail::validate(
		kalshi::GetWeatherIndexParams{.from = 1700000000000, .last_sec = 3600}));

	// GetHistoricalMarketsParams: mutually exclusive filters
	EXPECT_TRUE(kalshi::detail::validate(kalshi::GetHistoricalMarketsParams{.tickers = "KXA"}));
	EXPECT_FALSE(kalshi::detail::validate(
		kalshi::GetHistoricalMarketsParams{.tickers = "KXA", .event_ticker = "EVT-1"}));
}

using Weather = kalshi::CreateWeatherPointMarketRequest;
using Flight = kalshi::CreateFlightDisruptionMarketRequest;

// Whether `request` passes validation after `change` edits a copy of it.
template <class Request, class Change>
bool valid_with(Request request, Change change) {
	change(request);
	return kalshi::detail::validate(request).has_value();
}

// Rules the spec gives only as go-validator tags in x-oapi-codegen-extra-tags,
// with no JSON Schema keyword beside them (#131).
TEST(ApiSupport, ValidationEnforcesSpecValidatorTags) {
	const Weather weather{.latitude = 90,
						  .longitude = -180,
						  .variable = kalshi::WeatherPointVariable::MaxTemp,
						  .strike_type = kalshi::WeatherPointStrikeType::Greater,
						  .floor_value = 80,
						  .date = "2028-02-29",
						  .end_date = "2028-03-01",
						  .start_hour = 0,
						  .end_hour = 24,
						  .timezone = "America/New_York"};
	EXPECT_TRUE(kalshi::detail::validate(weather));
	EXPECT_FALSE(valid_with(weather, [](Weather& r) { r.latitude = 91; }));
	EXPECT_FALSE(valid_with(weather, [](Weather& r) { r.latitude = -91; }));
	EXPECT_FALSE(valid_with(weather, [](Weather& r) { r.longitude = 181; }));
	EXPECT_FALSE(valid_with(weather, [](Weather& r) { r.longitude = -181; }));
	EXPECT_FALSE(valid_with(weather, [](Weather& r) { r.latitude = std::nan(""); }));
	EXPECT_FALSE(valid_with(weather, [](Weather& r) { r.date = "not-a-date"; }));
	EXPECT_FALSE(valid_with(weather, [](Weather& r) { r.date = "12/01/2026"; }));
	EXPECT_FALSE(valid_with(weather, [](Weather& r) { r.date = "2026-02-29"; }));
	EXPECT_FALSE(valid_with(weather, [](Weather& r) { r.date = "2026-13-01"; }));
	EXPECT_FALSE(valid_with(weather, [](Weather& r) { r.date = "2026-04-31"; }));
	EXPECT_FALSE(valid_with(weather, [](Weather& r) { r.date = "2026-1-01"; }));
	EXPECT_FALSE(valid_with(weather, [](Weather& r) { r.end_date = "tomorrow"; }));
	EXPECT_FALSE(valid_with(weather, [](Weather& r) { r.end_date = ""; }));

	const Flight flight{.carrier = "B6",
						.flight_number = "1234",
						.departure_airport = "JFK",
						.arrival_airport = "LAX",
						.scheduled_date = "2026-12-01",
						.cover = kalshi::FlightCover::Either,
						.delay_basis = kalshi::FlightDelayBasis::Arrival,
						.delay_minutes = 30};
	EXPECT_TRUE(kalshi::detail::validate(flight));
	EXPECT_FALSE(valid_with(flight, [](Flight& r) { r.scheduled_date = "tomorrow"; }));
	EXPECT_FALSE(valid_with(flight, [](Flight& r) { r.carrier = "A"; }));
	EXPECT_FALSE(valid_with(flight, [](Flight& r) { r.carrier = "!!"; }));
	EXPECT_FALSE(valid_with(flight, [](Flight& r) { r.flight_number = "12345"; }));
	EXPECT_FALSE(valid_with(flight, [](Flight& r) { r.flight_number = "ABCD"; }));
	EXPECT_FALSE(valid_with(flight, [](Flight& r) { r.departure_airport = "AB"; }));
	EXPECT_FALSE(valid_with(flight, [](Flight& r) { r.departure_airport = "ABCD"; }));
	EXPECT_FALSE(valid_with(flight, [](Flight& r) { r.departure_airport = "123"; }));
	EXPECT_FALSE(valid_with(flight, [](Flight& r) { r.arrival_airport = "L0N"; }));
	EXPECT_FALSE(valid_with(flight, [](Flight& r) { r.delay_minutes = 0; }));
	EXPECT_FALSE(valid_with(flight, [](Flight& r) { r.delay_minutes = -5; }));
	EXPECT_TRUE(valid_with(flight, [](Flight& r) {
		r.cover = kalshi::FlightCover::Cancelled;
		r.delay_basis = std::nullopt;
		r.delay_minutes = std::nullopt;
	}));

	EXPECT_TRUE(kalshi::detail::validate(
		kalshi::CreateConcertCancellationMarketRequest{.jambase_event_id = "1",
													   .scheduled_date = "2026-12-01",
													   .cover = kalshi::ConcertCover::Either}));
	EXPECT_FALSE(kalshi::detail::validate(
		kalshi::CreateConcertCancellationMarketRequest{.jambase_event_id = "1",
													   .scheduled_date = "Dec 1",
													   .cover = kalshi::ConcertCover::Either}));

	const kalshi::CreateFCMPositionTransferRequest fcm{.source_subtrader_id = "a",
													   .target_subtrader_id = "b",
													   .market_ticker = "M",
													   .position_centicount = -100,
													   .price_centicents = 5000};
	EXPECT_TRUE(kalshi::detail::validate(fcm));
	kalshi::CreateFCMPositionTransferRequest no_position = fcm;
	no_position.position_centicount = 0;
	EXPECT_FALSE(kalshi::detail::validate(no_position));

	EXPECT_TRUE(kalshi::detail::validate(kalshi::ApplySubaccountTransferRequest{
		.client_transfer_id = "id", .amount_cents = 1, .exchange_index = 0}));
	EXPECT_FALSE(kalshi::detail::validate(kalshi::ApplySubaccountTransferRequest{
		.client_transfer_id = "id", .amount_cents = 1, .exchange_index = -1}));
	const kalshi::IntraExchangeInstanceTransferRequest intra{
		.source = kalshi::ExchangeInstance::EventContract,
		.destination = kalshi::ExchangeInstance::Margined,
		.amount = 1,
		.source_subaccount = 0,
		.destination_subaccount = 1};
	EXPECT_TRUE(kalshi::detail::validate(intra));
	kalshi::IntraExchangeInstanceTransferRequest bad_source = intra;
	bad_source.source_subaccount = -1;
	EXPECT_FALSE(kalshi::detail::validate(bad_source));
	kalshi::IntraExchangeInstanceTransferRequest bad_destination = intra;
	bad_destination.destination_subaccount = -1;
	EXPECT_FALSE(kalshi::detail::validate(bad_destination));

	// Query parameters carry the same tags.
	EXPECT_TRUE(kalshi::detail::validate(
		kalshi::GetFlightsParams{.carrier = "B6", .flight_number = "12", .date = "2026-12-01"}));
	EXPECT_FALSE(kalshi::detail::validate(
		kalshi::GetFlightsParams{.carrier = "!!", .flight_number = "12", .date = "2026-12-01"}));
	EXPECT_FALSE(kalshi::detail::validate(
		kalshi::GetFlightsParams{.carrier = "B6", .flight_number = "1A", .date = "2026-12-01"}));
	EXPECT_FALSE(kalshi::detail::validate(
		kalshi::GetFlightsParams{.carrier = "B6", .flight_number = "12", .date = "20261201"}));
	EXPECT_FALSE(
		kalshi::detail::validate(kalshi::GetConcertsParams{.metro_id = "1", .date_to = "soon"}));
	EXPECT_FALSE(kalshi::detail::validate(
		kalshi::GetConcertCancellationAvailabilityParams{.date_from = "x"}));
	EXPECT_TRUE(kalshi::detail::validate(
		kalshi::GetMarketCandlesticksParams{.start_ts = 1, .end_ts = 2, .period_interval = 60}));
	EXPECT_FALSE(kalshi::detail::validate(
		kalshi::GetMarketCandlesticksParams{.start_ts = 1, .end_ts = 2, .period_interval = 5}));
	EXPECT_TRUE(kalshi::detail::validate(
		kalshi::GetMarketOrderbooksParams{.tickers = {std::string(200, 'A')}}));
	EXPECT_FALSE(kalshi::detail::validate(
		kalshi::GetMarketOrderbooksParams{.tickers = {std::string(201, 'A')}}));
}

TEST(ApiSupport, CreateSubaccountValidatesItsExchangeIndex) {
	const std::shared_ptr<kalshi::test::RecordingTransport> transport =
		std::make_shared<kalshi::test::RecordingTransport>();
	kalshi::KalshiClient client{transport};
	const kalshi::Result<std::int64_t> rejected = client.create_subaccount({.exchange_index = -1});
	ASSERT_FALSE(rejected.has_value());
	EXPECT_EQ(rejected.error().code, kalshi::ErrorCode::InvalidRequest);
	EXPECT_EQ(transport->calls, 0);
}

// The route tests send default params, which now fail on period_interval 0, so
// these send valid ones through all three candlestick operations.
TEST(ApiSupport, CandlestickOperationsSendAValidPeriodInterval) {
	const std::shared_ptr<kalshi::test::RecordingTransport> transport =
		std::make_shared<kalshi::test::RecordingTransport>();
	kalshi::KalshiClient client{transport};

	EXPECT_TRUE(client.get_market_candlesticks(
		"KXS", "KXM", {.start_ts = 1, .end_ts = 2, .period_interval = 60}));
	EXPECT_EQ(transport->method, kalshi::HttpMethod::GET);
	EXPECT_EQ(transport->target,
			  "/series/KXS/markets/KXM/candlesticks?start_ts=1&end_ts=2&period_interval=60");

	EXPECT_TRUE(client.get_market_candlesticks_by_event(
		"KXS", "KXE", {.start_ts = 1, .end_ts = 2, .period_interval = 1440}));
	EXPECT_EQ(transport->method, kalshi::HttpMethod::GET);
	EXPECT_EQ(transport->target,
			  "/series/KXS/events/KXE/candlesticks?start_ts=1&end_ts=2&period_interval=1440");

	EXPECT_TRUE(client.get_market_candlesticks_historical(
		"KXM", {.start_ts = 1, .end_ts = 2, .period_interval = 1}));
	EXPECT_EQ(transport->method, kalshi::HttpMethod::GET);
	EXPECT_EQ(transport->target,
			  "/historical/markets/KXM/candlesticks?start_ts=1&end_ts=2&period_interval=1");
	EXPECT_EQ(transport->calls, 3);
}

// The spec gives period_interval as a JSON Schema enum and the percentiles as
// item bounds, with no go-validator tag beside them (#135).
TEST(ApiSupport, ForecastHistoryValidatesPeriodIntervalAndPercentiles) {
	using Forecast = kalshi::GetEventForecastPercentilesHistoryParams;
	const Forecast forecast{.percentiles = {0, 5000, 9999}, .start_ts = 1, .end_ts = 2};
	EXPECT_TRUE(kalshi::detail::validate(forecast)); // period_interval 0 is 5-second periods
	for (const std::int64_t period : {1, 60, 1440}) {
		EXPECT_TRUE(valid_with(forecast, [period](Forecast& p) { p.period_interval = period; }))
			<< period;
	}
	for (const std::int64_t period : {-1, 2, 5, 30, 1441}) {
		EXPECT_FALSE(valid_with(forecast, [period](Forecast& p) { p.period_interval = period; }))
			<< period;
	}
	EXPECT_FALSE(valid_with(forecast, [](Forecast& p) { p.percentiles = {-1}; }));
	EXPECT_FALSE(valid_with(forecast, [](Forecast& p) { p.percentiles = {10000}; }));
	EXPECT_FALSE(valid_with(forecast, [](Forecast& p) { p.percentiles = {5000, 10000}; }));
	EXPECT_FALSE(valid_with(forecast, [](Forecast& p) { p.percentiles = {}; }));

	const std::shared_ptr<kalshi::test::RecordingTransport> transport =
		std::make_shared<kalshi::test::RecordingTransport>();
	kalshi::KalshiClient client{transport};
	const kalshi::Result<std::vector<kalshi::ForecastPercentilesPoint>> rejected =
		client.get_event_forecast_percentiles_history(
			"KXS", "KXE", {.percentiles = {10000}, .start_ts = 1, .end_ts = 2});
	ASSERT_FALSE(rejected.has_value());
	EXPECT_EQ(rejected.error().code, kalshi::ErrorCode::InvalidRequest);
	EXPECT_EQ(transport->calls, 0);
}

// Prose rules the demo exchange enforces with 400 invalid_parameters (#136):
// "count_fp must match count", "target_cost_excludes_fees requires a target
// cost", and "every child must be sized by contracts_fp, or every child by
// target_cost_dollars".
TEST(ApiSupport, ValidationEnforcesMatchingCountsAndTargetCostRules) {
	using Rfq = kalshi::CreateRFQRequest;
	const Rfq rfq{.market_ticker = "KXA", .contracts = 10, .contracts_fp = "10.00"};
	EXPECT_TRUE(kalshi::detail::validate(rfq));
	EXPECT_TRUE(valid_with(rfq, [](Rfq& r) { r.contracts_fp = "10"; }));
	EXPECT_FALSE(valid_with(rfq, [](Rfq& r) { r.contracts_fp = "5.00"; }));
	EXPECT_FALSE(valid_with(rfq, [](Rfq& r) { r.contracts_fp = "10.50"; }));
	// Kalshi reads a zero `contracts` as unset, so only contracts_fp counts.
	EXPECT_TRUE(valid_with(rfq, [](Rfq& r) { r.contracts = 0; }));

	using Group = kalshi::CreateOrderGroupRequest;
	const Group group{.contracts_limit = 5, .contracts_limit_fp = "5.00"};
	EXPECT_TRUE(kalshi::detail::validate(group));
	EXPECT_FALSE(valid_with(group, [](Group& g) { g.contracts_limit_fp = "3.00"; }));
	EXPECT_TRUE(valid_with(group, [](Group& g) { g.contracts_limit.reset(); }));
	using Limit = kalshi::UpdateOrderGroupLimitRequest;
	const Limit limit{.contracts_limit = 5, .contracts_limit_fp = "5.00"};
	EXPECT_TRUE(kalshi::detail::validate(limit));
	EXPECT_FALSE(valid_with(limit, [](Limit& l) { l.contracts_limit_fp = "3.00"; }));

	const Rfq sized{
		.market_ticker = "KXA", .contracts_fp = "5.00", .target_cost_excludes_fees = true};
	EXPECT_FALSE(kalshi::detail::validate(sized));
	EXPECT_FALSE(valid_with(sized, [](Rfq& r) { r.target_cost_centi_cents = 0; }));
	EXPECT_TRUE(valid_with(sized, [](Rfq& r) { r.target_cost_excludes_fees = false; }));
	EXPECT_TRUE(valid_with(sized, [](Rfq& r) {
		r.contracts_fp.reset();
		r.target_cost_dollars = "5.00";
	}));
	EXPECT_TRUE(valid_with(sized, [](Rfq& r) {
		r.contracts_fp.reset();
		r.target_cost_centi_cents = 50000;
	}));

	using Batch = kalshi::CreateRFQBatchRequest;
	Batch batch;
	batch.children = {{.market_ticker = "KXA"}, {.market_ticker = "KXB"}};
	batch.contracts_fp = "1.00";
	EXPECT_TRUE(kalshi::detail::validate(batch));
	EXPECT_FALSE(valid_with(batch, [](Batch& b) { b.target_cost_excludes_fees = true; }));
	EXPECT_TRUE(valid_with(batch, [](Batch& b) {
		b.contracts_fp.reset();
		b.target_cost_dollars = "5.00";
		b.target_cost_excludes_fees = true;
	}));
	// One child sized by target cost while the other takes the batch's contracts.
	EXPECT_FALSE(valid_with(batch, [](Batch& b) { b.children[0].target_cost_dollars = "5.00"; }));
	EXPECT_TRUE(valid_with(batch, [](Batch& b) { b.children[0].contracts_fp = "2.00"; }));
	EXPECT_TRUE(valid_with(batch, [](Batch& b) {
		b.contracts_fp.reset();
		b.target_cost_dollars = "5.00";
		b.children[0].target_cost_dollars = "2.00";
		b.target_cost_excludes_fees = true;
	}));
}

TEST(ApiSupport, ExpandPathRejectsUnclosedBrace) {
	const kalshi::Result<std::string> path =
		kalshi::detail::expand_path("/markets/{ticker", {"KXA"});
	ASSERT_FALSE(path.has_value());
	EXPECT_EQ(path.error().code, kalshi::ErrorCode::InvalidRequest);
}

TEST(ApiSupport, ValidationEnforcesRequiredArraysAndOptionalEmptyAllocations) {
	const std::shared_ptr<kalshi::test::RecordingTransport> transport =
		std::make_shared<kalshi::test::RecordingTransport>();
	kalshi::KalshiClient client(transport);

	const kalshi::CreateOrderV2Request valid_order{
		.ticker = "KXA",
		.side = kalshi::BookSide::Bid,
		.count = "1.00",
		.price = "0.50",
		.time_in_force = kalshi::TimeInForce::GoodTillCanceled,
		.self_trade_prevention_type = kalshi::SelfTradePreventionType::TakerAtCross};

	const kalshi::Result<std::vector<kalshi::BatchCreateOrdersV2ResponseOrdersItem>>
		empty_batch_create = client.batch_create_orders(kalshi::BatchCreateOrdersV2Request{});
	ASSERT_FALSE(empty_batch_create.has_value());
	EXPECT_EQ(empty_batch_create.error().code, kalshi::ErrorCode::InvalidRequest);
	EXPECT_TRUE(
		client.batch_create_orders(kalshi::BatchCreateOrdersV2Request{.orders = {valid_order}})
			.has_value());

	const kalshi::Result<std::vector<kalshi::BatchCancelOrdersV2ResponseOrdersItem>>
		empty_batch_cancel = client.batch_cancel_orders(kalshi::BatchCancelOrdersV2Request{});
	ASSERT_FALSE(empty_batch_cancel.has_value());
	EXPECT_EQ(empty_batch_cancel.error().code, kalshi::ErrorCode::InvalidRequest);
	EXPECT_TRUE(client
					.batch_cancel_orders(
						kalshi::BatchCancelOrdersV2Request{.orders = {{.order_id = "ord-1"}}})
					.has_value());

	const kalshi::Result<kalshi::CreateMarketInMultivariateEventCollectionResponse> empty_mve =
		client.create_market_in_multivariate_event_collection(
			"COL-1", kalshi::CreateMarketInMultivariateEventCollectionRequest{});
	ASSERT_FALSE(empty_mve.has_value());
	EXPECT_EQ(empty_mve.error().code, kalshi::ErrorCode::InvalidRequest);
	EXPECT_TRUE(client
					.create_market_in_multivariate_event_collection(
						"COL-1",
						kalshi::CreateMarketInMultivariateEventCollectionRequest{
							.selected_markets = {{.market_ticker = "KXA",
												  .event_ticker = "EVT-1",
												  .side = kalshi::Side::Yes}}})
					.has_value());

	const kalshi::Result<std::vector<kalshi::LiveData>> empty_live_datas =
		client.get_live_datas(kalshi::GetLiveDatasParams{});
	ASSERT_FALSE(empty_live_datas.has_value());
	EXPECT_EQ(empty_live_datas.error().code, kalshi::ErrorCode::InvalidRequest);
	EXPECT_TRUE(
		client.get_live_datas(kalshi::GetLiveDatasParams{.milestone_ids = {"ms-1"}}).has_value());

	const kalshi::Result<std::vector<kalshi::ForecastPercentilesPoint>> empty_percentiles =
		client.get_event_forecast_percentiles_history(
			"SER-1", "EVT-1",
			kalshi::GetEventForecastPercentilesHistoryParams{
				.percentiles = {}, .start_ts = 1, .end_ts = 2, .period_interval = 60});
	ASSERT_FALSE(empty_percentiles.has_value());
	EXPECT_EQ(empty_percentiles.error().code, kalshi::ErrorCode::InvalidRequest);
	EXPECT_TRUE(
		client
			.get_event_forecast_percentiles_history(
				"SER-1", "EVT-1",
				kalshi::GetEventForecastPercentilesHistoryParams{
					.percentiles = {5000}, .start_ts = 1, .end_ts = 2, .period_interval = 60})
			.has_value());

	EXPECT_TRUE(kalshi::detail::validate(kalshi::SetTargetBalanceAllocationRequest{}));
	EXPECT_EQ(transport->calls, 5);
}

TEST(ApiSupport, ValidationEnforcesOrderGroupApiKeyEventAndBlockTradeRules) {
	// Order group limits require at least one of contracts_limit or contracts_limit_fp.
	EXPECT_FALSE(kalshi::detail::validate(kalshi::CreateOrderGroupRequest{}));
	EXPECT_TRUE(kalshi::detail::validate(kalshi::CreateOrderGroupRequest{.contracts_limit = 5}));
	EXPECT_TRUE(
		kalshi::detail::validate(kalshi::CreateOrderGroupRequest{.contracts_limit_fp = "5.00"}));

	EXPECT_FALSE(kalshi::detail::validate(kalshi::UpdateOrderGroupLimitRequest{}));
	EXPECT_TRUE(
		kalshi::detail::validate(kalshi::UpdateOrderGroupLimitRequest{.contracts_limit = 5}));
	EXPECT_TRUE(kalshi::detail::validate(
		kalshi::UpdateOrderGroupLimitRequest{.contracts_limit_fp = "5.00"}));

	// Block trade proposals allow at most one of subtrader_id or subaccount.
	EXPECT_TRUE(kalshi::detail::validate(kalshi::AcceptBlockTradeProposalRequest{}));
	EXPECT_TRUE(
		kalshi::detail::validate(kalshi::AcceptBlockTradeProposalRequest{.subtrader_id = "s-1"}));
	EXPECT_TRUE(kalshi::detail::validate(kalshi::AcceptBlockTradeProposalRequest{.subaccount = 1}));
	EXPECT_FALSE(kalshi::detail::validate(
		kalshi::AcceptBlockTradeProposalRequest{.subtrader_id = "s-1", .subaccount = 1}));

	// CreateApiKeyRequest & GenerateApiKeyRequest: subaccount XOR fcm_subtrader_id; Write needs
	// Read.
	const kalshi::CreateApiKeyRequest create_key{.name = "key", .public_key = "pem"};
	EXPECT_TRUE(kalshi::detail::validate(create_key));
	EXPECT_TRUE(valid_with(create_key, [](kalshi::CreateApiKeyRequest& r) { r.subaccount = 1; }));
	EXPECT_TRUE(valid_with(create_key,
						   [](kalshi::CreateApiKeyRequest& r) { r.fcm_subtrader_id = "fcm-1"; }));
	EXPECT_FALSE(valid_with(create_key, [](kalshi::CreateApiKeyRequest& r) {
		r.subaccount = 1;
		r.fcm_subtrader_id = "fcm-1";
	}));
	EXPECT_FALSE(valid_with(create_key, [](kalshi::CreateApiKeyRequest& r) {
		r.scopes = {kalshi::ApiKeyScope::Write};
	}));
	EXPECT_TRUE(valid_with(create_key, [](kalshi::CreateApiKeyRequest& r) {
		r.scopes = {kalshi::ApiKeyScope::Read};
	}));
	EXPECT_TRUE(valid_with(create_key, [](kalshi::CreateApiKeyRequest& r) {
		r.scopes = {kalshi::ApiKeyScope::Read, kalshi::ApiKeyScope::Write};
	}));

	const kalshi::GenerateApiKeyRequest generate_key{.name = "key"};
	EXPECT_TRUE(kalshi::detail::validate(generate_key));
	EXPECT_TRUE(
		valid_with(generate_key, [](kalshi::GenerateApiKeyRequest& r) { r.subaccount = 1; }));
	EXPECT_TRUE(valid_with(generate_key,
						   [](kalshi::GenerateApiKeyRequest& r) { r.fcm_subtrader_id = "fcm-1"; }));
	EXPECT_FALSE(valid_with(generate_key, [](kalshi::GenerateApiKeyRequest& r) {
		r.subaccount = 1;
		r.fcm_subtrader_id = "fcm-1";
	}));
	EXPECT_FALSE(valid_with(generate_key, [](kalshi::GenerateApiKeyRequest& r) {
		r.scopes = {kalshi::ApiKeyScope::Write};
	}));
	EXPECT_TRUE(valid_with(generate_key, [](kalshi::GenerateApiKeyRequest& r) {
		r.scopes = {kalshi::ApiKeyScope::Read, kalshi::ApiKeyScope::Write};
	}));

	// GetMultivariateEventsParams: at most one of series_ticker or collection_ticker.
	EXPECT_TRUE(
		kalshi::detail::validate(kalshi::GetMultivariateEventsParams{.series_ticker = "SER"}));
	EXPECT_TRUE(
		kalshi::detail::validate(kalshi::GetMultivariateEventsParams{.collection_ticker = "COL"}));
	EXPECT_FALSE(kalshi::detail::validate(
		kalshi::GetMultivariateEventsParams{.series_ticker = "SER", .collection_ticker = "COL"}));

	// GetEventParams: exclude_markets cannot be combined with with_nested_markets.
	EXPECT_TRUE(kalshi::detail::validate(kalshi::GetEventParams{.exclude_markets = true}));
	EXPECT_TRUE(kalshi::detail::validate(
		kalshi::GetEventParams{.exclude_markets = true, .with_nested_markets = false}));
	EXPECT_TRUE(kalshi::detail::validate(kalshi::GetEventParams{.with_nested_markets = true}));
	EXPECT_FALSE(kalshi::detail::validate(
		kalshi::GetEventParams{.exclude_markets = true, .with_nested_markets = true}));
}

TEST(ApiSupport, ValidationRejectsUnknownOptionalAndVectorEnumsOnRequestBodies) {
	EXPECT_FALSE(kalshi::detail::validate(kalshi::SetTargetBalanceAllocationRequest{
		.resting_margin_reservation = kalshi::RestingMarginReservation::Unknown}));
	EXPECT_TRUE(kalshi::detail::validate(kalshi::SetTargetBalanceAllocationRequest{
		.resting_margin_reservation = kalshi::RestingMarginReservation::Max}));

	EXPECT_FALSE(kalshi::detail::validate(
		kalshi::GenerateApiKeyRequest{.name = "key", .key_type = kalshi::ApiKeyType::Unknown}));
	EXPECT_FALSE(kalshi::detail::validate(kalshi::GenerateApiKeyRequest{
		.name = "key",
		.scopes = std::vector<kalshi::ApiKeyScope>{kalshi::ApiKeyScope::Read,
												   kalshi::ApiKeyScope::Unknown}}));
	EXPECT_FALSE(kalshi::detail::validate(
		kalshi::CreateApiKeyRequest{.name = "key",
									.public_key = "pem",
									.scopes = std::vector<kalshi::ApiKeyScope>{
										kalshi::ApiKeyScope::Read, kalshi::ApiKeyScope::Unknown}}));
	EXPECT_FALSE(kalshi::detail::validate(kalshi::SetEventContractExitTriggerRequest{
		.kind = kalshi::Kind::Unknown, .stop_loss_price = "0.20"}));
}

TEST(ApiSupport, ValidationEnforcesWeatherConcertFlightAndFcmProseRules) {
	// GetWeatherIndexParams: `from` requires `to`.
	EXPECT_FALSE(kalshi::detail::validate(kalshi::GetWeatherIndexParams{.from = 1000}));
	EXPECT_TRUE(kalshi::detail::validate(kalshi::GetWeatherIndexParams{.from = 1000, .to = 2000}));

	// GetConcertsParams: `date_to` must not precede `date_from`.
	EXPECT_FALSE(kalshi::detail::validate(kalshi::GetConcertsParams{
		.metro_id = "jambase:1", .date_from = "2026-06-10", .date_to = "2026-06-09"}));
	EXPECT_TRUE(kalshi::detail::validate(kalshi::GetConcertsParams{
		.metro_id = "jambase:1", .date_from = "2026-06-10", .date_to = "2026-06-10"}));

	// CreateFCMPositionTransferRequest: position_centicount must be whole contracts.
	const kalshi::CreateFCMPositionTransferRequest fcm{"src", "dst", "KXA", 200, 5000};
	EXPECT_TRUE(kalshi::detail::validate(fcm));
	EXPECT_FALSE(valid_with(
		fcm, [](kalshi::CreateFCMPositionTransferRequest& r) { r.position_centicount = 150; }));

	// CreateFlightDisruptionMarketRequest: delay_basis and delay_minutes are required for
	// delayed/either and omitted for cancelled.
	const Flight flight{.carrier = "AA",
						.flight_number = "100",
						.departure_airport = "JFK",
						.arrival_airport = "LAX",
						.scheduled_date = "2026-07-01",
						.cover = kalshi::FlightCover::Delayed,
						.delay_basis = kalshi::FlightDelayBasis::Departure,
						.delay_minutes = 60};
	EXPECT_TRUE(kalshi::detail::validate(flight));
	EXPECT_FALSE(valid_with(flight, [](Flight& r) { r.delay_minutes.reset(); }));
	EXPECT_FALSE(valid_with(flight, [](Flight& r) { r.delay_basis.reset(); }));
	EXPECT_FALSE(valid_with(flight, [](Flight& r) {
		r.cover = kalshi::FlightCover::Either;
		r.delay_basis.reset();
	}));
	EXPECT_FALSE(valid_with(flight, [](Flight& r) { r.cover = kalshi::FlightCover::Cancelled; }));
	EXPECT_FALSE(valid_with(flight, [](Flight& r) {
		r.cover = kalshi::FlightCover::Cancelled;
		r.delay_minutes.reset();
	}));
	EXPECT_FALSE(valid_with(flight, [](Flight& r) {
		r.cover = kalshi::FlightCover::Cancelled;
		r.delay_basis.reset();
	}));
	EXPECT_TRUE(valid_with(flight, [](Flight& r) {
		r.cover = kalshi::FlightCover::Cancelled;
		r.delay_basis.reset();
		r.delay_minutes.reset();
	}));

	// CreateWeatherPointMarketRequest: floor_value/cap_value match strike_type and order.
	const kalshi::CreateWeatherPointMarketRequest weather{
		.latitude = 40.7,
		.longitude = -74.0,
		.variable = kalshi::WeatherPointVariable::MaxTemp,
		.strike_type = kalshi::WeatherPointStrikeType::Between,
		.floor_value = 70,
		.cap_value = 80,
		.date = "2026-07-01",
		.start_hour = 0,
		.end_hour = 24,
		.timezone = "America/New_York"};
	EXPECT_TRUE(kalshi::detail::validate(weather));
	EXPECT_FALSE(
		valid_with(weather, [](kalshi::CreateWeatherPointMarketRequest& r) { r.cap_value = 69; }));
	EXPECT_FALSE(valid_with(weather, [](kalshi::CreateWeatherPointMarketRequest& r) {
		r.strike_type = kalshi::WeatherPointStrikeType::Greater;
	}));
	EXPECT_TRUE(valid_with(weather, [](kalshi::CreateWeatherPointMarketRequest& r) {
		r.strike_type = kalshi::WeatherPointStrikeType::Greater;
		r.cap_value.reset();
	}));
	EXPECT_FALSE(valid_with(weather, [](kalshi::CreateWeatherPointMarketRequest& r) {
		r.strike_type = kalshi::WeatherPointStrikeType::Less;
	}));
	EXPECT_TRUE(valid_with(weather, [](kalshi::CreateWeatherPointMarketRequest& r) {
		r.strike_type = kalshi::WeatherPointStrikeType::Less;
		r.floor_value.reset();
	}));
}

TEST(ApiSupport, EscapedEnumStringsDecodeAndInvalidEscapesFail) {
	const kalshi::Result<kalshi::CreateOrderV2Request> escaped = kalshi::detail::decode<
		kalshi::CreateOrderV2Request>(kalshi::HttpResponse{
		200,
		R"({"ticker":"KXA","side":"bid","count":"1.00","price":"0.50","time_in_force":"good\u005ftill_canceled","self_trade_prevention_type":"taker_at_cross"})",
		{}});
	ASSERT_TRUE(escaped.has_value()) << escaped.error().message;
	EXPECT_EQ(escaped->time_in_force, kalshi::TimeInForce::GoodTillCanceled);

	const kalshi::Result<kalshi::CreateOrderV2Request> bad_escape = kalshi::detail::decode<
		kalshi::CreateOrderV2Request>(kalshi::HttpResponse{
		200,
		R"({"ticker":"KXA","side":"bid","count":"1.00","price":"0.50","time_in_force":"good\qtill_canceled","self_trade_prevention_type":"taker_at_cross"})",
		{}});
	EXPECT_FALSE(bad_escape.has_value());
}

// Without a null terminator, a bare enum string ends at the end of the buffer,
// which Glaze's string readers report as end_reached rather than as an error.
TEST(ApiSupport, BareEnumStringsParseWithoutANullTerminator) {
	constexpr kalshi::detail::JsonReadOptions kSliceOptions{{.null_terminated = false}};
	for (const std::string_view json :
		 {std::string_view{R"("buy")"}, std::string_view{R"("b\u0075y")"}}) {
		kalshi::Action action{};
		EXPECT_FALSE(glz::read<kSliceOptions>(action, json)) << json;
		EXPECT_EQ(action, kalshi::Action::Buy) << json;
	}
	for (const std::string_view json :
		 {std::string_view{R"("b\qy")"}, std::string_view{"\"b\x01y\""}, std::string_view{R"("bu)"},
		  std::string_view{R"("b\u0075)"}}) {
		kalshi::Action action{};
		EXPECT_TRUE(glz::read<kSliceOptions>(action, json)) << json;
	}
}

TEST(ApiSupport, ValidationEnforcesPostOnlyQuoteBidAndOrderGroupWholeLimitRules) {
	// post_only works only with good_till_canceled.
	kalshi::CreateOrderV2Request order;
	order.ticker = "KXTEST";
	order.side = kalshi::BookSide::Bid;
	order.count = "1.00";
	order.price = "0.5000";
	order.time_in_force = kalshi::TimeInForce::GoodTillCanceled;
	order.self_trade_prevention_type = kalshi::SelfTradePreventionType::TakerAtCross;
	order.post_only = true;
	EXPECT_TRUE(kalshi::detail::validate(order));
	for (const kalshi::TimeInForce tif :
		 {kalshi::TimeInForce::ImmediateOrCancel, kalshi::TimeInForce::FillOrKill}) {
		order.time_in_force = tif;
		const kalshi::Result<void> rejected = kalshi::detail::validate(order);
		EXPECT_NE(rejected.error_or(kalshi::Error{}).message.find("post_only"), std::string::npos);
	}
	order.post_only = false;
	EXPECT_TRUE(kalshi::detail::validate(order));

	// Quote bids are below 1.00, and at most one of them is zero.
	const kalshi::CreateQuoteRequest quote{
		.rfq_id = "rfq-1", .yes_bid = "0.5600", .no_bid = "0.0000"};
	EXPECT_TRUE(kalshi::detail::validate(quote));
	EXPECT_TRUE(valid_with(quote, [](kalshi::CreateQuoteRequest& r) { r.yes_bid = "0.9999"; }));
	EXPECT_FALSE(valid_with(quote, [](kalshi::CreateQuoteRequest& r) { r.yes_bid = "1.0000"; }));
	EXPECT_FALSE(valid_with(quote, [](kalshi::CreateQuoteRequest& r) { r.no_bid = "1"; }));
	EXPECT_FALSE(valid_with(quote, [](kalshi::CreateQuoteRequest& r) { r.yes_bid = "0.00"; }));

	// Order group limits are whole contracts.
	EXPECT_FALSE(
		kalshi::detail::validate(kalshi::CreateOrderGroupRequest{.contracts_limit_fp = "5.50"}));
	EXPECT_TRUE(
		kalshi::detail::validate(kalshi::CreateOrderGroupRequest{.contracts_limit_fp = "5.00"}));
	EXPECT_TRUE(
		kalshi::detail::validate(kalshi::CreateOrderGroupRequest{.contracts_limit_fp = "5"}));
	EXPECT_FALSE(kalshi::detail::validate(
		kalshi::UpdateOrderGroupLimitRequest{.contracts_limit_fp = "0.01"}));

	// GetOrdersParams takes ticker or event_ticker, not both.
	EXPECT_TRUE(kalshi::detail::validate(kalshi::GetOrdersParams{.ticker = "KXA"}));
	EXPECT_TRUE(kalshi::detail::validate(kalshi::GetOrdersParams{.event_ticker = "KXE"}));
	EXPECT_FALSE(
		kalshi::detail::validate(kalshi::GetOrdersParams{.ticker = "KXA", .event_ticker = "KXE"}));
}
