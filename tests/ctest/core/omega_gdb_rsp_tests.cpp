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
	EXPECT_EQ(request.address, 0x00100000U);

	// Uppercase hexadecimal in the address field is legal, and this one is aligned.
	request = {};
	EXPECT_EQ(OmegaGdbRSP::ClassifyBreakpointPacket("Z0,0010000C,4", &request),
		OmegaGdbRSP::BreakpointPacketKind::SoftwareBreakpoint);
	EXPECT_EQ(request.address, 0x0010000CU);

	// The types RSP assigns today: 1 is a hardware breakpoint, 2 through 4 are the
	// write, read, and access watchpoints. None are implemented here, in either the
	// insert or the remove form.
	for (const char* packet : {"Z1,00100000,4", "Z2,00100000,4", "Z3,00100000,4", "Z4,00100000,4",
			 "z1,00100000,4", "z2,00100000,4", "z3,00100000,4", "z4,00100000,4"})
	{
		EXPECT_EQ(OmegaGdbRSP::ClassifyBreakpointPacket(packet, &request),
			OmegaGdbRSP::BreakpointPacketKind::Unsupported)
			<< packet;
	}

	// Types RSP has not assigned yet are just as unimplemented, and answering them
	// with an error would claim they exist here. This is the case that decides the
	// behaviour of every breakpoint type added after this endpoint was written, so
	// the classification cannot be a fixed list of the types that exist today.
	for (const char* packet : {"Z5,00100000,4", "Z6,00100000,4", "Z7,00100000,4", "Z8,00100000,4",
			 "Z9,00100000,4", "z5,00100000,4", "z6,00100000,4", "z7,00100000,4", "z8,00100000,4",
			 "z9,00100000,4"})
	{
		EXPECT_EQ(OmegaGdbRSP::ClassifyBreakpointPacket(packet, &request),
			OmegaGdbRSP::BreakpointPacketKind::Unsupported)
			<< packet;
	}

	// Any other present type field is a packet this stub does not recognize, and
	// draws the same empty reply. The rest of the packet does not matter: it is
	// never a z0/Z0, so "E01" would report on a request that was never made.
	for (const char* packet : {"Za,00100000,4", "ZA,00100000,4", "z%,00100000,4", "Z,00100000,4",
			 "Z1", "z4", "Z5"})
	{
		EXPECT_EQ(OmegaGdbRSP::ClassifyBreakpointPacket(packet, &request),
			OmegaGdbRSP::BreakpointPacketKind::Unsupported)
			<< packet;
	}

	// A z0/Z0 this endpoint refuses stays an error reply: the type is implemented,
	// this particular request is not acceptable.
	for (const char* packet : {
			 "Z0,00100002,4", // address is not four-byte aligned
			 "Z0,00100001,4", // address is not four-byte aligned
			 "Z0,00100000,2", // kind is not a whole R5900 instruction
			 "Z0,00100000,0", // kind is not a whole R5900 instruction
			 "Z0,100000000,4", // address is outside the 32-bit guest space
			 "Z0,10000000000000000,4", // address field is wider than 64 bits
			 "Z0,,00000004", // empty address field
			 "Z0,00100000,", // empty kind field
			 "Z0,00100000", // no kind field at all
			 "Z0,zzzzzzzz,4", // address field is not hexadecimal
			 "Z0,00100000,4;X1,0", // trailing conditional command list
			 "Z00,00100000,4", // type field is not a bare "0"
			 "Z0,4", // too short to be a complete request
			 "Z0", "z0", // truncated to the type field
			 "Z", "z", // no type field at all, so not a request for another type
		 })
	{
		EXPECT_EQ(OmegaGdbRSP::ClassifyBreakpointPacket(packet, &request),
			OmegaGdbRSP::BreakpointPacketKind::Malformed)
			<< packet;
	}

	for (const char* packet : {"m0,4", "", "g", "Hg0", "qSupported", "y0,00100000,4"})
	{
		EXPECT_EQ(OmegaGdbRSP::ClassifyBreakpointPacket(packet, &request),
			OmegaGdbRSP::BreakpointPacketKind::NotBreakpoint)
			<< packet;
	}

	// A rejected classification must leave the request out-parameter alone. The
	// server only reads it in the SoftwareBreakpoint case, so a partially filled
	// request escaping a rejection would be a breakpoint nobody asked for.
	OmegaGdbRSP::BreakpointRequest scribbled;
	scribbled.insert = true;
	scribbled.address = 0xdeadbeefU;
	scribbled.kind = 0x5aU;
	const OmegaGdbRSP::BreakpointRequest sentinel = scribbled;
	for (const char* packet : {"Z1,00100000,4", "Z5,00100000,4", "Z0,00100002,4", "Z", "m0,4", ""})
	{
		OmegaGdbRSP::ClassifyBreakpointPacket(packet, &scribbled);
		EXPECT_EQ(scribbled.insert, sentinel.insert) << packet;
		EXPECT_EQ(scribbled.address, sentinel.address) << packet;
		EXPECT_EQ(scribbled.kind, sentinel.kind) << packet;
	}
}

TEST(OmegaGdbRSP, BreakpointClassificationsMapToDistinctWireReplies)
{
	// The two rejections are different packets on the wire, not two spellings of a
	// failure. OmegaGdbServer::ProcessPacket answers Unsupported with an empty
	// payload and every other rejection with "E01"; the table below restates that
	// mapping so a change to the classification is read together with the reply it
	// selects. The selection itself lives in ProcessPacket, which needs a connected
	// socket, and is not exercised here.
	const auto rejection_reply = [](const OmegaGdbRSP::BreakpointPacketKind kind) -> std::string {
		switch (kind)
		{
			case OmegaGdbRSP::BreakpointPacketKind::Unsupported:
				return OmegaGdbRSP::FramePacket("");
			case OmegaGdbRSP::BreakpointPacketKind::Malformed:
			case OmegaGdbRSP::BreakpointPacketKind::NotBreakpoint:
				return OmegaGdbRSP::FramePacket("E01");
			case OmegaGdbRSP::BreakpointPacketKind::SoftwareBreakpoint:
				break;
		}
		return "<accepted, not a rejection>";
	};

	// An empty reply is still a framed packet, not silence: GDB waits for a reply to
	// every packet it sends and reads "$#00" as "this packet is not recognized".
	EXPECT_EQ(OmegaGdbRSP::FramePacket(""), "$#00");
	EXPECT_EQ(OmegaGdbRSP::FramePacket("E01"), "$E01#a6");
	EXPECT_NE(OmegaGdbRSP::FramePacket(""), OmegaGdbRSP::FramePacket("E01"));

	OmegaGdbRSP::BreakpointRequest request;
	for (const char* packet : {"Z1,00100000,4", "z4,00100000,4", "Z5,00100000,4", "z9,00100000,4"})
		EXPECT_EQ(rejection_reply(OmegaGdbRSP::ClassifyBreakpointPacket(packet, &request)), "$#00") << packet;

	for (const char* packet : {"Z0,00100002,4", "Z0,00100000,2", "Z0", "Z"})
		EXPECT_EQ(rejection_reply(OmegaGdbRSP::ClassifyBreakpointPacket(packet, &request)), "$E01#a6") << packet;

	// A well-formed z0/Z0 is neither: it reaches the CPU thread and its reply comes
	// from the breakpoint insertion itself.
	EXPECT_EQ(rejection_reply(OmegaGdbRSP::ClassifyBreakpointPacket("Z0,00100000,4", &request)),
		"<accepted, not a rejection>");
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
