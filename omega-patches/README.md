# Portable Omega patch archive

This directory contains immutable Git mailbox artifacts for the Omega research
branch. They are a second delivery path for the dedicated branches, so reviewed
work can be replayed after a fresh clone, fork replacement, or upstream
resynchronization.

`pcsx2-omega-research-v1-8f495970.patch` contains the complete one-commit v1
research change set. `pcsx2-omega-gdb-endpoint-v2-f0984dde.patch` contains the
ten ordered GDB-endpoint commits added after the archived v1 branch base.

## v1 identity

- Official PCSX2 base: `8f495970823e8b2b956a538c0bfd84a382de07e8`
- Source branch tip: `4db5d698e4e8d0cccfa2ba4d8f0a29c83d5f0145`
- Expected source tree: `85067ea5bceba6cdee32821aed4076cba1fc31f7`
- Patch commits: 1
- Patch bytes: 436656
- SHA-256: `ED611CE482316FB0C7F6346D60C3646193234D2D02548E31DC779F1997EE5D0B`

Verify the downloaded patch before use:

```powershell
(Get-FileHash .\pcsx2-omega-research-v1-8f495970.patch -Algorithm SHA256).Hash
```

## Apply to a fresh checkout

Keep any BIOS, image, savestate, memory-card file, dump, or site map outside the
checkout.

```powershell
git clone https://github.com/PCSX2/pcsx2.git pcsx2-omega-v1
Set-Location pcsx2-omega-v1
git switch --detach 8f495970823e8b2b956a538c0bfd84a382de07e8
git switch -c omega-research-v1
git am --3way <path-to-patch>\pcsx2-omega-research-v1-8f495970.patch
git rev-parse "HEAD^{tree}"
```

The final command must print the expected source-tree identity above. `git am`
preserves the ordered commit authorship and DCO trailers.

## v2 GDB endpoint identity

- Archived v1 branch base: `5ec8eed53d9c5af2fdb7971c2bdc08b349f6e690`
- Source branch tip: `f0984ddefc4eaf9a9cc18a7afb929c4f7dc3eff7`
- Expected source tree: `47fe73666fd9c5921c71cb2fad1568c1734b6a5d`
- Patch commits: 10
- Patch bytes: 211667
- SHA-256: `75C86BCACB418C43AF74BA7F001F005BF2AF78A35BA2329FB99A93CE4D29690D`

Verify the downloaded v2 patch before use:

```powershell
(Get-FileHash .\pcsx2-omega-gdb-endpoint-v2-f0984dde.patch -Algorithm SHA256).Hash
```

## Apply v2 in the required order

The v2 mailbox is based on `5ec8eed5`, which already contains the applied v1
source plus the immutable v1 archive. Therefore, start from that exact fork
commit and apply **v2 only**. Do not apply the v1 mailbox and then v2 directly:
the intermediate archive commit would be missing. Within v2, `git am` applies
the ten messages in their stored oldest-to-newest order; do not split or
reorder them.

```powershell
git clone https://github.com/Krilliac/pcsx2-omega.git pcsx2-omega-gdb-v2
Set-Location pcsx2-omega-gdb-v2
git switch --detach 5ec8eed53d9c5af2fdb7971c2bdc08b349f6e690
git switch -c omega-gdb-endpoint-v2
git am --3way <path-to-patch>\pcsx2-omega-gdb-endpoint-v2-f0984dde.patch
git rev-parse "HEAD^{tree}"
```

The final command must print the expected source tree above. The replayed commit
IDs can differ because `git am` creates new committer metadata, while preserving
the ten ordered changes, authorship, messages, and DCO trailers.

## Carry forward to a newer upstream

Do not replace or regenerate v1. Treat every published patch as immutable.
For a newer PCSX2 revision, create a new branch at the desired upstream commit,
apply the appropriate mailbox with `git am --3way`, resolve any conflicts, and
rerun the source, synthetic, security, Release-build, and live-capture gates.
Export the reviewed result as a separately named later-version patch with its
own base, tip, tree identity, byte length, and SHA-256.

If application fails, abort without modifying the archived patch:

```powershell
git am --abort
```
