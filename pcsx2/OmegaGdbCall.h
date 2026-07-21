// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <utility>

// Single-flight bookkeeping for the Omega GDB endpoint's socket-thread to
// CPU-thread requests. Deliberately free of PCSX2, Qt and socket dependencies so
// the ownership rules below can be exercised directly from core_test.
namespace OmegaGdbCall
{
	// A monotonic register naming the one call that currently owns the CPU
	// thread. Ids are never reused, so a release keyed on an id that is no longer
	// current is a no-op rather than a hand-off of a newer call's claim.
	class CallSlot
	{
	public:
		// Returns the acquired call id, or 0 when another call still owns the
		// slot. The id is consumed either way, which keeps ids monotonic.
		std::uint64_t TryAcquire()
		{
			const std::uint64_t call_id = m_next.fetch_add(1, std::memory_order_acq_rel) + 1;
			std::uint64_t idle = 0;
			if (!m_active.compare_exchange_strong(idle, call_id, std::memory_order_acq_rel))
				return 0;
			return call_id;
		}

		// Returns true when this call performed the release.
		bool Release(const std::uint64_t call_id)
		{
			std::uint64_t owner = call_id;
			return m_active.compare_exchange_strong(owner, 0, std::memory_order_acq_rel);
		}

		std::uint64_t Active() const { return m_active.load(std::memory_order_acquire); }

	private:
		std::atomic<std::uint64_t> m_next{0};
		std::atomic<std::uint64_t> m_active{0};
	};

	enum class CallState
	{
		// Posted to the CPU thread and not yet claimed by it.
		Queued,
		// Claimed by the CPU-thread closure, which now owns the slot.
		Running,
		// Abandoned by the waiter. Whatever the closure produces is dropped.
		Cancelled,
		// Completed normally: the result is readable and the slot is already free.
		Finished,
	};

	// What the caller of Cancel() must do about the slot.
	enum class CancelOutcome
	{
		// The cancel won Queued -> Cancelled, so it released the slot itself.
		ReleasedSlot,
		// The waiter must not release. Either the closure is running and keeps the
		// slot until it returns, or the slot has already been released once.
		CallbackOwnsSlot,
		// The closure completed first: the result is readable and the slot is free.
		AlreadyFinished,
	};

	// One socket-thread request and its CPU-thread closure. Exactly one side ever
	// releases the slot:
	//   * cancelled while queued  - the waiter releases and the closure does no
	//     work, because by the time it runs the slot can belong to a newer call;
	//   * cancelled while running - the closure keeps the slot until it returns,
	//     then drops its result and releases;
	//   * completed               - the closure publishes the result, releases the
	//     slot, and only then exposes the call as finished.
	template <typename Result, typename Slot = CallSlot>
	class PendingCall
	{
	public:
		PendingCall(Slot* slot, const std::uint64_t call_id)
			: m_slot(slot)
			, m_call_id(call_id)
		{
		}

		PendingCall(const PendingCall&) = delete;
		PendingCall& operator=(const PendingCall&) = delete;

		std::uint64_t CallId() const { return m_call_id; }

		CallState State() const
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			return m_state;
		}

		// CPU thread, before the closure looks at anything else. A closure that
		// loses this claim was cancelled while queued: it must do no work and must
		// not touch the slot.
		bool TryClaim()
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			if (m_state != CallState::Queued)
				return false;
			m_state = CallState::Running;
			return true;
		}

		// CPU thread, once a claimed closure has produced its result.
		void Complete(Result result)
		{
			{
				std::lock_guard<std::mutex> lock(m_mutex);
				// Only a claimed call owns the slot, so only a claimed call may
				// release it. Anything else here would be a second completion.
				if (m_state != CallState::Running && m_state != CallState::Cancelled)
					return;
				// A call cancelled while running has no waiter left to read the
				// result, so keeping it would only confuse the next request.
				if (m_state == CallState::Running)
					m_result = std::move(result);
			}

			// Release before exposing Finished: the waiter returns the moment it
			// sees Finished and may immediately issue its next request, which has
			// to find the slot free.
			m_slot->Release(m_call_id);

			{
				std::lock_guard<std::mutex> lock(m_mutex);
				if (m_state == CallState::Running)
					m_state = CallState::Finished;
			}
			m_cv.notify_all();
		}

		// Waiter thread, once per call, after it has given up waiting.
		CancelOutcome Cancel()
		{
			{
				std::lock_guard<std::mutex> lock(m_mutex);
				if (m_state == CallState::Finished)
					return CancelOutcome::AlreadyFinished;
				const bool claimed = (m_state != CallState::Queued);
				m_state = CallState::Cancelled;
				if (claimed)
					return CancelOutcome::CallbackOwnsSlot;
			}

			// Only a call still sitting in the queue can be released from here:
			// nothing on the CPU thread has claimed it, and nothing now will.
			m_slot->Release(m_call_id);
			return CancelOutcome::ReleasedSlot;
		}

		// Waiter thread. Returns true once the call is finished. `abandoned` is
		// polled every `poll` because the flags it reads are published outside this
		// call's condition variable.
		template <typename Abandoned>
		bool WaitForResult(const std::chrono::steady_clock::time_point deadline,
			const std::chrono::milliseconds poll, Abandoned abandoned)
		{
			for (;;)
			{
				const bool give_up = abandoned() || std::chrono::steady_clock::now() >= deadline;

				std::unique_lock<std::mutex> lock(m_mutex);
				// Checked after `give_up` so a completion that lands together with
				// the deadline still wins.
				if (m_state == CallState::Finished)
					return true;
				if (give_up)
					return false;
				m_cv.wait_for(lock, poll);
			}
		}

		// Waiter thread, valid once the call was reported finished.
		Result TakeResult()
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			return std::move(m_result);
		}

	private:
		mutable std::mutex m_mutex;
		std::condition_variable m_cv;
		Slot* m_slot = nullptr;
		std::uint64_t m_call_id = 0;
		CallState m_state = CallState::Queued;
		Result m_result{};
	};
} // namespace OmegaGdbCall
