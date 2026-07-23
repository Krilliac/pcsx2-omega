// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "OmegaSceneTraceModel.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <map>
#include <tuple>
#include <utility>

namespace OmegaSceneTraceModel
{
	namespace
	{
		constexpr Status OkStatus()
		{
			return {};
		}

		constexpr Status ErrorStatus(const Error error, const Capacity capacity = Capacity::None)
		{
			return {error, capacity};
		}

		template <typename T>
		constexpr Result<T> OkResult(const T value)
		{
			return {{}, value};
		}

		template <typename T>
		constexpr Result<T> ErrorResult(const Error error, const Capacity capacity = Capacity::None)
		{
			return {{error, capacity}, {}};
		}

		template <typename Tag>
		bool IsKnownId(const Id<Tag> id, const std::size_t count)
		{
			return id.IsValid() && static_cast<std::size_t>(id.value) <= count;
		}

		Status CheckNewIdCapacity(
			const std::size_t size, const std::size_t limit, const Capacity capacity)
		{
			if (size >= limit)
				return ErrorStatus(Error::CapacityExceeded, capacity);
			if (size >= std::numeric_limits<std::uint32_t>::max())
				return ErrorStatus(Error::ArithmeticOverflow);
			return OkStatus();
		}

		bool CheckedAdd(const std::uint64_t lhs, const std::uint64_t rhs, std::uint64_t* const result)
		{
			if (rhs > std::numeric_limits<std::uint64_t>::max() - lhs)
				return false;
			*result = lhs + rhs;
			return true;
		}

		std::uint32_t FloatBits(const float value)
		{
			std::uint32_t bits = 0;
			static_assert(sizeof(bits) == sizeof(value));
			std::memcpy(&bits, &value, sizeof(bits));
			return bits;
		}

		bool IsSupportedVifComponentWidth(const std::uint8_t bits)
		{
			return bits == 5 || bits == 8 || bits == 16 || bits == 32;
		}

		bool IsKnownVifMode(const VifMode mode)
		{
			return mode == VifMode::Normal || mode == VifMode::Offset || mode == VifMode::Difference;
		}

		bool IsKnownDrawDisposition(const DrawDisposition disposition)
		{
			return disposition == DrawDisposition::Submitted ||
			       disposition == DrawDisposition::SkippedByGsState;
		}

		bool IsKnownVifCycleClass(const VifCycleClass cycle_class)
		{
			return cycle_class == VifCycleClass::Contiguous || cycle_class == VifCycleClass::Fill ||
				cycle_class == VifCycleClass::Skip;
		}

		Status NormalizeRange(OptionalRange* const range)
		{
			if (!range->present)
			{
				range->minimum = 0.0;
				range->maximum = 0.0;
				return OkStatus();
			}
			if (!std::isfinite(range->minimum) || !std::isfinite(range->maximum))
				return ErrorStatus(Error::NonFiniteValue);
			if (range->minimum > range->maximum)
				return ErrorStatus(Error::InvalidArgument);
			if (range->minimum == 0.0)
				range->minimum = 0.0;
			if (range->maximum == 0.0)
				range->maximum = 0.0;
			return OkStatus();
		}

		Status NormalizeExtrema(DerivedExtrema* const extrema)
		{
			Status status = NormalizeRange(&extrema->x);
			if (!status)
				return status;
			status = NormalizeRange(&extrema->y);
			if (!status)
				return status;
			status = NormalizeRange(&extrema->depth);
			if (!status)
				return status;
			status = NormalizeRange(&extrema->texture_first);
			if (!status)
				return status;
			status = NormalizeRange(&extrema->texture_second);
			if (!status)
				return status;
			status = NormalizeRange(&extrema->texture_q);
			if (!status)
				return status;

			switch (extrema->texture_kind)
			{
				case TextureCoordinateKind::None:
					if (extrema->texture_first.present || extrema->texture_second.present ||
						extrema->texture_q.present)
					{
						return ErrorStatus(Error::InvalidArgument);
					}
					break;
				case TextureCoordinateKind::STQ:
					if (!extrema->texture_first.present || !extrema->texture_second.present ||
						!extrema->texture_q.present)
					{
						return ErrorStatus(Error::InvalidArgument);
					}
					break;
				case TextureCoordinateKind::UV:
					if (!extrema->texture_first.present || !extrema->texture_second.present ||
						extrema->texture_q.present)
					{
						return ErrorStatus(Error::InvalidArgument);
					}
					break;
				default:
					return ErrorStatus(Error::InvalidArgument);
			}
			return OkStatus();
		}

		void MergeRange(OptionalRange* const destination, const OptionalRange& source)
		{
			if (!source.present)
				return;
			if (!destination->present)
			{
				*destination = source;
				return;
			}
			destination->minimum = std::min(destination->minimum, source.minimum);
			destination->maximum = std::max(destination->maximum, source.maximum);
		}

		void MergeExtrema(DerivedExtrema* const destination, const DerivedExtrema& source)
		{
			MergeRange(&destination->x, source.x);
			MergeRange(&destination->y, source.y);
			MergeRange(&destination->depth, source.depth);
			if (source.texture_kind == TextureCoordinateKind::None)
				return;
			if (destination->texture_kind == TextureCoordinateKind::None)
				destination->texture_kind = source.texture_kind;
			MergeRange(&destination->texture_first, source.texture_first);
			MergeRange(&destination->texture_second, source.texture_second);
			MergeRange(&destination->texture_q, source.texture_q);
		}
	} // namespace

	struct Model::Impl
	{
		struct PrivateEntry
		{
			explicit PrivateEntry(const PrivateKey& source_key)
				: key(source_key)
			{
			}

			PrivateKey key;
		};

		using SpanEntry = PrivateEntry;
		using EeSiteEntry = PrivateEntry;
		using RecordEntry = PrivateEntry;
		using CameraComponentEntry = PrivateEntry;
		using VifDestinationExtentEntry = PrivateEntry;
		using GsStateEntry = PrivateEntry;

		using InlKey = std::tuple<std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t>;
		using VifKey = std::tuple<std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t,
			std::uint32_t, std::uint32_t, std::uint32_t, VifMode, std::uint16_t, std::uint16_t,
			VifCycleClass, std::uint8_t, std::uint8_t, bool, bool>;
		using CameraKey = std::pair<std::uint32_t, std::uint32_t>;

		explicit Impl(Limits requested_limits)
			: limits(std::move(requested_limits))
		{
			// Private identities never outgrow these configured ceilings. Reserving
			// once prevents reallocations from abandoning unwiped copies in released
			// heap blocks before the destructor can perform its best-effort wipe.
			private_spans.reserve(limits.spans);
			private_ee_sites.reserve(limits.ee_sites);
			private_records.reserve(limits.records);
			private_camera_components.reserve(limits.camera_components);
			private_vif_destination_extents.reserve(limits.vif_rows);
			private_gs_state_keys.reserve(limits.gs_state_keys);

			// The public result tables are appended from CPU- and GS-thread hot
			// hooks (ObserveInl, ObserveVifMetadata, AccumulatePrimitive, ...).
			// Reserving each to its hard ceiling up front removes the growth
			// reallocation from those hot paths; every ceiling used here is the
			// same one CheckNewIdCapacity/the explicit size checks already
			// enforce below, so no table can ever grow past its reservation.
			frames.reserve(limits.frames);
			spans.reserve(limits.spans);
			ee_sites.reserve(limits.ee_sites);
			records.reserve(limits.records);
			camera_components.reserve(limits.camera_components);
			// Destination extents share the VIF-row ceiling (see
			// InternVifDestinationExtent): each useful extent occurs in at least
			// one row, so vif_rows is already its tightest known upper bound.
			vif_destination_extents.reserve(limits.vif_rows);
			inl_rows.reserve(limits.inl_rows);
			vif_rows.reserve(limits.vif_rows);
			// Camera samples are deduplicated per (frame, component) pair, so
			// their count can never exceed this product regardless of how many
			// ObserveCamera calls occur; MAX_FIXED_OUTPUT_BYTES already prices
			// the wire format against this same bound.
			camera_samples.reserve(limits.frames * limits.camera_components);
			gs_state_keys.reserve(limits.gs_state_keys);
			draws.reserve(limits.draws);
			edges.reserve(limits.edges);
			// Bounded by the same edges ceiling AccumulatePrimitive/FinalizeGsDraw
			// already enforce against pending_contributors before it can grow
			// further (it drains into edges on every successful draw finalize).
			pending_contributors.reserve(limits.edges);
		}

		~Impl()
		{
			const auto wipe_private_entries = [](auto& entries) {
				for (auto& entry : entries)
				{
					volatile unsigned char* bytes =
						reinterpret_cast<volatile unsigned char*>(&entry.key);
					for (std::size_t index = 0; index < sizeof(entry.key); index++)
						bytes[index] = 0;
				}
			};
			wipe_private_entries(private_spans);
			wipe_private_entries(private_ee_sites);
			wipe_private_entries(private_records);
			wipe_private_entries(private_camera_components);
			wipe_private_entries(private_vif_destination_extents);
			wipe_private_entries(private_gs_state_keys);
		}

		bool GsLaneOpen() const
		{
			return phase == Phase::Capturing || phase == Phase::CpuClosed;
		}

		void ClearTransientGsState()
		{
			submission_open = false;
			submission_frame = {};
			submission_tag = {};
			pending_draw = false;
			pending_frame = {};
			pending_index_count = 0;
			pending_unique_referenced_vertices = 0;
			pending_primitive_counts.fill(0);
			pending_extrema = {};
			pending_contributors.clear();
		}

		Limits limits;
		Phase phase = Phase::Configuring;
		std::size_t tagged_packet_count = 0;

		std::vector<FrameDescriptor> frames;
		std::vector<SpanDescriptor> spans;
		std::vector<EeSiteDescriptor> ee_sites;
		std::vector<RecordDescriptor> records;
		std::vector<CameraComponentDescriptor> camera_components;
		std::vector<VifDestinationExtentDescriptor> vif_destination_extents;
		std::vector<InlObservationRow> inl_rows;
		std::vector<VifMetadataRow> vif_rows;
		std::vector<CameraSample> camera_samples;
		std::vector<GsStateDescriptor> gs_state_keys;
		std::vector<DrawSummary> draws;
		std::vector<MembershipEdge> edges;

		std::vector<SpanEntry> private_spans;
		std::vector<EeSiteEntry> private_ee_sites;
		std::vector<RecordEntry> private_records;
		std::vector<CameraComponentEntry> private_camera_components;
		std::vector<VifDestinationExtentEntry> private_vif_destination_extents;
		std::vector<GsStateEntry> private_gs_state_keys;

		std::map<InlKey, std::size_t> inl_index;
		std::map<VifKey, std::size_t> vif_index;
		std::map<CameraKey, std::size_t> camera_index;

		bool submission_open = false;
		FrameId submission_frame;
		RecordId submission_tag;

		bool pending_draw = false;
		FrameId pending_frame;
		std::uint64_t pending_index_count = 0;
		std::uint64_t pending_unique_referenced_vertices = 0;
		std::array<std::uint64_t, PRIMITIVE_KIND_COUNT> pending_primitive_counts{};
		DerivedExtrema pending_extrema;
		std::vector<RecordId> pending_contributors;
	};

	Model::Model(Limits limits)
		: m_impl(std::make_unique<Impl>(std::move(limits)))
	{
	}

	Model::~Model() = default;
	Model::Model(Model&&) noexcept = default;
	Model& Model::operator=(Model&&) noexcept = default;

	Phase Model::GetPhase() const
	{
		return m_impl->phase;
	}

	const Limits& Model::GetLimits() const
	{
		return m_impl->limits;
	}

	Usage Model::GetUsage() const
	{
		return {
			m_impl->frames.size(),
			m_impl->spans.size(),
			m_impl->ee_sites.size(),
			m_impl->records.size(),
			m_impl->camera_components.size(),
			m_impl->vif_destination_extents.size(),
			m_impl->inl_rows.size(),
			m_impl->vif_rows.size(),
			m_impl->draws.size(),
			m_impl->edges.size(),
			m_impl->gs_state_keys.size(),
			m_impl->tagged_packet_count,
		};
	}

	Result<SpanId> Model::InternSpan(const PrivateKey& key)
	{
		if (m_impl->phase != Phase::Configuring)
			return ErrorResult<SpanId>(Error::InvalidPhase);

		for (std::size_t i = 0; i < m_impl->private_spans.size(); i++)
		{
			if (m_impl->private_spans[i].key == key)
				return OkResult(SpanId{static_cast<std::uint32_t>(i + 1)});
		}

		const Status capacity = CheckNewIdCapacity(
			m_impl->spans.size(), m_impl->limits.spans, Capacity::Spans);
		if (!capacity)
			return {capacity, {}};

		const SpanId id{static_cast<std::uint32_t>(m_impl->spans.size() + 1)};
		m_impl->private_spans.emplace_back(key);
		m_impl->spans.push_back({id});
		return OkResult(id);
	}

	Result<EeSiteId> Model::InternEeSite(
		const SpanId span, const PrivateKey& key, const std::uint32_t access_width_bytes)
	{
		if (m_impl->phase != Phase::Configuring)
			return ErrorResult<EeSiteId>(Error::InvalidPhase);
		if (!IsKnownId(span, m_impl->spans.size()))
			return ErrorResult<EeSiteId>(Error::InvalidId);
		if (access_width_bytes == 0)
			return ErrorResult<EeSiteId>(Error::InvalidArgument);

		for (std::size_t i = 0; i < m_impl->private_ee_sites.size(); i++)
		{
			if (m_impl->private_ee_sites[i].key != key)
				continue;
			const EeSiteDescriptor& existing = m_impl->ee_sites[i];
			if (existing.span != span || existing.access_width_bytes != access_width_bytes)
				return ErrorResult<EeSiteId>(Error::Conflict);
			return OkResult(existing.id);
		}

		const Status capacity = CheckNewIdCapacity(
			m_impl->ee_sites.size(), m_impl->limits.ee_sites, Capacity::EeSites);
		if (!capacity)
			return {capacity, {}};

		const EeSiteId id{static_cast<std::uint32_t>(m_impl->ee_sites.size() + 1)};
		m_impl->private_ee_sites.emplace_back(key);
		m_impl->ee_sites.push_back({id, span, access_width_bytes});
		return OkResult(id);
	}

	Result<RecordId> Model::InternRecord(
		const SpanId span, const PrivateKey& key, const std::uint32_t byte_size)
	{
		if (m_impl->phase != Phase::Configuring && m_impl->phase != Phase::Capturing)
			return ErrorResult<RecordId>(Error::InvalidPhase);
		if (!IsKnownId(span, m_impl->spans.size()))
			return ErrorResult<RecordId>(Error::InvalidId);
		if (byte_size == 0)
			return ErrorResult<RecordId>(Error::InvalidArgument);

		for (std::size_t i = 0; i < m_impl->private_records.size(); i++)
		{
			if (m_impl->private_records[i].key != key)
				continue;
			const RecordDescriptor& existing = m_impl->records[i];
			if (existing.span != span || existing.byte_size != byte_size)
				return ErrorResult<RecordId>(Error::Conflict);
			return OkResult(existing.id);
		}

		const Status capacity = CheckNewIdCapacity(
			m_impl->records.size(), m_impl->limits.records, Capacity::Records);
		if (!capacity)
			return {capacity, {}};

		const RecordId id{static_cast<std::uint32_t>(m_impl->records.size() + 1)};
		m_impl->private_records.emplace_back(key);
		m_impl->records.push_back({id, span, byte_size});
		return OkResult(id);
	}

	Result<CameraComponentId> Model::InternCameraComponent(const PrivateKey& key)
	{
		if (m_impl->phase != Phase::Configuring)
			return ErrorResult<CameraComponentId>(Error::InvalidPhase);

		for (std::size_t i = 0; i < m_impl->private_camera_components.size(); i++)
		{
			if (m_impl->private_camera_components[i].key == key)
				return OkResult(CameraComponentId{static_cast<std::uint32_t>(i + 1)});
		}

		const Status capacity = CheckNewIdCapacity(m_impl->camera_components.size(),
			m_impl->limits.camera_components, Capacity::CameraComponents);
		if (!capacity)
			return {capacity, {}};

		const CameraComponentId id{static_cast<std::uint32_t>(m_impl->camera_components.size() + 1)};
		m_impl->private_camera_components.emplace_back(key);
		m_impl->camera_components.push_back({id});
		return OkResult(id);
	}

	Status Model::Prepare()
	{
		if (m_impl->phase != Phase::Configuring)
			return ErrorStatus(Error::InvalidPhase);
		m_impl->phase = Phase::Prepared;
		return OkStatus();
	}

	Status Model::Commit()
	{
		if (m_impl->phase != Phase::Prepared)
			return ErrorStatus(Error::InvalidPhase);
		m_impl->phase = Phase::Capturing;
		return OkStatus();
	}

	Status Model::Abort()
	{
		if (m_impl->phase == Phase::Complete || m_impl->phase == Phase::Aborted)
			return ErrorStatus(Error::InvalidPhase);
		m_impl->ClearTransientGsState();
		m_impl->phase = Phase::Aborted;
		return OkStatus();
	}

	Status Model::OnReset()
	{
		return Abort();
	}

	Status Model::CloseCpu()
	{
		if (m_impl->phase != Phase::Capturing)
			return ErrorStatus(Error::InvalidPhase);
		m_impl->phase = Phase::CpuClosed;
		return OkStatus();
	}

	Status Model::CloseGs()
	{
		if (m_impl->phase != Phase::CpuClosed)
			return ErrorStatus(Error::InvalidPhase);
		if (m_impl->submission_open)
			return ErrorStatus(Error::SubmissionStillOpen);
		if (m_impl->pending_draw)
			return ErrorStatus(Error::PendingDraw);
		m_impl->phase = Phase::Complete;
		return OkStatus();
	}

	Result<FrameId> Model::BeginFrame()
	{
		if (m_impl->phase != Phase::Capturing)
			return ErrorResult<FrameId>(Error::InvalidPhase);
		const Status capacity = CheckNewIdCapacity(
			m_impl->frames.size(), m_impl->limits.frames, Capacity::Frames);
		if (!capacity)
			return {capacity, {}};

		const FrameId id{static_cast<std::uint32_t>(m_impl->frames.size() + 1)};
		m_impl->frames.push_back({id});
		return OkResult(id);
	}

	Status Model::ObserveInl(const FrameId frame, const EeSiteId site, const RecordId record,
		const std::uint32_t record_byte_offset)
	{
		if (m_impl->phase != Phase::Capturing)
			return ErrorStatus(Error::InvalidPhase);
		if (!IsKnownId(frame, m_impl->frames.size()) || !IsKnownId(site, m_impl->ee_sites.size()) ||
			!IsKnownId(record, m_impl->records.size()))
		{
			return ErrorStatus(Error::InvalidId);
		}

		const EeSiteDescriptor& site_descriptor = m_impl->ee_sites[site.value - 1];
		const RecordDescriptor& record_descriptor = m_impl->records[record.value - 1];
		if (site_descriptor.span != record_descriptor.span)
			return ErrorStatus(Error::Conflict);
		if (record_byte_offset > record_descriptor.byte_size ||
			site_descriptor.access_width_bytes > record_descriptor.byte_size - record_byte_offset)
		{
			return ErrorStatus(Error::InvalidArgument);
		}

		const Impl::InlKey key{frame.value, site.value, record.value, record_byte_offset};
		const auto existing = m_impl->inl_index.find(key);
		if (existing != m_impl->inl_index.end())
		{
			InlObservationRow& row = m_impl->inl_rows[existing->second];
			if (row.occurrences == std::numeric_limits<std::uint64_t>::max())
				return ErrorStatus(Error::ArithmeticOverflow);
			row.occurrences++;
			return OkStatus();
		}

		if (m_impl->inl_rows.size() >= m_impl->limits.inl_rows)
			return ErrorStatus(Error::CapacityExceeded, Capacity::InlRows);

		const std::size_t index = m_impl->inl_rows.size();
		m_impl->inl_rows.push_back(
			{frame, site, record, record_byte_offset, site_descriptor.access_width_bytes, 1});
		m_impl->inl_index.emplace(key, index);
		return OkStatus();
	}

	Result<VifDestinationExtentId> Model::InternVifDestinationExtent(const PrivateKey& key)
	{
		if (m_impl->phase != Phase::Capturing)
			return ErrorResult<VifDestinationExtentId>(Error::InvalidPhase);

		for (std::size_t i = 0; i < m_impl->private_vif_destination_extents.size(); i++)
		{
			if (m_impl->private_vif_destination_extents[i].key == key)
				return OkResult(VifDestinationExtentId{static_cast<std::uint32_t>(i + 1)});
		}

		// Destination extents share the VIF-row ceiling: each useful extent must
		// occur in at least one row, so a separate, looser allocation budget would
		// only permit unreachable identities.
		const Status capacity = CheckNewIdCapacity(m_impl->vif_destination_extents.size(),
			m_impl->limits.vif_rows, Capacity::VifDestinationExtents);
		if (!capacity)
			return {capacity, {}};

		const VifDestinationExtentId id{
			static_cast<std::uint32_t>(m_impl->vif_destination_extents.size() + 1)};
		m_impl->private_vif_destination_extents.emplace_back(key);
		m_impl->vif_destination_extents.push_back({id});
		return OkResult(id);
	}

	Status Model::ObserveVifMetadata(
		const FrameId frame, const RecordId record, const VifMetadata& metadata)
	{
		if (m_impl->phase != Phase::Capturing)
			return ErrorStatus(Error::InvalidPhase);
		if (!IsKnownId(frame, m_impl->frames.size()) || !IsKnownId(record, m_impl->records.size()) ||
			!IsKnownId(metadata.destination_extent, m_impl->vif_destination_extents.size()))
			return ErrorStatus(Error::InvalidId);
		if (metadata.source_word_count == 0 || metadata.remaining_output_element_count_before == 0 ||
			metadata.buffered_prefix_bytes > 15 || !IsKnownVifMode(metadata.mode) ||
			metadata.cycle_cl > 256 || metadata.cycle_wl > 256 ||
			!IsKnownVifCycleClass(metadata.cycle_class) ||
			metadata.components_per_element == 0 || metadata.components_per_element > 4 ||
			!IsSupportedVifComponentWidth(metadata.bits_per_component) ||
			(metadata.bits_per_component == 5 && metadata.components_per_element != 4))
		{
			return ErrorStatus(Error::InvalidArgument);
		}
		const std::uint64_t source_byte_count =
			static_cast<std::uint64_t>(metadata.source_word_count) * sizeof(std::uint32_t) +
			metadata.buffered_prefix_bytes;
		if (source_byte_count > std::numeric_limits<std::uint32_t>::max() ||
			metadata.source_relative_byte_offset >
				std::numeric_limits<std::uint32_t>::max() - source_byte_count)
		{
			return ErrorStatus(Error::ArithmeticOverflow);
		}

		const Impl::VifKey key{frame.value, record.value, metadata.destination_extent.value,
			metadata.source_relative_byte_offset, metadata.source_word_count,
			metadata.remaining_output_element_count_before, metadata.buffered_prefix_bytes,
			metadata.mode, metadata.cycle_cl, metadata.cycle_wl, metadata.cycle_class,
			metadata.components_per_element, metadata.bits_per_component, metadata.masked,
			metadata.unsigned_values};
		const auto existing = m_impl->vif_index.find(key);
		if (existing != m_impl->vif_index.end())
		{
			VifMetadataRow& row = m_impl->vif_rows[existing->second];
			if (row.occurrences == std::numeric_limits<std::uint64_t>::max())
				return ErrorStatus(Error::ArithmeticOverflow);
			row.occurrences++;
			return OkStatus();
		}

		if (m_impl->vif_rows.size() >= m_impl->limits.vif_rows)
			return ErrorStatus(Error::CapacityExceeded, Capacity::VifRows);

		const std::size_t index = m_impl->vif_rows.size();
		m_impl->vif_rows.push_back({frame, record, metadata, 1});
		m_impl->vif_index.emplace(key, index);
		return OkStatus();
	}

	Status Model::ObserveCamera(
		const FrameId frame, const CameraComponentId component, float value)
	{
		if (m_impl->phase != Phase::Capturing)
			return ErrorStatus(Error::InvalidPhase);
		if (!IsKnownId(frame, m_impl->frames.size()) ||
			!IsKnownId(component, m_impl->camera_components.size()))
		{
			return ErrorStatus(Error::InvalidId);
		}
		if (!std::isfinite(value))
			return ErrorStatus(Error::NonFiniteValue);
		if (value == 0.0f)
			value = 0.0f;

		const Impl::CameraKey key{frame.value, component.value};
		const auto existing = m_impl->camera_index.find(key);
		if (existing != m_impl->camera_index.end())
		{
			const CameraSample& sample = m_impl->camera_samples[existing->second];
			return FloatBits(sample.value) == FloatBits(value) ? OkStatus() : ErrorStatus(Error::Conflict);
		}

		const std::size_t index = m_impl->camera_samples.size();
		m_impl->camera_samples.push_back({frame, component, value});
		m_impl->camera_index.emplace(key, index);
		return OkStatus();
	}

	Result<GsStateId> Model::InternGsStateKey(const PrivateKey& key)
	{
		if (!m_impl->GsLaneOpen())
			return ErrorResult<GsStateId>(Error::InvalidPhase);

		for (std::size_t i = 0; i < m_impl->private_gs_state_keys.size(); i++)
		{
			if (m_impl->private_gs_state_keys[i].key == key)
				return OkResult(GsStateId{static_cast<std::uint32_t>(i + 1)});
		}

		const Status capacity = CheckNewIdCapacity(
			m_impl->gs_state_keys.size(), m_impl->limits.gs_state_keys, Capacity::GsStateKeys);
		if (!capacity)
			return {capacity, {}};

		const GsStateId id{static_cast<std::uint32_t>(m_impl->gs_state_keys.size() + 1)};
		m_impl->private_gs_state_keys.emplace_back(key);
		m_impl->gs_state_keys.push_back({id});
		return OkResult(id);
	}

	Status Model::BeginGsSubmission(const FrameId frame, const RecordId tag)
	{
		if (!m_impl->GsLaneOpen())
			return ErrorStatus(Error::InvalidPhase);
		if (m_impl->submission_open)
			return ErrorStatus(Error::SubmissionAlreadyOpen);
		if (!IsKnownId(frame, m_impl->frames.size()) || !IsKnownId(tag, m_impl->records.size()))
			return ErrorStatus(Error::InvalidId);
		if (m_impl->pending_draw && m_impl->pending_frame != frame)
			return ErrorStatus(Error::Conflict);
		if (m_impl->tagged_packet_count >= m_impl->limits.tagged_packets)
			return ErrorStatus(Error::CapacityExceeded, Capacity::TaggedPackets);

		m_impl->tagged_packet_count++;
		m_impl->submission_open = true;
		m_impl->submission_frame = frame;
		m_impl->submission_tag = tag;
		return OkStatus();
	}

	Status Model::BeginUntaggedGsSubmission(const FrameId frame)
	{
		if (!m_impl->GsLaneOpen())
			return ErrorStatus(Error::InvalidPhase);
		if (m_impl->submission_open)
			return ErrorStatus(Error::SubmissionAlreadyOpen);
		if (!IsKnownId(frame, m_impl->frames.size()))
			return ErrorStatus(Error::InvalidId);
		if (m_impl->pending_draw && m_impl->pending_frame != frame)
			return ErrorStatus(Error::Conflict);

		m_impl->submission_open = true;
		m_impl->submission_frame = frame;
		m_impl->submission_tag = {};
		return OkStatus();
	}

	Status Model::AccumulatePrimitive(const PrimitiveSample& sample)
	{
		if (!m_impl->GsLaneOpen())
			return ErrorStatus(Error::InvalidPhase);
		if (!m_impl->submission_open)
			return ErrorStatus(Error::NoSubmissionOpen);
		const std::size_t kind_index = static_cast<std::size_t>(sample.kind);
		if (kind_index >= PRIMITIVE_KIND_COUNT || sample.completed_primitives != 1 ||
			sample.index_count == 0 || sample.index_count > sample.contributor_tags.size() ||
			sample.newly_unique_referenced_vertices > sample.index_count)
		{
			return ErrorStatus(Error::InvalidArgument);
		}

		std::array<RecordId, MAX_PRIMITIVE_INDEX_COUNT> contributors_to_add{};
		std::size_t contributor_count = 0;
		bool contains_submission_tag = false;
		for (std::size_t index = 0; index < sample.contributor_tags.size(); index++)
		{
			const RecordId contributor = sample.contributor_tags[index];
			if (index >= sample.index_count)
			{
				if (contributor.IsValid())
					return ErrorStatus(Error::InvalidArgument);
				continue;
			}
			if (!contributor.IsValid())
			{
				contains_submission_tag = contains_submission_tag || !m_impl->submission_tag.IsValid();
				continue;
			}
			if (!IsKnownId(contributor, m_impl->records.size()))
				return ErrorStatus(Error::InvalidId);
			contains_submission_tag = contains_submission_tag || contributor == m_impl->submission_tag;

			const bool already_pending =
				std::find(m_impl->pending_contributors.begin(), m_impl->pending_contributors.end(),
					contributor) != m_impl->pending_contributors.end();
			const bool already_added = std::find(contributors_to_add.begin(),
				contributors_to_add.begin() + contributor_count, contributor) !=
				contributors_to_add.begin() + contributor_count;
			if (!already_pending && !already_added)
				contributors_to_add[contributor_count++] = contributor;
		}
		// Every completion consumes at least the vertex accepted by the active
		// packet. Requiring that tag (or an untagged entry) prevents a caller from
		// silently attributing the primitive only to stale buffer vertices.
		if (!contains_submission_tag)
			return ErrorStatus(Error::Conflict);
		if (m_impl->pending_draw && m_impl->pending_frame != m_impl->submission_frame)
			return ErrorStatus(Error::Conflict);
		if (!m_impl->pending_draw && m_impl->draws.size() >= m_impl->limits.draws)
			return ErrorStatus(Error::CapacityExceeded, Capacity::Draws);

		DerivedExtrema normalized_extrema = sample.extrema;
		const Status extrema_status = NormalizeExtrema(&normalized_extrema);
		if (!extrema_status)
			return extrema_status;
		if (m_impl->pending_extrema.texture_kind != TextureCoordinateKind::None &&
			normalized_extrema.texture_kind != TextureCoordinateKind::None &&
			m_impl->pending_extrema.texture_kind != normalized_extrema.texture_kind)
		{
			return ErrorStatus(Error::Conflict);
		}

		std::uint64_t new_index_count = 0;
		std::uint64_t new_unique_referenced_vertices = 0;
		std::uint64_t new_primitive_count = 0;
		if (!CheckedAdd(m_impl->pending_index_count, sample.index_count, &new_index_count) ||
			!CheckedAdd(m_impl->pending_unique_referenced_vertices,
				sample.newly_unique_referenced_vertices, &new_unique_referenced_vertices) ||
			!CheckedAdd(m_impl->pending_primitive_counts[kind_index], sample.completed_primitives,
				&new_primitive_count))
		{
			return ErrorStatus(Error::ArithmeticOverflow);
		}

		if (m_impl->edges.size() > m_impl->limits.edges ||
			m_impl->pending_contributors.size() > m_impl->limits.edges - m_impl->edges.size() ||
			contributor_count > m_impl->limits.edges - m_impl->edges.size() -
				m_impl->pending_contributors.size())
		{
			return ErrorStatus(Error::CapacityExceeded, Capacity::Edges);
		}

		if (!m_impl->pending_draw)
		{
			m_impl->pending_draw = true;
			m_impl->pending_frame = m_impl->submission_frame;
		}
		m_impl->pending_index_count = new_index_count;
		m_impl->pending_unique_referenced_vertices = new_unique_referenced_vertices;
		m_impl->pending_primitive_counts[kind_index] = new_primitive_count;
		MergeExtrema(&m_impl->pending_extrema, normalized_extrema);
		m_impl->pending_contributors.insert(m_impl->pending_contributors.end(),
			contributors_to_add.begin(), contributors_to_add.begin() + contributor_count);
		return OkStatus();
	}

	Result<DrawId> Model::FinalizeGsDraw(
		const GsStateId state, const DrawDisposition disposition)
	{
		if (!m_impl->GsLaneOpen())
			return ErrorResult<DrawId>(Error::InvalidPhase);
		if (!IsKnownId(state, m_impl->gs_state_keys.size()))
			return ErrorResult<DrawId>(Error::InvalidId);
		if (!IsKnownDrawDisposition(disposition))
			return ErrorResult<DrawId>(Error::InvalidArgument);
		if (!m_impl->pending_draw)
			return ErrorResult<DrawId>(Error::NoPendingDraw);
		if (m_impl->draws.size() >= m_impl->limits.draws)
			return ErrorResult<DrawId>(Error::CapacityExceeded, Capacity::Draws);
		if (m_impl->pending_contributors.size() > m_impl->limits.edges - m_impl->edges.size())
			return ErrorResult<DrawId>(Error::CapacityExceeded, Capacity::Edges);

		const DrawId id{static_cast<std::uint32_t>(m_impl->draws.size() + 1)};
		m_impl->draws.push_back({id, m_impl->pending_frame, state, disposition,
			m_impl->pending_index_count,
			m_impl->pending_unique_referenced_vertices, m_impl->pending_primitive_counts,
			m_impl->pending_extrema});
		for (const RecordId contributor : m_impl->pending_contributors)
			m_impl->edges.push_back({contributor, id});

		m_impl->pending_draw = false;
		m_impl->pending_frame = {};
		m_impl->pending_index_count = 0;
		m_impl->pending_unique_referenced_vertices = 0;
		m_impl->pending_primitive_counts.fill(0);
		m_impl->pending_extrema = {};
		m_impl->pending_contributors.clear();
		return OkResult(id);
	}

	Status Model::EndGsSubmission()
	{
		if (!m_impl->GsLaneOpen())
			return ErrorStatus(Error::InvalidPhase);
		if (!m_impl->submission_open)
			return ErrorStatus(Error::NoSubmissionOpen);
		m_impl->submission_open = false;
		m_impl->submission_frame = {};
		m_impl->submission_tag = {};
		return OkStatus();
	}

	const std::vector<FrameDescriptor>& Model::Frames() const { return m_impl->frames; }
	const std::vector<SpanDescriptor>& Model::Spans() const { return m_impl->spans; }
	const std::vector<EeSiteDescriptor>& Model::EeSites() const { return m_impl->ee_sites; }
	const std::vector<RecordDescriptor>& Model::Records() const { return m_impl->records; }
	const std::vector<CameraComponentDescriptor>& Model::CameraComponents() const
	{
		return m_impl->camera_components;
	}
	const std::vector<VifDestinationExtentDescriptor>& Model::VifDestinationExtents() const
	{
		return m_impl->vif_destination_extents;
	}
	const std::vector<InlObservationRow>& Model::InlRows() const { return m_impl->inl_rows; }
	const std::vector<VifMetadataRow>& Model::VifRows() const { return m_impl->vif_rows; }
	const std::vector<CameraSample>& Model::CameraSamples() const { return m_impl->camera_samples; }
	const std::vector<GsStateDescriptor>& Model::GsStateKeys() const { return m_impl->gs_state_keys; }
	const std::vector<DrawSummary>& Model::Draws() const { return m_impl->draws; }
	const std::vector<MembershipEdge>& Model::Edges() const { return m_impl->edges; }
} // namespace OmegaSceneTraceModel
