#pragma once

#include <atomic>
#include <cstddef>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace kalshi::detail {

/// Network threads of clients destroyed from a network callback. Joining
/// between callbacks could deadlock, so each thread finishes on its own.
/// The worker sets a flag as its last step. Adopting another orphan joins
/// those already finished, so an app that keeps replacing its client from a
/// callback does not pile up unjoined threads. Joining the rest at the latest
/// from this object's destructor at exit keeps them from racing process
/// teardown. The destructor runs before OpenSSL's exit handler, which was
/// registered earlier.
class Orphans {
public:
	using Finished = std::shared_ptr<const std::atomic<bool>>;

	static Orphans& instance() {
		static Orphans orphans;
		return orphans;
	}

	Orphans() = default;
	Orphans(const Orphans&) = delete;
	Orphans& operator=(const Orphans&) = delete;

	~Orphans() {
		try {
			// Another service thread can destroy its own client and adopt itself
			// while we are joining an earlier orphan, so drain until empty.
			while (reap()) {
			}
		} catch (...) { // NOLINT(bugprone-empty-catch): process exit has no one to report to
		}
	}

	void adopt(std::thread thread, Finished finished) {
		std::vector<Orphan> done;
		{
			const std::lock_guard lock(mutex_);
			std::vector<Orphan> running;
			running.reserve(orphans_.size() + 1);
			for (Orphan& orphan : orphans_) {
				if (orphan.finished && orphan.finished->load(std::memory_order_acquire) &&
					orphan.thread.get_id() != std::this_thread::get_id()) {
					done.push_back(std::move(orphan));
				} else {
					running.push_back(std::move(orphan));
				}
			}
			running.push_back(Orphan{std::move(thread), std::move(finished)});
			orphans_.swap(running);
		}
		// Each of these has passed its last step, so joining returns at once.
		for (Orphan& orphan : done) {
			if (orphan.thread.joinable()) {
				orphan.thread.join();
			}
		}
	}

	/// Joins every adopted thread except the calling one. Returns true if any
	/// thread was joined.
	bool reap() {
		std::vector<Orphan> orphans;
		{
			const std::lock_guard lock(mutex_);
			orphans.swap(orphans_);
		}
		bool joined_any = false;
		for (Orphan& orphan : orphans) {
			if (orphan.thread.get_id() == std::this_thread::get_id()) {
				adopt(std::move(orphan.thread), std::move(orphan.finished));
			} else if (orphan.thread.joinable()) {
				orphan.thread.join();
				joined_any = true;
			}
		}
		return joined_any;
	}

	[[nodiscard]] std::size_t size() const {
		const std::lock_guard lock(mutex_);
		return orphans_.size();
	}

private:
	struct Orphan {
		std::thread thread;
		Finished finished;
	};

	mutable std::mutex mutex_;
	std::vector<Orphan> orphans_;
};

} // namespace kalshi::detail
