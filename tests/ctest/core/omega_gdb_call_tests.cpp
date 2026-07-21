// SPDX-License-Identifier: GPL-3.0+

#include "OmegaGdbCall.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <string>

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

	using Call = OmegaGdbCall::PendingCall<TestResult>;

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
	EXPECT_EQ(state_at_release, OmegaGdbCall::CallState::Running);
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
