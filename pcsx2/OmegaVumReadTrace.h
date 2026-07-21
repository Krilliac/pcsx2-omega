// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include "common/Pcsx2Types.h"

namespace OmegaVumReadTrace
{
	// Research-only, environment-gated tracing. The implementation deliberately retains no
	// guest PCs, payload bytes, file names, or paths in its report. Tracing is supported only on
	// Windows x64 with the retail 32 MiB EE RAM mode; ExtraMemory/devkit RAM is rejected. The
	// privately configured disc CRC gates the owned input, and the expected VUM CRC identifies
	// the file-relative primary span; the runtime 0x58 endpoint is
	// normalized back to that primary extent while hashing relocated copies.
	bool IsRequested();
	bool IsArmed();
	// [VM/emulation thread] Exactly one initial savestate load is permitted per trace lifecycle.
	// Any reload after configuration or arming fails closed and preserves a pending shutdown
	// request. Preparing both Omega producers must succeed before either producer is committed;
	// AbortSavestateArm() terminally clears a partially prepared/committed transaction.
	void OnSavestateLoadStarted();
	void OnSavestateLoadFailed();
	bool PrepareAfterSavestateLoad();
	bool CommitPreparedArm();
	void AbortSavestateArm();
	bool RequireArmedAfterBoot();
	// [VM/emulation thread] Called after reset confirmation and before any VM/JIT state is cleared.
	// An active trace fails closed and requests shutdown so observations can never span a VM reset.
	void OnVmResetStarted();

	u32 RegisterEeLoadSite(u32 guest_pc, u32 width);
	void OnEeLoad(u32 standardized_address, u32 opaque_site_token);
	void OnUnsupportedEeLoad();
	void OnOrdinaryMemcheckDetected();
	void OnVif1Unpack(
		const u32* source, u32 source_word_count, u32 remaining_output_element_count_before_chunk);
	void OnVSync();
	void Shutdown();
} // namespace OmegaVumReadTrace
