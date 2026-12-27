#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace kalshi::detail {

/// Network threads of clients destroyed from a network callback. Joining
/// between callbacks could deadlock, so each thread finishes on its own and
/// is handed to a dedicated reaper thread. Neither callbacks nor callers block
/// waiting for another worker inside adopt(). Joining the rest at the latest
/// from this object's destructor at exit keeps them from racing process
/// teardown. The destructor runs before OpenSSL's exit handler, which was
/// registered earlier.
class Orphans {
public:
	class Signal {
	public:
		Signal() = default;
		Signal(const Signal&) = delete;
		Signal& operator=(const Signal&) = delete;

		void mark_finished() noexcept {
			done_.store(true, std::memory_order_release);
			try {
				std::shared_ptr<Wake> target;
				{
					const std::lock_guard lock(mutex_);
					target = wake_.lock();
				}
				if (target) {
					const std::lock_guard wake_lock(target->mutex);
					target->cv.notify_all();
				}
			} catch (...) { // NOLINT(bugprone-empty-catch): called from thread_local destructor
			}
		}

		[[nodiscard]] bool is_done() const noexcept {
			return done_.load(std::memory_order_acquire);
		}

	private:
		friend class Orphans;

		struct Wake {
			std::mutex mutex;
			std::condition_variable cv;
		};

		void attach(const std::shared_ptr<Wake>& target) noexcept {
			try {
				const std::lock_guard lock(mutex_);
				wake_ = target;
			} catch (...) { // NOLINT(bugprone-empty-catch): best-effort wakeup attachment
			}
		}

		std::atomic<bool> done_{false};
		std::mutex mutex_;
		std::weak_ptr<Wake> wake_;
	};

	using Finished = std::shared_ptr<Signal>;

	static Orphans& instance() {
		static Orphans orphans;
		return orphans;
	}

	Orphans() = default;
	Orphans(const Orphans&) = delete;
	Orphans& operator=(const Orphans&) = delete;

	~Orphans() {
		try {
			std::thread reaper;
			{
				const std::lock_guard lock(state_->wake->mutex);
				state_->shutdown = true;
				state_->wake->cv.notify_all();
				reaper = std::move(reaper_);
			}
			if (reaper.joinable()) {
				reaper.join();
			}
			(void)drain_inline();
		} catch (...) { // NOLINT(bugprone-empty-catch): process exit has no one to report to
		}
	}

	void adopt(std::thread thread, Finished finished) {
		if (!thread.joinable()) {
			return;
		}
		if (finished) {
			finished->attach(state_->wake);
		}
		const std::lock_guard lock(state_->wake->mutex);
		state_->orphans.push_back(Orphan{std::move(thread), std::move(finished)});
		if (!state_->reaper_active && !state_->shutdown) {
			try {
				reaper_ = std::thread(&Orphans::reaper_loop, state_);
				state_->reaper_active = true;
			} catch (...) { // NOLINT(bugprone-empty-catch): ~Orphans() drains inline on failure
			}
		}
		state_->wake->cv.notify_all();
	}

	/// Waits until every currently adopted thread has been joined. Returns true
	/// if any thread was present to join.
	bool reap() {
		std::unique_lock lock(state_->wake->mutex);
		if (state_->orphans.empty() && state_->joining == 0) {
			return false;
		}
		if (state_->reaper_active) {
			++state_->reap_waiters;
			state_->wake->cv.notify_all();
			state_->drained.wait(lock, [this] {
				return (state_->orphans.empty() && state_->joining == 0) || !state_->reaper_active;
			});
			--state_->reap_waiters;
			if (state_->orphans.empty() && state_->joining == 0) {
				return true;
			}
		}
		lock.unlock();
		return drain_inline();
	}

	[[nodiscard]] std::size_t size() const {
		const std::lock_guard lock(state_->wake->mutex);
		return state_->orphans.size() + state_->joining;
	}

private:
	struct Orphan {
		std::thread thread;
		Finished finished;
	};

	struct State {
		std::shared_ptr<Signal::Wake> wake{std::make_shared<Signal::Wake>()};
		std::condition_variable drained;
		std::vector<Orphan> orphans;
		std::size_t joining{0};
		std::size_t reap_waiters{0};
		bool reaper_active{false};
		bool shutdown{false};
	};

	static void reaper_loop(const std::shared_ptr<State>& state) {
		std::unique_lock lock(state->wake->mutex);
		for (;;) {
			std::size_t index = state->orphans.size();
			for (std::size_t i = 0; i < state->orphans.size(); ++i) {
				const Orphan& orphan = state->orphans[i];
				if (!orphan.finished || orphan.finished->is_done()) {
					index = i;
					break;
				}
			}
			if (index == state->orphans.size() && (state->shutdown || state->reap_waiters > 0) &&
				!state->orphans.empty()) {
				index = 0;
			}
			if (index == state->orphans.size()) {
				if (state->shutdown) {
					state->reaper_active = false;
					state->drained.notify_all();
					return;
				}
				if (state->orphans.empty() && state->joining == 0) {
					state->drained.notify_all();
				}
				state->wake->cv.wait(lock);
				continue;
			}
			Orphan next = std::move(state->orphans[index]);
			state->orphans.erase(state->orphans.begin() + static_cast<std::ptrdiff_t>(index));
			++state->joining;
			lock.unlock();
			try {
				if (next.thread.joinable()) {
					next.thread.join();
				}
			} catch (...) { // NOLINT(bugprone-empty-catch): continue reaping remaining orphans
			}
			lock.lock();
			--state->joining;
			if (state->orphans.empty() && state->joining == 0) {
				state->drained.notify_all();
			}
		}
	}

	bool drain_inline() {
		bool joined_any = false;
		for (;;) {
			Orphan next;
			{
				const std::lock_guard lock(state_->wake->mutex);
				if (state_->orphans.empty()) {
					return joined_any;
				}
				next = std::move(state_->orphans.front());
				state_->orphans.erase(state_->orphans.begin());
			}
			if (next.thread.joinable()) {
				if (next.thread.get_id() == std::this_thread::get_id()) {
					next.thread.detach();
				} else {
					next.thread.join();
					joined_any = true;
				}
			}
		}
	}

	std::shared_ptr<State> state_{std::make_shared<State>()};
	std::thread reaper_;
};

} // namespace kalshi::detail
