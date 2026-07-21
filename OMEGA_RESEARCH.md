# Omega research instrumentation

This branch is an unofficial PCSX2 research fork. It is not supported or
endorsed by the upstream PCSX2 project. The changes remain covered by the
repository's GPL-3.0-or-later licensing terms; see `COPYING.GPLv3`.

The instrumentation is disabled by default and activates only through the
documented `OMEGA_VUM_*`, `OMEGA_FRONTEND_*`, or `OMEGA_GDB_RSP` environment
contracts. It adds:

- bounded passive tracing of selected VUM reads and VIF1 transfers;
- bounded front-end load and transition aggregation;
- coordinated savestate, reset, shutdown, and input lifecycle hooks;
- a mutually exclusive, loopback-only EE GDB endpoint documented in
  `pcsx2/OmegaGdbRSP.md`;
- a Windows runner that isolates private inputs and emits only a validated,
  address-free aggregate report.

## Clean-room boundary

No BIOS, disc image, executable extracted from a disc, savestate, memory-card
image, RAM dump, observer-site map, address ledger, private trace fragment, or
generated owner evidence belongs in this repository. The runner requires those
inputs and outputs to live outside every Git worktree. Common accidental input
and private-output names are ignored as defense in depth.

Title-specific disc CRCs and observer sites are runtime-only values. They are
not compiled into this fork. Only a report accepted by the companion public
validator may cross into the separate native-runtime repository.

Do not attach private inputs or full private traces to issues, pull requests,
CI artifacts, or releases.

## Version and validation status

- Upstream base: `8f495970823e8b2b956a538c0bfd84a382de07e8`
- Research branch: `omega/vum-frontend-trace-integration`
- Synthetic aggregate contract: passed on 2026-07-21
- Runner security suite: passed on 2026-07-21
- Windows x64 Release build of `pcsx2-qt`: passed on 2026-07-21
- Live owned-input capture: development-only; a complete retained fragment has
  not yet been filled, sealed, and accepted end to end

The branch and patch archive are therefore research/development artifacts, not
a validated PCSX2 release. Keep the fork's default `master` branch as an
upstream mirror until the live capture gate passes.

## Reproduce the public checks

The companion native checkout supplies the public aggregate validator. Pass it
explicitly; this fork makes no assumption about adjacent checkout layout.

```powershell
python -I -B tools\test_omega_frontend_trace_contract.py `
  <native-checkout>\tools\validate_frontend_trace.py

powershell -NoProfile -File tools\test_omega_frontend_runner_security.ps1 `
  -PublicValidator <native-checkout>\tools\validate_frontend_trace.py

cmake --build <build-directory> --config Release --target pcsx2-qt -- -j 1
```

The portable patch and replay instructions live in `omega-patches/`.
