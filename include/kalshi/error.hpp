#pragma once

#include <chrono>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <utility>

namespace kalshi {

enum class ErrorCode : std::uint8_t {
	NetworkError,		 ///< The request did not complete (DNS, TLS, timeout, reset), or HTTP 408.
	AuthenticationError, ///< HTTP 401 or 403.
	InvalidRequest,		 ///< Rejected before sending, or another HTTP 4xx.
	NotFound,			 ///< HTTP 404.
	RateLimited,		 ///< HTTP 429, or a local rate limit that would wait too long.
	ServerError,		 ///< HTTP 5xx.
	/// Data did not have the form it must: a response that was not the JSON the
	/// API documents or was larger than `ClientConfig::max_response_bytes`,
	/// pagination that repeats a cursor, or text that parse_timestamp() cannot
	/// read. From an HTTP call, it means the request was sent, so a write may
	/// have taken effect; this code is never retried.
	ParseError,
	SigningError, ///< The request could not be signed.
	InvalidKey,	  ///< The private key could not be loaded.
	Unknown
};

struct Error {
	ErrorCode code{ErrorCode::Unknown};
	std::string message;
	/// HTTP status when the server answered; 0 otherwise.
	int http_status{0};
	/// Kalshi's machine-readable error code, such as "market_not_found", when sent.
	std::string api_code;
	/// How long the server asked you to wait before trying again, when it said: a
	/// `Retry-After` header, or the `X-Retry-After` header of a 409 that pauses
	/// your quoting. Unset for HTTP dates and for values of 2^31 seconds or more.
	// The initializer keeps -Wmissing-field-initializers quiet for an Error built
	// from its first four members.
	// NOLINTNEXTLINE(readability-redundant-member-init)
	std::optional<std::chrono::seconds> retry_after{};

	[[nodiscard]] static Error network(std::string msg) {
		return {ErrorCode::NetworkError, std::move(msg), 0, {}};
	}

	[[nodiscard]] static Error auth(std::string msg) {
		return {ErrorCode::AuthenticationError, std::move(msg), 0, {}};
	}

	[[nodiscard]] static Error parse(std::string msg) {
		return {ErrorCode::ParseError, std::move(msg), 0, {}};
	}

	[[nodiscard]] static Error signing(std::string msg) {
		return {ErrorCode::SigningError, std::move(msg), 0, {}};
	}
};

/// Result type for SDK operations
template <typename T>
using Result = std::expected<T, Error>;

} // namespace kalshi
