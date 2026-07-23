# Omega private scene trace contract

`OmegaSceneTrace` is an opt-in, owner-local clean-room observation producer.
It is not a game feature and is disabled unless `OMEGA_SCENE_TRACE` is exactly
`1`. It never executes translated retail code outside normal PCSX2 emulation,
and it does not expose guest addresses, packets, registers, vertices, payload
bytes, source paths, or asset names.

The producer accepts exactly one runner-created, empty, inherited output handle.
The process-entry guard removes inheritance before ordinary constructors run.
The producer never accepts or creates an output path. It arms only after the
requested savestate completes the shared prepare-all/commit-all transaction,
requires retail EE RAM and the EE recompiler, rejects ordinary breakpoints and
memchecks, and fails closed if runtime identity, patch mode, configured spans,
or lifecycle state changes. VU1 and MTGS are drained before final publication.

### Known gap: no renderer-switch lifecycle hook yet

`MTGS::SetSoftwareRendering` / `MTGS::ToggleSoftwareRendering`
(`pcsx2/MTGS.cpp:1001-1025`) can switch the GS between hardware and software
rendering at any time during a run, on the GS thread, via a hotkey — the same
class of live, GS-thread-scheduled event `OnGsSoftReset` already fails the
capture closed for. This producer currently has no equivalent hook, hard
ceiling, or test for it, unlike VM reset, soft reset, and savestate reload,
which are all explicitly covered. This was investigated but deliberately not
implemented, because the correct behavior depends on two things this lane
could not verify without compiling and running the change:

1. Whether `private_state_key` (passed into `OnGsDraw` and interned as a
   `GsStateId` — see `GS/GSState.cpp`'s `FlushPrim`) is ever derived from
   anything renderer-backend-specific. If it is, a mid-capture switch could
   silently split what should be one continuous renderer-neutral state class
   into two, which is a correctness problem the "renderer-neutral GS state
   classes" claim above depends on being false.
2. Whether an in-flight tagged GS packet can be affected by
   `RunOnGSThread`'s scheduling relative to the packet ring across a switch.

The lowest-risk fix, matching the existing `OnGsSoftReset` pattern exactly,
is a new `OmegaSceneTrace::OnGsRendererSwitch()` hook called from
`MTGS::SetSoftwareRendering` that fails the capture closed
(`FailLocked("gs_renderer_switch", ...)`) whenever armed — conservative
(it discards a capture rather than risking silently wrong data) and
structurally identical to code already proven correct in this file. Codex
should implement and compile-verify it rather than this lane guessing at the
`GSState.cpp` internals uncompiled.

## Private configuration

The runner must provide a closed child environment containing:

- `OMEGA_SCENE_TRACE=1`;
- `OMEGA_SCENE_TRACE_OUTPUT_HANDLE`, naming the sole retained output handle;
- `OMEGA_SCENE_EXPECTED_DISC_CRC`, an eight-digit nonzero owner gate;
- `OMEGA_SCENE_RUNTIME_CONFIG_DIGEST`, a nonzero SHA-256 consistency label;
- `OMEGA_SCENE_TRACE_MAX_FRAMES`, from 1 through 600;
- `OMEGA_SCENE_SPANS`, at most 16 bounded, nonoverlapping retail-EE spans;
- `OMEGA_SCENE_SPAN_FLAGS`, exactly one `-` or `v` flag per span;
- `OMEGA_SCENE_SITES`, at most 512 bounded observer sites;
- `OMEGA_SCENE_CONTEXT_OFFSETS` only when an alias-context site requires it.

These values are private research configuration. They must not be printed,
committed, placed in CI, or copied into public reports. A scene run may not be
combined with the front-end aggregate tracer, VUM tracer, GDB endpoint,
ordinary debugger breakpoints, input recording, cheats, or non-retail patches.

## Fragment schema

The fixed little-endian fragment begins with `OMEGASCNPART0001`, version `1`, a
32-byte runtime/config digest, and twelve table counts. Tables contain dense,
first-seen anonymous IDs for frames, configured spans and sites, observed
records, camera components, VIF destination extents, renderer-neutral GS state
classes, and GS draws. Observation tables retain only:

- record-relative EE reads and occurrence counts;
- VIF metadata without packet words or destination addresses;
- finite camera-component samples;
- ordered GS draw summaries with submitted/skipped disposition, primitive and
  index counts, unique referenced-vertex counts, and derived XYZ/UV/STQ extrema;
- anonymous record-to-draw membership edges.

`DrawId` order is GS finalization order. The service carries anonymous packet
tags through GS buffer copies and forces an observed pending draw through a
renderer-neutral flush before the video-frame boundary closes.

An edge proves only that one configured anonymous record context contributed
primitives to a draw. It does not prove visibility, occlusion, ownership, a
widget role, a text role, or any other retail semantic. Private observations
must be joined to independently evidenced configuration before they can answer
a narrower behavioral question, and observations never auto-promote semantics.

Hard ceilings are 600 frames, 16 spans, 512 sites, 16,384 records, 64 camera
components, 32,768 INL rows, 32,768 VIF rows and destination extents, 4,096 GS
state classes, 32,768 draws, 131,072 edges, and 16 MiB of serialized output.
The actual v1 draw-summary wire width is 188 bytes: three 32-bit IDs, one
disposition byte, two 64-bit counts, seven 64-bit primitive counts, and 103
bytes of extrema. `MAX_FIXED_OUTPUT_BYTES` intentionally budgets 196 bytes per
draw as conservative whole-fragment headroom; those extra eight bytes are not
serialized fields. The hook contract test derives the 188-byte width from the
producer append calls and primitive enum, then compares it with the validator.

### Flat span/site/record model, not an invocation tree

An earlier planning pass framed this producer around generic `Invocation`
rows (`{id, frame, parent_invocation, enter_event, exit_event}`) and `Event`
rows (`{id, frame, invocation, closed_kind, reserved_zero}`) — a call-tree
shape general enough for re-entrant, nesting phases. The implementation
deliberately does not build that shape. `OMEGA_SCENE_SPANS` are configured as
"at most 16 bounded, nonoverlapping retail-EE spans" (see Private
configuration above), and `Model::BeginGsSubmission`/`EndGsSubmission` are an
open/closed pair with an explicit `SubmissionAlreadyOpen` failure, not a
push/pop stack — there is no re-entrant or nested phase anywhere in this
producer. Given that, `RecordDescriptor{id, span, byte_size}` plus the
deduplicated `InlObservationRow`/`VifMetadataRow` observation tables already
capture everything a flat model needs: which configured site was touched,
under which span, how many times. Adding a literal `Invocation`/`Event` pair
on top would model nesting and enter/exit sequencing this producer never
produces, at the cost of two more tables, two more sets of hard ceilings, and
two more failure-mode categories to keep evidence-tight.

This is a scope decision, not an oversight, and it should be confirmed rather
than silently assumed correct: if a later phase of this campaign needs
re-entrant or nested phase intervals (for example, a menu opening a
sub-dialog while still "inside" its parent phase), the flat model cannot
express that and would need the `Invocation`/`Event` shape after all.
`MembershipEdge{record, draw}` already plays the role a literal `Event`-to-
`DrawId` edge would have played; `record` is this design's stand-in for
"the anonymous context active when a packet was produced."

## Validation and diagnostics

`tools/validate_omega_scene_private_part.py` is inherited-handle-only. The
runner must pass the completed fragment as `OMEGA_SCENE_INPUT_HANDLE_00` and
invoke:

```text
--part-inherited-handle
--runtime-config-digest <private expected digest>
--expected-frames <bounded frame count>
```

Normal stdout/stderr are fixed categorical messages and contain no counts,
paths, identities, hashes, extrema, or exception text. An optional detailed
report requires both `--private-report-inherited-handle` and an empty inherited
`OMEGA_SCENE_PRIVATE_REPORT_HANDLE`. Report row and byte limits are
caller-tightenable beneath immutable ceilings. The row limit is one total
budget consumed deterministically in this fixed order: sites, records, INL
rows, VIF rows, camera samples, draws, then edges. Every omitted row is counted
explicitly. The digest is labeled as a consistency aid, never authentication.
No report contains the original binary fragment or payload bytes.

The validator is not the path, file-identity, reparse-point, link-count, lock,
mutation, cleanup, or atomic-publication boundary. Direct use with owner data
is forbidden until the shared runner below exists and passes its synthetic
security suite. The validator makes a best-effort attempt to truncate an empty
report destination if a write or flush fails, but process termination or a
second I/O failure can still leave incomplete output. A nonzero validator exit
therefore makes every report byte unusable.

Synthetic validation:

```powershell
& '<private-python-runtime>\python.exe' tools\test_omega_scene_private_part.py
& '<private-python-runtime>\python.exe' tools\test_omega_scene_trace_contract.py
```

The private fragment, any detailed JSON, owner inputs, savestates, copied
datapaths, and site/span configuration must remain outside every worktree.

## Build and test commands (serialized, for Codex)

No prior commit on this lane recorded the exact commands to compile and test
this producer; the two invocations above are the only ones that are Python-
only and require no build. Everything below requires a real MSVC toolchain
and was not run by the lead (the lead does not build C++ on this lane). It is
derived from this repo's own CI recipe
(`.github/workflows/windows_build_qt.yml`) and the verified-baseline build
already reported successful in the parent OpenOmega repository's README
(commit `86d76bbf5` base, `PCSX2` core / `pcsx2-qt` targets, one job at a
time), not invented from general PCSX2 knowledge. Two separate build systems
are involved, and only one of them currently builds this commit's new C++
tests:

1. **The actual emulator (`PCSX2_qt.sln`, MSBuild, one job).** `pcsx2.vcxproj`
   already has this lane's sources wired in (see `build(pcsx2): wire scene
   trace into MSBuild`). Configuration names that do not contain `Clang`
   build with `$(DefaultPlatformToolset)` — the ordinary MSVC toolset, not
   ClangCL (`pcsx2/pcsx2.vcxproj:12-13`) — which matches the plain
   `RelWithDebInfo`/`Release` configuration names the README's E-0099 entry
   already built successfully:
   ```bat
   call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat"
   msbuild PCSX2_qt.sln /t:PCSX2 /p:Configuration=RelWithDebInfo /p:Platform=x64 /m:1
   msbuild PCSX2_qt.sln /t:pcsx2-qt /p:Configuration=Release /p:Platform=x64 /m:1
   ```
   `/m:1` (explicitly one job) matches this lane's "serialized" requirement
   and the README's own "one-job" language. This path does not build or run
   `tests/ctest/core/omega_scene_trace_model_tests.cpp` — that target is not
   part of `PCSX2_qt.sln` (no matching `.vcxproj` exists under `tests/`; it
   is registered only through the CMake macro in
   `tests/ctest/CMakeLists.txt:5-24`).

2. **The new C++ unit tests (`core_test` / CTest, CMake, one job).**
   `tests/ctest/core/CMakeLists.txt:1-6` compiles
   `omega_scene_trace_model_tests.cpp` into the `core_test` target, which
   `tests/ctest/CMakeLists.txt:2-3,16-17` registers as CTest `core_test` and
   aggregates (with all other test targets) under a custom `unittests`
   target whose post-build step runs `ctest --output-on-failure`. This
   repo's `CMakePresets.json` only defines Clang presets (`clang-base`,
   `ninja-multi`, `clang-debug/devel/release`) — there is no MSVC preset yet,
   so an explicit, non-preset, vcvars-pinned configure is required (same
   `CC=claude.exe`-shadowing gotcha as any other CMake project on this
   machine):
   ```bat
   call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat"
   set CC=cl
   set CXX=cl
   cmake -S . -B build-omega-scene-trace -G "Ninja Multi-Config"
   cmake --build build-omega-scene-trace --config RelWithDebInfo --target core_test -j 1
   ctest --test-dir build-omega-scene-trace -C RelWithDebInfo -R ^core_test$ --output-on-failure
   ```
   This has not been verified against this checkout: the exact configure
   flags a from-scratch build needs (dependency location, `-DQT_BUILD`, and
   similar) are only confirmed from CI's Clang matrix entry
   (`.github/workflows/windows_build_qt.yml:141-143`), which passes
   `-DCMAKE_PREFIX_PATH=<deps>`, `-DQT_BUILD=ON`, and
   `-DCMAKE_BUILD_TYPE=Release` with the `Ninja` (single-config) generator —
   `core_test` itself does not obviously need the Qt front end, but whether
   the root `CMakeLists.txt` can configure without it has not been checked
   on this lane. Codex should confirm the minimal flag set (and whether
   `PCSX2_FLAGS`/`gtest`/`common` resolve without a full dependency fetch)
   before trusting this sequence verbatim, and should record whatever the
   real invocation turns out to be back into this section.

## Runner status and safe extraction plan

There is deliberately no scene runner yet. The existing front-end runner
contains the required Windows job, inherited-handle, identity, reparse-point,
single-link, lock, timeout, sealing, and cleanup controls, but copying that
large script would create two security boundaries which can drift.

The smallest safe next step is to extract those unchanged closed-launch
primitives into `tools/OmegaTraceRunnerCommon.psm1`. First, convert the
front-end runner to import that module and retain byte-identical synthetic
security and lifecycle results. Only then add a scene wrapper which:

1. admits and copies the manifest, runtime, configuration, savestate, and
   datapath under the same outside-Git, no-reparse, single-link identity rules;
2. creates exactly one empty producer handle and a closed environment allowlist;
3. launches one bounded job, waits for the configured frame/timeout terminal
   condition, and seals the fragment at 16 MiB;
4. invokes the validator in a separate process through inherited input and,
   only when explicitly requested, a temporary empty inherited private-report
   handle;
5. reconciles child success, report size, file identity, producer, fragment,
   validation, and cleanup terminal states before atomically publishing the
   temporary report; a failed reconciliation removes or quarantines the
   incomplete temporary output without treating it as evidence.

A fake child must exercise success, timeout, mutation, inherited-handle,
reparse, link-count, report-cap, and cleanup failures before any owner data is
used. This extraction is intentionally deferred rather than weakening or
duplicating the established launcher boundary.
