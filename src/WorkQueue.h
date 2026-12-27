#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <map>
#include <mutex>
#include <utility>
#include <vector>

namespace Core
{
	// Event producers may hold engine locks. Never call game/F4SE APIs, run
	// callbacks, or acquire inventory locks while this queue's mutex is held.
	class WorkQueue
	{
	public:
		enum Flags : unsigned
		{
			kRefresh = 1,
			kWorld = 2,
			kScanActors = 4,
			kScanVendors = 8,
			kVisual = 16
		};

		using Clock = std::chrono::steady_clock;
		static constexpr unsigned kMaxVisualChecks = 8;

		struct Request
		{
			std::uint32_t id{};
			unsigned flags{};
			std::uint64_t generation{};
			std::map<std::uint32_t, std::uint32_t> sales;
			unsigned visualCheck{};
		};

		static std::uint32_t AddCount(std::uint32_t a, std::uint32_t b)
		{
			const auto max = std::numeric_limits<std::uint32_t>::max();
			return b > max - a ? max : a + b;
		}

		void Enqueue(std::uint32_t id, unsigned flags = kRefresh,
			std::uint32_t soldArmor = 0, std::uint32_t count = 0)
		{
			// ID zero is reserved for the two rescan requests.
			if (!id && !(flags & (kScanActors | kScanVendors))) {
				return;
			}
			std::lock_guard lock{ mutex_ };
			delayed_.erase(id);
			auto& request = GetOrInsert(id);
			request.visualCheck = 0;
			request.flags |= flags;
			if (soldArmor && count) {
				request.sales[soldArmor] = AddCount(request.sales[soldArmor], count);
			}
		}

		// Rescan expansion must not enqueue IDs into a different save session.
		void EnqueueCurrent(std::uint64_t generation, std::uint32_t id)
		{
			std::lock_guard lock{ mutex_ };
			if (id && !paused_ && generation == generation_) {
				delayed_.erase(id);
				auto& request = GetOrInsert(id);
				request.flags |= kRefresh;
				request.visualCheck = 0;
			}
		}

		// Only IDs cross frames. A fresh event supersedes an old visual check.
		bool CheckLater(const Request& work, Clock::time_point now = Clock::now(), bool awaitInventory = false)
		{
			std::lock_guard lock{ mutex_ };
			if (paused_ || work.generation != generation_ || pending_.contains(work.id)) {
				return true;
			}
			if (work.visualCheck >= kMaxVisualChecks) {
				return false;
			}
			const unsigned shift = work.visualCheck < 3 ? work.visualCheck : 3;
			delayed_[work.id] = { now + std::chrono::milliseconds(100u << shift),
				work.visualCheck + 1, (work.flags & kWorld) | (awaitInventory ? kRefresh : kVisual) };
			return true;
		}

		std::vector<Request> Take(std::size_t limit, Clock::time_point now = Clock::now())
		{
			std::vector<Request> batch;
			std::lock_guard lock{ mutex_ };
			if (paused_) {
				return batch;
			}
			for (auto it = delayed_.begin(); it != delayed_.end();) {
				if (it->second.due > now) {
					++it;
					continue;
				}
				auto& request = GetOrInsert(it->first);
				request.flags = it->second.flags;
				request.visualCheck = it->second.attempt;
				it = delayed_.erase(it);
			}
			batch.reserve(limit < order_.size() ? limit : order_.size());
			while (!order_.empty() && batch.size() < limit) {
				const auto id = order_.front();
				auto it = pending_.find(id);
				batch.push_back(std::move(it->second));
				pending_.erase(it);
				order_.pop_front();
			}
			return batch;
		}

		// Retries go to the tail (or merge into a newer pending event).
		// A batch is taken only once per pump; a busy item cannot spin.
		void Retry(Request request)
		{
			std::lock_guard lock{ mutex_ };
			if (request.generation != generation_) {
				return;
			}
			auto& pending = GetOrInsert(request.id);
			if (!pending.flags) {
				pending.visualCheck = request.visualCheck;
			}
			pending.flags |= request.flags;
			for (const auto& [armor, count] : request.sales) {
				pending.sales[armor] = AddCount(pending.sales[armor], count);
			}
		}

		bool IsCurrent(std::uint64_t generation) const
		{
			std::lock_guard lock{ mutex_ };
			return !paused_ && generation == generation_;
		}

		// Reset at save transitions. Events for the new session may be
		// collected while paused, but no engine work is performed yet.
		void Reset()
		{
			std::lock_guard lock{ mutex_ };
			++generation_;
			paused_ = true;
			pending_.clear();
			delayed_.clear();
			order_.clear();
		}

		void Resume()
		{
			std::lock_guard lock{ mutex_ };
			paused_ = false;
		}

	private:
		Request& GetOrInsert(std::uint32_t id)
		{
			auto [it, inserted] = pending_.try_emplace(id, Request{ id, 0, generation_, {} });
			if (inserted) {
				order_.push_back(id);
			}
			return it->second;
		}

		struct Delayed
		{
			Clock::time_point due;
			unsigned attempt, flags;
		};
		std::map<std::uint32_t, Delayed> delayed_;
		mutable std::mutex mutex_;
		std::deque<std::uint32_t> order_;
		std::map<std::uint32_t, Request> pending_;
		std::uint64_t generation_{};
		bool paused_{ true };
	};

	// Unlike BSAutoRead/WriteLock, this never waits for another engine thread.
	// A failed attempt owns nothing and must not call unlock.
	template <class Mutex, bool Write>
	class TryInventoryLock
	{
	public:
		explicit TryInventoryLock(Mutex& mutex) :
			mutex_(mutex), owns_(Write ? mutex_.try_lock_write() : mutex_.try_lock_read())
		{}

		~TryInventoryLock()
		{
			if (owns_) {
				if constexpr (Write) {
					mutex_.unlock_write();
				} else {
					mutex_.unlock_read();
				}
			}
		}

		TryInventoryLock(const TryInventoryLock&) = delete;
		TryInventoryLock& operator=(const TryInventoryLock&) = delete;
		explicit operator bool() const { return owns_; }

	private:
		Mutex& mutex_;
		bool owns_;
	};
}
