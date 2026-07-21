// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include "common/Pcsx2Types.h"

#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace OmegaGdbRSP
{
	// The endpoint advertises and accepts at most 0x1000 payload bytes. Memory reads
	// are half that size because each guest byte is returned as two hexadecimal bytes.
	static constexpr size_t MAX_PACKET_PAYLOAD = 0x1000;
	static constexpr u32 MAX_MEMORY_READ = 0x800;
	static constexpr size_t MAX_SOFTWARE_BREAKPOINTS = 256;

	namespace RegisterLayout
	{
		static constexpr size_t R0 = 0;
		static constexpr size_t STATUS = 256;
		static constexpr size_t LO = 260;
		static constexpr size_t HI = 268;
		static constexpr size_t BADVADDR = 276;
		static constexpr size_t CAUSE = 280;
		static constexpr size_t PC = 284;
		static constexpr size_t F0 = 288;
		static constexpr size_t FCSR = 416;
		static constexpr size_t FIR = 420;
		static constexpr size_t EPC = 424;
		static constexpr size_t R0_UPPER = 428;
		static constexpr size_t LO_UPPER = 684;
		static constexpr size_t HI_UPPER = 692;
		static constexpr size_t SA = 700;
		static constexpr size_t FPU_ACC = 704;
		static constexpr size_t PACKET_BYTES = 708;
	} // namespace RegisterLayout

	struct RegisterSnapshot
	{
		std::array<u128, 32> gpr{};
		u128 lo{};
		u128 hi{};
		u32 status = 0;
		u32 badvaddr = 0;
		u32 cause = 0;
		u32 pc = 0;
		std::array<u32, 32> fpr{};
		u32 fcsr = 0;
		u32 fir = 0;
		u32 epc = 0;
		u32 sa = 0;
		u32 fpu_acc = 0;
	};

	std::vector<u8> EncodeRegisters(const RegisterSnapshot& snapshot);
	std::string HexEncode(const void* data, size_t size);
	std::string FramePacket(std::string_view payload);

	enum class ParserEventKind
	{
		None,
		Packet,
		Interrupt,
		ChecksumError,
		ProtocolError,
	};

	struct ParserEvent
	{
		ParserEventKind kind = ParserEventKind::None;
		std::string payload;
	};

	class PacketParser
	{
	public:
		PacketParser();
		ParserEvent Feed(u8 byte);
		void Reset();

	private:
		enum class State
		{
			Idle,
			Payload,
			Escaped,
			ChecksumHigh,
			ChecksumLow,
		};

		State m_state = State::Idle;
		std::string m_payload;
		u8 m_checksum = 0;
		u8 m_expected_checksum = 0;
		size_t m_wire_payload_size = 0;
	};

	struct MemoryReadRequest
	{
		u32 address = 0;
		u32 length = 0;
	};

	struct BreakpointRequest
	{
		bool insert = false;
		u32 address = 0;
		u32 kind = 0;
	};

	enum class BreakpointPacketKind
	{
		// Not a z/Z packet at all.
		NotBreakpoint,
		// A syntactically valid z/Z packet naming a numeric type other than 0,
		// whether it is one of the types RSP assigns today or one added later. RSP
		// requires an empty reply so the client marks the type unsupported; an error
		// reply would instead claim the type exists and merely failed.
		Unsupported,
		// A malformed z/Z packet or a z0/Z0 request this endpoint refuses. Answered
		// with an error reply.
		Malformed,
		// A well-formed z0/Z0 request.
		SoftwareBreakpoint,
	};

	std::optional<MemoryReadRequest> ParseMemoryRead(std::string_view packet);
	std::optional<BreakpointRequest> ParseSoftwareBreakpoint(std::string_view packet);
	BreakpointPacketKind ClassifyBreakpointPacket(std::string_view packet, BreakpointRequest* request);
	// Selects the exact RSP payload ProcessPacket sends after classification. The
	// success flag is consulted only for a well-formed type-0 request.
	std::string_view SelectBreakpointReplyPayload(
		BreakpointPacketKind kind, bool software_breakpoint_succeeded);
	bool IsSupportedThreadSelect(std::string_view packet);

	// Returns true when the query is recognized. The reply can intentionally be empty.
	bool HandleQuery(std::string_view packet, std::string* reply);
	const std::string& TargetXml();
} // namespace OmegaGdbRSP
