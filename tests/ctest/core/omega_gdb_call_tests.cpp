// SPDX-License-Identifier: GPL-3.0+

#include "OmegaGdbCall.h"

#include <gtest/gtest.h>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace
{
	struct TestResult
	{
		bool success = false;
		std::string reply;
	};

	// Wraps the real slot so a test can observe the exact moment the slot is
	// released, which is how the release-before-Finished ordering is checked
	// without any threading.
	class RecordingSlot
	{
	public:
		bool Release(const std::uint64_t call_id)
		{
			const bool released = m_slot.Release(call_id);
			if (released && m_on_release)
				m_on_release();
			return released;
		}

		std::uint64_t TryAcquire() { return m_slot.TryAcquire(); }
		std::uint64_t Active() const { return m_slot.Active(); }
		void SetOnRelease(std::function<void()> on_release) { m_on_release = std::move(on_release); }

	private:
		OmegaGdbCall::CallSlot m_slot;
		std::function<void()> m_on_release;
	};

	// Parks the completing thread inside Release() until the test lets it out.
	// While it is parked the call is stably mid-completion - the result is
	// published but the slot is still held - which is the exact window the
	// deadline and cancel races used to be decided in, and it is reached without
	// a single sleep or timing assumption.
	class GatedSlot
	{
	public:
		bool Release(const std::uint64_t call_id)
		{
			{
				std::unique_lock<std::mutex> lock(m_mutex);
				m_inside_release = true;
				m_entered.notify_all();
				m_open.wait(lock, [this] { return m_allowed; });
			}
			return m_slot.Release(call_id);
		}

		std::uint64_t TryAcquire() { return m_slot.TryAcquire(); }
		std::uint64_t Active() const { return m_slot.Active(); }

		// Returns once a completion is parked in Release(), i.e. once the call is
		// mid-completion and cannot advance until AllowRelease().
		void WaitUntilInsideRelease()
		{
			std::unique_lock<std::mutex> lock(m_mutex);
			m_entered.wait(lock, [this] { return m_inside_release; });
		}

		void AllowRelease()
		{
			{
				std::lock_guard<std::mutex> lock(m_mutex);
				m_allowed = true;
			}
			m_open.notify_all();
		}

		// PendingCall invokes this only while holding its own mutex after it has
		// observed Completing and immediately before it waits. Release() drops this
		// slot's mutex while parked, so the opposite lock order cannot deadlock.
		void OnCompletionWait()
		{
			{
				std::lock_guard<std::mutex> lock(m_mutex);
				m_inside_completion_wait = true;
			}
			m_completion_wait_entered.notify_all();
		}

		void WaitUntilCompletionWait()
		{
			std::unique_lock<std::mutex> lock(m_mutex);
			m_completion_wait_entered.wait(lock, [this] { return m_inside_completion_wait; });
		}

	private:
		OmegaGdbCall::CallSlot m_slot;
		mutable std::mutex m_mutex;
		std::condition_variable m_entered;
		std::condition_variable m_open;
		std::condition_variable m_completion_wait_entered;
		bool m_inside_release = false;
		bool m_allowed = false;
		bool m_inside_completion_wait = false;
	};

	// Any exceptional test exit after a worker starts first opens the gate and
	// then joins it, avoiding both a permanently parked worker and destruction of
	// a joinable std::thread.
	class GatedThreadCleanup
	{
	public:
		GatedThreadCleanup(GatedSlot& slot, std::thread& thread)
			: m_slot(slot)
			, m_thread(thread)
		{
		}

		~GatedThreadCleanup() { ReleaseAndJoin(); }

		GatedThreadCleanup(const GatedThreadCleanup&) = delete;
		GatedThreadCleanup& operator=(const GatedThreadCleanup&) = delete;

		void ReleaseAndJoin()
		{
			m_slot.AllowRelease();
			if (m_thread.joinable())
				m_thread.join();
		}

	private:
		GatedSlot& m_slot;
		std::thread& m_thread;
	};

	using Call = OmegaGdbCall::PendingCall<TestResult>;
	using GatedCall = OmegaGdbCall::PendingCall<TestResult, GatedSlot>;

	constexpr std::chrono::milliseconds NO_POLL{0};

	std::chrono::steady_clock::time_point ExpiredDeadline()
	{
		return std::chrono::steady_clock::now() - std::chrono::seconds(1);
	}

	bool NeverAbandoned()
	{
		return false;
	}
} // namespace

TEST(OmegaGdbCall, CallIdsStayMonotonicAcrossFailedAcquisitions)
{
	OmegaGdbCall::CallSlot slot;

	const std::uint64_t first = slot.TryAcquire();
	EXPECT_EQ(first, 1U);
	// The slot is single-flight, but a refused attempt still consumes an id so no
	// two calls can ever share one.
	EXPECT_EQ(slot.TryAcquire(), 0U);
	EXPECT_EQ(slot.Active(), first);

	EXPECT_TRUE(slot.Release(first));
	const std::uint64_t second = slot.TryAcquire();
	EXPECT_GT(second, first);
	EXPECT_EQ(second, 3U);
}

TEST(OmegaGdbCall, QueuedCancelReleasesTheSlotAndTheLateClosureDoesNothing)
{
	OmegaGdbCall::CallSlot slot;
	const std::uint64_t first_id = slot.TryAcquire();
	ASSERT_NE(first_id, 0U);
	Call abandoned(&slot, first_id);

	// The closure never reached the CPU thread, so the waiter owns the release.
	EXPECT_EQ(abandoned.Cancel(), OmegaGdbCall::CancelOutcome::ReleasedSlot);
	EXPECT_EQ(abandoned.State(), OmegaGdbCall::CallState::Cancelled);
	EXPECT_EQ(slot.Active(), 0U);

	const std::uint64_t second_id = slot.TryAcquire();
	ASSERT_NE(second_id, 0U);
	EXPECT_EQ(slot.Active(), second_id);

	// The abandoned closure finally runs. It must do no work, and its release is
	// keyed on its own id, so it cannot clear the newer call's claim.
	EXPECT_FALSE(abandoned.TryClaim());
	abandoned.Complete({true, "stale"});
	EXPECT_EQ(slot.Active(), second_id);
}

TEST(OmegaGdbCall, RunningCancelHoldsTheSlotUntilTheClosureReturns)
{
	OmegaGdbCall::CallSlot slot;
	const std::uint64_t running_id = slot.TryAcquire();
	ASSERT_NE(running_id, 0U);
	Call running(&slot, running_id);
	ASSERT_TRUE(running.TryClaim());

	EXPECT_EQ(running.Cancel(), OmegaGdbCall::CancelOutcome::CallbackOwnsSlot);
	EXPECT_EQ(running.State(), OmegaGdbCall::CallState::Cancelled);
	// The closure is still touching the session state, so no later request may
	// reach the CPU thread underneath it.
	EXPECT_EQ(slot.Active(), running_id);
	EXPECT_EQ(slot.TryAcquire(), 0U);

	running.Complete({true, "dropped"});
	EXPECT_EQ(slot.Active(), 0U);

	const std::uint64_t next_id = slot.TryAcquire();
	EXPECT_GT(next_id, running_id);
}

TEST(OmegaGdbCall, CancelledRunningCallDropsItsResultAndReleasesExactlyOnce)
{
	OmegaGdbCall::CallSlot slot;
	const std::uint64_t cancelled_id = slot.TryAcquire();
	ASSERT_NE(cancelled_id, 0U);
	Call cancelled(&slot, cancelled_id);
	ASSERT_TRUE(cancelled.TryClaim());
	ASSERT_EQ(cancelled.Cancel(), OmegaGdbCall::CancelOutcome::CallbackOwnsSlot);

	cancelled.Complete({true, "unwanted"});
	EXPECT_EQ(cancelled.State(), OmegaGdbCall::CallState::Cancelled);
	const TestResult dropped = cancelled.TakeResult();
	EXPECT_FALSE(dropped.success);
	EXPECT_TRUE(dropped.reply.empty());

	// A second completion must not release the slot a newer call now owns.
	const std::uint64_t next_id = slot.TryAcquire();
	ASSERT_NE(next_id, 0U);
	cancelled.Complete({true, "unwanted again"});
	EXPECT_EQ(slot.Active(), next_id);
}

TEST(OmegaGdbCall, CompletionReleasesTheSlotBeforeExposingFinished)
{
	RecordingSlot slot;
	const std::uint64_t call_id = slot.TryAcquire();
	ASSERT_NE(call_id, 0U);
	OmegaGdbCall::PendingCall<TestResult, RecordingSlot> call(&slot, call_id);
	ASSERT_TRUE(call.TryClaim());

	OmegaGdbCall::CallState state_at_release = OmegaGdbCall::CallState::Queued;
	int releases = 0;
	slot.SetOnRelease([&] {
		releases++;
		state_at_release = call.State();
	});

	call.Complete({true, "OK"});

	// The waiter issues its next request the instant it sees Finished, so the
	// slot has to be free by then.
	EXPECT_EQ(releases, 1);
	// Completing, not Running: the result and the win are already committed at
	// this point, and only the slot hand-back is outstanding.
	EXPECT_EQ(state_at_release, OmegaGdbCall::CallState::Completing);
	EXPECT_EQ(call.State(), OmegaGdbCall::CallState::Finished);
	EXPECT_EQ(slot.Active(), 0U);
}

TEST(OmegaGdbCall, CompletionWinsARaceWithTheDeadline)
{
	OmegaGdbCall::CallSlot slot;
	const std::uint64_t call_id = slot.TryAcquire();
	ASSERT_NE(call_id, 0U);
	Call call(&slot, call_id);
	ASSERT_TRUE(call.TryClaim());
	call.Complete({true, "S05"});

	// An expired deadline must not discard a result that already landed.
	EXPECT_TRUE(call.WaitForResult(ExpiredDeadline(), NO_POLL, &NeverAbandoned));
	EXPECT_EQ(call.Cancel(), OmegaGdbCall::CancelOutcome::AlreadyFinished);
	EXPECT_EQ(call.State(), OmegaGdbCall::CallState::Finished);

	const TestResult result = call.TakeResult();
	EXPECT_TRUE(result.success);
	EXPECT_EQ(result.reply, "S05");
	EXPECT_EQ(slot.Active(), 0U);
}

TEST(OmegaGdbCall, AbandonedWaitGivesUpWithoutWaitingForTheDeadline)
{
	OmegaGdbCall::CallSlot slot;
	const std::uint64_t call_id = slot.TryAcquire();
	ASSERT_NE(call_id, 0U);
	Call call(&slot, call_id);

	// Stands in for a stop request or a generation bump arriving mid-wait.
	bool abandoned = true;
	const auto far_deadline = std::chrono::steady_clock::now() + std::chrono::hours(1);
	EXPECT_FALSE(call.WaitForResult(far_deadline, NO_POLL, [&] { return abandoned; }));
	EXPECT_EQ(call.State(), OmegaGdbCall::CallState::Queued);

	EXPECT_EQ(call.Cancel(), OmegaGdbCall::CancelOutcome::ReleasedSlot);
	EXPECT_EQ(slot.Active(), 0U);
	abandoned = false;
}

TEST(OmegaGdbCall, CompletionInFlightKeepsTheSlotUntilTheHandBackFinishes)
{
	GatedSlot slot;
	const std::uint64_t call_id = slot.TryAcquire();
	ASSERT_NE(call_id, 0U);
	GatedCall call(&slot, call_id);
	ASSERT_TRUE(call.TryClaim());

	std::thread cpu([&] { call.Complete({true, "S05"}); });
	GatedThreadCleanup cpu_cleanup(slot, cpu);
	slot.WaitUntilInsideRelease();

	// The CPU thread cannot leave Release(), so this is a stable observation and
	// not a snapshot of a race: the call is committed to completing, and the slot
	// is still its own.
	EXPECT_EQ(call.State(), OmegaGdbCall::CallState::Completing);
	EXPECT_EQ(slot.Active(), call_id);
	EXPECT_EQ(slot.TryAcquire(), 0U);

	cpu_cleanup.ReleaseAndJoin();

	EXPECT_EQ(call.State(), OmegaGdbCall::CallState::Finished);
	EXPECT_EQ(slot.Active(), 0U);
	EXPECT_EQ(call.TakeResult().reply, "S05");
}

TEST(OmegaGdbCall, WaitForResultDoesNotAbandonACompletionInFlight)
{
	GatedSlot slot;
	const std::uint64_t call_id = slot.TryAcquire();
	ASSERT_NE(call_id, 0U);
	GatedCall call(&slot, call_id);
	ASSERT_TRUE(call.TryClaim());

	std::thread cpu([&] { call.Complete({true, "S05"}); });
	GatedThreadCleanup cpu_cleanup(slot, cpu);
	slot.WaitUntilInsideRelease();

	// Both give-up reasons fire at once: the deadline is long gone and the socket
	// thread reports the session abandoned. Completion already won, so the waiter
	// still has to come back with the result.
	bool finished = false;
	std::thread waiter([&] {
		finished = call.WaitForResult(ExpiredDeadline(), NO_POLL, [] { return true; });
	});
	GatedThreadCleanup waiter_cleanup(slot, waiter);

	// The waiter holds the call mutex, has observed Completing, and is about to
	// enter its predicate wait. Opening the release gate cannot let the CPU thread
	// reach Finished until that wait drops the call mutex.
	slot.WaitUntilCompletionWait();
	waiter_cleanup.ReleaseAndJoin();
	cpu_cleanup.ReleaseAndJoin();

	EXPECT_TRUE(finished);
	EXPECT_EQ(call.State(), OmegaGdbCall::CallState::Finished);
	EXPECT_EQ(slot.Active(), 0U);
	EXPECT_EQ(call.TakeResult().reply, "S05");
}

TEST(OmegaGdbCall, CancelDuringCompletionReportsFinishedOnlyAfterTheSlotIsFree)
{
	GatedSlot slot;
	const std::uint64_t call_id = slot.TryAcquire();
	ASSERT_NE(call_id, 0U);
	GatedCall call(&slot, call_id);
	ASSERT_TRUE(call.TryClaim());

	std::thread cpu([&] { call.Complete({true, "S05"}); });
	GatedThreadCleanup cpu_cleanup(slot, cpu);
	slot.WaitUntilInsideRelease();

	// A cancel that lands in the completion window must not be able to answer
	// CallbackOwnsSlot and make the caller abort a call that already succeeded,
	// nor return before the slot it is about to reuse is back.
	auto outcome = OmegaGdbCall::CancelOutcome::ReleasedSlot;
	std::uint64_t active_when_cancel_returned = call_id;
	std::thread waiter([&] {
		outcome = call.Cancel();
		active_when_cancel_returned = slot.Active();
	});
	GatedThreadCleanup waiter_cleanup(slot, waiter);

	slot.WaitUntilCompletionWait();
	waiter_cleanup.ReleaseAndJoin();
	cpu_cleanup.ReleaseAndJoin();

	EXPECT_EQ(outcome, OmegaGdbCall::CancelOutcome::AlreadyFinished);
	EXPECT_EQ(active_when_cancel_returned, 0U);
	EXPECT_EQ(call.State(), OmegaGdbCall::CallState::Finished);
	EXPECT_EQ(call.TakeResult().reply, "S05");
}

TEST(OmegaGdbCall, StaleQueuedClosureCannotDisturbASessionStartedAfterIt)
{
	OmegaGdbCall::CallSlot slot;

	// Previous session: the request timed out and the closure never ran.
	const std::uint64_t stale_id = slot.TryAcquire();
	ASSERT_NE(stale_id, 0U);
	Call stale(&slot, stale_id);
	ASSERT_EQ(stale.Cancel(), OmegaGdbCall::CancelOutcome::ReleasedSlot);
	ASSERT_EQ(slot.Active(), 0U);

	// New session: a fresh call is running on the CPU thread.
	const std::uint64_t fresh_id = slot.TryAcquire();
	ASSERT_NE(fresh_id, 0U);
	Call fresh(&slot, fresh_id);
	ASSERT_TRUE(fresh.TryClaim());

	// The event loop finally drains the stale closure.
	EXPECT_FALSE(stale.TryClaim());
	EXPECT_FALSE(slot.Release(stale_id));
	EXPECT_EQ(slot.Active(), fresh_id);

	fresh.Complete({true, "OK"});
	EXPECT_EQ(fresh.State(), OmegaGdbCall::CallState::Finished);
	EXPECT_EQ(fresh.TakeResult().reply, "OK");
	EXPECT_EQ(slot.Active(), 0U);
}
