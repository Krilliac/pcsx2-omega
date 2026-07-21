// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "OmegaSceneTraceModel.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>

namespace
{
	using namespace OmegaSceneTraceModel;

	PrivateKey GeneratedKey(const std::uint64_t ordinal)
	{
		return {0, ordinal};
	}

	PrimitiveSample GeneratedPrimitive(const PrimitiveKind kind,
		const std::uint32_t completed_primitives, const std::uint32_t index_count,
		const std::uint32_t newly_unique_referenced_vertices, const RecordId contributor = {})
	{
		PrimitiveSample sample;
		sample.kind = kind;
		sample.completed_primitives = completed_primitives;
		sample.index_count = index_count;
		sample.newly_unique_referenced_vertices = newly_unique_referenced_vertices;
		for (std::size_t index = 0;
			index < std::min<std::size_t>(index_count, sample.contributor_tags.size()); index++)
		{
			sample.contributor_tags[index] = contributor;
		}
		return sample;
	}

	VifMetadata GeneratedVifMetadata(const VifDestinationExtentId destination)
	{
		VifMetadata metadata;
		metadata.source_relative_byte_offset = 64;
		metadata.source_word_count = 9;
		metadata.remaining_output_element_count_before = 24;
		metadata.buffered_prefix_bytes = 3;
		metadata.destination_extent = destination;
		metadata.mode = VifMode::Offset;
		metadata.cycle_cl = 4;
		metadata.cycle_wl = 2;
		metadata.cycle_class = VifCycleClass::Skip;
		metadata.components_per_element = 4;
		metadata.bits_per_component = 32;
		metadata.masked = false;
		metadata.unsigned_values = false;
		return metadata;
	}

	struct GeneratedFixture
	{
		explicit GeneratedFixture(const Limits& limits = {})
			: model(limits)
		{
		}

		void Configure(const std::size_t record_count = 1)
		{
			const Result<SpanId> span_result = model.InternSpan(GeneratedKey(1));
			ASSERT_TRUE(span_result.Ok());
			span = span_result.value;

			const Result<EeSiteId> site_result = model.InternEeSite(span, GeneratedKey(2), 4);
			ASSERT_TRUE(site_result.Ok());
			site = site_result.value;

			const Result<CameraComponentId> camera_result =
				model.InternCameraComponent(GeneratedKey(3));
			ASSERT_TRUE(camera_result.Ok());
			camera = camera_result.value;

			for (std::size_t i = 0; i < record_count; i++)
			{
				const Result<RecordId> record_result =
					model.InternRecord(span, GeneratedKey(100 + i), 36);
				ASSERT_TRUE(record_result.Ok());
				records.push_back(record_result.value);
			}
		}

		void Arm()
		{
			ASSERT_TRUE(model.Prepare().Ok());
			ASSERT_TRUE(model.Commit().Ok());
		}

		FrameId AddFrame()
		{
			const Result<FrameId> frame = model.BeginFrame();
			EXPECT_TRUE(frame.Ok());
			return frame.value;
		}

		Model model;
		SpanId span;
		EeSiteId site;
		CameraComponentId camera;
		std::vector<RecordId> records;
	};

	TEST(OmegaSceneTraceModel, DefaultLimitsMatchTheBoundedContract)
	{
		Model model;
		const Limits& limits = model.GetLimits();
		EXPECT_EQ(limits.frames, 240u);
		EXPECT_EQ(limits.spans, 16u);
		EXPECT_EQ(limits.ee_sites, 512u);
		EXPECT_EQ(limits.records, 1024u);
		EXPECT_EQ(limits.camera_components, 64u);
		EXPECT_EQ(limits.inl_rows, 65536u);
		EXPECT_EQ(limits.vif_rows, 65536u);
		EXPECT_EQ(limits.draws, 131072u);
		EXPECT_EQ(limits.edges, 262144u);
		EXPECT_EQ(limits.gs_state_keys, 4096u);
		EXPECT_EQ(limits.tagged_packets, 1048576u);
		EXPECT_EQ(model.GetPhase(), Phase::Configuring);
	}

	TEST(OmegaSceneTraceModel, FirstSeenInterningIsDenseIdempotentAndConflictSafe)
	{
		Model model;
		const Result<SpanId> first_span = model.InternSpan(GeneratedKey(10));
		const Result<SpanId> repeated_span = model.InternSpan(GeneratedKey(10));
		const Result<SpanId> second_span = model.InternSpan(GeneratedKey(11));
		ASSERT_TRUE(first_span.Ok());
		ASSERT_TRUE(repeated_span.Ok());
		ASSERT_TRUE(second_span.Ok());
		EXPECT_EQ(first_span.value.value, 1u);
		EXPECT_EQ(repeated_span.value, first_span.value);
		EXPECT_EQ(second_span.value.value, 2u);

		const Result<EeSiteId> site = model.InternEeSite(first_span.value, GeneratedKey(20), 4);
		const Result<EeSiteId> repeated_site = model.InternEeSite(first_span.value, GeneratedKey(20), 4);
		ASSERT_TRUE(site.Ok());
		ASSERT_TRUE(repeated_site.Ok());
		EXPECT_EQ(repeated_site.value, site.value);

		const Usage before_conflict = model.GetUsage();
		const Result<EeSiteId> conflict = model.InternEeSite(first_span.value, GeneratedKey(20), 8);
		EXPECT_EQ(conflict.status.error, Error::Conflict);
		EXPECT_EQ(model.GetUsage().ee_sites, before_conflict.ee_sites);

		const Result<RecordId> record = model.InternRecord(first_span.value, GeneratedKey(30), 36);
		const Result<RecordId> repeated_record = model.InternRecord(first_span.value, GeneratedKey(30), 36);
		ASSERT_TRUE(record.Ok());
		ASSERT_TRUE(repeated_record.Ok());
		EXPECT_EQ(record.value, repeated_record.value);
		EXPECT_EQ(model.Spans().size(), 2u);
		EXPECT_EQ(model.EeSites().size(), 1u);
		EXPECT_EQ(model.Records().size(), 1u);
	}

	TEST(OmegaSceneTraceModel, ConfigurationCapsRejectOnlyNewIdentities)
	{
		Limits limits;
		limits.spans = 1;
		limits.ee_sites = 1;
		limits.records = 1;
		limits.camera_components = 1;
		Model model(limits);

		const Result<SpanId> span = model.InternSpan(GeneratedKey(40));
		ASSERT_TRUE(span.Ok());
		EXPECT_TRUE(model.InternSpan(GeneratedKey(40)).Ok());
		const Result<SpanId> span_capacity = model.InternSpan(GeneratedKey(41));
		EXPECT_EQ(span_capacity.status.error, Error::CapacityExceeded);
		EXPECT_EQ(span_capacity.status.capacity, Capacity::Spans);

		const Result<EeSiteId> site = model.InternEeSite(span.value, GeneratedKey(42), 4);
		ASSERT_TRUE(site.Ok());
		EXPECT_TRUE(model.InternEeSite(span.value, GeneratedKey(42), 4).Ok());
		const Result<EeSiteId> site_capacity =
			model.InternEeSite(span.value, GeneratedKey(43), 4);
		EXPECT_EQ(site_capacity.status.capacity, Capacity::EeSites);

		const Result<RecordId> record = model.InternRecord(span.value, GeneratedKey(44), 36);
		ASSERT_TRUE(record.Ok());
		EXPECT_TRUE(model.InternRecord(span.value, GeneratedKey(44), 36).Ok());
		const Result<RecordId> record_capacity =
			model.InternRecord(span.value, GeneratedKey(45), 36);
		EXPECT_EQ(record_capacity.status.capacity, Capacity::Records);

		const Result<CameraComponentId> camera =
			model.InternCameraComponent(GeneratedKey(46));
		ASSERT_TRUE(camera.Ok());
		EXPECT_TRUE(model.InternCameraComponent(GeneratedKey(46)).Ok());
		const Result<CameraComponentId> camera_capacity =
			model.InternCameraComponent(GeneratedKey(47));
		EXPECT_EQ(camera_capacity.status.capacity, Capacity::CameraComponents);

		const Usage usage = model.GetUsage();
		EXPECT_EQ(usage.spans, 1u);
		EXPECT_EQ(usage.ee_sites, 1u);
		EXPECT_EQ(usage.records, 1u);
		EXPECT_EQ(usage.camera_components, 1u);
	}

	TEST(OmegaSceneTraceModel, RuntimeRecordInterningIsFirstSeenBoundedAndCpuOnly)
	{
		Limits limits;
		limits.records = 1;
		Model model(limits);
		const Result<SpanId> span = model.InternSpan(GeneratedKey(50));
		ASSERT_TRUE(span.Ok());
		ASSERT_TRUE(model.Prepare().Ok());
		EXPECT_EQ(model.InternRecord(span.value, GeneratedKey(51), 36).status.error,
			Error::InvalidPhase);
		ASSERT_TRUE(model.Commit().Ok());

		const Result<RecordId> record = model.InternRecord(span.value, GeneratedKey(51), 36);
		ASSERT_TRUE(record.Ok());
		const Result<RecordId> repeated = model.InternRecord(span.value, GeneratedKey(51), 36);
		ASSERT_TRUE(repeated.Ok());
		EXPECT_EQ(record.value, repeated.value);
		const Usage before_capacity = model.GetUsage();
		const Result<RecordId> capacity = model.InternRecord(span.value, GeneratedKey(52), 36);
		EXPECT_EQ(capacity.status.error, Error::CapacityExceeded);
		EXPECT_EQ(capacity.status.capacity, Capacity::Records);
		EXPECT_EQ(model.GetUsage().records, before_capacity.records);

		ASSERT_TRUE(model.CloseCpu().Ok());
		EXPECT_EQ(model.InternRecord(span.value, GeneratedKey(53), 36).status.error,
			Error::InvalidPhase);
	}

	TEST(OmegaSceneTraceModel, LifecycleRequiresTwoPhaseArmAndOrderedLaneClose)
	{
		GeneratedFixture fixture;
		fixture.Configure();
		EXPECT_EQ(fixture.model.BeginFrame().status.error, Error::InvalidPhase);
		ASSERT_TRUE(fixture.model.Prepare().Ok());
		EXPECT_EQ(fixture.model.Prepare().error, Error::InvalidPhase);
		ASSERT_TRUE(fixture.model.Commit().Ok());
		EXPECT_EQ(fixture.model.Commit().error, Error::InvalidPhase);
		EXPECT_EQ(fixture.model.CloseGs().error, Error::InvalidPhase);
		ASSERT_TRUE(fixture.model.CloseCpu().Ok());
		ASSERT_TRUE(fixture.model.CloseGs().Ok());
		EXPECT_EQ(fixture.model.GetPhase(), Phase::Complete);
		EXPECT_EQ(fixture.model.Abort().error, Error::InvalidPhase);
	}

	TEST(OmegaSceneTraceModel, AbortAndResetAreTerminal)
	{
		Model prepared;
		ASSERT_TRUE(prepared.Prepare().Ok());
		ASSERT_TRUE(prepared.Abort().Ok());
		EXPECT_EQ(prepared.GetPhase(), Phase::Aborted);
		EXPECT_EQ(prepared.Commit().error, Error::InvalidPhase);

		GeneratedFixture active;
		active.Configure();
		active.Arm();
		ASSERT_TRUE(active.model.OnReset().Ok());
		EXPECT_EQ(active.model.GetPhase(), Phase::Aborted);
		EXPECT_EQ(active.model.BeginFrame().status.error, Error::InvalidPhase);
	}

	TEST(OmegaSceneTraceModel, InlRowsAreNormalizedCoalescedAndBounded)
	{
		Limits limits;
		limits.inl_rows = 1;
		GeneratedFixture fixture(limits);
		fixture.Configure();
		fixture.Arm();
		const FrameId frame = fixture.AddFrame();

		ASSERT_TRUE(fixture.model.ObserveInl(frame, fixture.site, fixture.records[0], 12).Ok());
		ASSERT_TRUE(fixture.model.ObserveInl(frame, fixture.site, fixture.records[0], 12).Ok());
		ASSERT_EQ(fixture.model.InlRows().size(), 1u);
		EXPECT_EQ(fixture.model.InlRows()[0].record_byte_offset, 12u);
		EXPECT_EQ(fixture.model.InlRows()[0].access_width_bytes, 4u);
		EXPECT_EQ(fixture.model.InlRows()[0].occurrences, 2u);

		const Usage before_bounds_failure = fixture.model.GetUsage();
		EXPECT_EQ(fixture.model.ObserveInl(frame, fixture.site, fixture.records[0], 34).error,
			Error::InvalidArgument);
		EXPECT_EQ(fixture.model.GetUsage().inl_rows, before_bounds_failure.inl_rows);

		const Status capacity = fixture.model.ObserveInl(frame, fixture.site, fixture.records[0], 16);
		EXPECT_EQ(capacity.error, Error::CapacityExceeded);
		EXPECT_EQ(capacity.capacity, Capacity::InlRows);
		EXPECT_EQ(fixture.model.InlRows().size(), 1u);
	}

	TEST(OmegaSceneTraceModel, InlRowsRejectCrossSpanCorrelationsBeforeMutation)
	{
		GeneratedFixture fixture;
		fixture.Configure();
		const Result<SpanId> other_span = fixture.model.InternSpan(GeneratedKey(900));
		ASSERT_TRUE(other_span.Ok());
		const Result<RecordId> other_record =
			fixture.model.InternRecord(other_span.value, GeneratedKey(901), 36);
		ASSERT_TRUE(other_record.Ok());
		fixture.Arm();
		const FrameId frame = fixture.AddFrame();

		EXPECT_EQ(fixture.model.ObserveInl(frame, fixture.site, other_record.value, 0).error,
			Error::Conflict);
		EXPECT_TRUE(fixture.model.InlRows().empty());
	}

	TEST(OmegaSceneTraceModel, VifRowsCoalesceMetadataAndRejectInvalidFormats)
	{
		Limits limits;
		limits.vif_rows = 1;
		GeneratedFixture fixture(limits);
		fixture.Configure();
		fixture.Arm();
		const FrameId frame = fixture.AddFrame();
		const Result<VifDestinationExtentId> destination =
			fixture.model.InternVifDestinationExtent(GeneratedKey(400));
		ASSERT_TRUE(destination.Ok());
		const Result<VifDestinationExtentId> repeated_destination =
			fixture.model.InternVifDestinationExtent(GeneratedKey(400));
		ASSERT_TRUE(repeated_destination.Ok());
		EXPECT_EQ(destination.value, repeated_destination.value);
		const Result<VifDestinationExtentId> destination_capacity =
			fixture.model.InternVifDestinationExtent(GeneratedKey(401));
		EXPECT_EQ(destination_capacity.status.error, Error::CapacityExceeded);
		EXPECT_EQ(destination_capacity.status.capacity, Capacity::VifDestinationExtents);
		EXPECT_EQ(fixture.model.VifDestinationExtents().size(), 1u);
		const VifMetadata metadata = GeneratedVifMetadata(destination.value);

		ASSERT_TRUE(fixture.model.ObserveVifMetadata(frame, fixture.records[0], metadata).Ok());
		ASSERT_TRUE(fixture.model.ObserveVifMetadata(frame, fixture.records[0], metadata).Ok());
		ASSERT_EQ(fixture.model.VifRows().size(), 1u);
		EXPECT_EQ(fixture.model.VifRows()[0].occurrences, 2u);
		EXPECT_EQ(fixture.model.VifRows()[0].metadata.source_relative_byte_offset, 64u);
		EXPECT_EQ(fixture.model.VifRows()[0].metadata.destination_extent, destination.value);
		EXPECT_EQ(fixture.model.GetUsage().vif_destination_extents, 1u);

		VifMetadata invalid = metadata;
		invalid.cycle_class = static_cast<VifCycleClass>(0xff);
		EXPECT_EQ(fixture.model.ObserveVifMetadata(frame, fixture.records[0], invalid).error,
			Error::InvalidArgument);
		EXPECT_EQ(fixture.model.VifRows().size(), 1u);

		VifMetadata overflow = metadata;
		overflow.source_relative_byte_offset = std::numeric_limits<std::uint32_t>::max() - 1;
		EXPECT_EQ(fixture.model.ObserveVifMetadata(frame, fixture.records[0], overflow).error,
			Error::ArithmeticOverflow);
		EXPECT_EQ(fixture.model.VifRows().size(), 1u);

		VifMetadata second = metadata;
		second.masked = true;
		const Status capacity = fixture.model.ObserveVifMetadata(frame, fixture.records[0], second);
		EXPECT_EQ(capacity.error, Error::CapacityExceeded);
		EXPECT_EQ(capacity.capacity, Capacity::VifRows);
		EXPECT_EQ(fixture.model.VifRows().size(), 1u);
	}

	TEST(OmegaSceneTraceModel, VifRawZeroCyclesPreserveObservedExecutionClass)
	{
		GeneratedFixture fixture;
		fixture.Configure();
		fixture.Arm();
		const FrameId frame = fixture.AddFrame();
		const auto destination = fixture.model.InternVifDestinationExtent(GeneratedKey(450));
		ASSERT_TRUE(destination.Ok());

		VifMetadata metadata = GeneratedVifMetadata(destination.value);
		metadata.cycle_cl = 0;
		metadata.cycle_wl = 1;
		metadata.cycle_class = VifCycleClass::Fill;
		ASSERT_TRUE(fixture.model.ObserveVifMetadata(frame, fixture.records[0], metadata).Ok());

		metadata.cycle_wl = 0;
		metadata.cycle_class = VifCycleClass::Fill;
		ASSERT_TRUE(fixture.model.ObserveVifMetadata(frame, fixture.records[0], metadata).Ok());
		EXPECT_EQ(fixture.model.VifRows().size(), 2u);
	}

	TEST(OmegaSceneTraceModel, CameraSamplesAreFiniteCanonicalAndConflictSafe)
	{
		GeneratedFixture fixture;
		fixture.Configure();
		fixture.Arm();
		const FrameId frame = fixture.AddFrame();

		ASSERT_TRUE(fixture.model.ObserveCamera(frame, fixture.camera, -0.0f).Ok());
		ASSERT_EQ(fixture.model.CameraSamples().size(), 1u);
		EXPECT_FALSE(std::signbit(fixture.model.CameraSamples()[0].value));
		ASSERT_TRUE(fixture.model.ObserveCamera(frame, fixture.camera, 0.0f).Ok());
		EXPECT_EQ(fixture.model.CameraSamples().size(), 1u);

		EXPECT_EQ(fixture.model.ObserveCamera(frame, fixture.camera, 1.0f).error, Error::Conflict);
		EXPECT_EQ(fixture.model.CameraSamples().size(), 1u);
		EXPECT_EQ(fixture.model.ObserveCamera(frame, fixture.camera,
								   std::numeric_limits<float>::infinity())
					  .error,
			Error::NonFiniteValue);
		EXPECT_EQ(fixture.model.ObserveCamera(frame, fixture.camera,
								   std::numeric_limits<float>::quiet_NaN())
					  .error,
			Error::NonFiniteValue);
		EXPECT_EQ(fixture.model.CameraSamples().size(), 1u);
	}

	TEST(OmegaSceneTraceModel, TaggedSubmissionsAccumulateOneDrawAndUniqueMembershipEdges)
	{
		GeneratedFixture fixture;
		fixture.Configure(2);
		fixture.Arm();
		const FrameId frame = fixture.AddFrame();
		const Result<GsStateId> state = fixture.model.InternGsStateKey(GeneratedKey(500));
		ASSERT_TRUE(state.Ok());

		ASSERT_TRUE(fixture.model.BeginGsSubmission(frame, fixture.records[0]).Ok());
		ASSERT_TRUE(fixture.model.AccumulatePrimitive(
									 GeneratedPrimitive(PrimitiveKind::Triangle, 1, 3, 3, fixture.records[0]))
						.Ok());
		ASSERT_TRUE(fixture.model.EndGsSubmission().Ok());
		ASSERT_TRUE(fixture.model.BeginGsSubmission(frame, fixture.records[1]).Ok());
		ASSERT_TRUE(fixture.model.AccumulatePrimitive(
									 GeneratedPrimitive(PrimitiveKind::Triangle, 1, 3, 3, fixture.records[1]))
						.Ok());
		ASSERT_TRUE(fixture.model.AccumulatePrimitive(
									 GeneratedPrimitive(PrimitiveKind::Line, 1, 2, 2, fixture.records[1]))
						.Ok());
		const Result<DrawId> draw =
			fixture.model.FinalizeGsDraw(state.value, DrawDisposition::Submitted);
		ASSERT_TRUE(draw.Ok());
		ASSERT_TRUE(fixture.model.EndGsSubmission().Ok());

		ASSERT_EQ(fixture.model.Draws().size(), 1u);
		const DrawSummary& summary = fixture.model.Draws()[0];
		EXPECT_EQ(summary.id, draw.value);
		EXPECT_EQ(summary.frame, frame);
		EXPECT_EQ(summary.state, state.value);
		EXPECT_EQ(summary.disposition, DrawDisposition::Submitted);
		EXPECT_EQ(summary.index_count, 8u);
		EXPECT_EQ(summary.unique_referenced_vertex_count, 8u);
		EXPECT_EQ(summary.primitive_counts[static_cast<std::size_t>(PrimitiveKind::Triangle)], 2u);
		EXPECT_EQ(summary.primitive_counts[static_cast<std::size_t>(PrimitiveKind::Line)], 1u);
		ASSERT_EQ(fixture.model.Edges().size(), 2u);
		EXPECT_EQ(fixture.model.Edges()[0].record, fixture.records[0]);
		EXPECT_EQ(fixture.model.Edges()[1].record, fixture.records[1]);
		EXPECT_EQ(fixture.model.Edges()[0].draw, draw.value);
		EXPECT_EQ(fixture.model.Edges()[1].draw, draw.value);
		EXPECT_EQ(fixture.model.GetUsage().tagged_packets, 2u);
	}

	TEST(OmegaSceneTraceModel, PacketSplitPrimitivePreservesEveryIndexContributor)
	{
		GeneratedFixture fixture;
		fixture.Configure(2);
		fixture.Arm();
		const FrameId frame = fixture.AddFrame();
		const Result<GsStateId> state = fixture.model.InternGsStateKey(GeneratedKey(550));
		ASSERT_TRUE(state.Ok());

		// The first packet accepts vertices but does not complete the triangle.
		ASSERT_TRUE(fixture.model.BeginGsSubmission(frame, fixture.records[0]).Ok());
		ASSERT_TRUE(fixture.model.EndGsSubmission().Ok());
		ASSERT_TRUE(fixture.model.BeginGsSubmission(frame, fixture.records[1]).Ok());
		PrimitiveSample split =
			GeneratedPrimitive(PrimitiveKind::Triangle, 1, 3, 3, fixture.records[1]);
		split.contributor_tags = {
			fixture.records[0], fixture.records[0], fixture.records[1]};
		ASSERT_TRUE(fixture.model.AccumulatePrimitive(split).Ok());
		const Result<DrawId> draw =
			fixture.model.FinalizeGsDraw(state.value, DrawDisposition::Submitted);
		ASSERT_TRUE(draw.Ok());
		ASSERT_TRUE(fixture.model.EndGsSubmission().Ok());

		ASSERT_EQ(fixture.model.Edges().size(), 2u);
		EXPECT_EQ(fixture.model.Edges()[0].record, fixture.records[0]);
		EXPECT_EQ(fixture.model.Edges()[1].record, fixture.records[1]);
		EXPECT_EQ(fixture.model.Edges()[0].draw, draw.value);
		EXPECT_EQ(fixture.model.Edges()[1].draw, draw.value);
	}

	TEST(OmegaSceneTraceModel, UntaggedCompletionRetainsPriorTaggedIndexContributor)
	{
		GeneratedFixture fixture;
		fixture.Configure();
		fixture.Arm();
		const FrameId frame = fixture.AddFrame();
		const Result<GsStateId> state = fixture.model.InternGsStateKey(GeneratedKey(575));
		ASSERT_TRUE(state.Ok());

		ASSERT_TRUE(fixture.model.BeginGsSubmission(frame, fixture.records[0]).Ok());
		ASSERT_TRUE(fixture.model.EndGsSubmission().Ok());
		ASSERT_TRUE(fixture.model.BeginUntaggedGsSubmission(frame).Ok());
		PrimitiveSample split = GeneratedPrimitive(PrimitiveKind::Line, 1, 2, 2);
		split.contributor_tags[0] = fixture.records[0];
		ASSERT_TRUE(fixture.model.AccumulatePrimitive(split).Ok());
		const Result<DrawId> draw =
			fixture.model.FinalizeGsDraw(state.value, DrawDisposition::Submitted);
		ASSERT_TRUE(draw.Ok());
		ASSERT_TRUE(fixture.model.EndGsSubmission().Ok());

		ASSERT_EQ(fixture.model.Edges().size(), 1u);
		EXPECT_EQ(fixture.model.Edges()[0].record, fixture.records[0]);
		EXPECT_EQ(fixture.model.Edges()[0].draw, draw.value);
	}

	TEST(OmegaSceneTraceModel, ContributorTagsAreValidatedBeforePendingStateMutation)
	{
		GeneratedFixture fixture;
		fixture.Configure(2);
		fixture.Arm();
		const FrameId frame = fixture.AddFrame();
		const Result<GsStateId> state = fixture.model.InternGsStateKey(GeneratedKey(590));
		ASSERT_TRUE(state.Ok());
		ASSERT_TRUE(fixture.model.BeginGsSubmission(frame, fixture.records[0]).Ok());

		PrimitiveSample unknown =
			GeneratedPrimitive(PrimitiveKind::Triangle, 1, 3, 3, fixture.records[0]);
		unknown.contributor_tags[1] = RecordId{99};
		EXPECT_EQ(fixture.model.AccumulatePrimitive(unknown).error, Error::InvalidId);

		PrimitiveSample trailing =
			GeneratedPrimitive(PrimitiveKind::Line, 1, 2, 2, fixture.records[0]);
		trailing.contributor_tags[2] = fixture.records[1];
		EXPECT_EQ(fixture.model.AccumulatePrimitive(trailing).error, Error::InvalidArgument);

		PrimitiveSample stale =
			GeneratedPrimitive(PrimitiveKind::Triangle, 1, 3, 3, fixture.records[1]);
		EXPECT_EQ(fixture.model.AccumulatePrimitive(stale).error, Error::Conflict);
		EXPECT_TRUE(fixture.model.Draws().empty());
		EXPECT_TRUE(fixture.model.Edges().empty());
		EXPECT_EQ(fixture.model.FinalizeGsDraw(state.value, DrawDisposition::Submitted)
					  .status.error,
			Error::NoPendingDraw);
		ASSERT_TRUE(fixture.model.EndGsSubmission().Ok());
	}

	TEST(OmegaSceneTraceModel, RepeatedTagsCreateOnlyOneMembershipEdgePerDraw)
	{
		GeneratedFixture fixture;
		fixture.Configure();
		fixture.Arm();
		const FrameId frame = fixture.AddFrame();
		const Result<GsStateId> state = fixture.model.InternGsStateKey(GeneratedKey(600));
		ASSERT_TRUE(state.Ok());

		for (int i = 0; i < 2; i++)
		{
			ASSERT_TRUE(fixture.model.BeginGsSubmission(frame, fixture.records[0]).Ok());
			ASSERT_TRUE(fixture.model.AccumulatePrimitive(
										 GeneratedPrimitive(PrimitiveKind::Sprite, 1, 2, 2, fixture.records[0]))
							.Ok());
			ASSERT_TRUE(fixture.model.EndGsSubmission().Ok());
		}
		ASSERT_TRUE(fixture.model.FinalizeGsDraw(
									 state.value, DrawDisposition::Submitted)
						.Ok());
		EXPECT_EQ(fixture.model.Edges().size(), 1u);
	}

	TEST(OmegaSceneTraceModel, PrimitiveExtremaMergeCanonicallyAndRejectCoordinateConflicts)
	{
		GeneratedFixture fixture;
		fixture.Configure();
		fixture.Arm();
		const FrameId frame = fixture.AddFrame();
		const Result<GsStateId> state = fixture.model.InternGsStateKey(GeneratedKey(650));
		ASSERT_TRUE(state.Ok());
		ASSERT_TRUE(fixture.model.BeginGsSubmission(frame, fixture.records[0]).Ok());

		PrimitiveSample first =
			GeneratedPrimitive(PrimitiveKind::Triangle, 1, 3, 3, fixture.records[0]);
		first.extrema.x = {true, -0.0, 5.0};
		first.extrema.y = {true, 2.0, 4.0};
		first.extrema.depth = {true, 0.0, 10.0};
		first.extrema.texture_kind = TextureCoordinateKind::UV;
		first.extrema.texture_first = {true, 1.0, 2.0};
		first.extrema.texture_second = {true, 3.0, 4.0};
		ASSERT_TRUE(fixture.model.AccumulatePrimitive(first).Ok());

		PrimitiveSample second =
			GeneratedPrimitive(PrimitiveKind::Triangle, 1, 3, 2, fixture.records[0]);
		second.extrema.x = {true, -2.0, 2.0};
		second.extrema.y = {true, -0.0, 8.0};
		second.extrema.texture_kind = TextureCoordinateKind::UV;
		second.extrema.texture_first = {true, -1.0, 5.0};
		second.extrema.texture_second = {true, 2.0, 7.0};
		ASSERT_TRUE(fixture.model.AccumulatePrimitive(second).Ok());

		PrimitiveSample conflict =
			GeneratedPrimitive(PrimitiveKind::Triangle, 1, 3, 3, fixture.records[0]);
		conflict.extrema.texture_kind = TextureCoordinateKind::STQ;
		conflict.extrema.texture_first = {true, 0.0, 1.0};
		conflict.extrema.texture_second = {true, 0.0, 1.0};
		conflict.extrema.texture_q = {true, 1.0, 1.0};
		EXPECT_EQ(fixture.model.AccumulatePrimitive(conflict).error, Error::Conflict);

		PrimitiveSample non_finite =
			GeneratedPrimitive(PrimitiveKind::Triangle, 1, 3, 3, fixture.records[0]);
		non_finite.extrema.x = {true, 0.0, std::numeric_limits<double>::infinity()};
		EXPECT_EQ(fixture.model.AccumulatePrimitive(non_finite).error, Error::NonFiniteValue);

		const Result<DrawId> draw =
			fixture.model.FinalizeGsDraw(state.value, DrawDisposition::Submitted);
		ASSERT_TRUE(draw.Ok());
		ASSERT_TRUE(fixture.model.EndGsSubmission().Ok());
		ASSERT_EQ(fixture.model.Draws().size(), 1u);
		const DrawSummary& summary = fixture.model.Draws()[0];
		EXPECT_EQ(summary.index_count, 6u);
		EXPECT_EQ(summary.unique_referenced_vertex_count, 5u);
		EXPECT_EQ(summary.extrema.texture_kind, TextureCoordinateKind::UV);
		EXPECT_DOUBLE_EQ(summary.extrema.x.minimum, -2.0);
		EXPECT_DOUBLE_EQ(summary.extrema.x.maximum, 5.0);
		EXPECT_DOUBLE_EQ(summary.extrema.y.minimum, 0.0);
		EXPECT_FALSE(std::signbit(summary.extrema.y.minimum));
		EXPECT_DOUBLE_EQ(summary.extrema.y.maximum, 8.0);
		EXPECT_DOUBLE_EQ(summary.extrema.depth.minimum, 0.0);
		EXPECT_DOUBLE_EQ(summary.extrema.depth.maximum, 10.0);
		EXPECT_DOUBLE_EQ(summary.extrema.texture_first.minimum, -1.0);
		EXPECT_DOUBLE_EQ(summary.extrema.texture_first.maximum, 5.0);
		EXPECT_FALSE(summary.extrema.texture_q.present);
	}

	TEST(OmegaSceneTraceModel, CapacityFailuresDoNotMutatePendingGsState)
	{
		Limits limits;
		limits.draws = 1;
		limits.edges = 1;
		limits.tagged_packets = 2;
		limits.gs_state_keys = 1;
		GeneratedFixture fixture(limits);
		fixture.Configure(2);
		fixture.Arm();
		const FrameId frame = fixture.AddFrame();
		const Result<GsStateId> state = fixture.model.InternGsStateKey(GeneratedKey(700));
		ASSERT_TRUE(state.Ok());
		EXPECT_EQ(fixture.model.InternGsStateKey(GeneratedKey(701)).status.capacity,
			Capacity::GsStateKeys);

		ASSERT_TRUE(fixture.model.BeginGsSubmission(frame, fixture.records[0]).Ok());
		ASSERT_TRUE(fixture.model.AccumulatePrimitive(
									 GeneratedPrimitive(PrimitiveKind::Triangle, 1, 3, 3, fixture.records[0]))
						.Ok());
		ASSERT_TRUE(fixture.model.EndGsSubmission().Ok());
		ASSERT_TRUE(fixture.model.BeginGsSubmission(frame, fixture.records[1]).Ok());
		const Status edge_capacity =
			fixture.model.AccumulatePrimitive(
				GeneratedPrimitive(PrimitiveKind::Triangle, 1, 3, 3, fixture.records[1]));
		EXPECT_EQ(edge_capacity.error, Error::CapacityExceeded);
		EXPECT_EQ(edge_capacity.capacity, Capacity::Edges);
		ASSERT_TRUE(fixture.model.EndGsSubmission().Ok());

		ASSERT_TRUE(fixture.model.FinalizeGsDraw(
									 state.value, DrawDisposition::Submitted)
						.Ok());
		ASSERT_EQ(fixture.model.Draws().size(), 1u);
		EXPECT_EQ(fixture.model.Draws()[0]
					  .primitive_counts[static_cast<std::size_t>(PrimitiveKind::Triangle)],
			1u);
		ASSERT_EQ(fixture.model.Edges().size(), 1u);
		EXPECT_EQ(fixture.model.Edges()[0].record, fixture.records[0]);

		ASSERT_TRUE(fixture.model.BeginUntaggedGsSubmission(frame).Ok());
		const Status draw_capacity =
			fixture.model.AccumulatePrimitive(
				GeneratedPrimitive(PrimitiveKind::Point, 1, 1, 1));
		EXPECT_EQ(draw_capacity.error, Error::CapacityExceeded);
		EXPECT_EQ(draw_capacity.capacity, Capacity::Draws);
		EXPECT_EQ(fixture.model.FinalizeGsDraw(
								   state.value, DrawDisposition::Submitted)
					  .status.error,
			Error::NoPendingDraw);
		ASSERT_TRUE(fixture.model.EndGsSubmission().Ok());
	}

	TEST(OmegaSceneTraceModel, GsDrainCanFinishAfterCpuCloseButMustBeStructurallyComplete)
	{
		GeneratedFixture fixture;
		fixture.Configure();
		fixture.Arm();
		const FrameId frame = fixture.AddFrame();
		const Result<GsStateId> state = fixture.model.InternGsStateKey(GeneratedKey(800));
		ASSERT_TRUE(state.Ok());
		ASSERT_TRUE(fixture.model.BeginGsSubmission(frame, fixture.records[0]).Ok());
		ASSERT_TRUE(fixture.model.AccumulatePrimitive(
									 GeneratedPrimitive(PrimitiveKind::Sprite, 1, 2, 2, fixture.records[0]))
						.Ok());

		ASSERT_TRUE(fixture.model.CloseCpu().Ok());
		EXPECT_EQ(fixture.model.CloseGs().error, Error::SubmissionStillOpen);
		EXPECT_EQ(fixture.model.GetPhase(), Phase::CpuClosed);
		ASSERT_TRUE(fixture.model.EndGsSubmission().Ok());
		EXPECT_EQ(fixture.model.CloseGs().error, Error::PendingDraw);
		EXPECT_EQ(fixture.model.GetPhase(), Phase::CpuClosed);
		ASSERT_TRUE(fixture.model.FinalizeGsDraw(
									 state.value, DrawDisposition::SkippedByGsState)
						.Ok());
		EXPECT_EQ(fixture.model.Draws()[0].disposition, DrawDisposition::SkippedByGsState);
		ASSERT_TRUE(fixture.model.CloseGs().Ok());
		EXPECT_EQ(fixture.model.GetPhase(), Phase::Complete);
	}

	TEST(OmegaSceneTraceModel, ADrawCannotCrossFrameBoundaries)
	{
		GeneratedFixture fixture;
		fixture.Configure();
		fixture.Arm();
		const FrameId first_frame = fixture.AddFrame();
		const FrameId second_frame = fixture.AddFrame();
		const Result<GsStateId> state = fixture.model.InternGsStateKey(GeneratedKey(850));
		ASSERT_TRUE(state.Ok());

		ASSERT_TRUE(fixture.model.BeginGsSubmission(first_frame, fixture.records[0]).Ok());
		ASSERT_TRUE(fixture.model.AccumulatePrimitive(
									 GeneratedPrimitive(PrimitiveKind::Triangle, 1, 3, 3, fixture.records[0]))
						.Ok());
		ASSERT_TRUE(fixture.model.EndGsSubmission().Ok());
		EXPECT_EQ(fixture.model.BeginGsSubmission(second_frame, fixture.records[0]).error,
			Error::Conflict);
		ASSERT_TRUE(fixture.model.BeginGsSubmission(first_frame, fixture.records[0]).Ok());
		ASSERT_TRUE(fixture.model.FinalizeGsDraw(
									 state.value, DrawDisposition::Submitted)
						.Ok());
		ASSERT_TRUE(fixture.model.EndGsSubmission().Ok());
	}

	TEST(OmegaSceneTraceModel, FrameAndTaggedPacketCapsAreExact)
	{
		Limits limits;
		limits.frames = 1;
		limits.tagged_packets = 1;
		GeneratedFixture fixture(limits);
		fixture.Configure();
		fixture.Arm();
		const FrameId frame = fixture.AddFrame();

		const Result<FrameId> second_frame = fixture.model.BeginFrame();
		EXPECT_EQ(second_frame.status.error, Error::CapacityExceeded);
		EXPECT_EQ(second_frame.status.capacity, Capacity::Frames);
		EXPECT_EQ(fixture.model.Frames().size(), 1u);

		ASSERT_TRUE(fixture.model.BeginGsSubmission(frame, fixture.records[0]).Ok());
		ASSERT_TRUE(fixture.model.EndGsSubmission().Ok());
		const Status second_packet = fixture.model.BeginGsSubmission(frame, fixture.records[0]);
		EXPECT_EQ(second_packet.error, Error::CapacityExceeded);
		EXPECT_EQ(second_packet.capacity, Capacity::TaggedPackets);
		EXPECT_EQ(fixture.model.GetUsage().tagged_packets, 1u);
		ASSERT_TRUE(fixture.model.BeginUntaggedGsSubmission(frame).Ok());
		ASSERT_TRUE(fixture.model.EndGsSubmission().Ok());
	}
} // namespace
