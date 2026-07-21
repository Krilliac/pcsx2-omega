# Private Omega front-end trace producer

`OmegaFrontendTrace` is an opt-in Windows x86-64 PCSX2 research producer for the public
`omega-frontend-trace-v1` contract. It records bounded anonymous counts only. Executable
positions, accessed addresses, the owner-disc CRC, controller binding names, and temporary
capture state never enter the final JSON.

The producer deliberately rejects non-Windows and non-x86-64 hosts. It receives only a runner-created
output handle and can never choose a private pathname or construct public JSON. The runner creates
each fragment and reconstruction candidate with `CREATE_NEW`, retains the original file handle, and
passes a duplicate through `PROC_THREAD_ATTRIBUTE_HANDLE_LIST`. PCSX2 and the isolated Python
assembler write and flush that inherited object directly. Neither component reopens a predictable
output pathname. Final public publication remains a separate same-handle, no-replace rename owned
only by the runner.

Keep the complete runnable PCSX2 directory, a self-contained Python runtime directory, immutable
config-template directory, private trial directory, savestate, disc image, site configuration, and generated report outside every Git
worktree. The runner rejects reparse points in every existing component and in every runtime or
template descendant before performing the lexical Git-worktree walk. A `.git` file or directory at
any manifest depth is also rejected. The native reimplementation accepts only the final JSON after
its public validator succeeds.

## Configuration

The runner starts PCSX2 with an owned savestate and constructs this dedicated child-only
environment. Do not set these variables in the invoking shell:

| Variable | Value |
| --- | --- |
| `OMEGA_FRONTEND_TRACE` | Exactly `1`. |
| `OMEGA_FRONTEND_EXPECTED_DISC_CRC` | Private eight-hex-digit owner-disc gate. |
| `OMEGA_FRONTEND_PRODUCER_ID` | Private 64-hex-digit SHA-256 identifier for the exact custom PCSX2 executable. |
| `OMEGA_FRONTEND_RUNTIME_CONFIG_DIGEST` | Nonzero 64-hex-digit SHA-256 identity of the complete bounded PCSX2 runtime, Python runtime, and immutable config-template manifests. |
| `OMEGA_FRONTEND_DISC_IMAGE_ID` | Private 64-hex-digit SHA-256 identifier for the exact owned disc image. |
| `OMEGA_FRONTEND_SAVESTATE_ID` | Private 64-hex-digit SHA-256 content identifier for the exact savestate. |
| `OMEGA_FRONTEND_ENVIRONMENT_DIGEST` | Nonzero 64-hex-digit digest of the retained allowlisted child environment and invariant capture values. |
| `OMEGA_FRONTEND_TRACE_OUTPUT_HANDLE` | Runner-injected decimal value for the one explicit inherited output handle. Never set this in the invoking shell. |
| `OMEGA_FRONTEND_SCENARIO` | `idle`, `previous`, `next`, `confirm`, or `back`. |
| `OMEGA_FRONTEND_TRIAL` | `0` or `1`. |
| `OMEGA_FRONTEND_INPUT_FRAME` | Shared input frame, 1 through 120. |
| `OMEGA_FRONTEND_FRAME_COUNT` | Trial limit, 1 through 600 and greater than the input frame. |
| `OMEGA_FRONTEND_QUIET_FRAMES` | Quiet bound, 1 through 120, fitting after the input frame. |
| `OMEGA_FRONTEND_ACTION_BINDINGS` | Four controller binding names, for example `previous=Up,next=Down,confirm=Cross,back=Triangle`. |
| `OMEGA_FRONTEND_SITES` | Semicolon-separated private observer records described below. |

An observer record is:

```text
EEEEEEEE:W:CLASS:RESOURCE:IDENTITY
```

- `EEEEEEEE` is an eight-digit private EE instruction position.
- `W` is the selected load width: `1`, `2`, `4`, `8`, or `16`.
- `CLASS` is `control`, `transition`, `render`, `resource`, or `other`.
- `RESOURCE` is `texture`, `font`, `audio`, or `other` for a resource observer and `-`
  otherwise.
- `IDENTITY` is `site` or `address` for a transition observer and `-` otherwise.

At least one transition observer is required. `site` assigns one identity to that exact configured
transition site. `address` assigns identities to `(configured transition site, effective address)`
pairs, so equal effective addresses observed at different configured sites remain distinct. All
identities are normalized to first-seen ordinals before persistence, and no private site or address
value is serialized.
Each guest instruction position may occur exactly once in the observer list. In particular, the
same position cannot be configured at two widths; one decoded instruction has one access width and
width aliases would make classification insertion-order dependent.

## Coordinated lifecycle

The VUM and front-end producers share one fail-closed savestate transaction on the PCSX2
VM/emulation thread. Each producer first validates and prepares its private state without exposing
an armed observer. PCSX2 commits either producer only after both preparations succeed, with no guest
execution between the two commits. A preparation or commit failure immediately disarms and
terminally fails both producers before control returns to the caller. A shutdown request raised by
either producer is never cleared during preparation.

Only the initial configured savestate load is accepted for a VM lifecycle. A second load fails both
producers with `unexpected_savestate_reload`; it cannot reset their lifecycle or re-arm observers.
After reset confirmation, PCSX2 notifies both producers before clearing VU, VM-memory, or JIT state.
Any configured, prepared, armed, or stopping front-end trial then fails with `vm_reset_started` and
requests shutdown, so one report can never span a reset boundary.

## Ten-run capture

Use the same complete PCSX2 and Python runtime bundles, immutable config template, owned image, savestate, site
configuration, input frame, frame bound, quiet bound, action bindings, private directory, and final
output for all ten launches. The runner bounds file count, directory count, traversal depth,
relative-path bytes, and aggregate file bytes; rejects `.git` sentinels, case-insensitive
relative-path collisions, and reparse descendants; and
streams every file once into a canonical, case-insensitively sorted SHA-256 manifest. Every file in
all three manifests must be a plain single-link file; hard-linked inputs are rejected and their
link count is rechecked through the retained identity. Every manifest
directory and file remains pinned by a no-follow handle for the matrix. The executable, disc,
savestate, Python interpreter, validators, and helper source also retain authenticated handles
through every use. The combined
256-bit PCSX2/Python/config digest is retained in full in every private fragment and never enters JSON.
The executable, image, and savestate also retain separate streaming SHA-256 identities.

The Python executable is resolved only as `python.exe` inside the supplied self-contained runtime;
ambient `PATH` lookup is forbidden. The complete runtime root, including its DLL, `DLLs`, `Lib`,
zip/stdlib, and other loader-visible members, is bounded and pinned rather than authenticating the
executable alone. `pyvenv.cfg` redirection is rejected, `._pth` entries must be non-executable
relative paths present in the manifest, and validator children run with `-I -E -s -S -B`.
Before and after every trial the runner revalidates bounded membership, metadata, and every pinned
file/directory identity without rereading the complete runtime tree or disc. Retained file handles
deny mutation and deletion for that interval; each content digest is computed once. For each launch it
exclusively creates a private datapath beneath the retained private-directory handle, creates each
template descendant beneath its retained parent, streams bytes from retained source handles into
exclusive destination handles, and retains the copied input files read-only through the child. It
passes that exact directory with `-datapath` and removes only that runner-owned directory after
bounded process-tree termination. Recursive cleanup opens every descendant without following
reparse points and deletes the opened object by handle. Each manifest directory retains its immediate
parent rather than reopening the full ancestor chain, avoiding per-entry handle amplification.
External roots retain and re-check their bounded ancestor chains and the absence of `.git`,
preventing path relocation into a worktree during capture.

Supported Win32 has no atomic create-directory-and-return-handle operation. The helper therefore
keeps the unavoidable `CreateDirectoryW` to no-follow `CreateFileW` interval to two adjacent calls,
then accepts only the retained plain direct child. If that handle cannot be acquired, it fails closed
and deliberately does not delete by pathname. This is the remaining same-user directory-creation
race boundary; producer and assembler output files do not have that gap. Template copies use an
exclusive durable construction handle followed by a read-only reopen under the pinned owned root
and an exact digest comparison because stock PCSX2 must later open those files by pathname.

The copied template files are intentionally locked against mutation while PCSX2 runs. PCSX2 may
create additional files in its owned datapath, but an attempt to rewrite a template-derived input
fails closed. A complete custom-runtime launch is still required to confirm that the selected
minimal template contains no file PCSX2 requires to rewrite during a batch capture.

Each child is created suspended with `PROC_THREAD_ATTRIBUTE_JOB_LIST`, making membership in a
Windows Job Object configured with `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE` atomic with process
creation. It is then resumed. There is no suspended orphan or assignment fallback. At the end of
every trial the runner calls `TerminateJobObject`, polls job accounting until active process count
reaches zero, and confirms the root process handle. Run scenario-major order, with trial zero then
trial one for each scenario.

Only the producer output duplicate is writable, with exactly `GENERIC_WRITE | FILE_READ_ATTRIBUTES`;
it has neither read-data nor delete authority. PCSX2 clears inheritance in a Windows process-entry
initializer registered ahead of ordinary C++ constructors, before Qt/Host initialization or any
descendant can be created. Later producer configuration proves that the same decimal handle was
secured, remains non-inheritable, and still denotes the empty single-link file.

Private variables are placed only in a dedicated PCSX2 child environment block; the runner process
environment is never mutated. The block is built from a fixed nine-name Windows ambient allowlist
plus the closed capture-variable set. Ambient `OMEGA_*`, Qt, Vulkan, loader, debugger, and profiler
injection variables are not copied. The invariant environment digest is included in the private
configuration fingerprint. Private and public validators receive a separate five-name environment,
execute as bounded job-owned children, suppress ambient/site configuration and bytecode
(`-I -E -s -S -B`), and consume
private inputs through explicit inherited read handles rather than reopening their paths.
The helper self-test launches a synthetic job-owned Windows PowerShell child with an exact minimal
environment. That child reports every received environment entry and its sole explicit inherited
output handle through a retained output object; the parent rejects any missing, changed, or extra
entry. This is the environment-isolation test, rather than inferring isolation from a later preseed rejection.

At arm time the producer fingerprints the complete ordered controller binding definition: every
binding's name, display name, icon name, type, index, and generic mapping. Every VSync recomputes
that fingerprint, re-resolves all four action names, and requires each to retain the same digital
button index. The post-binding controller fingerprint and resolved action indices are included in
the private configuration fingerprint. Any controller-definition drift fails the trial closed.

Compatibility patches and automatic game fixes must remain enabled. Cheats, widescreen patches,
no-interlacing patches, and every active non-GameDB patch must remain disabled. The producer checks
those exact PCSX2 modes before arming and again every frame. GameDB compatibility patches remain
allowed because they correct emulation rather than modify the observed title for convenience.

A savestate can already contain effects produced by earlier cheats, patches, or altered settings.
Create the neutral-menu savestate fresh under the enforced modes before capture. The producer cannot
establish trustworthy provenance for a state created under unknown settings, even when its content
hash remains stable.

Each successful launch fills one empty runner-created sanitized private binary fragment through its
inherited handle. Existing slots are never overwritten or resumed: the runner rejects every
pre-existing slot and requires exactly ten job-owned launches in the current invocation. It retains
each new fragment by identity from creation through validation and same-handle deletion. The full
runtime/config digest plus a private configuration fingerprint prevent
fragments from different owner setups from being combined; neither identity is written to JSON.
Every fragment independently requires the transition-site event histogram to equal the transition
row histogram on every frame, not merely in total.

After all ten strict slots exist, the runner creates and retains two empty candidates, performs two
separate bounded isolated reconstructions through inherited output handles,
requires their canonical minified bytes (including one trailing line feed) to match exactly,
requires byte-equivalent repeat reports and at least one action transition signature distinct from
idle, and runs the public validator against a candidate through an inherited read handle. It then
proves the candidates and all ten parts unchanged, marks both candidates and the ten retained private
fragments delete-pending by their original handles, revalidates fixed pinned identities and bounded
tree membership, and only then publishes the already validated public bytes without replacement.
This publication is the final fallible operation. A same-handle `FileRenameInfo` operation moves the
write-through GUID temporary to the final leaf with replacement disabled. Stale GUID temporaries are
removed by exact retained identity before capture, and any temporary-deletion failure is terminal.
After the rename succeeds the runner performs only nonthrowing buffer wiping and handle disposal;
it performs no rescan, deletion, validation, or error-producing cleanup that could report failure
after a report has already become visible.
Failures before publication create no final file and remove every fragment produced by this
invocation; a pre-existing or unexpectedly appearing output is never trusted, deleted, or overwritten.

On every terminal path the producer uses a non-elidable secure wipe for paths, private identifiers,
the full runtime/config digest, binding names and indices, sites, map keys and values, aggregates,
reports, round-trip copies, and serialized private buffers before releasing their storage. This is
process-memory hygiene for memory owned by the producer, not a guarantee that copies retained by the
operating system, libraries, the child environment, or other PCSX2 subsystems have been erased.

The runtime manifest pins the supplied user-space files and config start-state only. It cannot pin
Windows, GPU/audio/input drivers, firmware, hardware behavior, system services, or transient host
state. Those unmanifested layers can still affect behavior, so repeat agreement is evidence of a
stable capture under one host setup rather than a proof of cross-machine determinism.

A malicious process already running as the same Windows user can observe the random datapath name
and race the unavoidable directory-create/open interval or the template-copy read-only handoff. A
different identity, structure, or byte stream is rejected when retained and hashed; an attacker that
substitutes byte-identical template content cannot be distinguished. Parts, candidates, and final
publication do not cross such a close-to-reopen boundary. Higher-privilege kernel, filesystem, or
volume manipulation remains outside this user-mode provenance model.

Ordinary breakpoints, memchecks, input recording, a controller change, an execution-mode change, a
disc-gate mismatch, a configured PC compiling with the wrong load width/opcode class/store access,
capacity exhaustion, an interrupted trial, or any publication ambiguity fails closed and emits no
final JSON.

Validate the final file from the native reimplementation checkout before moving it across the
clean-room boundary:

```powershell
python -I -B tools/validate_frontend_trace.py <sanitized-report.json>
```

`tools/omega_frontend_trace_runner.ps1` holds an exclusive delete-on-close lock in the private
directory and a second lock beside the output for the full matrix. It validates bounded v2 fragments,
requires all ten slots to be absent before the first launch, stops immediately if a final output
appears, cleans only exact GUID publication temporaries, and never replaces an existing output.
The initial hashing pass is intentionally thorough; subsequent checks are bounded pinned-identity
and membership verification rather than repeated multi-gigabyte reads.
Supply all owner-only values at invocation time; do not save the command in the checkout:

```powershell
powershell -NoProfile -File tools\omega_frontend_trace_runner.ps1 `
  -Pcsx2Executable <custom-pcsx2.exe> `
  -RuntimeDirectory <outside-checkout-complete-pcsx2-directory> `
  -PythonRuntimeDirectory <outside-checkout-self-contained-python-directory> `
  -ConfigTemplateDirectory <outside-checkout-immutable-config-template> `
  -DiscImage <owned-image> `
  -Savestate <neutral-menu-state> `
  -PublicValidator <native-checkout>\tools\validate_frontend_trace.py `
  -Output <outside-checkout-report.json> `
  -PrivateDirectory <outside-checkout-private-directory> `
  -ExpectedDiscCrc <owner-crc> `
  -Sites <private-observer-records> `
  -ChildTimeoutSeconds 300
```

The stdlib-only synthetic check exercises the private binary-part layout, ten-report assembly, and
canonical round trip through the public validator without creating capture files:

```powershell
python -I -B tools\test_omega_frontend_trace_contract.py <native-checkout>\tools\validate_frontend_trace.py
powershell -NoProfile -File tools\test_omega_frontend_runner_security.ps1 `
  -PublicValidator <native-checkout>\tools\validate_frontend_trace.py
```

The first command checks the private format, inherited-handle assembly, process-entry inheritance
clearing, least-authority output duplication, linear bounded-manifest verification, missing/nonempty output
rejection, closed environment/source contracts, and canonical assembly. The second uses synthetic
files outside the checkout and the helper self-test to prove that hard links and excessive private
enumeration are rejected, a preseeded part is rejected before the fake executable can run, the exact
job-owned child environment is reported through a retained handle, path-based substitute writes fail,
cleanup failures are surfaced, GUID
publication debris is removed, and both locks close. A compiled custom PCSX2 run is
still required to validate hook timing, controller injection, lifecycle behavior, copied-config
read-only compatibility, and observed retail behavior.
