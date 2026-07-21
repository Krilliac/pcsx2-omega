// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include "common/Pcsx2Types.h"

namespace OmegaFrontendTrace
{
	// Private, environment-gated producer for the public omega-frontend-trace-v1
	// aggregate contract. No executable positions or observed values are serialized.
	bool IsRequested();
	bool IsArmed();
	bool WantsEeLoadSite(u32 guest_pc);

	// [VM/emulation thread] The front-end and VUM producers use one coordinated two-phase arm.
	// Both preparations must succeed before either commit; abort is terminal for this VM lifecycle.
	void OnSavestateLoadStarted();
	void OnSavestateLoadFailed();
	bool PrepareAfterSavestateLoad();
	bool CommitPreparedArm();
	void AbortSavestateArm();
	bool RequireArmedAfterBoot();
	// [VM/emulation thread] Fail closed at the confirmed reset boundary, before VM/JIT state clears.
	void OnVmResetStarted();

	u32 RegisterEeLoadSite(u32 guest_pc, u32 width, bool store);
	void OnEeLoad(u32 standardized_address, u32 opaque_site_token);
	void OnUnsupportedEeAccess(u32 guest_pc);
	void OnOrdinaryMemcheckDetected();
	void OnInputPolled();
	void OnVSync();
	void Shutdown();
} // namespace OmegaFrontendTrace
