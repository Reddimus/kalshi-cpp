#pragma once

// A local libwebsockets server that plays Kalshi's side of the WebSocket
// protocol for tests. It records handshake headers and the commands a client
// sends, and sends or drops frames when a test asks.

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <libwebsockets.h>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace kalshi::test {

class WsTestServer {
public:
	/// Whether headers() can report custom request headers such as the
	/// KALSHI-ACCESS-* ones. libwebsockets needs LWS_WITH_CUSTOM_HEADERS for it.
#if defined(LWS_WITH_CUSTOM_HEADERS)
	static constexpr bool kCapturesCustomHeaders = true;
#else
	static constexpr bool kCapturesCustomHeaders = false;
#endif

	/// Paths of a PEM certificate and its private key. Serving them makes the
	/// server speak TLS, and url() then starts with `wss://`.
	struct TlsFiles {
		std::string certificate;
		std::string private_key;
	};

	/// Listens on `address`, an IPv4 or IPv6 loopback address without brackets.
	/// running() is false when the machine cannot listen there.
	explicit WsTestServer(std::optional<TlsFiles> tls = std::nullopt,
						  std::string address = "127.0.0.1")
		: tls_(std::move(tls)), address_(std::move(address)) {
		lws_set_log_level(LLL_ERR, nullptr);
		protocols_[0] =
			lws_protocols{"kalshi-test", &WsTestServer::callback, 0, 65536, 0, nullptr, 0};
		protocols_[1] = lws_protocols{nullptr, nullptr, 0, 0, 0, nullptr, 0};
		lws_context_creation_info info{};
		info.port = 0; // the kernel picks a free port
		info.iface = address_.c_str();
		info.protocols = protocols_.data();
		info.user = this;
		if (tls_) {
			// libwebsockets 4.4 and later shut OpenSSL down with the last TLS
			// context. A test that serves TLS must have called
			// WebSocketClient::connect(), which keeps one alive, before this
			// server is destroyed.
			info.options = LWS_SERVER_OPTION_DO_SSL_GLOBAL_INIT;
			info.ssl_cert_filepath = tls_->certificate.c_str();
			info.ssl_private_key_filepath = tls_->private_key.c_str();
		}
		context_ = lws_create_context(&info);
		if (context_ != nullptr) {
			port_ = lws_get_vhost_listen_port(lws_get_vhost_by_name(context_, "default"));
			thread_ = std::thread([this] {
				while (!stop_) {
					lws_service(context_, 0);
				}
			});
		}
	}

	~WsTestServer() {
		{
			const std::lock_guard lock(mutex_);
			stop_ = true; // also releases a held handshake
		}
		changed_.notify_all();
		if (context_ != nullptr) {
			lws_cancel_service(context_);
			thread_.join();
			lws_context_destroy(context_);
		}
	}

	WsTestServer(const WsTestServer&) = delete;
	WsTestServer& operator=(const WsTestServer&) = delete;

	[[nodiscard]] bool running() const { return context_ != nullptr && port_ > 0; }

	[[nodiscard]] int port() const { return port_; }

	[[nodiscard]] std::string url() const {
		const bool ipv6 = address_.find(':') != std::string::npos;
		return std::string(tls_ ? "wss" : "ws") + "://" + (ipv6 ? "[" + address_ + "]" : address_) +
			   ":" + std::to_string(port_) + "/trade-api/ws/v2";
	}

	/// The next command a client sent, waiting up to `timeout`.
	std::optional<std::string>
	next_command(std::chrono::milliseconds timeout = std::chrono::seconds{5}) {
		std::unique_lock lock(mutex_);
		if (!changed_.wait_for(lock, timeout, [&] { return !received_.empty(); })) {
			return std::nullopt;
		}
		std::string command = std::move(received_.front());
		received_.pop_front();
		return command;
	}

	bool wait_for_connections(int count,
							  std::chrono::milliseconds timeout = std::chrono::seconds{10}) {
		std::unique_lock lock(mutex_);
		return changed_.wait_for(lock, timeout,
								 [&] { return connections_ >= count && client_ != nullptr; });
	}

	/// Sends a frame to the current connection.
	void send(std::string frame) {
		const std::lock_guard lock(mutex_);
		outgoing_.push_back(Outgoing{std::move(frame), LWS_WRITE_TEXT});
		lws_cancel_service(context_);
	}

	/// Sends one text message split across multiple WebSocket fragments.
	void send_fragments(std::vector<std::string> fragments) {
		if (fragments.empty()) {
			return;
		}
		const std::lock_guard lock(mutex_);
		for (std::size_t i = 0; i < fragments.size(); ++i) {
			const unsigned int first =
				static_cast<unsigned int>(i == 0 ? LWS_WRITE_TEXT : LWS_WRITE_CONTINUATION);
			const unsigned int fin =
				i + 1 == fragments.size() ? 0U : static_cast<unsigned int>(LWS_WRITE_NO_FIN);
			outgoing_.push_back(
				Outgoing{std::move(fragments[i]), static_cast<lws_write_protocol>(first | fin)});
		}
		lws_cancel_service(context_);
	}

	/// Closes the current connection, as a server restart would.
	void drop() {
		const std::lock_guard lock(mutex_);
		drop_ = true;
		lws_cancel_service(context_);
	}

	/// Refuses new handshakes when true.
	void reject(bool value) {
		const std::lock_guard lock(mutex_);
		reject_ = value;
	}

	/// Accepts new connections and closes them right away when true.
	void drop_on_connect(bool value) {
		const std::lock_guard lock(mutex_);
		drop_on_connect_ = value;
	}

	/// Keeps new handshakes waiting, unanswered, while true. The server answers
	/// nothing else meanwhile.
	void hold_handshakes(bool value) {
		{
			const std::lock_guard lock(mutex_);
			hold_ = value;
		}
		changed_.notify_all();
	}

	/// Waits until a handshake is being held.
	bool wait_for_held_handshake(std::chrono::milliseconds timeout = std::chrono::seconds{5}) {
		std::unique_lock lock(mutex_);
		return changed_.wait_for(lock, timeout, [&] { return holding_; });
	}

	[[nodiscard]] std::map<std::string, std::string> headers() const {
		const std::lock_guard lock(mutex_);
		return headers_;
	}

	[[nodiscard]] int connections() const {
		const std::lock_guard lock(mutex_);
		return connections_;
	}

private:
	// A header libwebsockets knows by token, or empty when the request lacks it.
	static std::string header(lws* wsi, lws_token_indexes token) {
		const int length = lws_hdr_total_length(wsi, token);
		if (length <= 0) {
			return {};
		}
		std::vector<char> buffer(static_cast<std::size_t>(length) + 1);
		if (lws_hdr_copy(wsi, buffer.data(), static_cast<int>(buffer.size()), token) <= 0) {
			return {};
		}
		return std::string(buffer.data(), static_cast<std::size_t>(length));
	}

	// Empty when libwebsockets was built without LWS_WITH_CUSTOM_HEADERS.
	static std::string header([[maybe_unused]] lws* wsi, [[maybe_unused]] const char* name) {
#if !defined(LWS_WITH_CUSTOM_HEADERS)
		return {};
#else
		const int length = lws_hdr_custom_length(wsi, name, static_cast<int>(std::strlen(name)));
		if (length <= 0) {
			return {};
		}
		std::vector<char> buffer(static_cast<std::size_t>(length) + 1);
		if (lws_hdr_custom_copy(wsi, buffer.data(), static_cast<int>(buffer.size()), name,
								static_cast<int>(std::strlen(name))) < 0) {
			return {};
		}
		return std::string(buffer.data(), static_cast<std::size_t>(length));
#endif
	}

	// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): libwebsockets' callback ABI
	static int callback(lws* wsi, lws_callback_reasons reason, void* /*user*/, void* in,
						std::size_t len) {
		lws_context* context = lws_get_context(wsi);
		WsTestServer* self =
			context == nullptr ? nullptr : static_cast<WsTestServer*>(lws_context_user(context));
		return self == nullptr ? 0 : self->on_event(wsi, reason, in, len);
	}

	int on_event(lws* wsi, lws_callback_reasons reason, void* in, std::size_t len) {
		switch (reason) {
			case LWS_CALLBACK_FILTER_PROTOCOL_CONNECTION: {
				bool reject = false;
				{
					std::unique_lock lock(mutex_);
					if (hold_) {
						holding_ = true;
						changed_.notify_all();
						changed_.wait(lock, [&] { return !hold_ || stop_; });
						holding_ = false;
					}
					reject = reject_;
				}
				if (!reject) {
					return 0;
				}
				// Answer 401 as Kalshi does, rather than just closing the socket.
				lws_return_http_status(wsi, HTTP_STATUS_UNAUTHORIZED, nullptr);
				return 1;
			}
			case LWS_CALLBACK_ESTABLISHED: {
				std::map<std::string, std::string> seen;
				for (const char* name : {"kalshi-access-key:", "kalshi-access-signature:",
										 "kalshi-access-timestamp:"}) {
					seen[name] = header(wsi, name);
				}
				// Host and Origin are built-in HTTP header tokens, not custom headers.
				seen["host:"] = header(wsi, WSI_TOKEN_HOST);
				seen["origin:"] = header(wsi, WSI_TOKEN_ORIGIN);
				std::array<char, 256> uri{};
				if (lws_hdr_copy(wsi, uri.data(), static_cast<int>(uri.size()), WSI_TOKEN_GET_URI) >
					0) {
					seen["path"] = uri.data();
				}
				bool drop_now = false;
				{
					const std::lock_guard lock(mutex_);
					headers_ = std::move(seen);
					client_ = wsi;
					partial_.clear();
					++connections_;
					outgoing_.clear();
					drop_ = drop_on_connect_;
					drop_now = drop_on_connect_;
				}
				changed_.notify_all();
				if (drop_now) {
					lws_callback_on_writable(wsi);
				}
				return 0;
			}
			case LWS_CALLBACK_RECEIVE: {
				const std::lock_guard lock(mutex_);
				partial_.append(static_cast<const char*>(in), len);
				if (lws_is_final_fragment(wsi) != 0 && lws_remaining_packet_payload(wsi) == 0) {
					received_.push_back(std::move(partial_));
					partial_.clear();
				}
			}
				changed_.notify_all();
				return 0;
			case LWS_CALLBACK_EVENT_WAIT_CANCELLED: {
				const std::lock_guard lock(mutex_);
				if (client_ != nullptr && (drop_ || !outgoing_.empty())) {
					lws_callback_on_writable(client_);
				}
				return 0;
			}
			case LWS_CALLBACK_SERVER_WRITEABLE: {
				Outgoing item;
				bool more = false;
				{
					const std::lock_guard lock(mutex_);
					if (wsi != client_) {
						return 0;
					}
					if (drop_) {
						drop_ = false;
						client_ = nullptr;
						partial_.clear();
						return -1;
					}
					if (outgoing_.empty()) {
						return 0;
					}
					item = std::move(outgoing_.front());
					outgoing_.pop_front();
					more = !outgoing_.empty();
				}
				std::vector<unsigned char> buffer(LWS_PRE + item.payload.size());
				std::memcpy(buffer.data() + LWS_PRE, item.payload.data(), item.payload.size());
				if (lws_write(wsi, buffer.data() + LWS_PRE, item.payload.size(), item.protocol) <
					static_cast<int>(item.payload.size())) {
					return -1;
				}
				if (more) {
					lws_callback_on_writable(wsi);
				}
				return 0;
			}
			case LWS_CALLBACK_CLOSED: {
				const std::lock_guard lock(mutex_);
				if (wsi == client_) {
					client_ = nullptr;
				}
				return 0;
			}
			default:
				return 0;
		}
	}

	std::optional<TlsFiles> tls_;
	std::string address_;
	std::array<lws_protocols, 2> protocols_{};
	lws_context* context_{nullptr};
	int port_{0};
	std::thread thread_;
	std::atomic<bool> stop_{false};

	mutable std::mutex mutex_;
	std::condition_variable changed_;
	struct Outgoing {
		std::string payload;
		lws_write_protocol protocol{LWS_WRITE_TEXT};
	};

	std::deque<std::string> received_;
	std::deque<Outgoing> outgoing_;
	std::string partial_;
	std::map<std::string, std::string> headers_;
	lws* client_{nullptr};
	int connections_{0};
	bool drop_{false};
	bool reject_{false};
	bool drop_on_connect_{false};
	bool hold_{false};
	bool holding_{false};
};

} // namespace kalshi::test
