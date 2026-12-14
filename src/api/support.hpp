#pragma once

// Shared plumbing for the generated operations in src/api/operations/.

#include "kalshi/api.hpp"

#include <concepts>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "../json_nulls.hpp"
#include "../models/json_meta.hpp"

namespace kalshi {

struct KalshiClient::Impl {
	std::shared_ptr<const HttpTransport> transport;

	/// Sends one request and turns transport failures and non-2xx statuses
	/// into Errors, so callers only see successful responses. A moved-from
	/// client has no Impl and fails with NetworkError, as HttpClient does.
	[[nodiscard]] static Result<HttpResponse> send(const Impl* impl, HttpMethod method,
												   std::string_view target, std::string_view body,
												   std::string_view operation);
};

namespace detail {

/// Percent-encodes everything except RFC 3986 unreserved characters.
[[nodiscard]] std::string percent_encode(std::string_view value);

/// Fills `{name}` placeholders in order with percent-encoded values. An empty
/// value, `.`, or `..` is an error because it would silently address a
/// different route.
[[nodiscard]] Result<std::string> expand_path(std::string_view pattern,
											  std::initializer_list<std::string_view> values);

/// Builds a query string. Unset optionals and empty repeated values are left out.
class Query {
public:
	explicit Query(std::string path) : text_(std::move(path)) {}

	void add(std::string_view key, std::string_view value) { append(key, percent_encode(value)); }
	void add(std::string_view key, std::int64_t value);
	/// Takes only a real bool. A plain bool parameter would also take any
	/// pointer, and a string literal would pick it over std::string_view.
	template <class Bool>
		requires std::same_as<Bool, bool>
	void add(std::string_view key, Bool value) {
		append(key, value ? "true" : "false");
	}
	void add(std::string_view key, double value);
	/// Repeats the key for each value (`?tickers=A&tickers=B`).
	template <class T>
	void add(std::string_view key, const std::vector<T>& values) {
		for (const T& value : values) {
			add(key, value);
		}
	}
	template <class Enum>
		requires std::is_enum_v<Enum>
	void add(std::string_view key, Enum value) {
		if (const std::string_view text = to_string(value); !text.empty()) {
			add(key, text);
		}
	}
	template <class T>
	void add(std::string_view key, const std::optional<T>& value) {
		if (value) {
			add(key, *value);
		}
	}

	[[nodiscard]] std::string str() && { return std::move(text_); }

private:
	template <typename Number>
	void append_number(std::string_view key, Number value);
	void append(std::string_view key, std::string_view encoded) {
		text_ += has_query_ ? '&' : '?';
		has_query_ = true;
		text_.append(key).append("=").append(encoded);
	}

	std::string text_;
	bool has_query_{false};
};

/// Maps an unsuccessful response to an Error, reading Kalshi's error body.
[[nodiscard]] Error http_error(const HttpResponse& response, std::string_view operation);

template <class T>
[[nodiscard]] std::string encode(const T& body) {
	std::string json;
	// Writing a plain aggregate cannot fail, and absent optionals are skipped.
	(void)glz::write<glz::opts{}>(body, json);
	return json;
}

template <class T>
[[nodiscard]] Result<T> decode(Result<HttpResponse> response) {
	if (!response) {
		return std::unexpected(std::move(response.error()));
	}
	T value{};
	if (!glz::read<kJsonReadOptions>(value, response->body)) {
		return value;
	}
	if (const glz::error_ctx error = glz::validate_json(response->body)) {
		return std::unexpected(Error{ErrorCode::ParseError,
									 "Invalid JSON response: " + glz::format_error(error),
									 response->status_code,
									 {}});
	}
	// Kalshi sometimes sends null for fields its spec marks non-null. Retry
	// without null members only then, so well-formed bodies parse in one pass,
	// preserving non-null RawJson subtrees verbatim.
	const std::string json = strip_null_members(response->body, raw_json_paths<T>());
	value = T{};
	if (const glz::error_ctx error = glz::read<kJsonReadOptions>(value, json)) {
		return std::unexpected(Error{ErrorCode::ParseError,
									 // The error names the problem but quotes none of the
									 // body, which can hold secrets (generate_api_key).
									 "Unexpected response body: " + glz::format_error(error),
									 response->status_code,
									 {}});
	}
	return value;
}

[[nodiscard]] inline Result<void> expect_success(Result<HttpResponse> response) {
	if (!response) {
		return std::unexpected(std::move(response.error()));
	}
	return {};
}

} // namespace detail
} // namespace kalshi
