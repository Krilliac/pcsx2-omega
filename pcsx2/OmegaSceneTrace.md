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
