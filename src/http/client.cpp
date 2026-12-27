#include "kalshi/http_client.hpp"
#include "kalshi/version.hpp"

#include <algorithm>
#include <atomic>
#include <curl/curl.h>
#include <limits>
#include <memory>
#include <mutex>
#include <string>

#include "../http_path.hpp"

// CURLOPT_CURLU, and a libcurl that copies the URL handle it is given.
#if LIBCURL_VERSION_NUM < 0x074100
#error "kalshi-cpp needs libcurl 7.65 or newer"
#endif

namespace kalshi {

namespace {

/// Ref-counted owner for curl_global_init/cleanup so global cleanup runs after
/// every HttpClient instance is destroyed (including static ones).
struct CurlGlobal {
	std::string user_agent{std::string("User-Agent: kalshi-cpp/") + VERSION};
	CURLcode init_result{CURLE_OK};

	CurlGlobal() : init_result(curl_global_init(CURL_GLOBAL_DEFAULT)) {}
	~CurlGlobal() {
		if (init_result == CURLE_OK) {
			curl_global_cleanup();
		}
	}
	CurlGlobal(const CurlGlobal&) = delete;
	CurlGlobal& operator=(const CurlGlobal&) = delete;
};

[[nodiscard]] std::shared_ptr<CurlGlobal> curl_global() {
	static const std::shared_ptr<CurlGlobal> global = std::make_shared<CurlGlobal>();
	return global;
}

struct CurlDeleter {
	void operator()(CURL* handle) const noexcept { curl_easy_cleanup(handle); }
};
struct SlistDeleter {
	void operator()(curl_slist* list) const noexcept { curl_slist_free_all(list); }
};
struct UrlDeleter {
	void operator()(CURLU* url) const noexcept { curl_url_cleanup(url); }
};
struct CurlFree {
	void operator()(char* text) const noexcept { curl_free(text); }
};

/// Unsets CURLOPT_CURLU when a request ends, so the handle never keeps a
/// pointer to a URL that has been freed.
class UrlOptionGuard {
public:
	explicit UrlOptionGuard(CURL* curl) noexcept : curl_(curl) {}
	~UrlOptionGuard() {
		(void)curl_easy_setopt(curl_, CURLOPT_CURLU, static_cast<CURLU*>(nullptr));
	}
	UrlOptionGuard(const UrlOptionGuard&) = delete;
	UrlOptionGuard& operator=(const UrlOptionGuard&) = delete;

private:
	CURL* curl_;
};

/// The flags libcurl itself reads a URL's path with when it builds the request
/// line: libcurl 7.84 and later re-encode it, earlier versions do not. Read
/// with these, the path is the one the server receives.
unsigned int sent_path_flags() noexcept {
	static const unsigned int flags =
		curl_version_info(CURLVERSION_NOW)->version_num >= 0x075400 ? CURLU_URLENCODE : 0U;
	return flags;
}

// Populated once by Impl::Impl (non-noexcept) so moved-from config() stays noexcept
// without emitting a dynamic global initializer.
constinit std::atomic<const ClientConfig*> moved_from_slot{nullptr};

[[nodiscard]] const ClientConfig& default_moved_from_config() {
	static const ClientConfig config{};
	return config;
}

[[nodiscard]] constexpr char ascii_lower(char ch) noexcept {
	return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch - 'A' + 'a') : ch;
}

struct ResponseSink {
	HttpResponse response;
	std::size_t limit;
	bool too_large{false};
};

std::size_t write_body(char* data, std::size_t size, std::size_t count, void* userdata) noexcept {
	ResponseSink& sink = *static_cast<ResponseSink*>(userdata);
	if (size != 0 && count > std::numeric_limits<std::size_t>::max() / size) {
		return 0;
	}
	const std::size_t bytes = size * count;
	if (sink.limit != 0 && bytes > sink.limit - sink.response.body.size()) {
		sink.too_large = true;
		return 0;
	}
	try {
		sink.response.body.append(data, bytes);
		return bytes;
	} catch (...) {
		return 0;
	}
}

std::size_t write_header(char* data, std::size_t size, std::size_t count, void* userdata) noexcept {
	if (size != 0 && count > std::numeric_limits<std::size_t>::max() / size) {
		return 0;
	}
	try {
		std::vector<std::pair<std::string, std::string>>& headers =
			*static_cast<std::vector<std::pair<std::string, std::string>>*>(userdata);
		const std::string_view line{data, size * count};
		if (line.starts_with("HTTP/")) {
			headers.clear();
			return size * count;
		}
		const std::size_t colon = line.find(':');
		if (colon != std::string_view::npos) {
			std::string_view value = line.substr(colon + 1);
			const std::size_t first = value.find_first_not_of(" \t\r\n");
			const std::size_t last = value.find_last_not_of(" \t\r\n");
			value = first == std::string_view::npos ? std::string_view{}
													: value.substr(first, last - first + 1);
			headers.emplace_back(std::string(line.substr(0, colon)), std::string(value));
		}
		return size * count;
	} catch (...) {
		return 0;
	}
}

/// libcurl reads a timeout of zero as "no timeout", so request() rejects
/// durations that are not positive before they get here.
long to_curl_millis(std::chrono::milliseconds duration) {
	return static_cast<long>(std::clamp<std::int64_t>(duration.count(), 1, 0x7fffffff));
}

} // namespace

std::optional<std::string_view> HttpResponse::header(std::string_view name) const noexcept {
	const auto equals_ignore_case = [](std::string_view a, std::string_view b) {
		return std::ranges::equal(
			a, b, [](char x, char y) noexcept { return ascii_lower(x) == ascii_lower(y); });
	};
	for (const std::pair<std::string, std::string>& entry : headers) {
		if (equals_ignore_case(entry.first, name)) {
			return std::string_view{entry.second};
		}
	}
	return std::nullopt;
}

struct HttpClient::Impl {
	std::optional<Signer> signer;
	ClientConfig config;
	std::shared_ptr<CurlGlobal> global; // must outlive `curl`
	std::unique_ptr<CURL, CurlDeleter> curl;
	std::mutex mutex;

	Impl(std::optional<Signer> s, ClientConfig c)
		: signer(std::move(s)), config(std::move(c)), global(curl_global()) {
		moved_from_slot.store(&default_moved_from_config(), std::memory_order_release);
		if (global && global->init_result == CURLE_OK) {
			curl.reset(curl_easy_init());
		}
	}
};

HttpClient::HttpClient(Signer signer, ClientConfig config)
	: impl_(std::make_unique<Impl>(std::move(signer), std::move(config))) {}

HttpClient::HttpClient(ClientConfig config)
	: impl_(std::make_unique<Impl>(std::nullopt, std::move(config))) {}

HttpClient::~HttpClient() = default;
HttpClient::HttpClient(HttpClient&&) noexcept = default;
HttpClient& HttpClient::operator=(HttpClient&&) noexcept = default;

const ClientConfig& HttpClient::config() const noexcept {
	if (impl_) {
		return impl_->config;
	}
	if (const ClientConfig* cached = moved_from_slot.load(std::memory_order_acquire);
		cached != nullptr) {
		return *cached;
	}
	static const ClientConfig empty{.base_url = std::string{}};
	return empty;
}

Result<HttpResponse> HttpClient::request(HttpMethod method, std::string_view path,
										 std::string_view body) const {
	if (!impl_) {
		return std::unexpected(Error::network("HttpClient is empty (moved-from)"));
	}
	if (impl_->config.timeout <= std::chrono::milliseconds::zero() ||
		impl_->config.connect_timeout <= std::chrono::milliseconds::zero()) {
		return std::unexpected(
			Error{ErrorCode::InvalidRequest,
				  "ClientConfig.timeout and ClientConfig.connect_timeout must be positive"});
	}
	if (detail::has_query_or_fragment(impl_->config.base_url)) {
		return std::unexpected(
			Error{ErrorCode::InvalidRequest,
				  "ClientConfig.base_url must not contain a query string or a fragment"});
	}
	CURL* curl = impl_->curl.get();
	if (curl == nullptr) {
		const CURLcode init = impl_->global ? impl_->global->init_result : CURLE_FAILED_INIT;
		return std::unexpected(Error::network(init == CURLE_OK ? "Failed to create a libcurl handle"
															   : curl_easy_strerror(init)));
	}

	// The base must name the host itself. Checked on the base, not the joined
	// URL, so an endpoint can never supply the scheme or the host.
	const std::string& base_url = impl_->config.base_url;
	if (!detail::names_http_host(base_url)) {
		return std::unexpected(
			Error{ErrorCode::InvalidRequest,
				  "ClientConfig.base_url must be an http:// or https:// URL with a host"});
	}
	// libcurl would drop dot segments before sending, so the request would go
	// to another path than the one given, under a signature that cannot verify.
	if (detail::has_dot_segment(detail::base_url_path(base_url)) || detail::has_dot_segment(path)) {
		return std::unexpected(
			Error{ErrorCode::InvalidRequest,
				  "Request paths must not contain a '.' or '..' segment, in the base URL or "
				  "the endpoint"});
	}
	const std::string url = detail::request_url(base_url, path);
	if (url.find('\0') != std::string::npos) {
		return std::unexpected(
			Error{ErrorCode::InvalidRequest, "Expected an HTTP or HTTPS URL without NUL bytes"});
	}
	// One parse yields both the signed path and the request libcurl sends.
	// libcurl rewrites some paths while parsing them, and each version
	// differently: 8.22 uppercases percent escapes, 8.18 does not. Signing the
	// path read back from the parse signs what the server receives.
	const std::unique_ptr<CURLU, UrlDeleter> parsed{curl_url()};
	if (!parsed) {
		return std::unexpected(Error::network("Failed to allocate a libcurl URL"));
	}
	if (curl_url_set(parsed.get(), CURLUPART_URL, url.c_str(), 0) != CURLUE_OK) {
		return std::unexpected(Error{ErrorCode::InvalidRequest,
									 "ClientConfig.base_url and the request path do not form a "
									 "URL libcurl accepts"});
	}
	ResponseSink sink{{}, impl_->config.max_response_bytes};

	const std::scoped_lock lock(impl_->mutex);
	std::unique_ptr<curl_slist, SlistDeleter> headers;
	bool headers_ok = true;
	const auto append_header = [&headers, &headers_ok](const char* header) {
		curl_slist* previous = headers.release();
		curl_slist* updated = curl_slist_append(previous, header);
		headers.reset(updated != nullptr ? updated : previous);
		headers_ok = headers_ok && updated != nullptr;
	};
	if (const std::optional<Signer>& signer = impl_->signer; signer.has_value()) {
		char* sent_path = nullptr;
		const CURLUcode read =
			curl_url_get(parsed.get(), CURLUPART_PATH, &sent_path, sent_path_flags());
		const std::unique_ptr<char, CurlFree> owned_path{sent_path};
		if (read != CURLUE_OK || sent_path == nullptr) {
			return std::unexpected(Error::signing("Failed to read the request path to sign"));
		}
		const Result<AuthHeaders> auth = signer->sign(to_string(method), sent_path);
		if (!auth) {
			return std::unexpected(auth.error());
		}
		append_header(("KALSHI-ACCESS-KEY: " + auth->access_key).c_str());
		append_header(("KALSHI-ACCESS-SIGNATURE: " + auth->signature).c_str());
		append_header(("KALSHI-ACCESS-TIMESTAMP: " + auth->timestamp).c_str());
	}
	append_header("Accept: application/json");
	const bool sends_body = method != HttpMethod::GET;
	if (sends_body) {
		append_header("Content-Type: application/json");
	}
	append_header(impl_->global->user_agent.c_str());
	if (!headers_ok) {
		return std::unexpected(Error::network("Failed to allocate HTTP headers"));
	}

	const UrlOptionGuard clear_url_option{curl};
	// Reset clears per-request options but keeps pooled connections and the
	// TLS session cache.
	curl_easy_reset(curl);
	CURLcode option_error = CURLE_OK;
	const auto set_option = [curl, &option_error](CURLoption option, auto value) {
		if (option_error == CURLE_OK) {
			option_error = curl_easy_setopt(curl, option, value);
		}
	};
	set_option(CURLOPT_CURLU, parsed.get());
#if LIBCURL_VERSION_NUM >= 0x075500
	set_option(CURLOPT_PROTOCOLS_STR, "http,https");
#else
	set_option(CURLOPT_PROTOCOLS, CURLPROTO_HTTP | CURLPROTO_HTTPS);
#endif
	set_option(CURLOPT_HTTPHEADER, headers.get());
	set_option(CURLOPT_NOSIGNAL, 1L);
	set_option(CURLOPT_TIMEOUT_MS, to_curl_millis(impl_->config.timeout));
	set_option(CURLOPT_CONNECTTIMEOUT_MS, to_curl_millis(impl_->config.connect_timeout));
	set_option(CURLOPT_TCP_KEEPALIVE, 1L);
	set_option(CURLOPT_ACCEPT_ENCODING, ""); // every encoding libcurl supports
	set_option(CURLOPT_SSL_VERIFYPEER, impl_->config.verify_ssl ? 1L : 0L);
	set_option(CURLOPT_SSL_VERIFYHOST, impl_->config.verify_ssl ? 2L : 0L);
	set_option(CURLOPT_WRITEFUNCTION, write_body);
	set_option(CURLOPT_WRITEDATA, &sink);
	set_option(CURLOPT_HEADERFUNCTION, write_header);
	set_option(CURLOPT_HEADERDATA, &sink.response.headers);

	if (method == HttpMethod::GET) {
		set_option(CURLOPT_HTTPGET, 1L);
	} else {
		// libcurl can repeat a request on a reused socket if the response
		// never arrives. Only the caller's retry policy may repeat a write.
		set_option(CURLOPT_FRESH_CONNECT, 1L);
		set_option(CURLOPT_CUSTOMREQUEST, to_string(method).data());
	}
	// Always pass the body explicitly, even when empty: a POST without
	// POSTFIELDS makes libcurl read the request body from stdin.
	if (sends_body) {
		set_option(CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size()));
		set_option(CURLOPT_POSTFIELDS, body.empty() ? "" : body.data());
	}

	if (option_error != CURLE_OK) {
		return std::unexpected(Error::network(curl_easy_strerror(option_error)));
	}
	const CURLcode result = curl_easy_perform(curl);
	if (sink.too_large) {
		long status = 0;
		curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
		// Not InvalidRequest, which says nothing was sent, and not NetworkError,
		// which retry policies repeat: the server has already acted on this.
		return std::unexpected(Error{ErrorCode::ParseError,
									 "Response body exceeds max_response_bytes; the request "
									 "was sent and may have taken effect",
									 static_cast<int>(status),
									 {}});
	}
	if (result != CURLE_OK) {
		return std::unexpected(Error::network(curl_easy_strerror(result)));
	}
	long status = 0;
	curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
	sink.response.status_code = static_cast<int>(status);
	return std::move(sink.response);
}

} // namespace kalshi
