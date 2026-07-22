// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include "common/Pcsx2Types.h"

#include <array>

namespace OmegaSceneTrace
{
	// Private, environment-gated producer used only for clean-room behavioral
	// research. Absolute guest positions, runtime identities, raw packets,
	// register values, and individual vertices must never reach sanitized output.
	bool IsRequested();
	bool IsCpuArmed();
	bool IsGsArmed();
	bool WantsEeAccessSite(u32 guest_pc);

	// [VM/emulation thread] The VUM, front-end, and scene producers participate in
	// one prepare-all/commit-all savestate transaction. Abort is terminal for the
	// current VM lifecycle.
	void OnSavestateLoadStarted();
	void OnSavestateLoadFailed();
	bool PrepareAfterSavestateLoad();
	bool CommitPreparedArm();
	void AbortSavestateArm();
	bool RequireArmedAfterBoot();
	void OnVmResetStarted();

	// The returned token is process-private and anonymous. Zero means that the
	// configured scene producer does not observe this generated access.
	u32 RegisterEeAccessSite(u32 guest_pc, u32 width, bool store);
	void OnEeAccess(u32 standardized_address, u32 opaque_site_token);
	void OnUnsupportedEeAccess(u32 guest_pc);
	void OnOrdinaryMemcheckDetected();

	struct Vif1UnpackSample
	{
		const u32* source = nullptr;
		u32 source_word_count = 0;
		u32 remaining_output_element_count_before = 0;
		u32 buffered_prefix_bytes = 0;
		u32 vu_destination = 0;
		u16 cl = 0;
		u16 wl = 0;
		u8 vn = 0;
		u8 vl = 0;
		u8 mode = 0;
		bool unsigned_values = false;
		bool masked = false;
		bool fill = false;
	};

	void OnVif1Unpack(const Vif1UnpackSample& sample);
	void OnCpuVSync();

	// [packet producer threads] Snapshot the current anonymous frame/record
	// correlation context and enqueue it immediately before the corresponding GS
	// packet. The token has no meaning outside this process.
	u32 CurrentSubmissionTag();

	// [GS thread] Renderer-neutral derived observations only.
	enum class PrimitiveKind : u8
	{
		Point,
		Line,
		LineStrip,
		Triangle,
		TriangleStrip,
		TriangleFan,
		Sprite,
	};

	enum class TextureCoordinateKind : u8
	{
		None,
		Stq,
		Uv,
	};

	struct GsPrimitiveSample
	{
		PrimitiveKind kind = PrimitiveKind::Point;
		TextureCoordinateKind texture_coordinates = TextureCoordinateKind::None;
		u32 index_count = 0;
		u32 unique_referenced_vertex_count = 0;
		bool finite = true;
		// Process-private GS buffer indices used only to derive draw-wide unique
		// reference counts. They must never be retained in sanitized output.
		u32 private_vertex_buffer_index = 0;
		std::array<u32, 3> private_referenced_vertices = {};
		s32 minimum_x = 0;
		s32 minimum_y = 0;
		s32 maximum_x = 0;
		s32 maximum_y = 0;
		u32 minimum_z = 0;
		u32 maximum_z = 0;
		float minimum_s = 0.0f;
		float minimum_t = 0.0f;
		float maximum_s = 0.0f;
		float maximum_t = 0.0f;
		float minimum_q = 0.0f;
		float maximum_q = 0.0f;
	};

	void OnGsSubmissionTag(u32 anonymous_record_tag);
	// [GS thread] Retain only anonymous packet tags beside GS buffer slots so a
	// primitive split across packets preserves every contributor. Buffer slots and
	// tags are process-private and are never serialized.
	void OnGsVertexAccepted(u32 private_buffer_index, u32 private_vertex_index);
	void OnGsVertexCopied(u32 source_buffer_index, u32 source_vertex_index,
		u32 destination_buffer_index, u32 destination_vertex_index);
	void OnGsPrimitive(const GsPrimitiveSample& sample);
	void OnGsDraw(bool submitted, u64 private_state_key);
	// [GS thread] A normal VSYNC flush may intentionally retain an offscreen
	// draw. The private producer requires an explicit boundary flush so derived
	// frame attribution cannot silently cross a video-frame boundary.
	bool NeedsGsBoundaryFlush();
	void OnGsVSync();
	void OnGsSoftReset();

	// Called after both VU1 and MTGS have drained.
	void Shutdown();
} // namespace OmegaSceneTrace
