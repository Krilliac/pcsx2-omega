// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

// Pure, bounded state model for the private Omega scene-correlation producer.
//
// This layer deliberately has no PCSX2 globals, threading, file I/O, environment
// parsing, or report serialization. The service layer owns synchronization and
// converts private runtime identities into PrivateKey values. PrivateKey values
// are retained only for first-seen interning and are never exposed by the model's
// result vectors.
namespace OmegaSceneTraceModel
{
	template <typename Tag>
	struct Id
	{
		std::uint32_t value = 0;

		constexpr bool IsValid() const { return value != 0; }
		explicit constexpr operator bool() const { return IsValid(); }

		friend constexpr bool operator==(const Id lhs, const Id rhs) { return lhs.value == rhs.value; }
		friend constexpr bool operator!=(const Id lhs, const Id rhs) { return !(lhs == rhs); }
		friend constexpr bool operator<(const Id lhs, const Id rhs) { return lhs.value < rhs.value; }
	};

	using FrameId = Id<struct FrameIdTag>;
	using SpanId = Id<struct SpanIdTag>;
	using EeSiteId = Id<struct EeSiteIdTag>;
	using RecordId = Id<struct RecordIdTag>;
	using CameraComponentId = Id<struct CameraComponentIdTag>;
	using VifDestinationExtentId = Id<struct VifDestinationExtentIdTag>;
	using GsStateId = Id<struct GsStateIdTag>;
	using DrawId = Id<struct DrawIdTag>;

	// Process-private source identity used only to allocate deterministic, dense,
	// first-seen IDs. It must never be copied into a sanitized report.
	struct PrivateKey
	{
		std::uint64_t high = 0;
		std::uint64_t low = 0;

		friend constexpr bool operator==(const PrivateKey& lhs, const PrivateKey& rhs)
		{
			return lhs.high == rhs.high && lhs.low == rhs.low;
		}
		friend constexpr bool operator!=(const PrivateKey& lhs, const PrivateKey& rhs) { return !(lhs == rhs); }
	};

	enum class Phase : std::uint8_t
	{
		Configuring,
		Prepared,
		Capturing,
		CpuClosed,
		Complete,
		Aborted,
	};

	enum class Capacity : std::uint8_t
	{
		None,
		Frames,
		Spans,
		EeSites,
		Records,
		CameraComponents,
		VifDestinationExtents,
		InlRows,
		VifRows,
		Draws,
		Edges,
		GsStateKeys,
		TaggedPackets,
	};

	enum class Error : std::uint8_t
	{
		None,
		InvalidPhase,
		InvalidArgument,
		InvalidId,
		CapacityExceeded,
		Conflict,
		NonFiniteValue,
		ArithmeticOverflow,
		SubmissionAlreadyOpen,
		NoSubmissionOpen,
		NoPendingDraw,
		SubmissionStillOpen,
		PendingDraw,
	};

	struct Status
	{
		Error error = Error::None;
		Capacity capacity = Capacity::None;

		constexpr bool Ok() const { return error == Error::None; }
		explicit constexpr operator bool() const { return Ok(); }
	};

	template <typename T>
	struct Result
	{
		Status status{};
		T value{};

		constexpr bool Ok() const { return status.Ok(); }
		explicit constexpr operator bool() const { return Ok(); }
	};

	struct Limits
	{
		std::size_t frames = 240;
		std::size_t spans = 16;
		std::size_t ee_sites = 512;
		std::size_t records = 1024;
		std::size_t camera_components = 64;
		std::size_t inl_rows = 65536;
		std::size_t vif_rows = 65536;
		std::size_t draws = 131072;
		std::size_t edges = 262144;
		std::size_t gs_state_keys = 4096;
		std::size_t tagged_packets = 1048576;
	};

	struct Usage
	{
		std::size_t frames = 0;
		std::size_t spans = 0;
		std::size_t ee_sites = 0;
		std::size_t records = 0;
		std::size_t camera_components = 0;
		std::size_t vif_destination_extents = 0;
		std::size_t inl_rows = 0;
		std::size_t vif_rows = 0;
		std::size_t draws = 0;
		std::size_t edges = 0;
		std::size_t gs_state_keys = 0;
		std::size_t tagged_packets = 0;
	};

	struct FrameDescriptor
	{
		FrameId id;
	};

	struct SpanDescriptor
	{
		SpanId id;
	};

	struct EeSiteDescriptor
	{
		EeSiteId id;
		SpanId span;
		std::uint32_t access_width_bytes = 0;
	};

	struct RecordDescriptor
	{
		RecordId id;
		SpanId span;
		std::uint32_t byte_size = 0;
	};

	struct CameraComponentDescriptor
	{
		CameraComponentId id;
	};

	struct VifDestinationExtentDescriptor
	{
		VifDestinationExtentId id;
	};

	struct GsStateDescriptor
	{
		// Dense class for a service-selected renderer-neutral state tuple. It is
		// deliberately not a claim of complete GS state equivalence.
		GsStateId id;
	};

	// A record-relative EE observation. Values and source addresses are not kept.
	// Identical rows are coalesced and counted in first-seen order.
	struct InlObservationRow
	{
		FrameId frame;
		EeSiteId site;
		RecordId record;
		std::uint32_t record_byte_offset = 0;
		std::uint32_t access_width_bytes = 0;
		std::uint64_t occurrences = 0;
	};

	enum class VifMode : std::uint8_t
	{
		Normal,
		Offset,
		Difference,
	};

	enum class VifCycleClass : std::uint8_t
	{
		// Producer-observed execution class. Raw CL/WL zero encodings are
		// retained, so this is not recomputed from normalized numeric values.
		Contiguous,
		Fill,
		Skip,
	};

	struct VifMetadata
	{
		// Offset within the service-defined source extent, never an absolute
		// address. Destination extent IDs are dense first-seen ordinals.
		std::uint32_t source_relative_byte_offset = 0;
		std::uint32_t source_word_count = 0;
		std::uint32_t remaining_output_element_count_before = 0;
		std::uint32_t buffered_prefix_bytes = 0;
		VifDestinationExtentId destination_extent;
		VifMode mode = VifMode::Normal;
		std::uint16_t cycle_cl = 1; // raw encoded value; zero is valid
		std::uint16_t cycle_wl = 1; // raw encoded value; zero is valid
		VifCycleClass cycle_class = VifCycleClass::Contiguous;
		std::uint8_t components_per_element = 0;
		std::uint8_t bits_per_component = 0;
		bool masked = false;
		bool unsigned_values = false;
	};

	// Packet payload words are never accepted. Identical metadata rows are
	// coalesced and counted in first-seen order.
	struct VifMetadataRow
	{
		FrameId frame;
		RecordId record;
		VifMetadata metadata;
		std::uint64_t occurrences = 0;
	};

	struct CameraSample
	{
		FrameId frame;
		CameraComponentId component;
		float value = 0.0f;
	};

	enum class PrimitiveKind : std::uint8_t
	{
		Point,
		Line,
		LineStrip,
		Triangle,
		TriangleStrip,
		TriangleFan,
		Sprite,
		Count,
	};

	inline constexpr std::size_t PRIMITIVE_KIND_COUNT = static_cast<std::size_t>(PrimitiveKind::Count);
	inline constexpr std::size_t MAX_PRIMITIVE_INDEX_COUNT = 3;

	struct OptionalRange
	{
		bool present = false;
		double minimum = 0.0;
		double maximum = 0.0;
	};

	enum class TextureCoordinateKind : std::uint8_t
	{
		None,
		STQ,
		UV,
	};

	struct DerivedExtrema
	{
		OptionalRange x;
		OptionalRange y;
		OptionalRange depth;
		TextureCoordinateKind texture_kind = TextureCoordinateKind::None;
		OptionalRange texture_first;
		OptionalRange texture_second;
		OptionalRange texture_q;
	};

	// The service supplies only derived counts and extrema, never vertex, index,
	// register, or packet payloads. Each sample describes exactly one completed
	// GS primitive, whose referenced indices are bounded by the native GS topology.
	// contributor_tags carries the anonymous record tag retained when each
	// referenced vertex was accepted; an invalid ID denotes an untagged vertex.
	// This preserves contributors when a primitive begins in one packet and is
	// completed in another. newly_unique_referenced_vertices is a delta: the
	// service must count only references not already represented in the pending
	// draw so the finalized total remains globally unique.
	struct PrimitiveSample
	{
		PrimitiveKind kind = PrimitiveKind::Point;
		std::uint32_t completed_primitives = 0;
		std::uint32_t index_count = 0;
		std::uint32_t newly_unique_referenced_vertices = 0;
		std::array<RecordId, MAX_PRIMITIVE_INDEX_COUNT> contributor_tags{};
		DerivedExtrema extrema;
	};

	enum class DrawDisposition : std::uint8_t
	{
		Submitted,
		SkippedByGsState,
	};

	struct DrawSummary
	{
		DrawId id;
		FrameId frame;
		GsStateId state;
		DrawDisposition disposition = DrawDisposition::Submitted;
		std::uint64_t index_count = 0;
		std::uint64_t unique_referenced_vertex_count = 0;
		std::array<std::uint64_t, PRIMITIVE_KIND_COUNT> primitive_counts{};
		DerivedExtrema extrema;
	};

	// This edge establishes only that a configured anonymous record context
	// contributed primitives to a GS draw submission. It does not establish
	// visibility, occlusion, ownership, or any retail semantic role.
	struct MembershipEdge
	{
		RecordId record;
		DrawId draw;
	};

	class Model final
	{
	public:
		explicit Model(Limits limits = {});
		~Model();

		Model(const Model&) = delete;
		Model& operator=(const Model&) = delete;
		Model(Model&&) noexcept;
		Model& operator=(Model&&) noexcept;

		Phase GetPhase() const;
		const Limits& GetLimits() const;
		Usage GetUsage() const;

		// Static spans, EE sites, and camera components are immutable after
		// Prepare(). Records may be discovered on the CPU lane while Capturing.
		// Repeated private keys return the first ID when all accompanying normalized
		// metadata agrees.
		Result<SpanId> InternSpan(const PrivateKey& key);
		Result<EeSiteId> InternEeSite(
			SpanId span, const PrivateKey& key, std::uint32_t access_width_bytes);
		Result<RecordId> InternRecord(SpanId span, const PrivateKey& key, std::uint32_t byte_size);
		Result<CameraComponentId> InternCameraComponent(const PrivateKey& key);

		Status Prepare();
		Status Commit();
		Status Abort();
		Status OnReset();
		Status CloseCpu();
		Status CloseGs();

		Result<FrameId> BeginFrame();
		Status ObserveInl(FrameId frame, EeSiteId site, RecordId record, std::uint32_t record_byte_offset);
		Result<VifDestinationExtentId> InternVifDestinationExtent(const PrivateKey& key);
		Status ObserveVifMetadata(FrameId frame, RecordId record, const VifMetadata& metadata);
		// Rejects non-finite values, canonicalizes negative zero, treats an exact
		// duplicate as idempotent, and rejects a conflicting value for the same
		// frame/component without mutation.
		Status ObserveCamera(FrameId frame, CameraComponentId component, float value);

		// GS state keys may be discovered while Capturing or after CloseCpu(), while
		// the drained GS lane is completing pending work.
		Result<GsStateId> InternGsStateKey(const PrivateKey& key);
		Status BeginGsSubmission(FrameId frame, RecordId tag);
		Status BeginUntaggedGsSubmission(FrameId frame);
		Status AccumulatePrimitive(const PrimitiveSample& sample);
		Result<DrawId> FinalizeGsDraw(GsStateId state, DrawDisposition disposition);
		Status EndGsSubmission();

		const std::vector<FrameDescriptor>& Frames() const;
		const std::vector<SpanDescriptor>& Spans() const;
		const std::vector<EeSiteDescriptor>& EeSites() const;
		const std::vector<RecordDescriptor>& Records() const;
		const std::vector<CameraComponentDescriptor>& CameraComponents() const;
		const std::vector<VifDestinationExtentDescriptor>& VifDestinationExtents() const;
		const std::vector<InlObservationRow>& InlRows() const;
		const std::vector<VifMetadataRow>& VifRows() const;
		const std::vector<CameraSample>& CameraSamples() const;
		const std::vector<GsStateDescriptor>& GsStateKeys() const;
		const std::vector<DrawSummary>& Draws() const;
		const std::vector<MembershipEdge>& Edges() const;

	private:
		struct Impl;
		std::unique_ptr<Impl> m_impl;
	};
} // namespace OmegaSceneTraceModel
