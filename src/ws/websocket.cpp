#include "kalshi/websocket.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <libwebsockets.h>
#include <limits>
#include <mutex>
#include <new>
#include <openssl/crypto.h>
#include <openssl/opensslv.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509_vfy.h>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include "callback_slot.hpp"
#include "frames.hpp"
#include "lws_tls_backend.hpp"
#include "orphans.hpp"
#include "reconnect.hpp"
#include "subscriptions.hpp"
#include "ws_endpoint.hpp"

#ifndef _WIN32
#include <csignal>
#include <sys/socket.h>
#endif

namespace kalshi {

namespace {

// A namespace-scope object, so the noexcept config() accessor never
// allocates while initializing a static.
const WsConfig kMovedFromConfig{};

Error moved_from() {
	return Error::network("WebSocketClient was moved from");
}

WsError gave_up_error(std::uint32_t attempts) {
	return WsError{0, "Gave up reconnecting after " + std::to_string(attempts) + " attempts"};
}

// A connection that drops sooner than this counts as a failed attempt, so a
// server that accepts and then closes at once still backs off and gives up.
constexpr std::chrono::seconds kStableConnection{10};

constexpr std::chrono::milliseconds kMaxConnectTimeout{0x7fffffff};

std::chrono::milliseconds bounded_connect_timeout(std::chrono::milliseconds timeout) noexcept {
	return std::min(timeout, kMaxConnectTimeout);
}

std::uint16_t seconds_field(std::chrono::seconds value) {
	return static_cast<std::uint16_t>(std::clamp<std::int64_t>(value.count(), 1, 65535));
}

// libwebsockets hands its callbacks an OpenSSL SSL_CTX only when OpenSSL is its
// TLS library; lws_tls_backend.hpp says when that is.
#if KALSHI_LWS_TLS_IS_OPENSSL

/// Fails every certificate check. Stands in when the trust store below cannot
/// be built, so the connection fails instead of trusting the wrong authorities.
int reject_every_certificate(X509_STORE_CTX* /*chain*/, void* /*unused*/) noexcept {
	return 0;
}

/// Makes `tls` trust only OpenSSL's default verify paths, which SSL_CERT_FILE
/// and SSL_CERT_DIR override, and the certificates libwebsockets put in the
/// store itself. REST calls trust whatever libcurl's TLS library and build
/// trust, which can differ: libcurl ignores those variables, and on macOS and
/// Windows it can use the system's TLS library and certificate store.
///
/// libwebsockets adds a CA directory to every client trust store that has no
/// CA file configured: LWS_OPENSSL_CLIENT_CERTS, which is "../share" unless
/// the library was built otherwise. OpenSSL resolves that against the working
/// directory, so anyone able to write there could have a certificate
/// authority of their own trusted. A store has no call that removes a
/// directory, so this builds a new one. It keeps the certificates
/// libwebsockets loaded directly, which on Windows are the system's roots. A
/// CA directory is read only while a chain is verified, so nothing from it is
/// among them yet.
void trust_default_verify_paths_only(SSL_CTX* tls) noexcept {
	X509_STORE* trusted = X509_STORE_new();
	X509_STORE* existing = SSL_CTX_get_cert_store(tls);
	bool complete =
		trusted != nullptr && existing != nullptr && X509_STORE_set_default_paths(trusted) == 1;
	if (complete) {
#if OPENSSL_VERSION_NUMBER >= 0x30300000L
		STACK_OF(X509_OBJECT)* loaded = X509_STORE_get1_objects(existing);
		complete = loaded != nullptr;
#else
		STACK_OF(X509_OBJECT)* loaded = X509_STORE_get0_objects(existing);
#endif
		for (int index = 0; complete && index < sk_X509_OBJECT_num(loaded); ++index) {
			const X509_OBJECT* object = sk_X509_OBJECT_value(loaded, index);
			if (X509* certificate = X509_OBJECT_get0_X509(object)) {
				complete = X509_STORE_add_cert(trusted, certificate) == 1;
			} else if (X509_CRL* revoked = X509_OBJECT_get0_X509_CRL(object)) {
				complete = X509_STORE_add_crl(trusted, revoked) == 1;
			}
		}
#if OPENSSL_VERSION_NUMBER >= 0x30300000L
		sk_X509_OBJECT_pop_free(loaded, X509_OBJECT_free);
#endif
	}
	if (!complete) {
		X509_STORE_free(trusted);
		SSL_CTX_set_cert_verify_callback(tls, reject_every_certificate, nullptr);
		return;
	}
	SSL_CTX_set_cert_store(tls, trusted); // frees the store it replaces
}

#define KALSHI_WS_OWNS_TRUST_STORE 1
#endif

/// libwebsockets calls OPENSSL_cleanup() when the last context created with
/// LWS_SERVER_OPTION_DO_SSL_GLOBAL_INIT is destroyed (4.4 and later). OpenSSL
/// cannot start again after that, so every later TLS connection in the
/// process would fail, REST calls included. One idle context that is never
/// destroyed keeps that count above zero. The static pointer keeps it
/// reachable, so leak checkers do not report it.
void keep_openssl_initialized() {
	static std::mutex mutex;
	static lws_context* keeper = nullptr;
	const std::lock_guard lock(mutex);
	if (keeper != nullptr) {
		return;
	}
	static const std::array<lws_protocols, 2> protocols{{
		{"kalshi-keeper", lws_callback_http_dummy, 0, 0, 0, nullptr, 0},
		{nullptr, nullptr, 0, 0, 0, nullptr, 0},
	}};
	lws_context_creation_info info{};
	info.port = CONTEXT_PORT_NO_LISTEN;
	info.protocols = protocols.data();
	info.options = LWS_SERVER_OPTION_DO_SSL_GLOBAL_INIT;
	keeper = lws_create_context(&info);
}

// Clients are told apart on a thread by serial, not pointer, so a callback that
// destroys its client leaves nothing dangling.
std::atomic<std::uint64_t> next_client_serial{1};
/// Intrusive stack of clients whose Disconnected callback is currently running
/// on this thread outside (or after) their service loop.
struct ReportingFrame {
	std::uint64_t client;
	std::uint64_t session;
	std::int64_t watermark;
	const ReportingFrame* previous;
};
thread_local const ReportingFrame* reporting_stack = nullptr;
/// The client whose connect() this thread is in, making its first attempt, during
/// which libwebsockets can run the client's callbacks on this thread; 0 for none.
thread_local std::uint64_t attempting_client = 0;
/// The client whose network service thread this is; 0 on caller threads.
thread_local std::uint64_t service_client = 0;
/// Session number and completion flag for this service thread.
thread_local std::uint64_t service_session = 0;
thread_local bool service_run_finished = false;

/// Pushes a client serial onto this thread's active Disconnected callback stack.
class ReportingMark {
public:
	ReportingMark(std::uint64_t client, std::uint64_t session, std::int64_t watermark) noexcept
		: frame_{client, session, watermark, reporting_stack} {
		reporting_stack = &frame_;
	}
	~ReportingMark() noexcept { reporting_stack = frame_.previous; }
	ReportingMark(const ReportingMark&) = delete;
	ReportingMark& operator=(const ReportingMark&) = delete;

private:
	ReportingFrame frame_;
};

[[nodiscard]] const ReportingFrame* find_reporting(std::uint64_t client) noexcept {
	for (const ReportingFrame* frame = reporting_stack; frame != nullptr; frame = frame->previous) {
		if (frame->client == client) {
			return frame;
		}
	}
	return nullptr;
}

[[nodiscard]] bool is_reporting(std::uint64_t client) noexcept {
	return find_reporting(client) != nullptr;
}

/// Sets a thread-local client mark for a scope.
class ClientMark {
public:
	ClientMark(std::uint64_t& slot, std::uint64_t client) noexcept : slot_(slot), outer_(slot) {
		slot_ = client;
	}
	~ClientMark() { slot_ = outer_; }
	ClientMark(const ClientMark&) = delete;
	ClientMark& operator=(const ClientMark&) = delete;

private:
	std::uint64_t& slot_;
	std::uint64_t outer_;
};

/// Releases excess capacity after an unusually large frame so one 64 MiB
/// snapshot does not pin heap memory for the lifetime of the client.
constexpr std::size_t kBufferShrinkThreshold = std::size_t{256} * 1024U;

template <typename Buffer>
void trim_buffer(Buffer& buffer) {
	buffer.clear();
	if (buffer.capacity() > kBufferShrinkThreshold) {
		buffer.shrink_to_fit();
	}
}

} // namespace

// Threads: connect() and disconnect() run on callers' threads; everything that
// touches libwebsockets after connect() runs on `thread`, the service thread.
// `mutex` guards the state both sides share. Service-thread-only members are
// marked below.
struct WebSocketClient::Impl : std::enable_shared_from_this<Impl> {
	// A libwebsockets timer whose owner can be recovered from its address.
	struct Timer {
		lws_sorted_usec_list_t sul;
		Impl* owner{nullptr};
	};

	Impl(Signer signer_in, WsConfig config_in)
		: signer(std::move(signer_in)), config(std::move(config_in)), rng(std::random_device{}()) {
		protocols[0] = lws_protocols{"kalshi-ws", &Impl::callback, 0, 65536, 0, nullptr, 0};
		protocols[1] = lws_protocols{nullptr, nullptr, 0, 0, 0, nullptr, 0};
		retry.secs_since_valid_ping = seconds_field(config.ping_interval);
		retry.secs_since_valid_hangup = seconds_field(config.idle_timeout);
		timer.owner = this;
	}

	const Signer signer;
	const WsConfig config;
	detail::CallbackSlot<void(const WsMessage&)> message_callback;
	detail::CallbackSlot<void(const WsError&)> error_callback;
	detail::CallbackSlot<void(WsState)> state_callback;

	/// Serializes connect() and disconnect() on callers' threads. Never held
	/// across user code: a callback that disconnects another client, whose own
	/// callback disconnects this one, would otherwise deadlock.
	std::mutex lifecycle;

	mutable std::mutex mutex;
	std::condition_variable changed;
	WsState state{WsState::Disconnected};
	const std::uint64_t serial{next_client_serial++};
	/// Sessions started, under `mutex`.
	std::uint64_t sessions{0};
	/// Under `mutex`: the session observers may believe is live, because connect()
	/// returned while it was up, it reported Connected or Reconnecting, or
	/// disconnect() stopped it; 0 for none. Its end owes them one Disconnected,
	/// whichever path claims it.
	mutable std::uint64_t live_session{0};
	/// A network callback stopped this session. Its own thread
	/// delivers Disconnected after the callback in progress returns.
	std::uint64_t deferred_end{0};
	bool connect_starting{false};
	mutable std::int64_t session_end_watermark{0};
	bool destroyed{false}; // teardown is permanent, even across a pending connect()
	std::atomic<bool> stopping{false};
	bool disconnect_requested{false};	// only an explicit disconnect cancels a replacement
	std::optional<Error> connect_error; // why the first attempt failed
	bool established{false};			// this session connected at least once
	std::deque<std::string> outbox;
	detail::SubscriptionRegistry registry;
	lws_context* context{nullptr};
	detail::WorkerThread thread;
	std::vector<detail::WorkerThread> retired_workers;
	std::shared_ptr<detail::RetiredJoiner> retired_joiner;
	std::shared_ptr<std::atomic<bool>> thread_run_done;
	std::shared_ptr<detail::Orphans> orphans;

	// Service thread only.
	lws* wsi{nullptr};
	std::string rx;
	std::vector<unsigned char> tx;
	AuthHeaders headers;
	detail::WsEndpoint endpoint;
	std::uint32_t failures{0};
	bool open{false};			 // the current connection finished its handshake
	bool failure_handled{false}; // on_failed() already dealt with this attempt
	std::chrono::steady_clock::time_point opened_at;
	std::minstd_rand rng;
	Timer timer{};
	lws_retry_bo_t retry{};
	std::array<lws_protocols, 2> protocols{};

	[[nodiscard]] static bool on_any_service_thread() noexcept { return service_client != 0; }

#if KALSHI_USE_PTHREAD_EXIT_KEY
	[[nodiscard]] bool enqueue_exited_worker_locked(detail::WorkerThread& worker) noexcept {
		if (!worker.has_exited()) {
			return false;
		}
		if (!retired_joiner) {
			try {
				retired_joiner = std::make_shared<detail::RetiredJoiner>();
			} catch (...) { // NOLINT(bugprone-empty-catch): caller retains worker on OOM
				return false;
			}
		}
		return retired_joiner->enqueue(worker);
	}
#endif

	void sweep_retired_workers_locked() noexcept {
		if (retired_workers.empty()) {
			return;
		}
		std::size_t kept = 0;
		for (std::size_t i = 0; i < retired_workers.size(); ++i) {
			bool reclaimed = retired_workers[i].try_join();
#if KALSHI_USE_PTHREAD_EXIT_KEY
			if (!reclaimed) {
				reclaimed = enqueue_exited_worker_locked(retired_workers[i]);
			}
#endif
			if (!reclaimed) {
				if (kept != i) {
					retired_workers[kept] = std::move(retired_workers[i]);
				}
				++kept;
			}
		}
		while (retired_workers.size() > kept) {
			retired_workers.pop_back();
		}
	}

	enum class RetireStatus { Ok, NoMemory, CapacityExhausted };

	[[nodiscard]] static Result<void> network_error_or_oom(std::string_view message) {
		try {
			return std::unexpected(Error::network(std::string(message)));
		} catch (const std::bad_alloc&) {
			// <= 10 chars so it fits small-string storage even on 32-bit libc++.
			return std::unexpected(Error::network("No memory"));
		}
	}

	[[nodiscard]] RetireStatus retire_worker_locked(detail::WorkerThread& incoming) noexcept {
		try {
			sweep_retired_workers_locked();
			bool reclaimed = incoming.try_join();
			std::size_t joiner_pending = retired_joiner ? retired_joiner->pending() : 0U;
			if (!reclaimed) {
				if (retired_workers.size() + joiner_pending >= detail::kMaxRetiredWorkers) {
					detail::last_retired_worker_count.store(retired_workers.size(),
															std::memory_order_release);
					detail::last_retired_joiner_pending.store(joiner_pending,
															  std::memory_order_release);
					return RetireStatus::CapacityExhausted;
				}
#if KALSHI_USE_PTHREAD_EXIT_KEY
				reclaimed = enqueue_exited_worker_locked(incoming);
#endif
				if (!reclaimed) {
					retired_workers.reserve(retired_workers.size() + 1);
					retired_workers.push_back(std::move(incoming));
				}
			}
			joiner_pending = retired_joiner ? retired_joiner->pending() : 0U;
			detail::last_retired_worker_count.store(retired_workers.size(),
													std::memory_order_release);
			detail::last_retired_joiner_pending.store(joiner_pending, std::memory_order_release);
			return RetireStatus::Ok;
		} catch (...) { // NOLINT(bugprone-empty-catch): caller retains incoming worker on OOM
			return RetireStatus::NoMemory;
		}
	}

	// ----- callbacks to the user --------------------------------------------

	void deliver(const WsMessage& message) const {
		if (!stopping) {
			message_callback.invoke(message);
		}
	}

	void deliver(const WsError& error) const {
		if (!stopping) {
			error_callback.invoke(error);
		}
	}

	struct ClaimedEnd {
		std::uint64_t session{0};
		std::int64_t watermark{0};
	};

	/// Claims the Disconnected owed for a live session no newer than `max_session`
	/// (or the current session when nullopt).
	[[nodiscard]] ClaimedEnd claim_end(std::optional<std::uint64_t> max_session) const {
		const std::lock_guard lock(mutex);
		const std::uint64_t ended = max_session.value_or(sessions);
		if (destroyed || live_session == 0 || live_session > ended) {
			return {};
		}
		live_session = 0;
		return ClaimedEnd{ended, session_end_watermark};
	}

	/// The number of the session running now, or that ended last.
	[[nodiscard]] std::uint64_t current_session() const {
		const std::lock_guard lock(mutex);
		return sessions;
	}

	/// Reports a state from libwebsockets' callbacks. Never called under `mutex`.
	/// During connect()'s first attempt those run on the caller's thread under
	/// `lifecycle`, so connect() reports for them once it releases the lock.
	void report(WsState next) const {
		if (attempting_client == serial) {
			return;
		}
		if (next == WsState::Disconnected) {
			const ClaimedEnd claimed = claim_end(std::nullopt);
			if (claimed.session == 0) {
				return;
			}
			const ReportingMark mark(serial, claimed.session, claimed.watermark);
			state_callback.invoke(next);
			return;
		}
		{
			const std::lock_guard lock(mutex);
			if (stopping) {
				return;
			}
			live_session = sessions;
			session_end_watermark = 0;
		}
		state_callback.invoke(next);
	}

	/// Reports the Disconnected owed for a live session no
	/// newer than `ended`. connect() fails inside the callback, as it does on the
	/// service thread. Touches no member after the callback, which may destroy
	/// the client.
	void report_ended(std::uint64_t ended) const {
		const ClaimedEnd claimed = claim_end(ended);
		if (claimed.session == 0) {
			return;
		}
		const ReportingMark mark(serial, claimed.session, claimed.watermark);
		state_callback.invoke(WsState::Disconnected);
	}

	[[nodiscard]] bool in_callback() const {
		return is_reporting(serial) || attempting_client == serial || service_client == serial;
	}

	// ----- lifecycle ---------------------------------------------------------

	Result<void> connect() {
		if (in_callback()) {
			return network_error_or_oom("connect() cannot run inside a WebSocket callback");
		}
		Result<void> result;
		std::uint64_t ended = 0;
		bool worker_started = false;
		{
			std::unique_lock lifecycle_lock(lifecycle, std::defer_lock);
			if (on_any_service_thread()) {
				// A callback can start an idle backup, but must never wait for a
				// worker or lifecycle operation that could be waiting for it.
				if (!lifecycle_lock.try_lock()) {
					return network_error_or_oom("WebSocket client is busy");
				}
			} else {
				lifecycle_lock.lock();
			}
			struct ConnectScope {
				Impl* owner;
				bool active{false};
				~ConnectScope() {
					if (active) {
						const std::lock_guard lock(owner->mutex);
						owner->connect_starting = false;
					}
				}
			} connect_scope{this};
			{
				const std::lock_guard lock(mutex);
				if (destroyed) {
					return network_error_or_oom("WebSocket client is shutting down");
				}
				if (state == WsState::Connected) {
					live_session = sessions;
					session_end_watermark = 0;
					return {};
				}
				if (on_any_service_thread() && thread.joinable()) {
					if (!thread_run_done || !thread_run_done->load(std::memory_order_acquire)) {
						return network_error_or_oom("WebSocket worker is still active");
					}
					const RetireStatus retired = retire_worker_locked(thread);
					if (retired != RetireStatus::Ok) {
						// <= 10 chars so it fits small-string storage even on 32-bit libc++.
						return std::unexpected(Error::network(
							retired == RetireStatus::CapacityExhausted ? "Too busy" : "No memory"));
					}
					thread_run_done.reset();
				}
				// A disconnect during reap() must cancel this attempt, even when
				// called from another network thread that cannot take lifecycle.
				disconnect_requested = false;
				connect_starting = true;
				connect_scope.active = true;
			}
			try {
				result = connect_session(worker_started);
			} catch (const std::bad_alloc&) {
				// Stop any running worker without allocating or erasing subscriptions
				// that stop() already preserved (if registry.on_disconnected() threw,
				// stop() already cleared them).
				halt_service();
				if (!on_any_service_thread()) {
					reap();
				}
				// <= 10 chars so it fits small-string storage even on 32-bit libc++.
				result = std::unexpected(Error::network("No memory"));
			} catch (...) {
				halt_service();
				if (!on_any_service_thread()) {
					reap();
				}
				result = std::unexpected(Error::network("WS failed"));
			}
			const std::lock_guard lock(mutex);
			ended = sessions;
			if (!result && !worker_started) {
				deferred_end = 0;
			}
			if (result && state != WsState::Disconnected) {
				live_session = sessions; // the caller now knows it is up
				session_end_watermark = 0;
			}
		}
		// A normal caller joined the worker and can report its end. When a
		// network callback starts a backup that launches a worker, leave any
		// pending notification to that worker; if no worker started, report here.
		if (!result && (!on_any_service_thread() || !worker_started)) {
			report_ended(ended);
		}
		return result;
	}

	/// connect() without the final report. Runs under `lifecycle`.
	Result<void> connect_session(bool& worker_started) {
		stop();
		if (!on_any_service_thread()) {
			reap(); // a session that dropped or gave up
		}

		Result<detail::WsEndpoint> parsed = detail::parse_ws_endpoint(config.url);
		if (!parsed) {
			return std::unexpected(std::move(parsed.error()));
		}
		if (config.connect_timeout <= std::chrono::milliseconds::zero()) {
			return std::unexpected(Error{
				ErrorCode::InvalidRequest, "WsConfig.connect_timeout must be positive", 0, {}});
		}
		// Compared as libwebsockets stores them; otherwise a healthy connection
		// would drop every idle_timeout.
		if (config.ping_interval <= std::chrono::seconds::zero() ||
			seconds_field(config.idle_timeout) <= seconds_field(config.ping_interval)) {
			return std::unexpected(
				Error{ErrorCode::InvalidRequest,
					  "WsConfig.idle_timeout must be longer than a positive ping_interval",
					  0,
					  {}});
		}
		lws_context_creation_info info{};
		info.port = CONTEXT_PORT_NO_LISTEN;
		info.protocols = protocols.data();
		info.user = this;
		// Needed for client TLS; keep_openssl_initialized() stops its cleanup.
		keep_openssl_initialized();
		const std::shared_ptr<detail::Orphans> shared_orphans = detail::Orphans::shared();
		if (shared_orphans) {
			shared_orphans->try_reap();
		}
		info.options = LWS_SERVER_OPTION_DO_SSL_GLOBAL_INIT;
		const std::chrono::milliseconds connect_timeout =
			bounded_connect_timeout(config.connect_timeout);
		// Bounds each reconnect's handshake the way connect_timeout bounds the first.
		const std::int64_t timeout_secs = std::max<std::int64_t>(
			1, std::chrono::ceil<std::chrono::seconds>(connect_timeout).count());
		info.timeout_secs = static_cast<unsigned int>(timeout_secs);
		// Keep cleanup callbacks under the same mark as the first attempt.
		const ClientMark attempting(attempting_client, serial);
		lws_context* created = lws_create_context(&info);
		if (created == nullptr) {
			return std::unexpected(Error::network("Failed to create the WebSocket context"));
		}
		struct ContextGuard {
			Impl* owner;
			lws_context* ctx;
			~ContextGuard() {
				if (ctx != nullptr) {
					{
						const std::lock_guard lock(owner->mutex);
						if (owner->context == ctx) {
							owner->context = nullptr;
						}
						owner->stopping = true;
						owner->state = WsState::Disconnected;
					}
					owner->changed.notify_all();
					lws_context_destroy(ctx);
				}
			}
			lws_context* release() noexcept {
				lws_context* raw = ctx;
				ctx = nullptr;
				return raw;
			}
		};
		ContextGuard created_guard{this, created};
		{
			const std::lock_guard lock(mutex);
			if (destroyed || disconnect_requested) {
				return std::unexpected(Error::network("Disconnected while connecting"));
			}
			endpoint = std::move(*parsed);
			context = created;
			++sessions;
			connect_starting = false;
			deferred_end = 0;
			if (live_session == 0) {
				session_end_watermark = 0;
			}
			stopping = false;
			state = WsState::Connecting;
			established = false;
			connect_error.reset();
			outbox.clear();
			failures = 0;
		}
		wsi = nullptr; // no service thread runs yet
		open = false;

		if (Result<void> started = attempt(); !started) {
			stop();
			{
				const std::lock_guard lock(mutex);
				if (connect_error) {
					// Copy directly into the return slot to avoid noexcept string move on
					// MSVC debug iterators.
					return Result<void>(std::unexpect, *connect_error);
				}
			}
			return std::unexpected(std::move(started.error()));
		}
		if (void (*const hook)() = detail::before_worker_start_hook.load(std::memory_order_acquire);
			hook != nullptr) {
			hook();
		}
		{
			const std::lock_guard lock(mutex);
			if (destroyed || stopping) {
				return std::unexpected(Error::network("Disconnected while connecting"));
			}
			orphans = shared_orphans;
			const std::uint64_t started_session = sessions;
			try {
				std::shared_ptr<std::atomic<bool>> run_done =
					std::make_shared<std::atomic<bool>>(false);
				detail::WorkerThread launched(
					[self = shared_from_this(), done = run_done, started_session]() mutable {
						service_client = self->serial;
						service_session = started_session;
						service_run_finished = false;
						self->run();
						service_run_finished = true;
						self.reset();
						done->store(true, std::memory_order_release);
						if (void (*const hook)() =
								detail::after_worker_done_hook.load(std::memory_order_acquire);
							hook != nullptr) {
							hook();
						}
					});
				thread_run_done = std::move(run_done);
				thread = std::move(launched);
			} catch (const std::bad_alloc&) {
				// <= 10 chars so it fits small-string storage (including 32-bit libc++),
				// with the same debug/COW ABI trade-off as Signer::from_pem_file.
				return std::unexpected(Error::network("No memory"));
			} catch (...) {
				return std::unexpected(Error::network("No worker"));
			}
			worker_started = true;
			(void)created_guard.release();
		}

		std::unique_lock lock(mutex);
		const bool settled = changed.wait_for(lock, connect_timeout, [&] {
			return state == WsState::Connected || connect_error.has_value() || stopping ||
				   established;
		});
		// A connection that opened and dropped at once is reconnecting already.
		if (state == WsState::Connected ||
			(established && state == WsState::Reconnecting && !stopping && config.auto_reconnect)) {
			return {};
		}
		const bool closed_after_open = established && !disconnect_requested;
		lock.unlock();
		if (void (*const hook)() = detail::before_connect_stop_hook.load(std::memory_order_acquire);
			hook != nullptr) {
			hook();
		}
		stop();
		if (!on_any_service_thread()) {
			reap();
		}
		try {
			{
				const std::lock_guard err_lock(mutex);
				if (connect_error) {
					return Result<void>(std::unexpect, *connect_error);
				}
			}
			if (closed_after_open) {
				return std::unexpected(
					Error::network("The WebSocket connection closed right after it opened"));
			}
			if (settled) {
				return std::unexpected(Error::network("Disconnected while connecting"));
			}
			return std::unexpected(Error::network("Timed out after " +
												  std::to_string(connect_timeout.count()) +
												  " ms waiting for the WebSocket handshake"));
		} catch (const std::bad_alloc&) {
			// <= 10 chars so it fits small-string storage even on 32-bit libc++.
			return std::unexpected(Error::network("No memory"));
		}
	}

	enum class StopReason { PreserveSubscriptions, Failure, Disconnect, Destroy };

	/// Ends the session without waiting for the service thread, and returns
	/// whether one was running. An explicit disconnect also cancels a
	/// pending connect() and owes observers a Disconnected even if they heard
	/// nothing of the session yet. Calls no user code, so it is safe under `lifecycle`.
	bool stop(StopReason reason = StopReason::PreserveSubscriptions) {
		bool was_up = false;
		{
			const std::lock_guard lock(mutex);
			was_up = state != WsState::Disconnected;
			if (reason == StopReason::Destroy) {
				destroyed = true;
			}
			if (was_up && reason == StopReason::Disconnect) {
				live_session = sessions;
				if (on_any_service_thread()) {
					deferred_end = sessions;
				}
			} else if (was_up && reason == StopReason::PreserveSubscriptions &&
					   on_any_service_thread() && service_client != serial && thread.joinable()) {
				// Another client's service thread cannot reap() this worker after a
				// failed connect(); let run() deliver any owed Disconnected on exit.
				deferred_end = sessions;
			}
			stopping = true;
			if (reason == StopReason::Disconnect) {
				disconnect_requested = true;
			}
			state = WsState::Disconnected;
			// Clear queued frames and cancel libwebsockets before any allocating
			// subscription update merge so OOM cannot leave the worker running.
			outbox.clear();
			if (context != nullptr) {
				lws_cancel_service(context);
			}
			if (reason != StopReason::PreserveSubscriptions) {
				registry.clear();
				session_end_watermark = 0;
			} else {
				try {
					(void)registry.on_disconnected(); // stop() calls no user code
					if (was_up && live_session == sessions) {
						session_end_watermark = registry.watermark();
					}
				} catch (...) {
					registry.clear();
					session_end_watermark = 0;
					changed.notify_all();
					throw;
				}
			}
		}
		changed.notify_all();
		return was_up;
	}

	/// Wakes and stops the service loop after a terminal non-reconnecting disconnect,
	/// keeping registered subscriptions intact for a future connect().
	void halt_service() {
		{
			const std::lock_guard lock(mutex);
			stopping = true;
			state = WsState::Disconnected;
			outbox.clear();
			if (context != nullptr) {
				lws_cancel_service(context);
			}
		}
		changed.notify_all();
	}

	// Internal failures may be allocation failures. Discard subscriptions rather
	// than replaying pending updates, which can allocate during normal stop().
	void fail_session() noexcept {
		try {
			stop(StopReason::Failure);
			report(WsState::Disconnected); // unless another path already did
		} catch (...) { // NOLINT(bugprone-empty-catch): never unwind through a C callback
		}
	}

	/// Joins a stopped service thread, sweeping callback-retired workers
	/// non-blockingly unless `join_retired` is requested during teardown.
	/// Never called on those threads.
	void reap(bool join_retired = false) {
		detail::WorkerThread worker;
		std::vector<detail::WorkerThread> retired;
		std::shared_ptr<detail::RetiredJoiner> joiner;
		{
			const std::lock_guard lock(mutex);
			worker = std::move(thread);
			if (join_retired) {
				retired.swap(retired_workers);
				joiner = std::move(retired_joiner);
			} else {
				sweep_retired_workers_locked();
			}
			thread_run_done.reset();
		}
		if (worker.joinable()) {
			worker.join();
		}
		for (detail::WorkerThread& previous : retired) {
			if (!previous.joinable()) {
				continue;
			}
			try {
				previous.join();
			} catch (...) { // NOLINT(bugprone-empty-catch): avoid terminating on join failure
				previous.detach();
			}
		}
		if (joiner) {
			joiner->shutdown_and_join();
		}
	}

	void disconnect() {
		if (const ReportingFrame* frame = find_reporting(serial); frame != nullptr) {
			const std::lock_guard lock(mutex);
			if (!destroyed && sessions == frame->session && !connect_starting) {
				stopping = true;
				disconnect_requested = true;
				if (frame->watermark > 0) {
					registry.clear_through(frame->watermark);
					session_end_watermark = 0;
				}
			}
			return;
		}
		if (service_client == serial && service_run_finished) {
			const std::lock_guard lock(mutex);
			if (!destroyed && !disconnect_requested && sessions == service_session &&
				!connect_starting) {
				registry.clear();
				session_end_watermark = 0;
				disconnect_requested = true;
			}
			return;
		}
		{
			const std::lock_guard lock(mutex);
			if (destroyed) {
				return;
			}
		}
		stop(StopReason::Disconnect); // also interrupts a connect() in progress
		if (on_any_service_thread() || attempting_client == serial) {
			// Let run() finish the callback before reporting the end, even
			// if the callback itself calls disconnect() again.
			return;
		}
		std::uint64_t ended = 0;
		{
			const std::lock_guard lifecycle_lock(lifecycle);
			// A connect() may have started a new session before we got the lock.
			stop(StopReason::Disconnect);
			reap();
			ended = current_session();
		}
		report_ended(ended);
	}

	/// Tears everything down for the destructor. Failures, such as a thread
	/// that cannot be joined, have no caller to report to.
	void destroy() noexcept {
		try {
			teardown();
		} catch (...) { // NOLINT(bugprone-empty-catch): see above
		}
	}

	void teardown() {
		// Publish the closed state before a released capture can call back in.
		stop(StopReason::Destroy);
		{
			const std::shared_ptr<const std::function<void(WsState)>> old_state =
				state_callback.close_and_take();
			const std::shared_ptr<const std::function<void(const WsMessage&)>> old_message =
				message_callback.close_and_take();
			const std::shared_ptr<const std::function<void(const WsError&)>> old_error =
				error_callback.close_and_take();
			(void)old_state;
			(void)old_message;
			(void)old_error;
		}
		if (on_any_service_thread() || attempting_client == serial) {
			// A network thread cannot join itself or another client's network thread.
			// The thread holds its own reference and finishes once stopped.
			detail::WorkerThread self;
			std::vector<detail::WorkerThread> retired;
			std::shared_ptr<detail::RetiredJoiner> joiner;
			std::shared_ptr<detail::Orphans> orphan_pool;
			{
				const std::lock_guard lock(mutex);
				self = std::move(thread);
				retired.swap(retired_workers);
				joiner = std::move(retired_joiner);
				thread_run_done.reset();
				orphan_pool = orphans;
			}
			if (self.joinable()) {
				if (orphan_pool) {
					orphan_pool->adopt(std::move(self));
				} else {
					self.detach();
				}
			}
			for (detail::WorkerThread& previous : retired) {
				if (!previous.joinable()) {
					continue;
				}
				if (orphan_pool) {
					orphan_pool->adopt(std::move(previous));
				} else {
					previous.detach();
				}
			}
			if (joiner) {
				if (orphan_pool) {
					orphan_pool->adopt_joiner(std::move(joiner));
				} else {
					detail::WorkerThread joiner_thread = joiner->request_stop_and_take_thread();
					if (joiner_thread.joinable()) {
						joiner_thread.detach();
					}
				}
			}
			return;
		}
		const std::lock_guard lifecycle_lock(lifecycle);
		// Join only this client. An unrelated orphan may be waiting for this caller.
		reap(true);
	}

	void run() {
#ifndef _WIN32
		// OpenSSL sends with write(), which raises SIGPIPE once the peer has reset the
		// connection. libwebsockets ignores SIGPIPE process-wide, but the app may restore
		// the default, which ends the process. Linux sends that signal to the writing
		// thread, so block it here. macOS and the BSDs send it to the whole process, so
		// there each socket also sets SO_NOSIGPIPE (see LWS_CALLBACK_CONNECTING).
		sigset_t pipe{};
		sigemptyset(&pipe);
		sigaddset(&pipe, SIGPIPE);
		pthread_sigmask(SIG_BLOCK, &pipe, nullptr);
#endif
		lws_context* active = nullptr;
		{
			const std::lock_guard lock(mutex);
			active = context;
		}
		try {
			while (!stopping) {
				if (lws_service(active, 0) < 0 && stop()) {
					report(WsState::Disconnected);
				}
			}
		} catch (...) {
			fail_session();
		}
		{
			const std::lock_guard lock(mutex);
			context = nullptr;
		}
		// The timer lives in this object, not the context; unlink it first so a
		// later connect() never touches the destroyed context's timer list.
		lws_sul_cancel(&timer.sul);
		lws_context_destroy(active);
		timer.sul = lws_sorted_usec_list_t{};
		wsi = nullptr;
		open = false;
		std::uint64_t ended = 0;
		{
			const std::lock_guard lock(mutex);
			ended = std::exchange(deferred_end, 0);
		}
		if (ended != 0) {
			report_ended(ended);
		}
#if KALSHI_LWS_TLS_IS_OPENSSL
		OPENSSL_thread_stop();
#endif
	}

	// ----- connection attempts (service thread, or before it starts) ---------

	Result<void> attempt() {
		// Reset before anything can fail. If signing fails below while this still
		// says the previous attempt was handled, on_timer() would neither report
		// the failure nor schedule another attempt, and the client would sit in
		// Reconnecting for good.
		open = false;
		failure_handled = false;
		// The signed path leaves out the query string.
		Result<AuthHeaders> signed_headers =
			signer.sign("GET", std::string_view{endpoint.path}.substr(0, endpoint.path.find('?')));
		if (!signed_headers) {
			return std::unexpected(std::move(signed_headers.error()));
		}
		headers = std::move(*signed_headers);

		lws_context* active = nullptr;
		{
			const std::lock_guard lock(mutex);
			active = context;
		}
		lws_client_connect_info info{};
		info.context = active;
		info.address = endpoint.host.c_str();
		info.port = endpoint.port;
		info.path = endpoint.path.c_str();
		// The Host header. libwebsockets also takes the TLS server name and the
		// name the certificate must carry from it, without the port.
		info.host = endpoint.authority.c_str();
		// Kalshi rejects upgrades that carry an Origin header, so leave it unset.
		info.origin = nullptr;
		info.ssl_connection =
			(endpoint.use_ssl ? LCCSCF_USE_SSL : 0) | LCCSCF_HTTP_NO_FOLLOW_REDIRECT;
		info.retry_and_idle_policy = &retry;
		wsi = lws_client_connect_via_info(&info);
		if (wsi == nullptr) {
			return std::unexpected(Error::network("Failed to start the WebSocket connection"));
		}
		return {};
	}

	std::chrono::milliseconds backoff() {
		std::uniform_real_distribution<double> jitter(0.5, 1.0);
		return detail::reconnect_delay(config, failures, jitter(rng));
	}

	void schedule_reconnect() {
		if (stopping) {
			return;
		}
		if (config.max_reconnect_attempts != 0 && failures >= config.max_reconnect_attempts) {
			{
				// Checked with the state change, or a disconnect() in between would
				// report Disconnected too.
				const std::lock_guard lock(mutex);
				if (stopping) {
					return;
				}
				state = WsState::Disconnected;
				if (live_session == sessions) {
					session_end_watermark = registry.watermark();
				}
			}
			changed.notify_all();
			report(WsState::Disconnected);
			deliver(gave_up_error(failures));
			halt_service();
			return;
		}
		const std::chrono::milliseconds delay = backoff();
		++failures;
		lws_context* active = nullptr;
		{
			const std::lock_guard lock(mutex);
			active = context;
		}
		lws_sul_schedule(active, 0, &timer.sul, &Impl::on_timer,
						 std::chrono::duration_cast<std::chrono::microseconds>(delay).count());
	}

	static void on_timer(lws_sorted_usec_list_t* sul) noexcept {
		Impl* self = reinterpret_cast<Timer*>(sul)->owner;
		try {
			if (self->stopping) {
				return;
			}
			// A synchronous failure may already have gone through on_failed(), which
			// reported it and scheduled the next attempt or gave up.
			if (Result<void> started = self->attempt(); !started && !self->failure_handled) {
				self->deliver(WsError{0, started.error().message});
				self->schedule_reconnect();
			}
		} catch (...) {
			self->fail_session();
		}
	}

	// ----- libwebsockets events (service thread) -----------------------------

	// libwebsockets fixes this callback ABI, including the adjacent opaque pointers.
	// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
	static int callback(lws* connection, lws_callback_reasons reason, void* user, void* in,
						std::size_t len) noexcept {
#if defined(KALSHI_WS_OWNS_TRUST_STORE)
		// Sent once the client's TLS context exists and before any handshake,
		// with that context in `user` and no real connection.
		if (reason == LWS_CALLBACK_OPENSSL_LOAD_EXTRA_CLIENT_VERIFY_CERTS) {
			if (user != nullptr) {
				trust_default_verify_paths_only(static_cast<SSL_CTX*>(user));
			}
			return 0;
		}
#else
		(void)user;
#endif
		lws_context* owner = lws_get_context(connection);
		Impl* self = owner == nullptr ? nullptr : static_cast<Impl*>(lws_context_user(owner));
		try {
			return self == nullptr ? 0 : self->on_event(connection, reason, in, len);
		} catch (...) {
			if (self != nullptr) {
				self->fail_session();
			}
			return -1;
		}
	}

	int on_event(lws* connection, lws_callback_reasons reason, void* in, std::size_t len) {
		switch (reason) {
#if defined(SO_NOSIGPIPE)
			case LWS_CALLBACK_CONNECTING: { // just before connect(); see run()
				const int enabled = 1;
				const lws_sockfd_type fd =
					static_cast<lws_sockfd_type>(reinterpret_cast<std::intptr_t>(in));
				setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled));
				return 0;
			}
#endif
			case LWS_CALLBACK_CLIENT_APPEND_HANDSHAKE_HEADER:
				return append_headers(connection, in, len);
			case LWS_CALLBACK_CLIENT_HTTP_REDIRECT:
				on_failed(connection, "WebSocket handshake redirected; redirects are disabled");
				return -1;
			case LWS_CALLBACK_CLIENT_ESTABLISHED:
				on_established(connection);
				return 0;
			case LWS_CALLBACK_CLIENT_RECEIVE:
				if (connection != wsi || stopping) {
					return stopping ? -1 : 0;
				}
				if (config.max_message_bytes != 0 && len > config.max_message_bytes - rx.size()) {
					trim_buffer(rx);
					deliver(WsError{0, "WebSocket message exceeds max_message_bytes"});
					return -1;
				}
				if (in != nullptr && len > 0) {
					rx.append(static_cast<const char*>(in), len);
				}
				if (lws_is_final_fragment(connection) != 0 &&
					lws_remaining_packet_payload(connection) == 0) {
					on_frame(connection);
					trim_buffer(rx);
				}
				return 0;
			case LWS_CALLBACK_CLIENT_WRITEABLE:
				return connection == wsi ? write_next(connection) : 0;
			case LWS_CALLBACK_CLIENT_CONNECTION_ERROR:
				on_failed(connection, in == nullptr
										  ? std::string{"connection failed"}
										  : std::string(static_cast<const char*>(in), len));
				return 0;
			case LWS_CALLBACK_CLIENT_CLOSED:
				on_closed(connection);
				return 0;
			case LWS_CALLBACK_EVENT_WAIT_CANCELLED:
				if (wsi != nullptr && !stopping) {
					const std::lock_guard lock(mutex);
					if (!outbox.empty()) {
						lws_callback_on_writable(wsi);
					}
				}
				return 0;
			default:
				return 0;
		}
	}

	int append_headers(lws* connection, void* in, std::size_t len) const {
		unsigned char** cursor = static_cast<unsigned char**>(in);
		unsigned char* end = *cursor + len;
		const std::array<std::pair<const char*, const std::string*>, 3> fields{{
			{"KALSHI-ACCESS-KEY:", &headers.access_key},
			{"KALSHI-ACCESS-SIGNATURE:", &headers.signature},
			{"KALSHI-ACCESS-TIMESTAMP:", &headers.timestamp},
		}};
		for (const std::pair<const char*, const std::string*>& field : fields) {
			if (lws_add_http_header_by_name(
					connection, reinterpret_cast<const unsigned char*>(field.first),
					reinterpret_cast<const unsigned char*>(field.second->data()),
					static_cast<int>(field.second->size()), cursor, end) != 0) {
				return -1;
			}
		}
		return 0;
	}

	void on_established(lws* connection) {
		std::vector<std::string> frames;
		{
			const std::lock_guard lock(mutex);
			if (stopping) {
				return;
			}
			wsi = connection;
			state = WsState::Connected;
			established = true;
			registry.on_connected(frames);
			outbox.assign(std::make_move_iterator(frames.begin()),
						  std::make_move_iterator(frames.end()));
		}
		rx.clear();
		open = true;
		opened_at = std::chrono::steady_clock::now();
		changed.notify_all();
		if (!frames.empty()) {
			lws_callback_on_writable(connection);
		}
		report(WsState::Connected);
	}

	void on_failed(lws* connection, const std::string& reason) {
		// libwebsockets may report one failed attempt more than once.
		if ((connection != wsi && wsi != nullptr) || failure_handled) {
			return;
		}
		failure_handled = true;
		wsi = nullptr;
		bool first = false;
		{
			const std::lock_guard lock(mutex);
			first = !established;
			if (first && !stopping) {
				connect_error = Error::network("WebSocket connection failed: " + reason);
			}
		}
		if (first) {
			changed.notify_all();
			return;
		}
		deliver(WsError{0, "Reconnect failed: " + reason});
		schedule_reconnect();
	}

	void on_closed(lws* connection) {
		if (connection != wsi) {
			return;
		}
		if (!open) {
			// Some platforms report a refused upgrade as a close, not an error.
			on_failed(connection, "the server closed the connection during the handshake");
			return;
		}
		open = false;
		wsi = nullptr;
		const bool stable = std::chrono::steady_clock::now() - opened_at >= kStableConnection;
		if (stable) {
			failures = 0;
		}
		const bool reconnect = config.auto_reconnect && (config.max_reconnect_attempts == 0 ||
														 failures < config.max_reconnect_attempts);
		const bool gave_up = config.auto_reconnect && !reconnect;
		WsState next = WsState::Disconnected;
		std::vector<ws::Subscription> ended;
		{
			const std::lock_guard lock(mutex);
			ended = registry.on_disconnected();
			outbox.clear();
			if (stopping) {
				return;
			}
			next = reconnect ? WsState::Reconnecting : WsState::Disconnected;
			state = next;
			if (next == WsState::Disconnected && live_session == sessions) {
				session_end_watermark = registry.watermark();
			}
		}
		changed.notify_all();
		report(next);
		// Unsubscribes the connection never confirmed are complete now.
		for (const ws::Subscription& handle : ended) {
			deliver(WsMessage{ws::Unsubscribed{handle, std::nullopt}});
		}
		if (next == WsState::Reconnecting) {
			schedule_reconnect();
		} else {
			if (gave_up) {
				deliver(gave_up_error(failures));
			}
			halt_service();
		}
	}

	int write_next(lws* connection) {
		std::string frame;
		bool more = false;
		{
			const std::lock_guard lock(mutex);
			if (outbox.empty() || stopping) {
				return stopping ? -1 : 0;
			}
			frame = std::move(outbox.front());
			outbox.pop_front();
			more = !outbox.empty();
		}
		tx.resize(LWS_PRE + frame.size());
		std::memcpy(tx.data() + LWS_PRE, frame.data(), frame.size());
		const int written =
			lws_write(connection, tx.data() + LWS_PRE, frame.size(), LWS_WRITE_TEXT);
		trim_buffer(tx);
		if (written < 0 || static_cast<std::size_t>(written) < frame.size()) {
			deliver(WsError{0, "Failed to write to the WebSocket"});
			return -1; // drop the connection; reconnecting resends the subscriptions
		}
		if (more) {
			lws_callback_on_writable(connection);
		}
		return 0;
	}

	void on_frame(lws* connection) {
		detail::Frame frame = detail::parse_frame(rx);
		detail::Reaction reaction;
		const WsMessage* data = nullptr;
		{
			const std::lock_guard lock(mutex);
			if (stopping) {
				return;
			}
			if (WsMessage* message = std::get_if<WsMessage>(&frame)) {
				reaction = registry.on_data(*message, config.resync_on_gap);
				if (!reaction.drop_data) {
					data = message;
				}
			} else if (const detail::SubscribedFrame* subscribed =
						   std::get_if<detail::SubscribedFrame>(&frame)) {
				reaction = registry.on_subscribed(*subscribed);
			} else if (const detail::UnsubscribedFrame* unsubscribed =
						   std::get_if<detail::UnsubscribedFrame>(&frame)) {
				reaction = registry.on_unsubscribed(*unsubscribed);
			} else if (const detail::OkFrame* ok = std::get_if<detail::OkFrame>(&frame)) {
				reaction = registry.on_ok(*ok, config.resync_on_gap);
			} else if (const detail::ErrorFrame* error = std::get_if<detail::ErrorFrame>(&frame)) {
				reaction = registry.on_error(*error, config.resync_on_gap);
			} else if (const detail::MalformedFrame* malformed =
						   std::get_if<detail::MalformedFrame>(&frame)) {
				reaction = registry.on_malformed(*malformed, config.resync_on_gap);
			}
			for (std::string& command : reaction.frames) {
				outbox.push_back(std::move(command));
			}
		}
		if (!reaction.frames.empty()) {
			lws_callback_on_writable(connection);
		}
		// A gap is reported before the frame that reveals it.
		if (reaction.gap) {
			deliver(*reaction.gap);
		}
		if (reaction.error) {
			deliver(*reaction.error);
		}
		if (data != nullptr) {
			deliver(*data);
		}
		if (reaction.message) {
			deliver(*reaction.message);
		}
	}

	// ----- commands from callers' threads ------------------------------------

	/// Queues frames and wakes the service thread. Requires `mutex`.
	void queue(std::vector<std::string>& frames) {
		if (frames.empty()) {
			return;
		}
		for (std::string& frame : frames) {
			outbox.push_back(std::move(frame));
		}
		if (context != nullptr) {
			lws_cancel_service(context);
		}
	}
};

WebSocketClient::WebSocketClient(Signer signer, WsConfig config)
	: impl_(std::make_shared<Impl>(std::move(signer), std::move(config))) {}

WebSocketClient::~WebSocketClient() {
	const std::shared_ptr<Impl> impl = impl_;
	if (impl) {
		impl->destroy();
	}
}

WebSocketClient::WebSocketClient(WebSocketClient&& other) noexcept = default;

WebSocketClient& WebSocketClient::operator=(WebSocketClient&& other) noexcept {
	if (this != &other) {
		// A released callback can own the last reference to other or reenter
		// disconnect(). Take the replacement first and install it last.
		std::shared_ptr<Impl> incoming = std::move(other.impl_);
		const std::shared_ptr<Impl> old = impl_;
		if (old) {
			old->destroy();
		}
		impl_ = std::move(incoming);
	}
	return *this;
}

Result<void> WebSocketClient::connect() {
	const std::shared_ptr<Impl> impl = impl_;
	return impl ? impl->connect() : std::unexpected(moved_from());
}

void WebSocketClient::disconnect() {
	const std::shared_ptr<Impl> impl = impl_;
	if (impl) {
		impl->disconnect();
	}
}

WsState WebSocketClient::state() const noexcept {
	const std::shared_ptr<Impl> impl = impl_;
	if (!impl) {
		return WsState::Disconnected;
	}
	const std::lock_guard lock(impl->mutex);
	return impl->state;
}

bool WebSocketClient::is_connected() const noexcept {
	return state() == WsState::Connected;
}

Result<ws::Subscription> WebSocketClient::subscribe(ws::Channel channel,
													ws::SubscribeParams params) {
	const std::shared_ptr<Impl> impl = impl_;
	if (!impl) {
		return std::unexpected(moved_from());
	}
	std::vector<std::string> frames;
	const std::lock_guard lock(impl->mutex);
	Result<ws::Subscription> subscription = impl->registry.subscribe(
		channel, std::move(params), impl->state == WsState::Connected, frames);
	impl->queue(frames);
	return subscription;
}

Result<void> WebSocketClient::unsubscribe(ws::Subscription subscription) {
	const std::shared_ptr<Impl> impl = impl_;
	if (!impl) {
		return std::unexpected(moved_from());
	}
	std::vector<std::string> frames;
	const std::lock_guard lock(impl->mutex);
	Result<void> result = impl->registry.unsubscribe(subscription, frames);
	impl->queue(frames);
	return result;
}

Result<void> WebSocketClient::update_subscription(ws::Subscription subscription,
												  const ws::UpdateSubscriptionParams& params) {
	const std::shared_ptr<Impl> impl = impl_;
	if (!impl) {
		return std::unexpected(moved_from());
	}
	std::vector<std::string> frames;
	const std::lock_guard lock(impl->mutex);
	Result<void> result =
		impl->registry.update(subscription, params, impl->state == WsState::Connected, frames);
	impl->queue(frames);
	return result;
}

Result<void> WebSocketClient::add_markets(ws::Subscription subscription,
										  std::vector<std::string> market_tickers) {
	return update_subscription(subscription, {.market_tickers = std::move(market_tickers),
											  .action = ws::UpdateAction::AddMarkets});
}

Result<void> WebSocketClient::remove_markets(ws::Subscription subscription,
											 std::vector<std::string> market_tickers) {
	return update_subscription(subscription, {.market_tickers = std::move(market_tickers),
											  .action = ws::UpdateAction::DeleteMarkets});
}

Result<void> WebSocketClient::request_snapshot(ws::Subscription subscription,
											   std::vector<std::string> market_tickers) {
	return update_subscription(subscription, {.market_tickers = std::move(market_tickers),
											  .action = ws::UpdateAction::GetSnapshot});
}

Result<std::int64_t> WebSocketClient::list_subscriptions() {
	const std::shared_ptr<Impl> impl = impl_;
	if (!impl) {
		return std::unexpected(moved_from());
	}
	std::vector<std::string> frames;
	const std::lock_guard lock(impl->mutex);
	if (impl->state != WsState::Connected) {
		return std::unexpected(Error::network("Not connected"));
	}
	const std::int64_t id = impl->registry.list_subscriptions(frames);
	impl->queue(frames);
	return id;
}

std::vector<ws::Subscription> WebSocketClient::subscriptions() const {
	const std::shared_ptr<Impl> impl = impl_;
	if (!impl) {
		return {};
	}
	const std::lock_guard lock(impl->mutex);
	return impl->registry.subscriptions();
}

void WebSocketClient::on_message(std::function<void(const WsMessage&)> callback) {
	const std::shared_ptr<Impl> impl = impl_;
	if (impl) {
		impl->message_callback.set(std::move(callback));
	}
}

void WebSocketClient::on_error(std::function<void(const WsError&)> callback) {
	const std::shared_ptr<Impl> impl = impl_;
	if (impl) {
		impl->error_callback.set(std::move(callback));
	}
}

void WebSocketClient::on_state_change(std::function<void(WsState)> callback) {
	const std::shared_ptr<Impl> impl = impl_;
	if (impl) {
		impl->state_callback.set(std::move(callback));
	}
}

const WsConfig& WebSocketClient::config() const noexcept {
	return impl_ ? impl_->config : kMovedFromConfig;
}

} // namespace kalshi
