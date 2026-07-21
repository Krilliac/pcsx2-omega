// SPDX-License-Identifier: GPL-3.0+

#pragma once

enum class VMState;

namespace OmegaGdbServer
{
	// Development-only, environment-gated EE/R5900 GDB remote endpoint.
	bool IsRequested();
	bool StartForVm();
	void Shutdown();

	// All lifecycle callbacks execute on the VM/emulation thread.
	void OnVmStateChanged(VMState old_state, VMState new_state);
	void OnVmResetStarted();
	void OnSavestateLoadStarted();
} // namespace OmegaGdbServer
