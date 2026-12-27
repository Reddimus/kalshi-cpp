#pragma once

#include <atomic>
#include <climits>
#include <condition_variable>
#include <cstddef>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#if !defined(_WIN32)
#include <pthread.h>
#endif

#if defined(__linux__) && defined(__GLIBC__) && defined(_GNU_SOURCE)
#define KALSHI_USE_PTHREAD_TRYJOIN 1
#define KALSHI_USE_PTHREAD_EXIT_KEY 0
#elif !defined(_WIN32)
#define KALSHI_USE_PTHREAD_TRYJOIN 0
#define KALSHI_USE_PTHREAD_EXIT_KEY 1
#else
#define KALSHI_USE_PTHREAD_TRYJOIN 0
#define KALSHI_USE_PTHREAD_EXIT_KEY 0
#endif

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace kalshi::detail {

inline std::atomic<void (*)()> before_worker_start_hook{nullptr};

inline void set_before_worker_start_hook(void (*hook)()) noexcept {
	before_worker_start_hook.store(hook, std::memory_order_release);
}

inline std::atomic<void (*)()> before_connect_stop_hook{nullptr};

inline void set_before_connect_stop_hook(void (*hook)()) noexcept {
	before_connect_stop_hook.store(hook, std::memory_order_release);
}

inline std::atomic<std::size_t> last_retired_worker_count{0};
inline std::atomic<std::size_t> last_retired_joiner_pending{0};

inline std::atomic<void (*)()> after_worker_done_hook{nullptr};

inline void set_after_worker_done_hook(void (*hook)()) noexcept {
	after_worker_done_hook.store(hook, std::memory_order_release);
}

inline constexpr std::size_t kMaxRetiredWorkers = 8;

/// Move-only worker thread handle with a strictly non-blocking try_reap()
/// that reclaims exited workers without blocking the caller or spawning a
/// background thread.
class WorkerThread {
public:
	WorkerThread() noexcept = default;

	explicit WorkerThread(std::function<void()> task) {
#if KALSHI_USE_PTHREAD_TRYJOIN
		std::unique_ptr<StartData> data = std::make_unique<StartData>(StartData{std::move(task)});
		const int rc = pthread_create(&handle_, nullptr, &WorkerThread::start_routine, data.get());
		if (rc != 0) {
			throw std::system_error(rc, std::generic_category(), "pthread_create failed");
		}
		const StartData* const transferred = data.release();
		(void)transferred;
		joinable_ = true;
#elif KALSHI_USE_PTHREAD_EXIT_KEY
		const ExitKey key = exit_key();
		if (!key.valid) {
			throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again),
									"pthread_key_create failed");
		}
		exited_ = std::make_shared<std::atomic<bool>>(false);
		std::unique_ptr<ExitSlot> exit_slot =
			std::make_unique<ExitSlot>(ExitSlot{exited_, key.key, kExtraExitPasses});
		std::unique_ptr<StartData> data =
			std::make_unique<StartData>(StartData{std::move(task), std::move(exit_slot)});
		const int rc = pthread_create(&handle_, nullptr, &WorkerThread::start_routine, data.get());
		if (rc != 0) {
			exited_.reset();
			throw std::system_error(rc, std::generic_category(), "pthread_create failed");
		}
		const StartData* const transferred = data.release();
		(void)transferred;
		joinable_ = true;
#else
		thread_ = std::thread(std::move(task));
#endif
	}

	WorkerThread(const WorkerThread&) = delete;
	WorkerThread& operator=(const WorkerThread&) = delete;

	WorkerThread(WorkerThread&& other) noexcept { move_from(std::move(other)); }

	WorkerThread& operator=(WorkerThread&& other) noexcept {
		if (this != &other) {
			if (joinable()) {
				std::terminate();
			}
			move_from(std::move(other));
		}
		return *this;
	}

	~WorkerThread() {
		if (joinable()) {
			std::terminate();
		}
	}

	[[nodiscard]] bool joinable() const noexcept {
#if KALSHI_USE_PTHREAD_TRYJOIN || KALSHI_USE_PTHREAD_EXIT_KEY
		return joinable_;
#else
		return thread_.joinable();
#endif
	}

	[[nodiscard]] bool is_current_thread() const noexcept {
#if KALSHI_USE_PTHREAD_TRYJOIN || KALSHI_USE_PTHREAD_EXIT_KEY
		return joinable_ && pthread_equal(handle_, pthread_self()) != 0;
#else
		return thread_.joinable() && thread_.get_id() == std::this_thread::get_id();
#endif
	}

	struct NativeId {
#if KALSHI_USE_PTHREAD_TRYJOIN || KALSHI_USE_PTHREAD_EXIT_KEY
		pthread_t handle{};
#else
		std::thread::id id{};
#endif
		bool valid{false};

		[[nodiscard]] bool is_current_thread() const noexcept {
			if (!valid) {
				return false;
			}
#if KALSHI_USE_PTHREAD_TRYJOIN || KALSHI_USE_PTHREAD_EXIT_KEY
			return pthread_equal(handle, pthread_self()) != 0;
#else
			return id == std::this_thread::get_id();
#endif
		}
	};

	[[nodiscard]] NativeId native_id() const noexcept {
		if (!joinable()) {
			return {};
		}
#if KALSHI_USE_PTHREAD_TRYJOIN || KALSHI_USE_PTHREAD_EXIT_KEY
		return NativeId{handle_, true};
#else
		return NativeId{thread_.get_id(), true};
#endif
	}

	[[nodiscard]] bool try_join() noexcept {
		if (!joinable()) {
			return true;
		}
		if (is_current_thread()) {
			return false;
		}
#if KALSHI_USE_PTHREAD_TRYJOIN
		const int rc = pthread_tryjoin_np(handle_, nullptr);
		if (rc == 0) {
			joinable_ = false;
			handle_ = pthread_t{};
			return true;
		}
		return false;
#elif defined(_WIN32)
		return try_join_win32(thread_);
#else
		return false;
#endif
	}

	[[nodiscard]] bool has_exited() const noexcept {
#if KALSHI_USE_PTHREAD_EXIT_KEY
		return !joinable() || (exited_ && exited_->load(std::memory_order_acquire));
#else
		return !joinable();
#endif
	}

	[[nodiscard]] bool try_reap() noexcept {
#if KALSHI_USE_PTHREAD_EXIT_KEY
		if (!joinable()) {
			return true;
		}
		if (is_current_thread()) {
			return false;
		}
		if (exited_ && exited_->load(std::memory_order_acquire)) {
			detach();
			return !joinable_;
		}
		return false;
#else
		return try_join();
#endif
	}

	void join() {
		if (!joinable()) {
			throw std::system_error(std::make_error_code(std::errc::invalid_argument));
		}
		if (is_current_thread()) {
			throw std::system_error(std::make_error_code(std::errc::resource_deadlock_would_occur));
		}
#if KALSHI_USE_PTHREAD_TRYJOIN || KALSHI_USE_PTHREAD_EXIT_KEY
		const int rc = pthread_join(handle_, nullptr);
		if (rc != 0) {
			throw std::system_error(rc, std::generic_category(), "pthread_join failed");
		}
		joinable_ = false;
		handle_ = pthread_t{};
#if KALSHI_USE_PTHREAD_EXIT_KEY
		exited_.reset();
#endif
#else
		thread_.join();
#endif
	}

	void detach() noexcept {
		if (!joinable()) {
			return;
		}
#if KALSHI_USE_PTHREAD_TRYJOIN || KALSHI_USE_PTHREAD_EXIT_KEY
		(void)pthread_detach(handle_);
		joinable_ = false;
		handle_ = pthread_t{};
#if KALSHI_USE_PTHREAD_EXIT_KEY
		exited_.reset();
#endif
#else
		try {
			thread_.detach();
		} catch (...) { // NOLINT(bugprone-empty-catch): best-effort detach
		}
#endif
	}

private:
#if KALSHI_USE_PTHREAD_TRYJOIN
	struct StartData {
		std::function<void()> fn;
	};

	static void* start_routine(void* arg) noexcept {
		const std::unique_ptr<StartData> data(static_cast<StartData*>(arg));
		try {
			data->fn();
		} catch (...) {
			std::terminate();
		}
		return nullptr;
	}

	void move_from(WorkerThread&& other) noexcept {
		handle_ = other.handle_;
		joinable_ = other.joinable_;
		other.handle_ = pthread_t{};
		other.joinable_ = false;
	}

	pthread_t handle_{};
	bool joinable_{false};
#elif KALSHI_USE_PTHREAD_EXIT_KEY
	struct ExitSlot {
		std::shared_ptr<std::atomic<bool>> exited;
		pthread_key_t key{};
		int remaining_passes{0};
	};

	struct StartData {
		std::function<void()> fn;
		std::unique_ptr<ExitSlot> exit_slot;
	};

	struct ExitKey {
		pthread_key_t key{};
		bool valid{false};
	};

	static ExitKey exit_key() noexcept {
		static std::atomic<int> state{0}; // 0 = unset, 1 = creating, 2 = ready
		static pthread_key_t key{};
		if (state.load(std::memory_order_acquire) == 2) {
			return ExitKey{key, true};
		}
		for (;;) {
			int expected = 0;
			if (state.compare_exchange_strong(expected, 1, std::memory_order_acq_rel,
											  std::memory_order_acquire)) {
				pthread_key_t created{};
				if (pthread_key_create(&created, &WorkerThread::on_thread_exit) == 0) {
					key = created;
					state.store(2, std::memory_order_release);
					return ExitKey{created, true};
				}
				state.store(0, std::memory_order_release);
				return ExitKey{};
			}
			if (expected == 2) {
				return ExitKey{key, true};
			}
			std::this_thread::yield();
		}
	}

#ifdef PTHREAD_DESTRUCTOR_ITERATIONS
	static constexpr int kExtraExitPasses = PTHREAD_DESTRUCTOR_ITERATIONS > 1
												? (PTHREAD_DESTRUCTOR_ITERATIONS - 1)
												: 0;
#else
	static constexpr int kExtraExitPasses = 3;
#endif

	static void on_thread_exit(void* arg) noexcept {
		std::unique_ptr<ExitSlot> slot(static_cast<ExitSlot*>(arg));
		if (!slot) {
			return;
		}
		if (slot->remaining_passes > 0) {
			--slot->remaining_passes;
			if (pthread_setspecific(slot->key, slot.get()) == 0) {
				const ExitSlot* const transferred = slot.release();
				(void)transferred;
				return;
			}
		}
		if (slot->exited) {
			slot->exited->store(true, std::memory_order_release);
		}
	}

	static void* start_routine(void* arg) noexcept {
		std::unique_ptr<StartData> data(static_cast<StartData*>(arg));
		std::unique_ptr<ExitSlot> slot = std::move(data->exit_slot);
		if (slot && pthread_setspecific(slot->key, slot.get()) == 0) {
			const ExitSlot* const transferred = slot.release();
			(void)transferred;
		}
		std::function<void()> fn = std::move(data->fn);
		data.reset();
		try {
			fn();
		} catch (...) {
			std::terminate();
		}
		return nullptr;
	}

	void move_from(WorkerThread&& other) noexcept {
		handle_ = other.handle_;
		joinable_ = other.joinable_;
		exited_ = std::move(other.exited_);
		other.handle_ = pthread_t{};
		other.joinable_ = false;
	}

	pthread_t handle_{};
	bool joinable_{false};
	std::shared_ptr<std::atomic<bool>> exited_;
#else
	void move_from(WorkerThread&& other) noexcept { thread_ = std::move(other.thread_); }

#if defined(_WIN32)
	template <typename Thread>
	[[nodiscard]] static bool try_join_win32(Thread& thread) noexcept {
		if constexpr (std::is_convertible_v<typename Thread::native_handle_type, HANDLE>) {
			const DWORD wait_rc =
				WaitForSingleObject(static_cast<HANDLE>(thread.native_handle()), 0);
			if (wait_rc != WAIT_OBJECT_0) {
				return false;
			}
			try {
				thread.join();
				return true;
			} catch (...) { // NOLINT(bugprone-empty-catch): treat failed join as not yet reaped
				return false;
			}
		} else {
			return false;
		}
	}
#endif

	std::thread thread_;
#endif
};

/// Lazily joins exited workers on pthread exit-key targets so repeated
/// callback-driven replacements stay bounded while preserving exact joins.
class RetiredJoiner : public std::enable_shared_from_this<RetiredJoiner> {
public:
	explicit RetiredJoiner(std::size_t max_pending = kMaxRetiredWorkers) noexcept
		: max_pending_(max_pending) {}
	RetiredJoiner(const RetiredJoiner&) = delete;
	RetiredJoiner& operator=(const RetiredJoiner&) = delete;

	~RetiredJoiner() noexcept { shutdown_and_join(); }

	[[nodiscard]] bool enqueue(WorkerThread& worker) noexcept {
		if (!worker.joinable()) {
			return true;
		}
		try {
			const std::lock_guard lock(mutex_);
			if (stop_) {
				return false;
			}
			const std::size_t current_pending = queue_.size() + (joining_ ? 1U : 0U);
			if (current_pending >= max_pending_) {
				return false;
			}
			// Reserve before starting the joiner thread so OOM leaves worker untouched.
			queue_.reserve(queue_.size() + 1);
			if (!thread_.joinable()) {
				thread_ = WorkerThread([self = shared_from_this()]() mutable { self->run(); });
			}
			queue_.push_back(std::move(worker));
		} catch (...) { // NOLINT(bugprone-empty-catch): caller retains worker on failure
			return false;
		}
		cv_.notify_one();
		return true;
	}

	void wait_idle() {
		std::unique_lock lock(mutex_);
		idle_cv_.wait(lock, [this] { return queue_.empty() && !joining_; });
	}

	void shutdown_and_join() noexcept {
		WorkerThread worker;
		{
			const std::lock_guard lock(mutex_);
			stop_ = true;
			worker = std::move(thread_);
		}
		cv_.notify_all();
		if (!worker.joinable()) {
			return;
		}
		if (worker.is_current_thread()) {
			worker.detach();
			return;
		}
		try {
			worker.join();
		} catch (...) { // NOLINT(bugprone-empty-catch): best-effort teardown join
			worker.detach();
		}
	}

	[[nodiscard]] WorkerThread request_stop_and_take_thread() noexcept {
		WorkerThread worker;
		{
			const std::lock_guard lock(mutex_);
			stop_ = true;
			worker = std::move(thread_);
		}
		cv_.notify_all();
		return worker;
	}

	void request_stop() noexcept {
		{
			const std::lock_guard lock(mutex_);
			stop_ = true;
		}
		cv_.notify_all();
	}

	[[nodiscard]] bool try_reap_thread() noexcept {
		const std::lock_guard lock(mutex_);
		return !thread_.joinable() || thread_.try_reap();
	}

	[[nodiscard]] bool blocks_current_thread() const noexcept {
		const std::lock_guard lock(mutex_);
		if (thread_.is_current_thread() || (joining_ && joining_target_.is_current_thread())) {
			return true;
		}
		for (const WorkerThread& worker : queue_) {
			if (worker.is_current_thread()) {
				return true;
			}
		}
		return false;
	}

	void shutdown_for_exit() noexcept {
		WorkerThread worker;
		bool detach_joiner = false;
		{
			const std::lock_guard lock(mutex_);
			stop_ = true;
			std::size_t kept = 0;
			for (std::size_t i = 0; i < queue_.size(); ++i) {
				if (queue_[i].is_current_thread()) {
					queue_[i].detach();
				} else {
					if (kept != i) {
						queue_[kept] = std::move(queue_[i]);
					}
					++kept;
				}
			}
			while (queue_.size() > kept) {
				queue_.pop_back();
			}
			detach_joiner =
				thread_.is_current_thread() || (joining_ && joining_target_.is_current_thread());
			worker = std::move(thread_);
		}
		cv_.notify_all();
		if (!worker.joinable()) {
			return;
		}
		if (detach_joiner) {
			worker.detach();
			return;
		}
		try {
			worker.join();
		} catch (...) { // NOLINT(bugprone-empty-catch): best-effort exit join
			worker.detach();
		}
	}

	[[nodiscard]] std::size_t pending() const {
		const std::lock_guard lock(mutex_);
		return queue_.size() + (joining_ ? 1U : 0U);
	}

	[[nodiscard]] bool is_joining() const {
		const std::lock_guard lock(mutex_);
		return joining_;
	}

private:
	void run() noexcept {
		for (;;) {
			WorkerThread next;
			{
				std::unique_lock lock(mutex_);
				cv_.wait(lock, [this] { return stop_ || !queue_.empty(); });
				if (queue_.empty()) {
					idle_cv_.notify_all();
					return;
				}
				next = std::move(queue_.back());
				queue_.pop_back();
				joining_ = true;
				joining_target_ = next.native_id();
			}
			if (next.joinable()) {
				if (next.is_current_thread()) {
					next.detach();
				} else {
					try {
						next.join();
					} catch (...) { // NOLINT(bugprone-empty-catch): detach failing retired join
						next.detach();
					}
				}
			}
			{
				const std::lock_guard lock(mutex_);
				joining_ = false;
				joining_target_ = {};
				if (queue_.empty()) {
					idle_cv_.notify_all();
				}
			}
		}
	}

	mutable std::mutex mutex_;
	std::condition_variable cv_;
	std::condition_variable idle_cv_;
	std::vector<WorkerThread> queue_;
	WorkerThread thread_;
	WorkerThread::NativeId joining_target_{};
	std::size_t max_pending_{kMaxRetiredWorkers};
	bool stop_{false};
	bool joining_{false};
};

/// Network threads of clients destroyed from a network callback. Joining
/// between callbacks could deadlock, so adopt() only performs non-blocking
/// try_reap() checks with no background reaper thread. Each client holds a
/// shared_ptr acquired after OpenSSL initialization, and the singleton state
/// remains live through process exit so teardown can never touch a destroyed
/// pool handle.
class Orphans {
public:
	static std::shared_ptr<Orphans> shared() {
		struct State {
			std::mutex mutex;
			std::shared_ptr<Orphans> pool;
			bool exiting{false};
		};
		static State* const state = []() {
			std::unique_ptr<State> created = std::make_unique<State>();
			created->pool = std::make_shared<Orphans>();
			State* const raw = created.release();
			static struct ExitGuard {
				State* target;
				~ExitGuard() noexcept {
					std::shared_ptr<Orphans> pool;
					{
						const std::lock_guard lock(target->mutex);
						target->exiting = true;
						pool = std::move(target->pool);
					}
					try {
						if (pool) {
							(void)pool->reap(true);
						}
					} catch (...) { // NOLINT(bugprone-empty-catch): process exit has no caller
					}
				}
			} exit_guard{raw};
			(void)exit_guard;
			return raw;
		}();
		const std::lock_guard lock(state->mutex);
		return state->exiting ? std::shared_ptr<Orphans>{} : state->pool;
	}

	Orphans() = default;
	Orphans(const Orphans&) = delete;
	Orphans& operator=(const Orphans&) = delete;

	~Orphans() noexcept {
		try {
			(void)reap(true);
		} catch (...) { // NOLINT(bugprone-empty-catch): process exit has no caller
		}
	}

	void adopt(WorkerThread thread) noexcept {
		const bool incoming_reaped = !thread.joinable() || thread.try_reap();
		try {
			const std::lock_guard lock(mutex_);
			if (exiting_) {
				if (!incoming_reaped) {
					thread.detach();
				}
				return;
			}
			sweep_locked();
			if (!incoming_reaped) {
				orphans_.push_back(std::move(thread));
			}
		} catch (...) { // NOLINT(bugprone-empty-catch): detach rather than terminate on OOM
			if (thread.joinable()) {
				thread.detach();
			}
		}
	}

	void adopt_joiner(std::shared_ptr<RetiredJoiner> joiner) noexcept {
		if (!joiner) {
			return;
		}
		joiner->request_stop();
		if (joiner->try_reap_thread()) {
			return;
		}
		try {
			const std::lock_guard lock(mutex_);
			if (exiting_) {
				WorkerThread worker = joiner->request_stop_and_take_thread();
				if (worker.joinable()) {
					worker.detach();
				}
				return;
			}
			sweep_locked();
			joiners_.push_back(std::move(joiner));
		} catch (...) { // NOLINT(bugprone-empty-catch): detach rather than terminate on OOM
			if (joiner) {
				WorkerThread worker = joiner->request_stop_and_take_thread();
				if (worker.joinable()) {
					worker.detach();
				}
			}
		}
	}

	void try_reap() noexcept {
		try {
			const std::lock_guard lock(mutex_);
			sweep_locked();
		} catch (...) { // NOLINT(bugprone-empty-catch): best-effort non-blocking sweep
		}
	}

	/// Joins adopted threads and retired joiners except those blocking the
	/// calling thread. When mark_exiting is true, detaches the calling thread
	/// (or any joiner currently joining it) and stops accepting future joins
	/// once the queues drain.
	bool reap(bool mark_exiting = false) {
		bool joined_any = false;
		for (;;) {
			std::vector<WorkerThread> batch;
			std::vector<std::shared_ptr<RetiredJoiner>> joiner_batch;
			{
				const std::lock_guard lock(mutex_);
				if (orphans_.empty() && joiners_.empty()) {
					if (mark_exiting) {
						exiting_ = true;
					}
					return joined_any;
				}
				batch.swap(orphans_);
				joiner_batch.swap(joiners_);
			}
			std::vector<WorkerThread> self_threads;
			std::vector<std::shared_ptr<RetiredJoiner>> self_joiners;
			bool pass_joined = false;
			for (WorkerThread& worker : batch) {
				if (!worker.joinable()) {
					continue;
				}
				if (worker.is_current_thread()) {
					if (mark_exiting) {
						worker.detach();
					} else {
						self_threads.push_back(std::move(worker));
					}
				} else {
					try {
						worker.join();
						joined_any = true;
						pass_joined = true;
					} catch (...) { // NOLINT(bugprone-empty-catch): detach failing exit join
						worker.detach();
					}
				}
			}
			for (std::shared_ptr<RetiredJoiner>& joiner : joiner_batch) {
				if (!joiner) {
					continue;
				}
				if (mark_exiting) {
					joiner->shutdown_for_exit();
					joined_any = true;
					pass_joined = true;
				} else if (joiner->blocks_current_thread()) {
					self_joiners.push_back(std::move(joiner));
				} else {
					joiner->shutdown_and_join();
					joined_any = true;
					pass_joined = true;
				}
			}
			if (!self_threads.empty() || !self_joiners.empty()) {
				std::vector<std::shared_ptr<RetiredJoiner>> exiting_joiners;
				exiting_joiners.reserve(self_joiners.size());
				{
					const std::lock_guard lock(mutex_);
					for (WorkerThread& self_worker : self_threads) {
						if (exiting_) {
							self_worker.detach();
						} else {
							orphans_.push_back(std::move(self_worker));
						}
					}
					for (std::shared_ptr<RetiredJoiner>& self_joiner : self_joiners) {
						if (exiting_) {
							exiting_joiners.push_back(std::move(self_joiner));
						} else {
							joiners_.push_back(std::move(self_joiner));
						}
					}
				}
				for (std::shared_ptr<RetiredJoiner>& self_joiner : exiting_joiners) {
					self_joiner->shutdown_for_exit();
				}
				if (!pass_joined) {
					return joined_any;
				}
			}
		}
	}

	[[nodiscard]] std::size_t size() const {
		const std::lock_guard lock(mutex_);
		return orphans_.size() + joiners_.size();
	}

private:
	void sweep_locked() {
		std::size_t kept = 0;
		for (std::size_t i = 0; i < orphans_.size(); ++i) {
			if (!orphans_[i].try_reap()) {
				if (kept != i) {
					orphans_[kept] = std::move(orphans_[i]);
				}
				++kept;
			}
		}
		orphans_.resize(kept);
		std::size_t kept_joiners = 0;
		for (std::size_t i = 0; i < joiners_.size(); ++i) {
			if (joiners_[i] && !joiners_[i]->try_reap_thread()) {
				if (kept_joiners != i) {
					joiners_[kept_joiners] = std::move(joiners_[i]);
				}
				++kept_joiners;
			}
		}
		joiners_.resize(kept_joiners);
	}

	mutable std::mutex mutex_;
	std::vector<WorkerThread> orphans_;
	std::vector<std::shared_ptr<RetiredJoiner>> joiners_;
	bool exiting_{false};
};

} // namespace kalshi::detail
