// SPDX-License-Identifier: GPL-3.0+

#include "OmegaGdbServer.h"

#include "Common.h"
#include "GS/GS.h"
#include "GSDumpReplayer.h"
#include "Host.h"
#include "OmegaFrontendTrace.h"
#include "OmegaGdbCall.h"
#include "OmegaGdbLink.h"
#include "OmegaGdbRSP.h"
#include "OmegaSceneTrace.h"
#include "OmegaVumReadTrace.h"
#include "VMManager.h"

#include "DebugTools/Breakpoints.h"
#include "DebugTools/DebugInterface.h"
#include "DebugTools/MIPSAnalyst.h"

#include "common/Assertions.h"
#include "common/Threading.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include "common/RedtapeWindows.h"
#include <WinSock2.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace OmegaGdbServer
{
	namespace
	{
		static constexpr u16 DEFAULT_PORT = 1234;
		static constexpr std::chrono::seconds CPU_REQUEST_TIMEOUT(5);
		static constexpr const char* BREAKPOINT_DESCRIPTION = "Omega GDB RSP remote-owned";

#ifdef _WIN32
		using SocketHandle = SOCKET;
		static constexpr SocketHandle INVALID_SOCKET_HANDLE = INVALID_SOCKET;
#else
		using SocketHandle = int;
		static constexpr SocketHandle INVALID_SOCKET_HANDLE = -1;
#endif

		struct CpuResult
		{
			bool success = false;
			std::string reply;
		};

		using PendingCpuCall = OmegaGdbCall::PendingCall<CpuResult>;

		std::thread s_thread;
		std::atomic_bool s_enabled{false};
		std::atomic_bool s_stop{true};
		// Only the socket thread ever acquires this, and every call it starts is
		// resolved before RunOnCPUThread() returns. Lifecycle code deliberately
		// never writes it: see Shutdown().
		OmegaGdbCall::CallSlot s_cpu_call_slot;
		// Opened by StartForVm() and handed to the socket thread when it starts,
		// which from then on is its only user and its only closer.
		SocketHandle s_listener = INVALID_SOCKET_HANDLE;
		std::atomic<u64> s_generation{0};
		std::atomic<u64> s_vm_epoch{0};
		std::atomic<VMState> s_vm_state{VMState::Shutdown};
		std::atomic_bool s_stop_reply_ready{false};
		std::mutex s_state_mutex;
		std::condition_variable s_state_cv;

		// CPU-thread-only session state. The socket thread never reads these fields.
		bool s_session_attached = false;
		u64 s_session_generation = 0;
		u64 s_session_epoch = 0;
		bool s_resume_on_detach = false;
		bool s_waiting_for_stop = false;
		bool s_owned_skip_first = false;
		std::set<u32> s_owned_breakpoints;
		std::optional<u32> s_step_breakpoint;

#ifdef _WIN32
		bool s_winsock_started = false;
#endif

		bool SocketIsValid(const SocketHandle socket)
		{
			return socket != INVALID_SOCKET_HANDLE;
		}

		// Unblocks whatever the socket thread has in flight on this handle without
		// freeing the descriptor number, so the handle stays valid -- and stays the
		// socket thread's -- until that thread retires it.
		void ShutdownSocketHandle(const SocketHandle socket)
		{
			if (!SocketIsValid(socket))
				return;

#ifdef _WIN32
			shutdown(socket, SD_BOTH);
#else
			shutdown(socket, SHUT_RDWR);
#endif
		}

		// Socket thread only, and only after the handle has been retired.
		void CloseSocketHandle(const SocketHandle socket)
		{
			if (!SocketIsValid(socket))
				return;

			ShutdownSocketHandle(socket);
#ifdef _WIN32
			closesocket(socket);
#else
			// Never retried on EINTR. POSIX leaves the descriptor's state
			// unspecified after an interrupted close and Linux has already released
			// it, so a retry would close whatever the host handed out under that
			// number in the meantime.
			close(socket);
#endif
		}

		bool SetSocketNonBlocking(const SocketHandle socket, const bool non_blocking)
		{
#ifdef _WIN32
			u_long mode = non_blocking ? 1 : 0;
			return ioctlsocket(socket, FIONBIO, &mode) == 0;
#else
			const int flags = fcntl(socket, F_GETFL, 0);
			if (flags < 0)
				return false;
			const int updated = non_blocking ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK);
			return fcntl(socket, F_SETFL, updated) == 0;
#endif
		}

		// The accepted client, published by the socket thread. Every other thread
		// reaches it only through RequestClientShutdown().
		using ClientShutdownFn = void (*)(SocketHandle);
		OmegaGdbLink::ClientRegistry<SocketHandle, ClientShutdownFn> s_clients{
			INVALID_SOCKET_HANDLE, &ShutdownSocketHandle};

		// Any thread. Names one exact generation, so a request that lost a race with
		// a replacement client cannot touch that replacement.
		void RequestClientShutdown(const u64 generation)
		{
			s_clients.RequestShutdown(generation);
		}

		// A signal-interrupted socket call is not a connection failure. Without this
		// any signal delivered to the socket thread tears down the debug session.
		bool SocketErrorIsInterrupt()
		{
#ifdef _WIN32
			return false;
#else
			return errno == EINTR;
#endif
		}

		bool GenerationIsCurrent(const u64 generation)
		{
			return !s_stop.load(std::memory_order_acquire) &&
			       generation == s_generation.load(std::memory_order_acquire);
		}

		bool TraceModeConflicts()
		{
			return OmegaFrontendTrace::IsRequested() || OmegaFrontendTrace::IsArmed() ||
			       OmegaVumReadTrace::IsRequested() || OmegaVumReadTrace::IsArmed() ||
			       OmegaSceneTrace::IsRequested() || OmegaSceneTrace::IsCpuArmed() ||
			       OmegaSceneTrace::IsGsArmed() || GSDumpScheduler::IsConfigured();
		}

		bool ParsePort(u16* port)
		{
			const char* value = std::getenv("OMEGA_GDB_RSP_PORT");
			if (!value)
			{
				*port = DEFAULT_PORT;
				return true;
			}

			if (*value == '\0')
				return false;

			u32 parsed = 0;
			size_t length = 0;
			for (const char* cursor = value; *cursor != '\0'; cursor++)
			{
				if (++length > 5 || *cursor < '0' || *cursor > '9')
					return false;
				parsed = (parsed * 10) + static_cast<u32>(*cursor - '0');
			}

			if (parsed == 0 || parsed > std::numeric_limits<u16>::max())
				return false;

			*port = static_cast<u16>(parsed);
			return true;
		}

		// Every reply, acknowledgement and negative acknowledgement carries the
		// generation it belongs to, so a write that resumes after an interruption or
		// a short write re-proves the session is still the current one before it
		// touches the handle again.
		bool SendAll(const SocketHandle socket, const u64 generation, const std::string_view data)
		{
			return OmegaGdbLink::SendAll(
				data, [generation] { return GenerationIsCurrent(generation); },
				[socket](const char* bytes, const size_t size) -> OmegaGdbLink::SendOutcome {
					const int chunk = static_cast<int>(std::min<size_t>(size, std::numeric_limits<int>::max()));
#ifdef _WIN32
					const int result = send(socket, bytes, chunk, 0);
#else
#ifdef MSG_NOSIGNAL
					const int result = static_cast<int>(send(socket, bytes, static_cast<size_t>(chunk), MSG_NOSIGNAL));
#else
					const int result = static_cast<int>(send(socket, bytes, static_cast<size_t>(chunk), 0));
#endif
#endif
					if (result < 0 && SocketErrorIsInterrupt())
						return {OmegaGdbLink::SendStatus::Interrupted, 0};
					if (result <= 0)
						return {OmegaGdbLink::SendStatus::Failed, 0};
					return {OmegaGdbLink::SendStatus::Sent, static_cast<size_t>(result)};
				});
		}

		bool SendPacket(const SocketHandle socket, const u64 generation, const std::string_view payload)
		{
			if (payload.size() > OmegaGdbRSP::MAX_PACKET_PAYLOAD)
				return false;
			return SendAll(socket, generation, OmegaGdbRSP::FramePacket(payload));
		}

		bool IsTaggedBreakpoint(const BreakPoint& breakpoint, const bool temporary, const u32 address)
		{
			return breakpoint.cpu == BREAKPOINT_EE && breakpoint.temporary == temporary && breakpoint.enabled &&
			       standardizeBreakpointAddress(breakpoint.addr) == address && breakpoint.description == BREAKPOINT_DESCRIPTION &&
			       (!temporary || breakpoint.stepping) && !breakpoint.hasCond;
		}

		bool VerifyExclusiveBreakpointsOnCPUThread()
		{
			if (!s_session_attached || s_session_epoch != s_vm_epoch.load(std::memory_order_acquire) ||
				CBreakPoints::GetNumMemchecks() != 0 || !CBreakPoints::GetBreakpoints(BREAKPOINT_IOP, true).empty())
			{
				return false;
			}

			const std::vector<BreakPoint> breakpoints = CBreakPoints::GetBreakpoints(BREAKPOINT_EE, true);
			std::set<u32> observed_owned;
			bool observed_step = false;
			for (const BreakPoint& breakpoint : breakpoints)
			{
				if (breakpoint.cpu != BREAKPOINT_EE)
					return false;

				const u32 address = standardizeBreakpointAddress(breakpoint.addr);
				if (breakpoint.temporary)
				{
					if (!s_step_breakpoint.has_value() || observed_step || address != *s_step_breakpoint ||
						!IsTaggedBreakpoint(breakpoint, true, address))
					{
						return false;
					}
					observed_step = true;
				}
				else
				{
					if (s_owned_breakpoints.find(address) == s_owned_breakpoints.end() ||
						!IsTaggedBreakpoint(breakpoint, false, address) || !observed_owned.insert(address).second)
					{
						return false;
					}
				}
			}

			return observed_owned == s_owned_breakpoints && observed_step == s_step_breakpoint.has_value();
		}

		void RemoveOwnedBreakpointsOnCPUThread()
		{
			const std::vector<BreakPoint> breakpoints = CBreakPoints::GetBreakpoints(BREAKPOINT_EE, true);
			for (const BreakPoint& breakpoint : breakpoints)
			{
				const u32 address = standardizeBreakpointAddress(breakpoint.addr);
				const bool expected_persistent = !breakpoint.temporary &&
				                                 s_owned_breakpoints.find(address) != s_owned_breakpoints.end();
				const bool expected_step = breakpoint.temporary && s_step_breakpoint.has_value() &&
				                           address == *s_step_breakpoint;
				if ((expected_persistent || expected_step) &&
					IsTaggedBreakpoint(breakpoint, breakpoint.temporary, address))
				{
					CBreakPoints::RemoveBreakPointExact(BREAKPOINT_EE, address, breakpoint.temporary);
				}
			}
			s_owned_breakpoints.clear();
			s_step_breakpoint.reset();
		}

		void ResetSessionStateOnCPUThread()
		{
			s_session_attached = false;
			s_session_generation = 0;
			s_session_epoch = 0;
			s_resume_on_detach = false;
			s_waiting_for_stop = false;
			s_owned_skip_first = false;
			s_stop_reply_ready.store(false, std::memory_order_release);
			s_owned_breakpoints.clear();
			s_step_breakpoint.reset();
		}

		bool CleanupSessionOnCPUThread(const bool restore_prior_state)
		{
			if (!s_session_attached)
				return true;

			const bool was_exclusive = VerifyExclusiveBreakpointsOnCPUThread();
			const u32 current_pc = standardizeBreakpointAddress(r5900Debug.getPC());
			const bool clear_remote_trigger = was_exclusive && s_waiting_for_stop &&
			                                  CBreakPoints::GetBreakpointTriggered() && CBreakPoints::GetBreakpointTriggeredCpu() == BREAKPOINT_EE &&
			                                  (s_owned_breakpoints.find(current_pc) != s_owned_breakpoints.end() ||
												  (s_step_breakpoint.has_value() && current_pc == *s_step_breakpoint));
			if (VMManager::GetState() == VMState::Running)
				r5900Debug.pauseCpu();

			RemoveOwnedBreakpointsOnCPUThread();
			if (s_owned_skip_first)
			{
				CBreakPoints::ClearSkipFirst(BREAKPOINT_EE);
				CBreakPoints::CommitClearSkipFirst(BREAKPOINT_EE);
				s_owned_skip_first = false;
			}
			if (clear_remote_trigger)
				CBreakPoints::SetBreakpointTriggered(false, BREAKPOINT_EE);

			const bool should_resume = restore_prior_state && s_resume_on_detach && was_exclusive &&
			                           VMManager::GetState() == VMState::Paused;
			ResetSessionStateOnCPUThread();
			if (should_resume)
				r5900Debug.resumeCpu();
			return was_exclusive;
		}

		// Invalidation is always ordered the same way: retire the exact generation
		// first, then ask for that one generation to be shut down, then wake the
		// waiters. The bump returns the generation it retired, so the request can
		// only ever name a session this call is entitled to end -- never a
		// replacement the socket thread published in the meantime.
		void InvalidateCurrentGeneration()
		{
			RequestClientShutdown(s_generation.fetch_add(1, std::memory_order_acq_rel));
			s_state_cv.notify_all();
		}

		void FailSessionOnCPUThread()
		{
			CleanupSessionOnCPUThread(false);
			InvalidateCurrentGeneration();
		}

		void QueueOrphanCleanup(const u64 generation)
		{
			Host::RunOnCPUThread([generation] {
				if (s_session_attached && s_session_generation == generation)
					CleanupSessionOnCPUThread(false);
			},
				false);
		}

		void AbortGenerationFromSocketThread(const u64 generation)
		{
			u64 expected = generation;
			if (s_generation.compare_exchange_strong(expected, generation + 1, std::memory_order_acq_rel))
			{
				RequestClientShutdown(generation);
				QueueOrphanCleanup(generation);
				s_state_cv.notify_all();
			}
		}

		bool RunOnCPUThread(const u64 generation, std::function<CpuResult()> function, CpuResult* result)
		{
			if (s_stop.load(std::memory_order_acquire) || generation != s_generation.load(std::memory_order_acquire))
				return false;

			const u64 call_id = s_cpu_call_slot.TryAcquire();
			if (call_id == 0)
				return false;

			const std::shared_ptr<PendingCpuCall> call = std::make_shared<PendingCpuCall>(&s_cpu_call_slot, call_id);
			Host::RunOnCPUThread([generation, call, function = std::move(function)]() mutable {
				// Claim the call before reading anything else. Host::RunOnCPUThread()
				// posts a queued invocation that can sit in the emulation thread's
				// event loop long after the requester gave up, and a closure that
				// lost the claim must neither run its function nor touch the slot,
				// which by then can already belong to a newer call.
				if (!call->TryClaim())
					return;

				CpuResult local_result;
				if (!s_stop.load(std::memory_order_acquire) &&
					generation == s_generation.load(std::memory_order_acquire))
				{
					local_result = function();
				}
				if (generation != s_generation.load(std::memory_order_acquire))
					local_result = {};

				// Publishes the result, releases the slot, and only then reports the
				// call finished, so the waiter never resumes into a fresh request
				// while this one still owns the CPU thread.
				call->Complete(std::move(local_result));
			},
				false);

			const auto deadline = std::chrono::steady_clock::now() + CPU_REQUEST_TIMEOUT;
			const bool finished = call->WaitForResult(deadline, std::chrono::milliseconds(50), [generation] {
				return s_stop.load(std::memory_order_acquire) ||
				       generation != s_generation.load(std::memory_order_acquire);
			});

			if (!finished)
			{
				// A call that never reached the CPU thread has to give the slot back
				// here, or one timed-out request locks every later client out of the
				// CPU thread for the rest of the VM session. A call that is already
				// running keeps the slot until its closure returns instead: releasing
				// it now would let the next request reach the CPU thread underneath a
				// closure that is still touching the session state.
				const OmegaGdbCall::CancelOutcome outcome = call->Cancel();
				if (outcome != OmegaGdbCall::CancelOutcome::AlreadyFinished)
				{
					if (generation == s_generation.load(std::memory_order_acquire))
						AbortGenerationFromSocketThread(generation);
					return false;
				}
			}

			*result = call->TakeResult();
			return result->success;
		}

		CpuResult PrepareSessionOnCPUThread(const u64 generation)
		{
			if (!VMManager::HasValidVM() || TraceModeConflicts() || s_session_attached)
				return {};

			const bool was_running = (VMManager::GetState() == VMState::Running);
			if (was_running)
				r5900Debug.pauseCpu();
			if (VMManager::GetState() != VMState::Paused)
				return {};

			if (CBreakPoints::GetNumMemchecks() != 0 || !CBreakPoints::GetBreakpoints(BREAKPOINT_EE, true).empty() ||
				!CBreakPoints::GetBreakpoints(BREAKPOINT_IOP, true).empty() || CBreakPoints::GetBreakpointTriggered())
			{
				if (was_running)
					r5900Debug.resumeCpu();
				return {};
			}

			s_session_attached = true;
			s_session_generation = generation;
			s_session_epoch = s_vm_epoch.load(std::memory_order_acquire);
			s_resume_on_detach = was_running;
			s_waiting_for_stop = false;
			return {true, {}};
		}

		bool ValidatePausedSessionOnCPUThread()
		{
			if (!s_session_attached || s_session_generation != s_generation.load(std::memory_order_acquire) ||
				!VMManager::HasValidVM() || VMManager::GetState() != VMState::Paused || TraceModeConflicts() ||
				!VerifyExclusiveBreakpointsOnCPUThread())
			{
				FailSessionOnCPUThread();
				return false;
			}
			return true;
		}

		CpuResult ReadRegistersOnCPUThread()
		{
			if (!ValidatePausedSessionOnCPUThread())
				return {};

			OmegaGdbRSP::RegisterSnapshot snapshot;
			for (int i = 0; i < 32; i++)
				snapshot.gpr[i] = r5900Debug.getRegister(EECAT_GPR, i);
			snapshot.status = r5900Debug.getRegister(EECAT_CP0, 12)._u32[0];
			snapshot.lo = r5900Debug.getLO();
			snapshot.hi = r5900Debug.getHI();
			snapshot.badvaddr = r5900Debug.getRegister(EECAT_CP0, 8)._u32[0];
			snapshot.cause = r5900Debug.getRegister(EECAT_CP0, 13)._u32[0];
			snapshot.pc = r5900Debug.getPC();
			for (int i = 0; i < 32; i++)
				snapshot.fpr[i] = r5900Debug.getRegister(EECAT_FPR, i)._u32[0];
			snapshot.fcsr = r5900Debug.getRegister(EECAT_FCR, 31)._u32[0];
			snapshot.fir = r5900Debug.getRegister(EECAT_FCR, 0)._u32[0];
			snapshot.epc = r5900Debug.getRegister(EECAT_CP0, 14)._u32[0];
			snapshot.sa = r5900Debug.getEEShiftAmount();
			snapshot.fpu_acc = r5900Debug.getFPUAccumulator();

			const std::vector<u8> bytes = OmegaGdbRSP::EncodeRegisters(snapshot);
			if (bytes.size() != OmegaGdbRSP::RegisterLayout::PACKET_BYTES)
				return {};
			return {true, OmegaGdbRSP::HexEncode(bytes.data(), bytes.size())};
		}

		CpuResult ReadMemoryOnCPUThread(const OmegaGdbRSP::MemoryReadRequest request)
		{
			if (!ValidatePausedSessionOnCPUThread() || request.length == 0 ||
				request.length > OmegaGdbRSP::MAX_MEMORY_READ)
			{
				return {};
			}

			std::vector<u8> bytes(request.length);
			if (!r5900Debug.ReadBytes(request.address, bytes.data(), request.length))
				return {true, "E01"};
			return {true, OmegaGdbRSP::HexEncode(bytes.data(), bytes.size())};
		}

		CpuResult ChangeBreakpointOnCPUThread(const OmegaGdbRSP::BreakpointRequest request)
		{
			if (!ValidatePausedSessionOnCPUThread())
				return {};

			const u32 address = standardizeBreakpointAddress(request.address);
			if (request.insert)
			{
				if (CBreakPoints::IsAddressBreakPoint(BREAKPOINT_EE, address))
				{
					if (s_owned_breakpoints.find(address) != s_owned_breakpoints.end() &&
						VerifyExclusiveBreakpointsOnCPUThread())
					{
						return {true, "OK"};
					}
					FailSessionOnCPUThread();
					return {};
				}
				if (s_owned_breakpoints.size() >= OmegaGdbRSP::MAX_SOFTWARE_BREAKPOINTS)
					return {true, "E01"};

				CBreakPoints::AddBreakPoint(BREAKPOINT_EE, address, false, true, false);
				if (!CBreakPoints::ChangeBreakPointDescriptionExact(
						BREAKPOINT_EE, address, false, BREAKPOINT_DESCRIPTION))
				{
					CBreakPoints::RemoveBreakPointExact(BREAKPOINT_EE, address, false);
					FailSessionOnCPUThread();
					return {};
				}
				s_owned_breakpoints.insert(address);
				if (!VerifyExclusiveBreakpointsOnCPUThread())
				{
					FailSessionOnCPUThread();
					return {};
				}
				return {true, "OK"};
			}

			const auto owned = s_owned_breakpoints.find(address);
			if (owned == s_owned_breakpoints.end())
			{
				if (CBreakPoints::IsAddressBreakPoint(BREAKPOINT_EE, address))
				{
					FailSessionOnCPUThread();
					return {};
				}
				return {true, "OK"};
			}

			if (!CBreakPoints::RemoveBreakPointExact(BREAKPOINT_EE, address, false))
			{
				FailSessionOnCPUThread();
				return {};
			}
			s_owned_breakpoints.erase(owned);
			return VerifyExclusiveBreakpointsOnCPUThread() ? CpuResult{true, "OK"} : CpuResult{};
		}

		CpuResult BeginExecutionOnCPUThread(const bool step)
		{
			if (!ValidatePausedSessionOnCPUThread() || s_waiting_for_stop)
				return {};

			const u32 pc = r5900Debug.getPC();
			CBreakPoints::SetSkipFirst(BREAKPOINT_EE, pc);
			s_owned_skip_first = true;
			if (step)
			{
				const MIPSAnalyst::MipsOpcodeInfo info = MIPSAnalyst::GetOpcodeInfo(&r5900Debug, pc);
				u32 breakpoint_address = pc + 4;
				if (info.isBranch)
				{
					breakpoint_address = (!info.isConditional || info.conditionMet) ? info.branchTarget : pc + 8;
				}
				if (info.isSyscall)
					breakpoint_address = info.branchTarget;

				breakpoint_address = standardizeBreakpointAddress(breakpoint_address);
				CBreakPoints::AddBreakPoint(BREAKPOINT_EE, breakpoint_address, true, true, true);
				if (!CBreakPoints::ChangeBreakPointDescriptionExact(
						BREAKPOINT_EE, breakpoint_address, true, BREAKPOINT_DESCRIPTION))
				{
					CBreakPoints::RemoveBreakPointExact(BREAKPOINT_EE, breakpoint_address, true);
					FailSessionOnCPUThread();
					return {};
				}
				s_step_breakpoint = breakpoint_address;
			}

			if (!VerifyExclusiveBreakpointsOnCPUThread())
			{
				FailSessionOnCPUThread();
				return {};
			}

			s_waiting_for_stop = true;
			s_stop_reply_ready.store(false, std::memory_order_release);
			r5900Debug.resumeCpu();
			return {true, {}};
		}

		CpuResult InterruptOnCPUThread()
		{
			if (!s_session_attached || s_session_generation != s_generation.load(std::memory_order_acquire) ||
				!VMManager::HasValidVM())
			{
				return {};
			}
			if (VMManager::GetState() == VMState::Running)
				r5900Debug.pauseCpu();
			return {VMManager::GetState() == VMState::Paused, "S05"};
		}

		CpuResult StopReasonOnCPUThread()
		{
			if (!ValidatePausedSessionOnCPUThread())
				return {};
			return {true, "S05"};
		}

		CpuResult DetachOnCPUThread()
		{
			const bool safe = CleanupSessionOnCPUThread(true);
			return {safe, safe ? "OK" : std::string()};
		}

		bool SocketReadable(const SocketHandle socket)
		{
#ifdef _WIN32
			// Winsock's fd_set is a bounded handle array, not a descriptor bitmap, so
			// FD_SET() is safe for any handle value here.
			fd_set read_set;
			FD_ZERO(&read_set);
			FD_SET(socket, &read_set);
			timeval timeout{};
			timeout.tv_usec = 50000;
			return select(0, &read_set, nullptr, nullptr, &timeout) > 0;
#else
			// poll() rather than select(): fd_set only has room for FD_SETSIZE
			// descriptors, so FD_SET() writes past the end of the object once a
			// descriptor reaches that limit, and a long-lived host process can hand out
			// descriptors that high. poll() has no descriptor ceiling.
			pollfd descriptor{};
			descriptor.fd = socket;
			descriptor.events = POLLIN;
			const int result = poll(&descriptor, 1, 50);
			return result > 0 && (descriptor.revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) != 0;
#endif
		}

		bool WaitForStop(const SocketHandle socket, const u64 generation)
		{
			while (!s_stop.load(std::memory_order_acquire) &&
				   generation == s_generation.load(std::memory_order_acquire))
			{
				if (s_vm_state.load(std::memory_order_acquire) == VMState::Paused &&
					s_stop_reply_ready.load(std::memory_order_acquire))
					return true;

				if (SocketReadable(socket))
				{
					u8 byte = 0;
#ifdef _WIN32
					const int received = recv(socket, reinterpret_cast<char*>(&byte), 1, 0);
#else
					const int received = static_cast<int>(recv(socket, &byte, 1, 0));
#endif
					if (received < 0 && SocketErrorIsInterrupt())
						continue;
					if (received <= 0)
						return false;
					if (byte == 0x03)
					{
						CpuResult ignored;
						if (!RunOnCPUThread(generation, &InterruptOnCPUThread, &ignored))
							return false;
					}
					else if (byte != '+' && byte != '-')
					{
						AbortGenerationFromSocketThread(generation);
						return false;
					}
				}
				else
				{
					std::unique_lock lock(s_state_mutex);
					s_state_cv.wait_for(lock, std::chrono::milliseconds(50));
				}
			}
			return false;
		}

		bool ProcessPacket(
			const SocketHandle socket, const u64 generation, const std::string_view packet, bool* detach)
		{
			if (packet.empty())
				return SendPacket(socket, generation, "");

			std::string reply;
			if (OmegaGdbRSP::HandleQuery(packet, &reply))
				return SendPacket(socket, generation, reply);

			if (packet == "qC")
				return SendPacket(socket, generation, "QC1");
			if (packet == "qfThreadInfo")
				return SendPacket(socket, generation, "m1");
			if (packet == "qsThreadInfo")
				return SendPacket(socket, generation, "l");
			if (packet == "qAttached")
				return SendPacket(socket, generation, "1");
			if (packet == "qOffsets")
				return SendPacket(socket, generation, "Text=0;Data=0;Bss=0");
			if (OmegaGdbRSP::IsSupportedThreadSelect(packet) || packet == "T1")
				return SendPacket(socket, generation, "OK");

			CpuResult result;
			if (packet == "?")
			{
				if (!RunOnCPUThread(generation, &StopReasonOnCPUThread, &result))
					return false;
				return SendPacket(socket, generation, result.reply);
			}
			if (packet == "g")
			{
				if (!RunOnCPUThread(generation, &ReadRegistersOnCPUThread, &result))
					return false;
				return SendPacket(socket, generation, result.reply);
			}
			if (packet.front() == 'm')
			{
				const std::optional<OmegaGdbRSP::MemoryReadRequest> request = OmegaGdbRSP::ParseMemoryRead(packet);
				if (!request.has_value())
					return SendPacket(socket, generation, "E01");
				if (!RunOnCPUThread(generation, [request] { return ReadMemoryOnCPUThread(*request); }, &result))
					return false;
				return SendPacket(socket, generation, result.reply);
			}
			if (packet.front() == 'Z' || packet.front() == 'z')
			{
				OmegaGdbRSP::BreakpointRequest request;
				const OmegaGdbRSP::BreakpointPacketKind kind =
					OmegaGdbRSP::ClassifyBreakpointPacket(packet, &request);
				if (kind == OmegaGdbRSP::BreakpointPacketKind::SoftwareBreakpoint)
				{
					if (!RunOnCPUThread(
							generation, [request] { return ChangeBreakpointOnCPUThread(request); }, &result))
					{
						return false;
					}
					return SendPacket(socket, generation,
						OmegaGdbRSP::SelectBreakpointReplyPayload(kind, result.reply == "OK"));
				}

				return SendPacket(socket, generation,
					OmegaGdbRSP::SelectBreakpointReplyPayload(kind, false));
			}

			const bool continue_request = (packet == "c");
			const bool step_request = (packet == "s");
			if (continue_request || step_request)
			{
				if (!RunOnCPUThread(generation, [step_request] { return BeginExecutionOnCPUThread(step_request); }, &result) || !WaitForStop(socket, generation))
				{
					return false;
				}
				return SendPacket(socket, generation, "S05");
			}

			if (packet == "D")
			{
				if (!RunOnCPUThread(generation, &DetachOnCPUThread, &result))
					return false;
				*detach = true;
				return SendPacket(socket, generation, result.reply);
			}
			if (packet == "k")
			{
				// Do not map an RSP kill request to VM shutdown. Close this debug
				// session after conservative cleanup and leave the VM paused.
				RunOnCPUThread(generation, [] { return CpuResult{CleanupSessionOnCPUThread(false), {}}; }, &result);
				*detach = true;
				return false;
			}
			if (packet.front() == 'G' || packet.front() == 'P' || packet.front() == 'M' || packet.front() == 'X')
				return SendPacket(socket, generation, "E03");

			return SendPacket(socket, generation, "");
		}

		void ClientLoop(const SocketHandle socket, const u64 generation)
		{
			OmegaGdbRSP::PacketParser parser;
			// Read one byte at a time so a Ctrl-C following c/s always remains in the
			// socket for WaitForStop() instead of being stranded in a local read-ahead buffer.
			std::array<u8, 1> input{};
			bool detach = false;
			while (!detach && !s_stop.load(std::memory_order_acquire) &&
				   generation == s_generation.load(std::memory_order_acquire))
			{
#ifdef _WIN32
				const int received = recv(socket, reinterpret_cast<char*>(input.data()), static_cast<int>(input.size()), 0);
#else
				const int received = static_cast<int>(recv(socket, input.data(), input.size(), 0));
#endif
				if (received < 0 && SocketErrorIsInterrupt())
					continue;
				if (received <= 0)
					break;

				for (int i = 0; i < received && !detach; i++)
				{
					OmegaGdbRSP::ParserEvent event = parser.Feed(input[static_cast<size_t>(i)]);
					switch (event.kind)
					{
						case OmegaGdbRSP::ParserEventKind::None:
							break;
						case OmegaGdbRSP::ParserEventKind::ChecksumError:
							if (!SendAll(socket, generation, "-"))
								detach = true;
							break;
						case OmegaGdbRSP::ParserEventKind::ProtocolError:
							detach = true;
							break;
						case OmegaGdbRSP::ParserEventKind::Interrupt:
						{
							CpuResult result;
							if (!RunOnCPUThread(generation, &InterruptOnCPUThread, &result) ||
								!SendPacket(socket, generation, result.reply))
							{
								detach = true;
							}
							break;
						}
						case OmegaGdbRSP::ParserEventKind::Packet:
							if (!SendAll(socket, generation, "+") || !ProcessPacket(socket, generation, event.payload, &detach))
								detach = true;
							break;
					}
				}
			}
		}

		// Unpublishes this thread's client and closes it here. Retiring it first is
		// what makes the close safe: from that point no other thread can be inside,
		// or enter, RequestClientShutdown() with this handle, so the descriptor
		// number cannot be handed to a new socket while another thread still means
		// to use it.
		void RetireClientOnSocketThread()
		{
			CloseSocketHandle(s_clients.Retire());
		}

		void MainLoop()
		{
			Threading::SetNameOfCurrentThread("Omega GDB RSP");
			const SocketHandle listener = s_listener;
			if (!SocketIsValid(listener))
				return;

			for (;;)
			{
				SocketHandle socket = INVALID_SOCKET_HANDLE;
				const OmegaGdbLink::AcceptStep step = OmegaGdbLink::RunAcceptStep(
					[] { return s_stop.load(std::memory_order_acquire); },
					// Bounded, so a stop is honoured within one poll window instead
					// of waiting on a client that may never connect. That is what
					// lets Shutdown() ask for the thread to leave rather than
					// closing the listener out from under it.
					[listener] { return SocketReadable(listener); },
					[listener, &socket] {
						socket = accept(listener, nullptr, nullptr);
						return SocketIsValid(socket);
					});
				if (step == OmegaGdbLink::AcceptStep::Stop)
					break;
				if (step != OmegaGdbLink::AcceptStep::Accepted)
					continue;

				// accept() may hand back the listener's non-blocking mode, which
				// would turn every recv() in the session into a busy poll.
				if (!SetSocketNonBlocking(socket, false))
				{
					CloseSocketHandle(socket);
					continue;
				}

#ifdef SO_NOSIGPIPE
				int no_sigpipe = 1;
				setsockopt(socket, SOL_SOCKET, SO_NOSIGPIPE, &no_sigpipe, sizeof(no_sigpipe));
#endif

				const u64 generation = s_generation.fetch_add(1, std::memory_order_acq_rel) + 1;
				s_clients.Publish(socket, generation);
				// An invalidation that landed between the bump above and the
				// publication found nothing to shut down. Re-read the generation now
				// that the publication lock has ordered the two against each other,
				// so the miss cannot leave this client running unattended.
				if (!GenerationIsCurrent(generation))
				{
					RetireClientOnSocketThread();
					continue;
				}

				CpuResult prepared;
				if (RunOnCPUThread(generation, [generation] { return PrepareSessionOnCPUThread(generation); }, &prepared))
					ClientLoop(socket, generation);

				CpuResult ignored;
				if (generation == s_generation.load(std::memory_order_acquire))
				{
					RunOnCPUThread(generation, [] { return CpuResult{CleanupSessionOnCPUThread(true), {}}; }, &ignored);
					u64 expected = generation;
					s_generation.compare_exchange_strong(expected, generation + 1, std::memory_order_acq_rel);
				}
				// Every read and write on this client has returned, so retire and
				// close it before accepting a replacement. No two clients are ever
				// published at once, so a shutdown request naming the session that
				// just ended can never reach the one that follows it.
				RetireClientOnSocketThread();
			}

			// The socket thread has owned the listener since it started and is its
			// only closer, so nothing else can be using this handle now.
			CloseSocketHandle(listener);
			s_listener = INVALID_SOCKET_HANDLE;
		}

		bool OpenListener(const u16 port)
		{
#ifdef _WIN32
			WSADATA data{};
			if (WSAStartup(MAKEWORD(2, 2), &data) != 0)
				return false;
			s_winsock_started = true;
#endif

			const SocketHandle listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
			if (!SocketIsValid(listener))
				return false;

			sockaddr_in address{};
			address.sin_family = AF_INET;
			address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			address.sin_port = htons(port);
			// Non-blocking, because the socket thread polls the listener for
			// readiness rather than parking in accept() until a client arrives.
			if (bind(listener, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0 ||
				listen(listener, 1) != 0 || !SetSocketNonBlocking(listener, true))
			{
				CloseSocketHandle(listener);
				return false;
			}

			s_listener = listener;
			return true;
		}

		void InvalidateEpochOnCPUThread()
		{
			if (!s_enabled.load(std::memory_order_acquire))
				return;

			s_vm_epoch.fetch_add(1, std::memory_order_acq_rel);
			CleanupSessionOnCPUThread(false);
			InvalidateCurrentGeneration();
		}
	} // namespace

	bool IsRequested()
	{
		const char* value = std::getenv("OMEGA_GDB_RSP");
		return value && value[0] == '1' && value[1] == '\0';
	}

	bool StartForVm()
	{
		const char* enabled = std::getenv("OMEGA_GDB_RSP");
		if (!enabled)
			return true;
		if (enabled[0] != '1' || enabled[1] != '\0')
		{
			Console.Error("[OmegaGdbServer] OMEGA_GDB_RSP must be exactly 1 when present.");
			return false;
		}
		if (GSDumpReplayer::IsRunner())
		{
			Console.Error("[OmegaGdbServer] The GDB endpoint is supported only by the desktop Qt host.");
			return false;
		}
		if (TraceModeConflicts())
		{
			Console.Error("[OmegaGdbServer] Refusing to combine the GDB endpoint with an Omega trace producer.");
			return false;
		}

		u16 port = 0;
		if (!ParsePort(&port))
		{
			Console.Error("[OmegaGdbServer] OMEGA_GDB_RSP_PORT must be a decimal port from 1 through 65535.");
			return false;
		}
		if (!s_stop.load(std::memory_order_acquire) || s_thread.joinable())
		{
			Console.Error("[OmegaGdbServer] Refusing to start a duplicate endpoint.");
			return false;
		}
		// A held slot means a previous session left a CPU-thread closure unaccounted
		// for. Starting anyway would either deadlock every request of the new
		// session or let that closure run against it, so fail closed instead.
		if (s_cpu_call_slot.Active() != 0)
		{
			Console.Error("[OmegaGdbServer] Refusing to start: a previous session's CPU-thread call is unaccounted for.");
			return false;
		}

		s_stop.store(false, std::memory_order_release);
		s_generation.fetch_add(1, std::memory_order_acq_rel);
		s_vm_epoch.fetch_add(1, std::memory_order_acq_rel);
		s_vm_state.store(VMManager::GetState(), std::memory_order_release);
		if (!OpenListener(port))
		{
			s_stop.store(true, std::memory_order_release);
			Console.Error("[OmegaGdbServer] Failed to open the loopback listener.");
#ifdef _WIN32
			if (s_winsock_started)
			{
				WSACleanup();
				s_winsock_started = false;
			}
#endif
			return false;
		}

		try
		{
			s_thread = std::thread(&MainLoop);
		}
		catch (...)
		{
			s_stop.store(true, std::memory_order_release);
			// Ownership never reached the socket thread, so this thread is still the
			// listener's only user and closes it here.
			CloseSocketHandle(s_listener);
			s_listener = INVALID_SOCKET_HANDLE;
			Console.Error("[OmegaGdbServer] Failed to start the socket thread.");
#ifdef _WIN32
			if (s_winsock_started)
			{
				WSACleanup();
				s_winsock_started = false;
			}
#endif
			return false;
		}

		s_enabled.store(true, std::memory_order_release);
		Console.WriteLn("[OmegaGdbServer] Non-writing EE GDB endpoint listening on 127.0.0.1:%u.",
			static_cast<unsigned>(port));
		return true;
	}

	void Shutdown()
	{
		if (!s_enabled.exchange(false, std::memory_order_acq_rel) && !s_thread.joinable())
			return;

		s_vm_epoch.fetch_add(1, std::memory_order_acq_rel);
		CleanupSessionOnCPUThread(false);
		s_stop.store(true, std::memory_order_release);
		// Ask the socket thread to leave; never close its descriptors from here. It
		// unblocks its client through the publication and notices the stop within one
		// bounded listener poll, then closes both handles itself on the way out.
		InvalidateCurrentGeneration();
		if (s_thread.joinable())
			s_thread.join();

		// The socket thread is the only acquirer of the CPU-call slot and it
		// resolves every call it starts before returning, so the slot has to be
		// idle now. Shutdown() deliberately does not clear it: it does not own the
		// slot, and forcing it to zero would hand a still-queued closure's claim to
		// the next session. Leaving a leak visible makes StartForVm() fail closed.
		const bool cpu_call_slot_idle = (s_cpu_call_slot.Active() == 0);
		if (!cpu_call_slot_idle)
			Console.Error("[OmegaGdbServer] A CPU-thread call is still outstanding after the socket thread exited.");
		pxAssertMsg(cpu_call_slot_idle, "Omega GDB CPU-call slot is idle once the socket thread has joined");

#ifdef _WIN32
		if (s_winsock_started)
		{
			WSACleanup();
			s_winsock_started = false;
		}
#endif
		s_stop.store(true, std::memory_order_release);
	}

	void OnVmStateChanged(const VMState, const VMState new_state)
	{
		s_vm_state.store(new_state, std::memory_order_release);
		if (s_enabled.load(std::memory_order_acquire) && new_state == VMState::Paused &&
			s_session_attached && s_waiting_for_stop)
		{
			if (!VerifyExclusiveBreakpointsOnCPUThread())
			{
				FailSessionOnCPUThread();
				return;
			}

			const u32 pc = standardizeBreakpointAddress(r5900Debug.getPC());
			if (CBreakPoints::GetBreakpointTriggered())
			{
				const bool expected_address = s_owned_breakpoints.find(pc) != s_owned_breakpoints.end() ||
				                              (s_step_breakpoint.has_value() && pc == *s_step_breakpoint);
				if (CBreakPoints::GetBreakpointTriggeredCpu() != BREAKPOINT_EE || !expected_address)
				{
					FailSessionOnCPUThread();
					return;
				}
				CBreakPoints::SetBreakpointTriggered(false, BREAKPOINT_EE);
			}

			CBreakPoints::SetSkipFirst(BREAKPOINT_EE, pc);
			s_owned_skip_first = true;
			s_waiting_for_stop = false;

			if (!s_step_breakpoint.has_value())
			{
				s_stop_reply_ready.store(true, std::memory_order_release);
			}
			else
			{
				// SetPaused() can run inside the interpreter/dynarec breakpoint path.
				// Defer the reset-causing removal until that path has exited and the
				// paused Qt event loop is servicing CPU-thread work.
				const u64 generation = s_session_generation;
				const u64 epoch = s_session_epoch;
				Host::RunOnCPUThread([generation, epoch] {
					if (!s_session_attached || s_session_generation != generation || s_session_epoch != epoch ||
						generation != s_generation.load(std::memory_order_acquire))
					{
						return;
					}
					if (VMManager::GetState() != VMState::Paused || !s_step_breakpoint.has_value() ||
						!VerifyExclusiveBreakpointsOnCPUThread())
					{
						FailSessionOnCPUThread();
						return;
					}

					const u32 step_address = *s_step_breakpoint;
					if (!CBreakPoints::RemoveBreakPointExact(BREAKPOINT_EE, step_address, true))
					{
						FailSessionOnCPUThread();
						return;
					}
					s_step_breakpoint.reset();
					if (!VerifyExclusiveBreakpointsOnCPUThread())
					{
						FailSessionOnCPUThread();
						return;
					}

					s_stop_reply_ready.store(true, std::memory_order_release);
					s_state_cv.notify_all();
				},
					false);
			}
		}
		s_state_cv.notify_all();
	}

	void OnVmResetStarted()
	{
		InvalidateEpochOnCPUThread();
	}

	void OnSavestateLoadStarted()
	{
		InvalidateEpochOnCPUThread();
	}
} // namespace OmegaGdbServer
