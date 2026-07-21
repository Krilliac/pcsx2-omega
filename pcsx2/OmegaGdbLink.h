// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string_view>
#include <utility>

// Descriptor-lifetime and write-path rules for the Omega GDB endpoint's socket
// thread. The platform calls are supplied by the caller, so this header pulls in
// no PCSX2, Qt or socket dependencies and core_test can drive the orderings
// directly.
namespace OmegaGdbLink
{
	// The socket thread's publication of the accepted client. Other threads can
	// ask for a named generation to be shut down; they never learn the handle,
	// never close it and never keep a copy of it for later. Only the socket thread
	// turns a live descriptor back into a free descriptor number, which is what
	// keeps a request issued against a retired session from reaching whatever the
	// host has since handed out under the same number.
	template <typename Handle, typename ShutdownFn>
	class ClientRegistry
	{
	public:
		ClientRegistry(const Handle invalid, ShutdownFn shutdown)
			: m_invalid(invalid)
			, m_handle(invalid)
			, m_shutdown(std::move(shutdown))
		{
		}

		ClientRegistry(const ClientRegistry&) = delete;
		ClientRegistry& operator=(const ClientRegistry&) = delete;

		// Socket thread, after it has accepted a client and stamped it with a
		// generation.
		void Publish(const Handle handle, const std::uint64_t generation)
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			m_handle = handle;
			m_generation = generation;
		}

		// Any thread. Unblocks the socket thread's in-flight reads and writes for
		// exactly `generation`. Shutting the handle down rather than closing it
		// leaves the descriptor number owned by the socket thread, so an unrelated
		// socket can never be opened underneath it.
		bool RequestShutdown(const std::uint64_t generation)
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			if (m_handle == m_invalid || m_generation != generation)
				return false;
			m_shutdown(m_handle);
			return true;
		}

		// Socket thread, once every read and write on the client has returned.
		// Unpublishing under the same lock is what makes the close that follows
		// safe: no other thread can still be inside RequestShutdown() with this
		// handle, and none can enter with it afterwards.
		Handle Retire()
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			const Handle handle = m_handle;
			m_handle = m_invalid;
			m_generation = 0;
			return handle;
		}

		bool IsPublished() const
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			return m_handle != m_invalid;
		}

		std::uint64_t PublishedGeneration() const
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			return m_generation;
		}

	private:
		mutable std::mutex m_mutex;
		Handle m_invalid;
		Handle m_handle;
		std::uint64_t m_generation = 0;
		ShutdownFn m_shutdown;
	};

	enum class SendStatus
	{
		// The transport accepted `bytes`, which may be fewer than were offered.
		Sent,
		// The call was interrupted before it transferred anything.
		Interrupted,
		// The peer is gone, or the handle is no longer usable.
		Failed,
	};

	struct SendOutcome
	{
		SendStatus status = SendStatus::Failed;
		std::size_t bytes = 0;
	};

	// Writes `data` in whatever chunks the transport accepts. `is_current` is
	// re-tested before every attempt, so a retry after an interruption or a short
	// write can never target a handle that was invalidated -- and possibly reissued
	// under the same number -- while the previous attempt was blocked.
	template <typename IsCurrentFn, typename SendFn>
	bool SendAll(const std::string_view data, IsCurrentFn is_current, SendFn send)
	{
		std::size_t sent = 0;
		while (sent < data.size())
		{
			if (!is_current())
				return false;

			const SendOutcome outcome = send(data.data() + sent, data.size() - sent);
			if (outcome.status == SendStatus::Interrupted)
				continue;
			// A zero-byte success would spin forever, so treat it as a dead peer.
			if (outcome.status != SendStatus::Sent || outcome.bytes == 0)
				return false;
			sent += outcome.bytes;
		}
		// A transport that claimed more than it was offered has not written the
		// reply this loop was asked to write, so do not report that it did.
		return sent == data.size();
	}

	enum class AcceptStep
	{
		// A stop was requested. Neither the poll nor the accept ran.
		Stop,
		// Nothing arrived within the poll window, or the accept did not produce a
		// client.
		Retry,
		// A client was accepted.
		Accepted,
	};

	// One iteration of the listener loop. The stop flag is tested before the poll
	// and the poll is bounded, so a stop is honoured within one poll window rather
	// than waiting on a client that may never connect -- which is what lets the
	// listener stay owned, and closed, by the socket thread alone.
	template <typename StoppedFn, typename ReadyFn, typename AcceptFn>
	AcceptStep RunAcceptStep(StoppedFn stopped, ReadyFn ready, AcceptFn accept)
	{
		if (stopped())
			return AcceptStep::Stop;
		if (!ready())
			return AcceptStep::Retry;
		return accept() ? AcceptStep::Accepted : AcceptStep::Retry;
	}
} // namespace OmegaGdbLink
