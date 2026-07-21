# Portable Omega patch archive

`pcsx2-omega-research-v1-8f495970.patch` is an immutable one-commit Git mailbox
containing the complete v1 research change set. It is a second delivery
path for the dedicated branch, so the work can be replayed after a fresh clone,
fork replacement, or upstream resynchronization.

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

## Carry forward to a newer upstream

Do not replace or regenerate v1. Treat every published patch as immutable.
For a newer PCSX2 revision, create a new branch at the desired upstream commit,
apply v1 with `git am --3way`, resolve any conflicts, and rerun the source,
synthetic, security, Release-build, and live-capture gates. Export the reviewed
result as a separately named v2 patch with its own base, tip, tree identity,
byte length, and SHA-256.

If application fails, abort without modifying the archived patch:

```powershell
git am --abort
```
