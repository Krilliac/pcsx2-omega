// SPDX-License-Identifier: GPL-3.0+

#include "OmegaGdbRSP.h"

#include <algorithm>
#include <limits>

namespace OmegaGdbRSP
{
	static_assert(RegisterLayout::STATUS == RegisterLayout::R0 + (32 * sizeof(u64)));
	static_assert(RegisterLayout::LO == RegisterLayout::STATUS + sizeof(u32));
	static_assert(RegisterLayout::HI == RegisterLayout::LO + sizeof(u64));
	static_assert(RegisterLayout::BADVADDR == RegisterLayout::HI + sizeof(u64));
	static_assert(RegisterLayout::CAUSE == RegisterLayout::BADVADDR + sizeof(u32));
	static_assert(RegisterLayout::PC == RegisterLayout::CAUSE + sizeof(u32));
	static_assert(RegisterLayout::F0 == RegisterLayout::PC + sizeof(u32));
	static_assert(RegisterLayout::FCSR == RegisterLayout::F0 + (32 * sizeof(u32)));
	static_assert(RegisterLayout::FIR == RegisterLayout::FCSR + sizeof(u32));
	static_assert(RegisterLayout::EPC == RegisterLayout::FIR + sizeof(u32));
	static_assert(RegisterLayout::R0_UPPER == RegisterLayout::EPC + sizeof(u32));
	static_assert(RegisterLayout::LO_UPPER == RegisterLayout::R0_UPPER + (32 * sizeof(u64)));
	static_assert(RegisterLayout::HI_UPPER == RegisterLayout::LO_UPPER + sizeof(u64));
	static_assert(RegisterLayout::SA == RegisterLayout::HI_UPPER + sizeof(u64));
	static_assert(RegisterLayout::FPU_ACC == RegisterLayout::SA + sizeof(u32));
	static_assert(RegisterLayout::PACKET_BYTES == RegisterLayout::FPU_ACC + sizeof(u32));

	namespace
	{
		constexpr char HEX[] = "0123456789abcdef";

		int HexDigit(const char value)
		{
			if (value >= '0' && value <= '9')
				return value - '0';
			if (value >= 'a' && value <= 'f')
				return value - 'a' + 10;
			if (value >= 'A' && value <= 'F')
				return value - 'A' + 10;
			return -1;
		}

		bool ParseHexU64(const std::string_view text, u64* value)
		{
			if (text.empty() || text.size() > 16)
				return false;

			u64 parsed = 0;
			for (const char c : text)
			{
				const int digit = HexDigit(c);
				if (digit < 0 || parsed > ((std::numeric_limits<u64>::max() - static_cast<u64>(digit)) >> 4))
					return false;
				parsed = (parsed << 4) | static_cast<u64>(digit);
			}

			*value = parsed;
			return true;
		}

		bool ParseDecimalU64(const std::string_view text, u64* value)
		{
			if (text.empty())
				return false;

			u64 parsed = 0;
			for (const char c : text)
			{
				if (c < '0' || c > '9')
					return false;
				const u64 digit = static_cast<u64>(c - '0');
				if (parsed > ((std::numeric_limits<u64>::max() - digit) / 10))
					return false;
				parsed = (parsed * 10) + digit;
			}

			*value = parsed;
			return true;
		}

		struct BreakpointPacketFields
		{
			u64 type = 0;
			u64 address = 0;
			u64 kind = 0;
		};

		bool ParseBreakpointPacketFields(const std::string_view packet, BreakpointPacketFields* fields)
		{
			if (packet.empty() || (packet.front() != 'Z' && packet.front() != 'z'))
				return false;

			const size_t type_comma = packet.find(',', 1);
			if (type_comma == std::string_view::npos)
				return false;
			const size_t address_comma = packet.find(',', type_comma + 1);
			if (address_comma == std::string_view::npos ||
				packet.find(',', address_comma + 1) != std::string_view::npos)
			{
				return false;
			}

			BreakpointPacketFields parsed;
			if (!ParseDecimalU64(packet.substr(1, type_comma - 1), &parsed.type) ||
				!ParseHexU64(packet.substr(type_comma + 1, address_comma - type_comma - 1), &parsed.address) ||
				!ParseHexU64(packet.substr(address_comma + 1), &parsed.kind))
			{
				return false;
			}

			*fields = parsed;
			return true;
		}

		template <typename T>
		void AppendLittleEndian(std::vector<u8>* output, T value)
		{
			for (size_t i = 0; i < sizeof(T); i++)
				output->push_back(static_cast<u8>(value >> (i * 8)));
		}

		void AppendRegister(std::string* xml, const char* name, const u32 bitsize, const u32 regnum,
			const char* type, const char* group)
		{
			xml->append("    <reg name=\"");
			xml->append(name);
			xml->append("\" bitsize=\"");
			xml->append(std::to_string(bitsize));
			xml->append("\" regnum=\"");
			xml->append(std::to_string(regnum));
			xml->append("\" type=\"");
			xml->append(type);
			xml->append("\" group=\"");
			xml->append(group);
			xml->append("\"/>\n");
		}

		std::string BuildTargetXml()
		{
			std::string xml;
			xml.reserve(9000);
			xml.append("<?xml version=\"1.0\"?>\n");
			xml.append("<!DOCTYPE target SYSTEM \"gdb-target.dtd\">\n");
			xml.append("<target version=\"1.0\">\n");
			xml.append("  <architecture>mips:5900</architecture>\n");
			xml.append("  <feature name=\"org.gnu.gdb.mips.cpu\">\n");
			for (u32 i = 0; i < 32; i++)
			{
				const std::string name = "r" + std::to_string(i);
				AppendRegister(&xml, name.c_str(), 64, i, "uint64", "general");
			}
			AppendRegister(&xml, "lo", 64, 33, "uint64", "general");
			AppendRegister(&xml, "hi", 64, 34, "uint64", "general");
			AppendRegister(&xml, "pc", 32, 37, "code_ptr", "general");
			xml.append("  </feature>\n");

			xml.append("  <feature name=\"org.gnu.gdb.mips.cp0\">\n");
			AppendRegister(&xml, "status", 32, 32, "uint32", "system");
			AppendRegister(&xml, "badvaddr", 32, 35, "uint32", "system");
			AppendRegister(&xml, "cause", 32, 36, "uint32", "system");
			xml.append("  </feature>\n");

			xml.append("  <feature name=\"org.gnu.gdb.mips.fpu\">\n");
			for (u32 i = 0; i < 32; i++)
			{
				const std::string name = "f" + std::to_string(i);
				AppendRegister(&xml, name.c_str(), 32, 38 + i, "ieee_single", "float");
			}
			AppendRegister(&xml, "fcsr", 32, 70, "uint32", "float");
			AppendRegister(&xml, "fir", 32, 71, "uint32", "float");
			xml.append("  </feature>\n");

			xml.append("  <feature name=\"org.openomega.ps2.ee\">\n");
			AppendRegister(&xml, "epc", 32, 72, "uint32", "system");
			for (u32 i = 0; i < 32; i++)
			{
				const std::string name = "r" + std::to_string(i) + "_upper";
				AppendRegister(&xml, name.c_str(), 64, 73 + i, "uint64", "general");
			}
			AppendRegister(&xml, "lo_upper", 64, 105, "uint64", "general");
			AppendRegister(&xml, "hi_upper", 64, 106, "uint64", "general");
			AppendRegister(&xml, "sa", 32, 107, "uint32", "general");
			AppendRegister(&xml, "fpu_acc", 32, 108, "ieee_single", "float");
			xml.append("  </feature>\n");
			xml.append("</target>\n");
			return xml;
		}
	} // namespace

	std::vector<u8> EncodeRegisters(const RegisterSnapshot& snapshot)
	{
		std::vector<u8> output;
		output.reserve(RegisterLayout::PACKET_BYTES);

		for (const u128& reg : snapshot.gpr)
			AppendLittleEndian(&output, reg.lo);
		AppendLittleEndian(&output, snapshot.status);
		AppendLittleEndian(&output, snapshot.lo.lo);
		AppendLittleEndian(&output, snapshot.hi.lo);
		AppendLittleEndian(&output, snapshot.badvaddr);
		AppendLittleEndian(&output, snapshot.cause);
		AppendLittleEndian(&output, snapshot.pc);
		for (const u32 reg : snapshot.fpr)
			AppendLittleEndian(&output, reg);
		AppendLittleEndian(&output, snapshot.fcsr);
		AppendLittleEndian(&output, snapshot.fir);
		AppendLittleEndian(&output, snapshot.epc);
		for (const u128& reg : snapshot.gpr)
			AppendLittleEndian(&output, reg.hi);
		AppendLittleEndian(&output, snapshot.lo.hi);
		AppendLittleEndian(&output, snapshot.hi.hi);
		AppendLittleEndian(&output, snapshot.sa);
		AppendLittleEndian(&output, snapshot.fpu_acc);

		return output;
	}

	std::string HexEncode(const void* data, const size_t size)
	{
		const u8* bytes = static_cast<const u8*>(data);
		std::string output;
		output.resize(size * 2);
		for (size_t i = 0; i < size; i++)
		{
			output[i * 2] = HEX[bytes[i] >> 4];
			output[(i * 2) + 1] = HEX[bytes[i] & 0xf];
		}
		return output;
	}

	std::string FramePacket(const std::string_view payload)
	{
		std::string output;
		output.reserve(payload.size() + 4);
		output.push_back('$');
		u8 checksum = 0;
		for (const u8 byte : payload)
		{
			if (byte == '$' || byte == '#' || byte == '}' || byte == '*')
			{
				output.push_back('}');
				output.push_back(static_cast<char>(byte ^ 0x20));
				checksum = static_cast<u8>(checksum + static_cast<u8>('}') + static_cast<u8>(byte ^ 0x20));
			}
			else
			{
				output.push_back(static_cast<char>(byte));
				checksum = static_cast<u8>(checksum + byte);
			}
		}
		output.push_back('#');
		output.push_back(HEX[checksum >> 4]);
		output.push_back(HEX[checksum & 0xf]);
		return output;
	}

	PacketParser::PacketParser()
	{
		m_payload.reserve(MAX_PACKET_PAYLOAD);
	}

	void PacketParser::Reset()
	{
		m_state = State::Idle;
		m_payload.clear();
		m_checksum = 0;
		m_expected_checksum = 0;
		m_wire_payload_size = 0;
	}

	ParserEvent PacketParser::Feed(const u8 byte)
	{
		if (m_state == State::Idle)
		{
			if (byte == 0x03)
				return {ParserEventKind::Interrupt, {}};
			if (byte == '$')
			{
				Reset();
				m_state = State::Payload;
			}
			return {};
		}

		// A raw '$' cannot legally appear inside a payload or a checksum field: the
		// sender must escape it. Seeing one means the packet in flight was truncated
		// or corrupted, so resynchronize onto the new packet. Without this the stray
		// '$' is folded into the current payload and the following well-formed packet
		// is destroyed with it, and a '$' arriving in a checksum field is reported as
		// a protocol error that tears down the whole session.
		//
		// State::Escaped is deliberately excluded: "}$" is the legal encoding of 0x04
		// and must keep decoding as payload data.
		if (byte == '$' && m_state != State::Escaped)
		{
			Reset();
			m_state = State::Payload;
			return {};
		}

		switch (m_state)
		{
			case State::Payload:
				if (byte == '#')
				{
					m_state = State::ChecksumHigh;
					return {};
				}
				m_checksum = static_cast<u8>(m_checksum + byte);
				m_wire_payload_size++;
				if (m_wire_payload_size > MAX_PACKET_PAYLOAD)
				{
					Reset();
					return {ParserEventKind::ProtocolError, {}};
				}
				if (byte == '}')
				{
					m_state = State::Escaped;
					return {};
				}
				m_payload.push_back(static_cast<char>(byte));
				return {};

			case State::Escaped:
				m_checksum = static_cast<u8>(m_checksum + byte);
				m_wire_payload_size++;
				if (m_wire_payload_size > MAX_PACKET_PAYLOAD || m_payload.size() >= MAX_PACKET_PAYLOAD)
				{
					Reset();
					return {ParserEventKind::ProtocolError, {}};
				}
				m_payload.push_back(static_cast<char>(byte ^ 0x20));
				m_state = State::Payload;
				return {};

			case State::ChecksumHigh:
			{
				const int digit = HexDigit(static_cast<char>(byte));
				if (digit < 0)
				{
					Reset();
					return {ParserEventKind::ProtocolError, {}};
				}
				m_expected_checksum = static_cast<u8>(digit << 4);
				m_state = State::ChecksumLow;
				return {};
			}

			case State::ChecksumLow:
			{
				const int digit = HexDigit(static_cast<char>(byte));
				if (digit < 0)
				{
					Reset();
					return {ParserEventKind::ProtocolError, {}};
				}
				m_expected_checksum = static_cast<u8>(m_expected_checksum | static_cast<u8>(digit));
				const bool valid = (m_checksum == m_expected_checksum);
				std::string payload = valid ? std::move(m_payload) : std::string();
				Reset();
				return {valid ? ParserEventKind::Packet : ParserEventKind::ChecksumError, std::move(payload)};
			}

			case State::Idle:
				break;
		}

		Reset();
		return {ParserEventKind::ProtocolError, {}};
	}

	std::optional<MemoryReadRequest> ParseMemoryRead(const std::string_view packet)
	{
		if (packet.size() < 4 || packet.front() != 'm')
			return std::nullopt;

		const size_t comma = packet.find(',', 1);
		if (comma == std::string_view::npos || packet.find(',', comma + 1) != std::string_view::npos)
			return std::nullopt;

		u64 address = 0;
		u64 length = 0;
		if (!ParseHexU64(packet.substr(1, comma - 1), &address) || !ParseHexU64(packet.substr(comma + 1), &length) ||
			address > std::numeric_limits<u32>::max() || length == 0 || length > MAX_MEMORY_READ ||
			address + length > (static_cast<u64>(std::numeric_limits<u32>::max()) + 1))
		{
			return std::nullopt;
		}

		return MemoryReadRequest{static_cast<u32>(address), static_cast<u32>(length)};
	}

	std::optional<BreakpointRequest> ParseSoftwareBreakpoint(const std::string_view packet)
	{
		BreakpointPacketFields fields;
		if (!ParseBreakpointPacketFields(packet, &fields) || packet.size() < 3 || packet[1] != '0' ||
			packet[2] != ',' || fields.type != 0 ||
			fields.address > std::numeric_limits<u32>::max() || (fields.address & 3) != 0 || fields.kind != 4)
		{
			return std::nullopt;
		}

		return BreakpointRequest{
			packet.front() == 'Z', static_cast<u32>(fields.address), static_cast<u32>(fields.kind)};
	}

	BreakpointPacketKind ClassifyBreakpointPacket(const std::string_view packet, BreakpointRequest* request)
	{
		if (packet.empty() || (packet.front() != 'Z' && packet.front() != 'z'))
			return BreakpointPacketKind::NotBreakpoint;

		BreakpointPacketFields fields;
		if (!ParseBreakpointPacketFields(packet, &fields))
			return BreakpointPacketKind::Malformed;

		// Type 0 is the only type this endpoint implements. A syntactically valid
		// request for any other numeric type draws the empty reply RSP reserves for
		// an unrecognized breakpoint type. Parse the complete field first: treating
		// any non-'0' byte as a type would also hide malformed and truncated packets.
		if (fields.type != 0)
			return BreakpointPacketKind::Unsupported;

		const std::optional<BreakpointRequest> parsed = ParseSoftwareBreakpoint(packet);
		if (!parsed.has_value())
			return BreakpointPacketKind::Malformed;

		*request = *parsed;
		return BreakpointPacketKind::SoftwareBreakpoint;
	}

	std::string_view SelectBreakpointReplyPayload(
		const BreakpointPacketKind kind, const bool software_breakpoint_succeeded)
	{
		switch (kind)
		{
			case BreakpointPacketKind::Unsupported:
				return {};
			case BreakpointPacketKind::SoftwareBreakpoint:
				return software_breakpoint_succeeded ? "OK" : "E01";
			case BreakpointPacketKind::Malformed:
			case BreakpointPacketKind::NotBreakpoint:
				return "E01";
		}

		return "E01";
	}

	bool IsSupportedThreadSelect(const std::string_view packet)
	{
		return packet == "Hg0" || packet == "Hg1" || packet == "Hc-1" || packet == "Hc0" || packet == "Hc1";
	}

	bool HandleQuery(const std::string_view packet, std::string* reply)
	{
		if (packet.compare(0, 10, "qSupported") == 0 &&
			(packet.size() == 10 || (packet.size() > 10 && packet[10] == ':')))
		{
			*reply = "PacketSize=1000;qXfer:features:read+";
			return true;
		}

		constexpr std::string_view prefix = "qXfer:features:read:target.xml:";
		if (packet.compare(0, prefix.size(), prefix) == 0)
		{
			const std::string_view range = packet.substr(prefix.size());
			const size_t comma = range.find(',');
			u64 offset = 0;
			u64 length = 0;
			if (comma == std::string_view::npos || range.find(',', comma + 1) != std::string_view::npos ||
				!ParseHexU64(range.substr(0, comma), &offset) || !ParseHexU64(range.substr(comma + 1), &length))
			{
				*reply = "E01";
				return true;
			}

			const std::string& xml = TargetXml();
			if (offset >= xml.size() || length == 0)
			{
				*reply = "l";
				return true;
			}

			const size_t requested_size = static_cast<size_t>(std::min<u64>(length, MAX_PACKET_PAYLOAD - 1));
			const size_t chunk_size = std::min<size_t>(requested_size, xml.size() - static_cast<size_t>(offset));
			*reply = ((static_cast<size_t>(offset) + chunk_size) < xml.size()) ? "m" : "l";
			reply->append(xml, static_cast<size_t>(offset), chunk_size);
			return true;
		}

		return false;
	}

	const std::string& TargetXml()
	{
		static const std::string xml = BuildTargetXml();
		return xml;
	}
} // namespace OmegaGdbRSP
