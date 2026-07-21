// SPDX-License-Identifier: GPL-3.0+

#include "DebugTools/Breakpoints.h"
#include "OmegaGdbRSP.h"

#include <gtest/gtest.h>

#include <array>
#include <string>
#include <vector>

namespace
{
	template <typename T>
	T ReadLittleEndian(const std::vector<u8>& bytes, const size_t offset)
	{
		T value = 0;
		for (size_t i = 0; i < sizeof(T); i++)
			value |= static_cast<T>(bytes[offset + i]) << (i * 8);
		return value;
	}

	OmegaGdbRSP::ParserEvent FeedPacket(OmegaGdbRSP::PacketParser* parser, const std::string& packet)
	{
		OmegaGdbRSP::ParserEvent event;
		for (const char byte : packet)
		{
			event = parser->Feed(static_cast<u8>(byte));
			if (event.kind != OmegaGdbRSP::ParserEventKind::None)
				return event;
		}
		return event;
	}
} // namespace

TEST(OmegaGdbRSP, RegisterPacketUsesExactR5900Layout)
{
	OmegaGdbRSP::RegisterSnapshot snapshot;
	for (u32 i = 0; i < 32; i++)
	{
		snapshot.gpr[i].lo = 0x1000000000000000ULL + i;
		snapshot.gpr[i].hi = 0x2000000000000000ULL + i;
		snapshot.fpr[i] = 0x30000000U + i;
	}
	snapshot.status = 0x41424344;
	snapshot.lo.lo = 0x5152535455565758ULL;
	snapshot.lo.hi = 0x6162636465666768ULL;
	snapshot.hi.lo = 0x7172737475767778ULL;
	snapshot.hi.hi = 0x8182838485868788ULL;
	snapshot.badvaddr = 0x91929394;
	snapshot.cause = 0xa1a2a3a4;
	snapshot.pc = 0xb1b2b3b4;
	snapshot.fcsr = 0xc1c2c3c4;
	snapshot.fir = 0xd1d2d3d4;
	snapshot.epc = 0xe1e2e3e4;
	snapshot.sa = 0xf1f2f3f4;
	snapshot.fpu_acc = 0x01020304;

	const std::vector<u8> bytes = OmegaGdbRSP::EncodeRegisters(snapshot);
	EXPECT_EQ(bytes.size(), 708U);
	EXPECT_EQ(OmegaGdbRSP::HexEncode(bytes.data(), bytes.size()).size(), 1416U);
	EXPECT_EQ(ReadLittleEndian<u64>(bytes, 0), snapshot.gpr[0].lo);
	EXPECT_EQ(ReadLittleEndian<u64>(bytes, 31 * 8), snapshot.gpr[31].lo);
	EXPECT_EQ(ReadLittleEndian<u32>(bytes, 256), snapshot.status);
	EXPECT_EQ(ReadLittleEndian<u64>(bytes, 260), snapshot.lo.lo);
	EXPECT_EQ(ReadLittleEndian<u64>(bytes, 268), snapshot.hi.lo);
	EXPECT_EQ(ReadLittleEndian<u32>(bytes, 276), snapshot.badvaddr);
	EXPECT_EQ(ReadLittleEndian<u32>(bytes, 280), snapshot.cause);
	EXPECT_EQ(ReadLittleEndian<u32>(bytes, 284), snapshot.pc);
	EXPECT_EQ(ReadLittleEndian<u32>(bytes, 288), snapshot.fpr[0]);
	EXPECT_EQ(ReadLittleEndian<u32>(bytes, 288 + (31 * 4)), snapshot.fpr[31]);
	EXPECT_EQ(ReadLittleEndian<u32>(bytes, 416), snapshot.fcsr);
	EXPECT_EQ(ReadLittleEndian<u32>(bytes, 420), snapshot.fir);
	EXPECT_EQ(ReadLittleEndian<u32>(bytes, 424), snapshot.epc);
	EXPECT_EQ(ReadLittleEndian<u64>(bytes, 428), snapshot.gpr[0].hi);
	EXPECT_EQ(ReadLittleEndian<u64>(bytes, 428 + (31 * 8)), snapshot.gpr[31].hi);
	EXPECT_EQ(ReadLittleEndian<u64>(bytes, 684), snapshot.lo.hi);
	EXPECT_EQ(ReadLittleEndian<u64>(bytes, 692), snapshot.hi.hi);
	EXPECT_EQ(ReadLittleEndian<u32>(bytes, 700), snapshot.sa);
	EXPECT_EQ(ReadLittleEndian<u32>(bytes, 704), snapshot.fpu_acc);
}

TEST(OmegaGdbRSP, TargetDescriptionIsInlineAndComplete)
{
	const std::string& xml = OmegaGdbRSP::TargetXml();
	EXPECT_NE(xml.find("<architecture>mips:5900</architecture>"), std::string::npos);
	EXPECT_NE(xml.find("feature name=\"org.gnu.gdb.mips.cpu\""), std::string::npos);
	EXPECT_NE(xml.find("feature name=\"org.gnu.gdb.mips.cp0\""), std::string::npos);
	EXPECT_NE(xml.find("feature name=\"org.gnu.gdb.mips.fpu\""), std::string::npos);
	EXPECT_NE(xml.find("feature name=\"org.openomega.ps2.ee\""), std::string::npos);
	EXPECT_NE(xml.find("name=\"pc\" bitsize=\"32\" regnum=\"37\""), std::string::npos);
	EXPECT_NE(xml.find("name=\"epc\" bitsize=\"32\" regnum=\"72\""), std::string::npos);
	EXPECT_NE(xml.find("name=\"fpu_acc\" bitsize=\"32\" regnum=\"108\""), std::string::npos);
	EXPECT_EQ(xml.find("xi:include"), std::string::npos);
	for (u32 regnum = 0; regnum <= 108; regnum++)
	{
		const std::string needle = "regnum=\"" + std::to_string(regnum) + "\"";
		const size_t first = xml.find(needle);
		ASSERT_NE(first, std::string::npos) << "missing regnum " << regnum;
		EXPECT_EQ(xml.find(needle, first + needle.size()), std::string::npos) << "duplicate regnum " << regnum;
	}
}

TEST(OmegaGdbRSP, ParserAcceptsEscapedAndEmptyPackets)
{
	OmegaGdbRSP::PacketParser parser;
	const std::string payload("g$#}*", 5);
	OmegaGdbRSP::ParserEvent event = FeedPacket(&parser, OmegaGdbRSP::FramePacket(payload));
	EXPECT_EQ(event.kind, OmegaGdbRSP::ParserEventKind::Packet);
	EXPECT_EQ(event.payload, payload);

	event = FeedPacket(&parser, "$#00");
	EXPECT_EQ(event.kind, OmegaGdbRSP::ParserEventKind::Packet);
	EXPECT_TRUE(event.payload.empty());
}

TEST(OmegaGdbRSP, ParserRejectsBadChecksumAndOversizePayload)
{
	OmegaGdbRSP::PacketParser parser;
	OmegaGdbRSP::ParserEvent event = FeedPacket(&parser, "$g#00");
	EXPECT_EQ(event.kind, OmegaGdbRSP::ParserEventKind::ChecksumError);

	EXPECT_EQ(parser.Feed('$').kind, OmegaGdbRSP::ParserEventKind::None);
	for (size_t i = 0; i < OmegaGdbRSP::MAX_PACKET_PAYLOAD; i++)
		EXPECT_EQ(parser.Feed('a').kind, OmegaGdbRSP::ParserEventKind::None);
	event = parser.Feed('a');
	EXPECT_EQ(event.kind, OmegaGdbRSP::ParserEventKind::ProtocolError);

	event = parser.Feed(0x03);
	EXPECT_EQ(event.kind, OmegaGdbRSP::ParserEventKind::Interrupt);
}

TEST(OmegaGdbRSP, ParserResynchronizesOnUnescapedPacketStart)
{
	// A '$' arriving mid-payload means the packet in flight was truncated. The
	// following well-formed packet must survive rather than being absorbed into
	// the damaged one and failing its checksum.
	OmegaGdbRSP::PacketParser parser;
	OmegaGdbRSP::ParserEvent event = FeedPacket(&parser, "$m0,4$g#67");
	EXPECT_EQ(event.kind, OmegaGdbRSP::ParserEventKind::Packet);
	EXPECT_EQ(event.payload, "g");

	// A '$' in either checksum nibble position must also resynchronize instead of
	// reporting a protocol error, which the server escalates to a disconnect.
	parser.Reset();
	event = FeedPacket(&parser, "$g#$g#67");
	EXPECT_EQ(event.kind, OmegaGdbRSP::ParserEventKind::Packet);
	EXPECT_EQ(event.payload, "g");

	parser.Reset();
	event = FeedPacket(&parser, "$g#6$g#67");
	EXPECT_EQ(event.kind, OmegaGdbRSP::ParserEventKind::Packet);
	EXPECT_EQ(event.payload, "g");

	// Resynchronizing must not leave stale payload or checksum state behind.
	parser.Reset();
	event = FeedPacket(&parser, "$qqqq$#00");
	EXPECT_EQ(event.kind, OmegaGdbRSP::ParserEventKind::Packet);
	EXPECT_TRUE(event.payload.empty());
}

TEST(OmegaGdbRSP, ParserKeepsEscapedPacketStartAsPayload)
{
	// "}$" is the legal escape for 0x04 and must decode as data, not resynchronize.
	OmegaGdbRSP::PacketParser parser;
	const OmegaGdbRSP::ParserEvent event = FeedPacket(&parser, "$}$#a1");
	EXPECT_EQ(event.kind, OmegaGdbRSP::ParserEventKind::Packet);
	ASSERT_EQ(event.payload.size(), 1U);
	EXPECT_EQ(static_cast<u8>(event.payload[0]), 0x04);
}

TEST(OmegaGdbRSP, QueryRepliesAreBounded)
{
	std::string reply;
	ASSERT_TRUE(OmegaGdbRSP::HandleQuery("qSupported:multiprocess+", &reply));
	EXPECT_EQ(reply, "PacketSize=1000;qXfer:features:read+");
	EXPECT_FALSE(OmegaGdbRSP::HandleQuery("qSupportedBogus", &reply));

	ASSERT_TRUE(OmegaGdbRSP::HandleQuery("qXfer:features:read:target.xml:0,fff", &reply));
	EXPECT_LE(reply.size(), OmegaGdbRSP::MAX_PACKET_PAYLOAD);
	EXPECT_EQ(reply.front(), 'm');
	ASSERT_TRUE(OmegaGdbRSP::HandleQuery("qXfer:features:read:target.xml:0,1000", &reply));
	EXPECT_LE(reply.size(), OmegaGdbRSP::MAX_PACKET_PAYLOAD);
	EXPECT_EQ(reply.front(), 'm');
	ASSERT_TRUE(OmegaGdbRSP::HandleQuery("qXfer:features:read:target.xml:ffffffffffffffff,10", &reply));
	EXPECT_EQ(reply, "l");
}

TEST(OmegaGdbRSP, MemoryReadsAreBoundedAndDoNotWrap)
{
	const std::optional<OmegaGdbRSP::MemoryReadRequest> valid =
		OmegaGdbRSP::ParseMemoryRead("mfffffffc,4");
	ASSERT_TRUE(valid.has_value());
	EXPECT_EQ(valid->address, 0xfffffffcU);
	EXPECT_EQ(valid->length, 4U);
	EXPECT_TRUE(OmegaGdbRSP::ParseMemoryRead("m0,800").has_value());
	EXPECT_FALSE(OmegaGdbRSP::ParseMemoryRead("m0,801").has_value());
	EXPECT_FALSE(OmegaGdbRSP::ParseMemoryRead("m0,0").has_value());
	EXPECT_FALSE(OmegaGdbRSP::ParseMemoryRead("mfffffffc,5").has_value());
	EXPECT_FALSE(OmegaGdbRSP::ParseMemoryRead("mnothex,4").has_value());
}

TEST(OmegaGdbRSP, SoftwareBreakpointsRequireAlignedR5900Instructions)
{
	const std::optional<OmegaGdbRSP::BreakpointRequest> insert =
		OmegaGdbRSP::ParseSoftwareBreakpoint("Z0,00100000,4");
	ASSERT_TRUE(insert.has_value());
	EXPECT_TRUE(insert->insert);
	EXPECT_EQ(insert->address, 0x00100000U);
	EXPECT_TRUE(OmegaGdbRSP::ParseSoftwareBreakpoint("z0,00100000,4").has_value());
	EXPECT_FALSE(OmegaGdbRSP::ParseSoftwareBreakpoint("Z0,00100002,4").has_value());
	EXPECT_FALSE(OmegaGdbRSP::ParseSoftwareBreakpoint("Z0,00100000,2").has_value());
	EXPECT_FALSE(OmegaGdbRSP::ParseSoftwareBreakpoint("Z1,00100000,4").has_value());
}

TEST(OmegaGdbRSP, UnsupportedBreakpointTypesAreReportedAsUnimplemented)
{
	OmegaGdbRSP::BreakpointRequest request;
	EXPECT_EQ(OmegaGdbRSP::ClassifyBreakpointPacket("Z0,00100000,4", &request),
		OmegaGdbRSP::BreakpointPacketKind::SoftwareBreakpoint);
	EXPECT_TRUE(request.insert);
	EXPECT_EQ(request.address, 0x00100000U);

	request = {};
	EXPECT_EQ(OmegaGdbRSP::ClassifyBreakpointPacket("z0,00100000,4", &request),
		OmegaGdbRSP::BreakpointPacketKind::SoftwareBreakpoint);
	EXPECT_FALSE(request.insert);

	// Hardware breakpoints and the three watchpoint flavours are unimplemented, so
	// they must classify as unsupported and draw an empty reply on the wire.
	for (const char* packet : {"Z1,00100000,4", "Z2,00100000,4", "Z3,00100000,4", "Z4,00100000,4",
			 "z1,00100000,4", "z4,00100000,4"})
	{
		EXPECT_EQ(OmegaGdbRSP::ClassifyBreakpointPacket(packet, &request),
			OmegaGdbRSP::BreakpointPacketKind::Unsupported)
			<< packet;
	}

	// Software breakpoint requests this endpoint refuses stay error replies: the
	// type is implemented, this particular request is not acceptable.
	for (const char* packet : {"Z0,00100002,4", "Z0,00100000,2", "Z0,00100000,4;X1,0", "Z0", "z",
			 "Z5,00100000,4"})
	{
		EXPECT_EQ(OmegaGdbRSP::ClassifyBreakpointPacket(packet, &request),
			OmegaGdbRSP::BreakpointPacketKind::Malformed)
			<< packet;
	}

	EXPECT_EQ(OmegaGdbRSP::ClassifyBreakpointPacket("m0,4", &request),
		OmegaGdbRSP::BreakpointPacketKind::NotBreakpoint);
	EXPECT_EQ(OmegaGdbRSP::ClassifyBreakpointPacket("", &request),
		OmegaGdbRSP::BreakpointPacketKind::NotBreakpoint);
}

TEST(OmegaGdbRSP, ThreadSelectionIsNarrowAndSingleThreaded)
{
	EXPECT_TRUE(OmegaGdbRSP::IsSupportedThreadSelect("Hg0"));
	EXPECT_TRUE(OmegaGdbRSP::IsSupportedThreadSelect("Hg1"));
	EXPECT_TRUE(OmegaGdbRSP::IsSupportedThreadSelect("Hc-1"));
	EXPECT_TRUE(OmegaGdbRSP::IsSupportedThreadSelect("Hc0"));
	EXPECT_TRUE(OmegaGdbRSP::IsSupportedThreadSelect("Hc1"));
	EXPECT_FALSE(OmegaGdbRSP::IsSupportedThreadSelect(""));
	EXPECT_FALSE(OmegaGdbRSP::IsSupportedThreadSelect("Hg-1"));
	EXPECT_FALSE(OmegaGdbRSP::IsSupportedThreadSelect("Hg2"));
	EXPECT_FALSE(OmegaGdbRSP::IsSupportedThreadSelect("Hc2"));
	EXPECT_FALSE(OmegaGdbRSP::IsSupportedThreadSelect("Hc1;extra"));
}

TEST(OmegaGdbRSP, ExactRemovalPreservesOverlappingBreakpoint)
{
	BreakPoint persistent;
	persistent.cpu = BREAKPOINT_EE;
	persistent.addr = 0x00100000;
	persistent.enabled = true;

	BreakPoint temporary = persistent;
	temporary.temporary = true;
	temporary.stepping = true;

	BreakPoint iop = persistent;
	iop.cpu = BREAKPOINT_IOP;

	std::vector<BreakPoint> breakpoints{persistent, temporary, iop};
	ASSERT_TRUE(BreakPointHelpers::EraseExact(breakpoints, BREAKPOINT_EE, 0x00100000, true));
	ASSERT_EQ(breakpoints.size(), 2U);
	EXPECT_EQ(breakpoints[0].cpu, BREAKPOINT_EE);
	EXPECT_FALSE(breakpoints[0].temporary);
	EXPECT_EQ(breakpoints[1].cpu, BREAKPOINT_IOP);
	EXPECT_FALSE(BreakPointHelpers::EraseExact(breakpoints, BREAKPOINT_EE, 0x00100000, true));
}
