// SPDX-License-Identifier: GPL-3.0+

#include "OmegaGdbLink.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{
	// Stands in for a descriptor number. The host reissues these, which is the
	// whole reason a generation has to travel with one.
	using Handle = int;
	constexpr Handle NO_HANDLE = -1;

	class FakeTransport
	{
	public:
		void Shutdown(const Handle handle) { m_shutdowns.push_back(handle); }
		void Close(const Handle handle) { m_closes.push_back(handle); }

		const std::vector<Handle>& Shutdowns() const { return m_shutdowns; }
		const std::vector<Handle>& Closes() const { return m_closes; }

	private:
		std::vector<Handle> m_shutdowns;
		std::vector<Handle> m_closes;
	};

	// Records every write attempt so a test can prove that no attempt was made
	// after the session was invalidated.
	class FakeWriter
	{
	public:
		void QueueSent(const std::size_t bytes) { m_script.push_back({OmegaGdbLink::SendStatus::Sent, bytes}); }
		void QueueInterrupted() { m_script.push_back({OmegaGdbLink::SendStatus::Interrupted, 0}); }
		void QueueFailed() { m_script.push_back({OmegaGdbLink::SendStatus::Failed, 0}); }

		OmegaGdbLink::SendOutcome operator()(const char* bytes, const std::size_t size)
		{
			m_attempts.push_back(std::string(bytes, size));
			if (m_step >= m_script.size())
				return {OmegaGdbLink::SendStatus::Failed, 0};

			const OmegaGdbLink::SendOutcome outcome = m_script[m_step++];
			if (m_on_attempt)
				m_on_attempt(m_attempts.size());
			return outcome;
		}

		void SetOnAttempt(std::function<void(std::size_t)> on_attempt) { m_on_attempt = std::move(on_attempt); }

		// Exactly what was offered to the transport on each attempt, so a test can
		// assert both where a retry resumed and that no attempt happened at all.
		const std::vector<std::string>& Attempts() const { return m_attempts; }

	private:
		std::vector<OmegaGdbLink::SendOutcome> m_script;
		std::vector<std::string> m_attempts;
		std::function<void(std::size_t)> m_on_attempt;
		std::size_t m_step = 0;
	};

	bool AlwaysCurrent()
	{
		return true;
	}
} // namespace

TEST(OmegaGdbLink, ShutdownRequestNeverClosesThePublishedClient)
{
	FakeTransport transport;
	auto shutdown = [&transport](const Handle handle) { transport.Shutdown(handle); };
	OmegaGdbLink::ClientRegistry<Handle, decltype(shutdown)> clients{NO_HANDLE, shutdown};

	clients.Publish(7, 1);
	EXPECT_TRUE(clients.RequestShutdown(1));

	// The requester unblocks the socket thread's I/O and stops there. Freeing the
	// descriptor number is the socket thread's job alone.
	EXPECT_EQ(transport.Shutdowns(), std::vector<Handle>{7});
	EXPECT_TRUE(transport.Closes().empty());
	EXPECT_TRUE(clients.IsPublished());
	EXPECT_EQ(clients.PublishedGeneration(), 1U);
}

TEST(OmegaGdbLink, StaleGenerationCannotReachAClientReusingTheSameHandleNumber)
{
	FakeTransport transport;
	auto shutdown = [&transport](const Handle handle) { transport.Shutdown(handle); };
	OmegaGdbLink::ClientRegistry<Handle, decltype(shutdown)> clients{NO_HANDLE, shutdown};

	clients.Publish(7, 1);
	transport.Close(clients.Retire());

	// The host hands the same descriptor number back out for the next client.
	clients.Publish(7, 2);

	// A request left over from the first session names generation 1, and must not
	// touch the second session even though the numbers match.
	EXPECT_FALSE(clients.RequestShutdown(1));
	EXPECT_TRUE(transport.Shutdowns().empty());

	EXPECT_TRUE(clients.RequestShutdown(2));
	EXPECT_EQ(transport.Shutdowns(), std::vector<Handle>{7});
}

TEST(OmegaGdbLink, RetirementSerializesEveryLaterShutdownRequestOut)
{
	FakeTransport transport;
	auto shutdown = [&transport](const Handle handle) { transport.Shutdown(handle); };
	OmegaGdbLink::ClientRegistry<Handle, decltype(shutdown)> clients{NO_HANDLE, shutdown};

	clients.Publish(9, 4);
	EXPECT_EQ(clients.Retire(), 9);
	EXPECT_FALSE(clients.IsPublished());

	// Once retired, nothing can name the handle again, which is what makes the
	// close the socket thread performs next safe.
	EXPECT_FALSE(clients.RequestShutdown(4));
	EXPECT_FALSE(clients.RequestShutdown(0));
	EXPECT_TRUE(transport.Shutdowns().empty());

	transport.Close(9);
	EXPECT_EQ(transport.Closes(), std::vector<Handle>{9});
}

TEST(OmegaGdbLink, RapidReplacementNeverPublishesTwoClientsAtOnce)
{
	FakeTransport transport;
	auto shutdown = [&transport](const Handle handle) { transport.Shutdown(handle); };
	OmegaGdbLink::ClientRegistry<Handle, decltype(shutdown)> clients{NO_HANDLE, shutdown};

	for (std::uint64_t generation = 1; generation <= 4; generation++)
	{
		clients.Publish(11, generation);
		EXPECT_EQ(clients.PublishedGeneration(), generation);

		// Every retired session's request is refused by the live one.
		for (std::uint64_t stale = 1; stale < generation; stale++)
			EXPECT_FALSE(clients.RequestShutdown(stale));
		EXPECT_TRUE(clients.RequestShutdown(generation));

		transport.Close(clients.Retire());
	}

	EXPECT_EQ(transport.Shutdowns().size(), 4U);
	EXPECT_EQ(transport.Closes().size(), 4U);
}

TEST(OmegaGdbLink, SendCompletesAcrossPartialWrites)
{
	FakeWriter writer;
	writer.QueueSent(2);
	writer.QueueSent(1);
	writer.QueueSent(3);

	EXPECT_TRUE(OmegaGdbLink::SendAll("$OK#9a", &AlwaysCurrent, std::ref(writer)));
	ASSERT_EQ(writer.Attempts().size(), 3U);
	EXPECT_EQ(writer.Attempts()[0], "$OK#9a");
	EXPECT_EQ(writer.Attempts()[1], "K#9a");
	EXPECT_EQ(writer.Attempts()[2], "#9a");
}

TEST(OmegaGdbLink, SendRetriesAnInterruptedWriteWithoutLosingItsPlace)
{
	FakeWriter writer;
	writer.QueueSent(1);
	writer.QueueInterrupted();
	writer.QueueSent(2);

	EXPECT_TRUE(OmegaGdbLink::SendAll("+ab", &AlwaysCurrent, std::ref(writer)));
	ASSERT_EQ(writer.Attempts().size(), 3U);
	EXPECT_EQ(writer.Attempts()[1], "ab");
	EXPECT_EQ(writer.Attempts()[2], "ab");
}

TEST(OmegaGdbLink, SendStopsAfterAPartialWriteOnceTheGenerationIsInvalidated)
{
	FakeWriter writer;
	writer.QueueSent(2);
	writer.QueueSent(4);

	// The session is invalidated while the first chunk is in flight: the handle
	// may already have been retired and its number reissued, so the rest of the
	// reply must never be written.
	bool current = true;
	writer.SetOnAttempt([&current](const std::size_t attempt) {
		if (attempt == 1)
			current = false;
	});

	EXPECT_FALSE(OmegaGdbLink::SendAll("$OK#9a", [&current] { return current; }, std::ref(writer)));
	EXPECT_EQ(writer.Attempts().size(), 1U);
}

TEST(OmegaGdbLink, SendStopsAfterAnInterruptionOnceTheGenerationIsInvalidated)
{
	FakeWriter writer;
	writer.QueueInterrupted();
	writer.QueueSent(6);

	bool current = true;
	writer.SetOnAttempt([&current](const std::size_t attempt) {
		if (attempt == 1)
			current = false;
	});

	// An interruption is the one case that retries without having made progress,
	// so it is also the one that must re-prove the session before trying again.
	EXPECT_FALSE(OmegaGdbLink::SendAll("$OK#9a", [&current] { return current; }, std::ref(writer)));
	EXPECT_EQ(writer.Attempts().size(), 1U);
}

TEST(OmegaGdbLink, SendRefusesToStartOnAnAlreadyInvalidatedGeneration)
{
	FakeWriter writer;
	writer.QueueSent(6);

	EXPECT_FALSE(OmegaGdbLink::SendAll("$OK#9a", [] { return false; }, std::ref(writer)));
	EXPECT_TRUE(writer.Attempts().empty());
}

TEST(OmegaGdbLink, SendStopsAtTheFirstHardFailure)
{
	FakeWriter writer;
	writer.QueueSent(2);
	writer.QueueFailed();
	writer.QueueSent(4);

	// A dead peer ends the reply where it stands; the remaining bytes are not
	// retried.
	EXPECT_FALSE(OmegaGdbLink::SendAll("$OK#9a", &AlwaysCurrent, std::ref(writer)));
	EXPECT_EQ(writer.Attempts().size(), 2U);
}

TEST(OmegaGdbLink, SendTreatsAZeroByteSuccessAsADeadPeer)
{
	FakeWriter writer;
	writer.QueueSent(0);

	// Retrying a zero-byte success would spin on the handle forever.
	EXPECT_FALSE(OmegaGdbLink::SendAll("+", &AlwaysCurrent, std::ref(writer)));
	EXPECT_EQ(writer.Attempts().size(), 1U);
}

TEST(OmegaGdbLink, AcceptStepHonoursAStopBeforeItPolls)
{
	int polls = 0;
	int accepts = 0;
	const OmegaGdbLink::AcceptStep step = OmegaGdbLink::RunAcceptStep(
		[] { return true; }, [&polls] { polls++; return true; }, [&accepts] { accepts++; return true; });

	// The stop is what bounds Shutdown()'s join, so it has to be seen without
	// waiting on a client that may never connect.
	EXPECT_EQ(step, OmegaGdbLink::AcceptStep::Stop);
	EXPECT_EQ(polls, 0);
	EXPECT_EQ(accepts, 0);
}

TEST(OmegaGdbLink, AcceptStepRetriesWhenThePollWindowExpires)
{
	int accepts = 0;
	const OmegaGdbLink::AcceptStep step = OmegaGdbLink::RunAcceptStep(
		[] { return false; }, [] { return false; }, [&accepts] { accepts++; return true; });

	// The bounded poll expiring returns control to the loop, which re-tests the
	// stop flag rather than blocking in accept().
	EXPECT_EQ(step, OmegaGdbLink::AcceptStep::Retry);
	EXPECT_EQ(accepts, 0);
}

TEST(OmegaGdbLink, AcceptStepReportsAcceptedOnlyAfterAReadyListener)
{
	EXPECT_EQ(OmegaGdbLink::RunAcceptStep([] { return false; }, [] { return true; }, [] { return true; }),
		OmegaGdbLink::AcceptStep::Accepted);

	// A ready listener whose accept() produces nothing -- an interruption, or a
	// connection dropped before it was picked up -- is a retry, not a failure.
	EXPECT_EQ(OmegaGdbLink::RunAcceptStep([] { return false; }, [] { return true; }, [] { return false; }),
		OmegaGdbLink::AcceptStep::Retry);
}
