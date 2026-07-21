# SPDX-License-Identifier: GPL-3.0+

param(
    [Parameter(Mandatory = $true)]
    [ValidateNotNullOrEmpty()]
    [string]$Pcsx2Executable,

    [Parameter(Mandatory = $true)]
    [ValidateNotNullOrEmpty()]
    [string]$RuntimeDirectory,

    [Parameter(Mandatory = $true)]
    [ValidateNotNullOrEmpty()]
    [string]$PythonRuntimeDirectory,

    [Parameter(Mandatory = $true)]
    [ValidateNotNullOrEmpty()]
    [string]$ConfigTemplateDirectory,

    [Parameter(Mandatory = $true)]
    [ValidateNotNullOrEmpty()]
    [string]$DiscImage,

    [Parameter(Mandatory = $true)]
    [ValidateNotNullOrEmpty()]
    [string]$Savestate,

    [Parameter(Mandatory = $true)]
    [ValidateNotNullOrEmpty()]
    [string]$Output,

    [Parameter(Mandatory = $true)]
    [ValidateNotNullOrEmpty()]
    [string]$PrivateDirectory,

    [Parameter(Mandatory = $true)]
    [ValidateNotNullOrEmpty()]
    [string]$ExpectedDiscCrc,

    [Parameter(Mandatory = $true)]
    [ValidateNotNullOrEmpty()]
    [string]$Sites,

    [ValidateNotNullOrEmpty()]
    [string]$ActionBindings = 'previous=Up,next=Down,confirm=Cross,back=Triangle',

    [ValidateRange(1, 120)]
    [int]$InputFrame = 30,

    [ValidateRange(2, 600)]
    [int]$FrameCount = 180,

    [ValidateRange(1, 120)]
    [int]$QuietFrames = 60,

    [ValidateRange(30, 1800)]
    [int]$ChildTimeoutSeconds = 300,

    [Parameter(Mandatory = $true)]
    [ValidateNotNullOrEmpty()]
    [string]$PublicValidator
)

Set-StrictMode -Version 3.0
$ErrorActionPreference = 'Stop'

$script:ManifestMaximumFiles = 8192
$script:ManifestMaximumDirectories = 2048
$script:ManifestMaximumBytes = [UInt64](4GB)
$script:ManifestMaximumPathBytes = 4MB
$script:ManifestMaximumSinglePathBytes = 2048
$script:ManifestMaximumDepth = 32
$script:CleanupMaximumEntries = 16384
$script:CleanupMaximumDepth = $script:ManifestMaximumDepth
$script:PrivateEnumerationMaximumEntries = 256
$script:OutputParentEnumerationMaximumEntries = 4096
$script:PartMagic = [System.Text.Encoding]::ASCII.GetBytes("OMEGAFEPART0002`n")
$script:Scenarios = @('idle', 'previous', 'next', 'confirm', 'back')
$script:Pcsx2AmbientEnvironmentAllowlist = @(
    'SystemRoot', 'WINDIR', 'TEMP', 'TMP', 'ComSpec',
    'USERPROFILE', 'LOCALAPPDATA', 'APPDATA', 'PROGRAMDATA'
)
$script:Pcsx2PrivateEnvironmentAllowlist = @(
    'OMEGA_FRONTEND_TRACE',
    'OMEGA_FRONTEND_EXPECTED_DISC_CRC',
    'OMEGA_FRONTEND_PRODUCER_ID',
    'OMEGA_FRONTEND_RUNTIME_CONFIG_DIGEST',
    'OMEGA_FRONTEND_DISC_IMAGE_ID',
    'OMEGA_FRONTEND_SAVESTATE_ID',
    'OMEGA_FRONTEND_ENVIRONMENT_DIGEST',
    'OMEGA_FRONTEND_INPUT_FRAME',
    'OMEGA_FRONTEND_FRAME_COUNT',
    'OMEGA_FRONTEND_QUIET_FRAMES',
    'OMEGA_FRONTEND_ACTION_BINDINGS',
    'OMEGA_FRONTEND_SITES',
    'OMEGA_FRONTEND_SCENARIO',
    'OMEGA_FRONTEND_TRIAL'
)

function Resolve-ExistingFilePath {
    param([string]$Path, [string]$Label)

    try {
        $fullPath = [System.IO.Path]::GetFullPath($Path)
        if (-not (Test-Path -LiteralPath $fullPath -PathType Leaf)) {
            throw 'missing'
        }
        return (Get-Item -LiteralPath $fullPath -Force).FullName
    }
    catch {
        throw "$Label must name an existing file."
    }
}

function Resolve-ExistingDirectoryPath {
    param([string]$Path, [string]$Label)

    try {
        $fullPath = [System.IO.Path]::GetFullPath($Path)
        if (-not (Test-Path -LiteralPath $fullPath -PathType Container)) {
            throw 'missing'
        }
        $resolved = (Get-Item -LiteralPath $fullPath -Force).FullName
        $root = [System.IO.Path]::GetPathRoot($resolved)
        if ([System.StringComparer]::OrdinalIgnoreCase.Equals(
                $resolved.TrimEnd('\', '/'),
                $root.TrimEnd('\', '/'))) {
            throw 'broad_root'
        }
        return $resolved.TrimEnd(
            [System.IO.Path]::DirectorySeparatorChar,
            [System.IO.Path]::AltDirectorySeparatorChar
        )
    }
    catch {
        throw "$Label must name an existing directory."
    }
}

function Test-LexicalDirectoryEntryExists {
    param(
        [string]$Path,
        [int]$MaximumEntries = $script:OutputParentEnumerationMaximumEntries
    )

    $fullPath = [System.IO.Path]::GetFullPath($Path)
    $parent = [System.IO.Path]::GetDirectoryName($fullPath)
    if ([string]::IsNullOrEmpty($parent) -or -not [System.IO.Directory]::Exists($parent)) {
        return $false
    }
    $enumerated = 0
    foreach ($entry in [System.IO.Directory]::EnumerateFileSystemEntries($parent)) {
        if (++$enumerated -gt $MaximumEntries) {
            throw 'A lexical parent exceeded its bounded enumeration limit.'
        }
        if ([System.StringComparer]::OrdinalIgnoreCase.Equals(
                [System.IO.Path]::GetFullPath($entry),
                $fullPath)) {
            return $true
        }
    }
    return $false
}

function Resolve-NewFilePath {
    param([string]$Path, [string]$Label)

    try {
        $fullPath = [System.IO.Path]::GetFullPath($Path)
        $parentPath = [System.IO.Path]::GetDirectoryName($fullPath)
        if ([string]::IsNullOrEmpty($parentPath) -or
            -not (Test-Path -LiteralPath $parentPath -PathType Container) -or
            (Test-LexicalDirectoryEntryExists -Path $fullPath)) {
            throw 'unavailable'
        }
        return $fullPath
    }
    catch {
        throw "$Label must name a new file in an existing directory."
    }
}

function Assert-NoReparsePointComponents {
    param([string]$Path, [string]$Label)

    try {
        $probe = [System.IO.Path]::GetFullPath($Path)
        while (-not [string]::IsNullOrEmpty($probe)) {
            if (-not (Test-Path -LiteralPath $probe)) {
                throw 'missing_component'
            }
            $attributes = [System.IO.File]::GetAttributes($probe)
            if (($attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) {
                throw 'reparse_component'
            }
            $parent = [System.IO.Directory]::GetParent($probe)
            if ($null -eq $parent -or
                [System.StringComparer]::OrdinalIgnoreCase.Equals($probe, $parent.FullName)) {
                break
            }
            $probe = $parent.FullName
        }
    }
    catch {
        throw "$Label and every existing path component must be present and must not be a reparse point."
    }
}

function Assert-OutsideGitWorktree {
    param([string]$Path, [string]$Label, [switch]$Directory)

    try {
        $probe = if ($Directory) { $Path } else { [System.IO.Path]::GetDirectoryName($Path) }
        while (-not [string]::IsNullOrEmpty($probe)) {
            if (Test-Path -LiteralPath (Join-Path -Path $probe -ChildPath '.git')) {
                throw 'inside_worktree'
            }
            $parent = [System.IO.Directory]::GetParent($probe)
            if ($null -eq $parent -or
                [System.StringComparer]::OrdinalIgnoreCase.Equals($probe, $parent.FullName)) {
                break
            }
            $probe = $parent.FullName
        }
    }
    catch {
        throw "$Label must remain outside every Git worktree."
    }
}

function Test-PathWithinDirectory {
    param([string]$Path, [string]$Directory, [switch]$AllowEqual)

    $candidate = [System.IO.Path]::GetFullPath($Path).TrimEnd('\', '/')
    $root = [System.IO.Path]::GetFullPath($Directory).TrimEnd('\', '/')
    if ($AllowEqual -and [System.StringComparer]::OrdinalIgnoreCase.Equals($candidate, $root)) {
        return $true
    }
    $prefix = $root + [System.IO.Path]::DirectorySeparatorChar
    return $candidate.StartsWith($prefix, [System.StringComparison]::OrdinalIgnoreCase)
}

function Assert-DirectoriesDisjoint {
    param([string]$Left, [string]$Right, [string]$Label)

    if ((Test-PathWithinDirectory -Path $Left -Directory $Right -AllowEqual) -or
        (Test-PathWithinDirectory -Path $Right -Directory $Left -AllowEqual)) {
        throw "$Label must be separate and non-nested."
    }
}

function Enter-ExclusiveLocks {
    param($PrivateIdentity, [string]$PrivateLeaf, $OutputParentIdentity, [string]$OutputLeaf)

    $privatePath = Join-Path -Path $PrivateIdentity.Path -ChildPath $PrivateLeaf
    $outputPath = Join-Path -Path $OutputParentIdentity.Path -ChildPath $OutputLeaf
    if ([System.StringComparer]::OrdinalIgnoreCase.Equals($privatePath, $outputPath)) {
        throw 'The private-directory lock and output-sibling lock must be distinct.'
    }

    $locks = New-Object 'System.Collections.Generic.List[object]'
    try {
        $locks.Add($PrivateIdentity.CreateDeleteOnCloseFileExclusive($PrivateLeaf))
        $locks.Add($OutputParentIdentity.CreateDeleteOnCloseFileExclusive($OutputLeaf))
        return ,$locks.ToArray()
    }
    catch {
        for ($index = $locks.Count - 1; $index -ge 0; $index--) {
            $locks[$index].Dispose()
        }
        throw 'Another producer owns the private directory or output path, or a stale lock path is present.'
    }
}

function ConvertTo-Hexadecimal {
    param([byte[]]$Bytes)
    return ([System.BitConverter]::ToString($Bytes)).Replace('-', '')
}

function ConvertFrom-Hexadecimal {
    param([string]$Text)

    if ($Text -notmatch '^[0-9A-Fa-f]+$' -or ($Text.Length % 2) -ne 0) {
        throw 'A hexadecimal value was malformed.'
    }
    $bytes = New-Object byte[] ($Text.Length / 2)
    for ($index = 0; $index -lt $bytes.Length; $index++) {
        $bytes[$index] = [Convert]::ToByte($Text.Substring($index * 2, 2), 16)
    }
    return ,$bytes
}

function Get-U32LittleEndian {
    param([UInt32]$Value)
    return ,([byte[]]@(
        [byte]($Value -band 0xFF),
        [byte](($Value -shr 8) -band 0xFF),
        [byte](($Value -shr 16) -band 0xFF),
        [byte](($Value -shr 24) -band 0xFF)
    ))
}

function Get-U64LittleEndian {
    param([UInt64]$Value)
    return ,([byte[]]@(
        [byte]($Value -band 0xFF),
        [byte](($Value -shr 8) -band 0xFF),
        [byte](($Value -shr 16) -band 0xFF),
        [byte](($Value -shr 24) -band 0xFF),
        [byte](($Value -shr 32) -band 0xFF),
        [byte](($Value -shr 40) -band 0xFF),
        [byte](($Value -shr 48) -band 0xFF),
        [byte](($Value -shr 56) -band 0xFF)
    ))
}

function Update-Sha256 {
    param(
        [System.Security.Cryptography.HashAlgorithm]$Hash,
        [byte[]]$Bytes
    )

    if ($Bytes.Length -gt 0) {
        [void]$Hash.TransformBlock($Bytes, 0, $Bytes.Length, $Bytes, 0)
    }
}

function Get-BoundedDirectoryManifest {
    param([string]$Root, [string]$Label, $Identity = $null)

    if ($null -ne $Identity) {
        $Identity.Verify()
    }
    Assert-NoReparsePointComponents -Path $Root -Label $Label
    $rootFull = [System.IO.Path]::GetFullPath($Root).TrimEnd('\', '/')
    $rootPrefix = $rootFull + [System.IO.Path]::DirectorySeparatorChar
    $pending = New-Object 'System.Collections.Generic.Stack[object]'
    if ($null -eq $Identity) {
        throw "$Label requires a retained root identity."
    }
    $pending.Push([pscustomobject]@{ Path = $rootFull; Depth = 0; Identity = $Identity })
    $entries = New-Object 'System.Collections.Generic.List[object]'
    $relativeNames = New-Object 'System.Collections.Generic.HashSet[string]' ([System.StringComparer]::OrdinalIgnoreCase)
    $fileCount = 0
    $directoryCount = 0
    [UInt64]$totalBytes = 0
    $totalPathBytes = 0
    $utf8 = New-Object System.Text.UTF8Encoding($false, $true)

    while ($pending.Count -gt 0) {
        $pendingDirectory = $pending.Pop()
        $directory = $pendingDirectory.Path
        foreach ($entryPath in [System.IO.Directory]::EnumerateFileSystemEntries($directory)) {
            $entryFull = [System.IO.Path]::GetFullPath($entryPath)
            if (-not (Test-PathWithinDirectory -Path $entryFull -Directory $rootFull)) {
                throw "$Label contains an entry outside its lexical root."
            }
            $attributes = [System.IO.File]::GetAttributes($entryFull)
            if (($attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) {
                throw "$Label contains a reparse-point descendant."
            }
            if ([System.StringComparer]::OrdinalIgnoreCase.Equals(
                    [System.IO.Path]::GetFileName($entryFull),
                    '.git')) {
                throw "$Label contains a forbidden .git sentinel descendant."
            }
            $entryDepth = $pendingDirectory.Depth + 1
            if ($entryDepth -gt $script:ManifestMaximumDepth) {
                throw "$Label exceeds its bounded manifest depth."
            }

            $relative = $entryFull.Substring($rootPrefix.Length).Replace('\', '/')
            $canonicalRelative = $relative.Normalize([System.Text.NormalizationForm]::FormC)
            if ($canonicalRelative -ne $relative -or [string]::IsNullOrEmpty($canonicalRelative) -or
                -not $relativeNames.Add($canonicalRelative)) {
                throw "$Label contains a noncanonical or case-insensitively colliding relative path."
            }
            $relativeBytes = $utf8.GetBytes($canonicalRelative)
            if ($relativeBytes.Length -gt $script:ManifestMaximumSinglePathBytes -or
                $totalPathBytes -gt $script:ManifestMaximumPathBytes - $relativeBytes.Length) {
                throw "$Label exceeds its bounded manifest path budget."
            }
            $totalPathBytes += $relativeBytes.Length

            if (($attributes -band [System.IO.FileAttributes]::Directory) -ne 0) {
                $directoryCount++
                if ($directoryCount -gt $script:ManifestMaximumDirectories) {
                    throw "$Label contains too many directories."
                }
                $entryIdentity = $pendingDirectory.Identity.OpenBoundedChildDirectoryIdentity(
                    [System.IO.Path]::GetFileName($entryFull)
                )
                $entries.Add([pscustomobject]@{
                    Kind = 'D'
                    FullPath = $entryFull
                    RelativePath = $canonicalRelative
                    Length = [UInt64]0
                    Attributes = [UInt32]$attributes
                    Identity = $entryIdentity
                })
                $pending.Push([pscustomobject]@{
                    Path = $entryFull
                    Depth = $entryDepth
                    Identity = $entryIdentity
                })
            }
            else {
                $fileCount++
                if ($fileCount -gt $script:ManifestMaximumFiles) {
                    throw "$Label contains too many files."
                }
                $fileIdentity = $pendingDirectory.Identity.OpenBoundedChildFileIdentity(
                    [System.IO.Path]::GetFileName($entryFull),
                    $false,
                    [OmegaFrontendTraceRunner.FileLinkPolicy]::RequireSingleLink
                )
                [UInt64]$length = $fileIdentity.GetBoundedMemberLength()
                if ($length -gt $script:ManifestMaximumBytes - $totalBytes) {
                    $fileIdentity.Dispose()
                    throw "$Label exceeds its bounded aggregate byte budget."
                }
                $totalBytes += $length
                $entries.Add([pscustomobject]@{
                    Kind = 'F'
                    FullPath = $entryFull
                    RelativePath = $canonicalRelative
                    Length = $length
                    Attributes = [UInt32]$attributes
                    Digest = $null
                    Identity = $fileIdentity
                })
            }
        }
    }

    $byRelativePath = New-Object 'System.Collections.Generic.Dictionary[string,object]' ([System.StringComparer]::Ordinal)
    $keys = New-Object 'System.Collections.Generic.List[string]'
    foreach ($entry in $entries) {
        $byRelativePath.Add($entry.RelativePath, $entry)
        $keys.Add($entry.RelativePath)
    }
    $sortedKeys = [string[]]$keys.ToArray()
    [System.Array]::Sort($sortedKeys, [System.StringComparer]::OrdinalIgnoreCase)

    $orderedEntries = New-Object 'System.Collections.Generic.List[object]'
    $sha256 = [System.Security.Cryptography.SHA256]::Create()
    try {
        Update-Sha256 -Hash $sha256 -Bytes $utf8.GetBytes("OMEGA-DIRECTORY-MANIFEST-V1`0")
        foreach ($key in $sortedKeys) {
            $entry = $byRelativePath[$key]
            $orderedEntries.Add($entry)
            $kindByte = if ($entry.Kind -eq 'D') { [byte]68 } else { [byte]70 }
            Update-Sha256 -Hash $sha256 -Bytes ([byte[]]@($kindByte))
            $pathBytes = $utf8.GetBytes($entry.RelativePath)
            Update-Sha256 -Hash $sha256 -Bytes (Get-U32LittleEndian ([UInt32]$pathBytes.Length))
            Update-Sha256 -Hash $sha256 -Bytes $pathBytes
            if ($entry.Kind -eq 'F') {
                $entry.Identity.VerifyBoundedMember()
                Update-Sha256 -Hash $sha256 -Bytes (Get-U64LittleEndian $entry.Length)
                $entry.Digest = $entry.Identity.GetBoundedMemberSha256()
                $fileDigest = ConvertFrom-Hexadecimal $entry.Digest
                if (([UInt64]$entry.Identity.GetBoundedMemberLength()) -ne $entry.Length) {
                    throw "$Label changed while its manifest was being hashed."
                }
                Update-Sha256 -Hash $sha256 -Bytes $fileDigest
            }
        }
        $empty = New-Object byte[] 0
        [void]$sha256.TransformFinalBlock($empty, 0, 0)
        $manifestDigest = [byte[]]$sha256.Hash.Clone()
    }
    finally {
        $sha256.Dispose()
    }

    if ($null -ne $Identity) {
        $Identity.Verify()
    }

    return [pscustomobject]@{
        DigestBytes = $manifestDigest
        Digest = ConvertTo-Hexadecimal $manifestDigest
        FileCount = $fileCount
        DirectoryCount = $directoryCount
        TotalBytes = $totalBytes
        Entries = [object[]]$orderedEntries.ToArray()
        ByRelativePath = $byRelativePath
    }
}

function Get-RuntimeConfigDigest {
    param($RuntimeManifest, $ConfigManifest, $PythonRuntimeManifest)

    $sha256 = [System.Security.Cryptography.SHA256]::Create()
    $utf8 = New-Object System.Text.UTF8Encoding($false, $true)
    try {
        Update-Sha256 -Hash $sha256 -Bytes $utf8.GetBytes("OMEGA-RUNTIME-CONFIG-PYTHON-V2`0")
        Update-Sha256 -Hash $sha256 -Bytes $RuntimeManifest.DigestBytes
        Update-Sha256 -Hash $sha256 -Bytes $ConfigManifest.DigestBytes
        Update-Sha256 -Hash $sha256 -Bytes $PythonRuntimeManifest.DigestBytes
        $empty = New-Object byte[] 0
        [void]$sha256.TransformFinalBlock($empty, 0, 0)
        return ConvertTo-Hexadecimal ([byte[]]$sha256.Hash.Clone())
    }
    finally {
        $sha256.Dispose()
    }
}

function Assert-SelfContainedPythonRuntimeManifest {
    param($Manifest, [string]$Root)

    $rootDlls = [object[]]@($Manifest.Entries | Where-Object {
        $_.Kind -eq 'F' -and $_.RelativePath -notmatch '/' -and
        [System.IO.Path]::GetFileName($_.RelativePath) -match '^python[0-9]+\.dll$'
    })
    $hasDllsDirectory = [object[]]@($Manifest.Entries | Where-Object {
        $_.Kind -eq 'D' -and $_.RelativePath -eq 'DLLs'
    })
    $hasLibDirectory = [object[]]@($Manifest.Entries | Where-Object {
        $_.Kind -eq 'D' -and $_.RelativePath -eq 'Lib'
    })
    $hasStdlibZip = [object[]]@($Manifest.Entries | Where-Object {
        $_.Kind -eq 'F' -and $_.RelativePath -notmatch '/' -and
        [System.IO.Path]::GetFileName($_.RelativePath) -match '^python[0-9]+\.zip$'
    })
    if ($rootDlls.Length -lt 1 -or $hasDllsDirectory.Length -ne 1 -or
        ($hasLibDirectory.Length -ne 1 -and $hasStdlibZip.Length -lt 1)) {
        throw 'The Python root is not a complete self-contained exe/DLL/DLLs/stdlib runtime.'
    }
    $venvConfigs = [object[]]@($Manifest.Entries | Where-Object {
        [System.StringComparer]::OrdinalIgnoreCase.Equals($_.RelativePath, 'pyvenv.cfg')
    })
    if ($venvConfigs.Length -ne 0) {
        throw 'The self-contained Python runtime must not redirect through pyvenv.cfg.'
    }

    $utf8 = New-Object System.Text.UTF8Encoding($false, $true)
    foreach ($entry in $Manifest.Entries) {
        if ($entry.Kind -ne 'F' -or
            -not $entry.RelativePath.EndsWith('._pth', [System.StringComparison]::OrdinalIgnoreCase)) {
            continue
        }
        $raw = $entry.Identity.ReadBoundedBytes(64KB)
        try {
            $text = $utf8.GetString($raw)
            foreach ($sourceLine in $text.Split([char[]]@("`r", "`n"), [System.StringSplitOptions]::RemoveEmptyEntries)) {
                $line = $sourceLine.Trim()
                if ([string]::IsNullOrEmpty($line) -or $line.StartsWith('#', [System.StringComparison]::Ordinal)) {
                    continue
                }
                if ($line -match '^import(?:\s|$)' -or [System.IO.Path]::IsPathRooted($line)) {
                    throw 'A Python ._pth file contains executable or externally rooted configuration.'
                }
                $resolved = [System.IO.Path]::GetFullPath((Join-Path -Path $Root -ChildPath $line))
                if ([System.StringComparer]::OrdinalIgnoreCase.Equals(
                        $resolved.TrimEnd('\', '/'),
                        [System.IO.Path]::GetFullPath($Root).TrimEnd('\', '/'))) {
                    continue
                }
                if (-not (Test-PathWithinDirectory -Path $resolved -Directory $Root)) {
                    throw 'A Python ._pth entry escapes the retained runtime root.'
                }
                $relative = $resolved.Substring(
                    [System.IO.Path]::GetFullPath($Root).TrimEnd('\', '/').Length + 1
                ).Replace('\', '/')
                if (-not $Manifest.ByRelativePath.ContainsKey($relative)) {
                    throw 'A Python ._pth entry is absent from the retained runtime manifest.'
                }
            }
        }
        finally {
            [System.Array]::Clear($raw, 0, $raw.Length)
        }
    }
}

function Close-ManifestIdentities {
    param($Manifest)

    if ($null -eq $Manifest -or $null -eq $Manifest.Entries) {
        return
    }
    for ($index = $Manifest.Entries.Length - 1; $index -ge 0; $index--) {
        $entry = $Manifest.Entries[$index]
        if ($null -ne $entry.Identity) {
            $entry.Identity.Dispose()
        }
    }
}

function Assert-BoundedDirectoryManifestUnchanged {
    param($Manifest, [string]$Root, [string]$Label, $Identity)

    $Identity.Verify()
    $rootFull = [System.IO.Path]::GetFullPath($Root).TrimEnd('\', '/')
    $rootPrefix = $rootFull + [System.IO.Path]::DirectorySeparatorChar
    $pending = New-Object 'System.Collections.Generic.Stack[object]'
    $pending.Push([pscustomobject]@{ Path = $rootFull; Depth = 0; Identity = $Identity })
    $seen = New-Object 'System.Collections.Generic.HashSet[string]' ([System.StringComparer]::OrdinalIgnoreCase)
    $utf8 = New-Object System.Text.UTF8Encoding($false, $true)
    $fileCount = 0
    $directoryCount = 0
    [UInt64]$totalBytes = 0
    $totalPathBytes = 0

    while ($pending.Count -gt 0) {
        $pendingDirectory = $pending.Pop()
        foreach ($entryPath in [System.IO.Directory]::EnumerateFileSystemEntries($pendingDirectory.Path)) {
            $entryFull = [System.IO.Path]::GetFullPath($entryPath)
            if (-not (Test-PathWithinDirectory -Path $entryFull -Directory $rootFull)) {
                throw "$Label acquired an entry outside its lexical root."
            }
            $attributes = [System.IO.File]::GetAttributes($entryFull)
            if (($attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) {
                throw "$Label acquired a reparse-point descendant."
            }
            if ([System.StringComparer]::OrdinalIgnoreCase.Equals(
                    [System.IO.Path]::GetFileName($entryFull), '.git')) {
                throw "$Label acquired a forbidden .git sentinel descendant."
            }
            $entryDepth = $pendingDirectory.Depth + 1
            if ($entryDepth -gt $script:ManifestMaximumDepth) {
                throw "$Label exceeds its bounded verification depth."
            }
            $relative = $entryFull.Substring($rootPrefix.Length).Replace('\', '/')
            $canonicalRelative = $relative.Normalize([System.Text.NormalizationForm]::FormC)
            if ($canonicalRelative -ne $relative -or [string]::IsNullOrEmpty($canonicalRelative) -or
                -not $seen.Add($canonicalRelative)) {
                throw "$Label acquired a noncanonical or colliding relative path."
            }
            $pathBytes = $utf8.GetBytes($canonicalRelative)
            if ($pathBytes.Length -gt $script:ManifestMaximumSinglePathBytes -or
                $totalPathBytes -gt $script:ManifestMaximumPathBytes - $pathBytes.Length) {
                throw "$Label exceeds its bounded verification path budget."
            }
            $totalPathBytes += $pathBytes.Length
            if (-not $Manifest.ByRelativePath.ContainsKey($canonicalRelative)) {
                throw "$Label acquired a new directory member."
            }
            $expected = $Manifest.ByRelativePath[$canonicalRelative]
            if ([UInt32]$attributes -ne $expected.Attributes) {
                throw "$Label changed retained entry metadata."
            }
            if (($attributes -band [System.IO.FileAttributes]::Directory) -ne 0) {
                $directoryCount++
                if ($directoryCount -gt $script:ManifestMaximumDirectories -or $expected.Kind -ne 'D') {
                    throw "$Label changed directory membership or kind."
                }
                $expected.Identity.VerifyBoundedMember()
                $pending.Push([pscustomobject]@{
                    Path = $entryFull
                    Depth = $entryDepth
                    Identity = $expected.Identity
                })
            }
            else {
                $fileCount++
                if ($fileCount -gt $script:ManifestMaximumFiles -or $expected.Kind -ne 'F') {
                    throw "$Label changed file membership or kind."
                }
                $expected.Identity.VerifyBoundedMember()
                [UInt64]$length = $expected.Identity.GetBoundedMemberLength()
                if ($length -ne $expected.Length -or $length -gt $script:ManifestMaximumBytes - $totalBytes) {
                    throw "$Label changed retained file metadata or exceeded its byte bound."
                }
                $totalBytes += $length
            }
        }
    }
    if ($fileCount -ne $Manifest.FileCount -or $directoryCount -ne $Manifest.DirectoryCount -or
        $totalBytes -ne $Manifest.TotalBytes -or $seen.Count -ne $Manifest.Entries.Length) {
        throw "$Label lost a retained member or changed bounded aggregate metadata."
    }
    $Identity.Verify()
}

function Assert-CaptureIdentitiesUnchanged {
    param($Baseline)

    Assert-BoundedDirectoryManifestUnchanged `
        -Manifest $Baseline.RuntimeManifest `
        -Root $Baseline.RuntimeDirectory `
        -Label 'The private runtime bundle' `
        -Identity $Baseline.RuntimeIdentity
    Assert-BoundedDirectoryManifestUnchanged `
        -Manifest $Baseline.ConfigManifest `
        -Root $Baseline.ConfigTemplateDirectory `
        -Label 'The immutable config template' `
        -Identity $Baseline.ConfigIdentity
    Assert-BoundedDirectoryManifestUnchanged `
        -Manifest $Baseline.PythonRuntimeManifest `
        -Root $Baseline.PythonRuntimeDirectory `
        -Label 'The self-contained Python runtime' `
        -Identity $Baseline.PythonRuntimeIdentity
    foreach ($identity in $Baseline.FixedFileIdentities) {
        $identity.Verify()
    }
    foreach ($identity in $Baseline.DirectoryIdentities) {
        $identity.Verify()
    }
}

function Copy-ConfigTemplate {
    param($TemplateManifest, $TemplateIdentity, $DestinationIdentity)

    $TemplateIdentity.Verify()
    $DestinationIdentity.Verify()
    $directories = New-Object 'System.Collections.Generic.Dictionary[string,object]' ([System.StringComparer]::Ordinal)
    $createdDirectories = New-Object 'System.Collections.Generic.List[object]'
    $createdFiles = New-Object 'System.Collections.Generic.List[object]'
    $directories.Add('', $DestinationIdentity)
    try {
        foreach ($entry in $TemplateManifest.Entries) {
            if ($entry.Kind -ne 'D') {
                continue
            }
            $nativeRelative = $entry.RelativePath.Replace('/', '\')
            $parentRelative = [System.IO.Path]::GetDirectoryName($nativeRelative)
            if ($null -eq $parentRelative) { $parentRelative = '' }
            $parentRelative = $parentRelative.Replace('\', '/')
            if (-not $directories.ContainsKey($parentRelative)) {
                throw 'The config template directory order lost a retained parent identity.'
            }
            $created = $directories[$parentRelative].CreateOwnedChildDirectoryExclusive(
                [System.IO.Path]::GetFileName($nativeRelative)
            )
            $directories.Add($entry.RelativePath, $created)
            $createdDirectories.Add($created)
        }
        foreach ($entry in $TemplateManifest.Entries) {
            if ($entry.Kind -ne 'F') {
                continue
            }
            $nativeRelative = $entry.RelativePath.Replace('/', '\')
            $parentRelative = [System.IO.Path]::GetDirectoryName($nativeRelative)
            if ($null -eq $parentRelative) { $parentRelative = '' }
            $parentRelative = $parentRelative.Replace('\', '/')
            if (-not $directories.ContainsKey($parentRelative)) {
                throw 'The config template file lost its retained destination parent identity.'
            }
            $copied = $entry.Identity.CopyExclusiveTo(
                $directories[$parentRelative],
                [System.IO.Path]::GetFileName($nativeRelative)
            )
            if (-not [System.StringComparer]::OrdinalIgnoreCase.Equals(
                    $copied.GetBoundedMemberSha256(),
                    $entry.Identity.GetBoundedMemberSha256())) {
                $copied.Dispose()
                throw 'A handle-bound config-template copy changed bytes.'
            }
            $createdFiles.Add($copied)
        }
        $TemplateIdentity.Verify()
        $DestinationIdentity.Verify()
        return [pscustomobject]@{
            DirectoryIdentities = [object[]]$createdDirectories.ToArray()
            FileIdentities = [object[]]$createdFiles.ToArray()
        }
    }
    catch {
        for ($index = $createdFiles.Count - 1; $index -ge 0; $index--) {
            $createdFiles[$index].Dispose()
        }
        for ($index = $createdDirectories.Count - 1; $index -ge 0; $index--) {
            $createdDirectories[$index].Dispose()
        }
        throw
    }
}

function New-OwnedTrialDatapath {
    param(
        [string]$PrivateRoot,
        [int]$Ordinal,
        $TemplateManifest,
        $PrivateIdentity,
        $TemplateIdentity,
        $EmergencyOwners
    )

    $leaf = '.omega-frontend-datapath-{0:D2}-{1}' -f $Ordinal, ([Guid]::NewGuid().ToString('N'))
    $path = Join-Path -Path $PrivateRoot -ChildPath $leaf
    $markerPath = "$path.owner.lock"
    if (-not [System.StringComparer]::OrdinalIgnoreCase.Equals(
            [System.IO.Path]::GetDirectoryName($path),
            [System.IO.Path]::GetFullPath($PrivateRoot)) -or
        $leaf -notmatch '^\.omega-frontend-datapath-[0-9]{2}-[0-9a-f]{32}$') {
        throw 'The runner refused an unsafe owned datapath name.'
    }

    $marker = $null
    $identity = $null
    $copy = $null
    $created = $false
    try {
        $PrivateIdentity.Verify()
        $marker = $PrivateIdentity.CreateDeleteOnCloseFileExclusive([System.IO.Path]::GetFileName($markerPath))
        $identity = $PrivateIdentity.CreateOwnedChildDirectoryExclusive($leaf)
        $created = $true
        $copy = Copy-ConfigTemplate `
            -TemplateManifest $TemplateManifest `
            -TemplateIdentity $TemplateIdentity `
            -DestinationIdentity $identity
        return [pscustomobject]@{
            Path = $path
            MarkerPath = $markerPath
            Marker = $marker
            Identity = $identity
            DirectoryIdentities = $copy.DirectoryIdentities
            FileIdentities = $copy.FileIdentities
        }
    }
    catch {
        $cleanupFailure = $null
        if ($created -and $null -ne $identity) {
            try {
                if ($null -ne $copy) {
                    for ($index = $copy.FileIdentities.Length - 1; $index -ge 0; $index--) {
                        $copy.FileIdentities[$index].Dispose()
                    }
                    for ($index = $copy.DirectoryIdentities.Length - 1; $index -ge 0; $index--) {
                        $copy.DirectoryIdentities[$index].Dispose()
                    }
                }
                $identity.DeleteTreeContents($script:CleanupMaximumEntries, $script:CleanupMaximumDepth)
                $identity.DeleteEmptyOwnedDirectory()
            }
            catch {
                $cleanupFailure = $_
            }
        }
        if ($null -ne $cleanupFailure) {
            if ($null -ne $EmergencyOwners -and $null -ne $identity -and $null -ne $marker) {
                $EmergencyOwners.Add([pscustomobject]@{
                    Path = $path
                    MarkerPath = $markerPath
                    Marker = $marker
                    Identity = $identity
                    DirectoryIdentities = if ($null -eq $copy) { @() } else { $copy.DirectoryIdentities }
                    FileIdentities = if ($null -eq $copy) { @() } else { $copy.FileIdentities }
                })
                $identity = $null
                $marker = $null
            }
            if ($null -ne $identity) { $identity.Dispose() }
            if ($null -ne $marker) { $marker.Dispose() }
            throw [System.InvalidOperationException]::new(
                'A failed config-template copy retained exact datapath authority after cleanup failed.',
                $cleanupFailure.Exception
            )
        }
        if ($null -ne $marker) { $marker.Dispose() }
        if ($null -ne $identity) { $identity.Dispose() }
        throw
    }
}

function Remove-OwnedTrialDatapath {
    param($OwnedDatapath, [string]$PrivateRoot, $PrivateIdentity)

    $path = [System.IO.Path]::GetFullPath($OwnedDatapath.Path)
    $parent = [System.IO.Path]::GetDirectoryName($path)
    $leaf = [System.IO.Path]::GetFileName($path)
    if (-not [System.StringComparer]::OrdinalIgnoreCase.Equals($parent, [System.IO.Path]::GetFullPath($PrivateRoot)) -or
        $leaf -notmatch '^\.omega-frontend-datapath-[0-9]{2}-[0-9a-f]{32}$' -or
        $null -eq $OwnedDatapath.Marker -or $null -eq $OwnedDatapath.Identity) {
        throw 'The runner refused to remove a datapath it did not exactly own.'
    }

    $PrivateIdentity.Verify()
    $OwnedDatapath.Identity.Verify()
    if (-not (Test-Path -LiteralPath $path -PathType Container)) {
        throw 'The exact runner-owned datapath disappeared before cleanup.'
    }
    $rootAttributes = [System.IO.File]::GetAttributes($path)
    if (($rootAttributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) {
        throw 'The exact runner-owned datapath root became a reparse point.'
    }
    for ($index = $OwnedDatapath.FileIdentities.Length - 1; $index -ge 0; $index--) {
        $OwnedDatapath.FileIdentities[$index].Dispose()
    }
    for ($index = $OwnedDatapath.DirectoryIdentities.Length - 1; $index -ge 0; $index--) {
        $OwnedDatapath.DirectoryIdentities[$index].Dispose()
    }
    $OwnedDatapath.Identity.DeleteTreeContents(
        $script:CleanupMaximumEntries,
        $script:CleanupMaximumDepth
    )
    $OwnedDatapath.Identity.Verify()
    $OwnedDatapath.Identity.DeleteEmptyOwnedDirectory()
    $OwnedDatapath.Identity.Dispose()
    $OwnedDatapath.Marker.Dispose()
    $PrivateIdentity.Verify()
    if ((Test-Path -LiteralPath $path) -or (Test-Path -LiteralPath $OwnedDatapath.MarkerPath)) {
        throw 'The exact runner-owned datapath or ownership marker survived cleanup.'
    }
}

function Get-ExpectedPartPath {
    param([string]$PrivateRoot, [int]$Ordinal)
    return Join-Path -Path $PrivateRoot -ChildPath ('omega-frontend-{0:D2}.part' -f $Ordinal)
}

function Assert-NoPrivateTemporaries {
    param([string]$PrivateRoot, [string]$OutputPath, $PrivateIdentity = $null, $OutputParentIdentity = $null)

    if ($null -ne $PrivateIdentity) { $PrivateIdentity.Verify() }
    if ($null -ne $OutputParentIdentity) { $OutputParentIdentity.Verify() }
    if (Test-LexicalDirectoryEntryExists -Path "$OutputPath.tmp") {
        throw 'The final-output temporary exists.'
    }
    $outputLeaf = [System.IO.Path]::GetFileName($OutputPath)
    $publishPattern = '^' + [System.Text.RegularExpressions.Regex]::Escape($outputLeaf) +
        '\.[0-9a-fA-F]{32}\.publish\.tmp$'
    $outputEntries = 0
    foreach ($entry in [System.IO.Directory]::EnumerateFileSystemEntries(
            [System.IO.Path]::GetDirectoryName($OutputPath))) {
        if (++$outputEntries -gt $script:OutputParentEnumerationMaximumEntries) {
            throw 'The final-output parent exceeds its bounded enumeration limit.'
        }
        if ([System.IO.Path]::GetFileName($entry) -match $publishPattern) {
            throw 'A GUID publication temporary exists.'
        }
    }
    $privateEntries = 0
    foreach ($entry in [System.IO.Directory]::EnumerateFileSystemEntries($PrivateRoot)) {
        if (++$privateEntries -gt $script:PrivateEnumerationMaximumEntries) {
            throw 'The private producer directory exceeds its bounded enumeration limit.'
        }
        $name = [System.IO.Path]::GetFileName($entry)
        if ($name.EndsWith('.tmp', [System.StringComparison]::OrdinalIgnoreCase)) {
            throw 'A private temporary exists.'
        }
    }
    if ($null -ne $PrivateIdentity) { $PrivateIdentity.Verify() }
    if ($null -ne $OutputParentIdentity) { $OutputParentIdentity.Verify() }
}

function Assert-PrivateDirectoryShape {
    param([string]$PrivateRoot, [string[]]$LockPaths, $PrivateIdentity = $null)

    if ($null -ne $PrivateIdentity) { $PrivateIdentity.Verify() }
    $allowed = New-Object 'System.Collections.Generic.HashSet[string]' ([System.StringComparer]::OrdinalIgnoreCase)
    foreach ($lockPath in $LockPaths) {
        [void]$allowed.Add([System.IO.Path]::GetFullPath($lockPath))
    }
    for ($ordinal = 0; $ordinal -lt 10; $ordinal++) {
        [void]$allowed.Add([System.IO.Path]::GetFullPath((Get-ExpectedPartPath -PrivateRoot $PrivateRoot -Ordinal $ordinal)))
    }
    $enumerated = 0
    foreach ($entry in [System.IO.Directory]::EnumerateFileSystemEntries($PrivateRoot)) {
        if (++$enumerated -gt $script:PrivateEnumerationMaximumEntries) {
            throw 'The private producer directory exceeds its bounded shape limit.'
        }
        $fullEntry = [System.IO.Path]::GetFullPath($entry)
        $name = [System.IO.Path]::GetFileName($fullEntry)
        if ($name -like 'omega-frontend-*.part*') {
            $attributes = [System.IO.File]::GetAttributes($fullEntry)
            if (($attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) {
                throw 'The private directory contains a reparse-point producer fragment.'
            }
        }
        if ($name -like 'omega-frontend-*.part*' -and -not $allowed.Contains($fullEntry)) {
            throw 'The private directory contains an unexpected producer fragment.'
        }
        if ($name -like '.omega-frontend-datapath-*' -or $name -like '*.owner.lock') {
            throw 'The private directory contains a stale owned datapath artifact.'
        }
    }
    if ($null -ne $PrivateIdentity) { $PrivateIdentity.Verify() }
}

function New-AllowlistedAmbientEnvironment {
    param([string[]]$Names)

    $environment = New-Object 'System.Collections.Generic.Dictionary[string,string]' ([System.StringComparer]::OrdinalIgnoreCase)
    foreach ($name in $Names) {
        $value = [System.Environment]::GetEnvironmentVariable($name, [System.EnvironmentVariableTarget]::Process)
        if (-not [string]::IsNullOrEmpty($value)) {
            $environment.Add($name, $value)
        }
    }
    return ,$environment
}

function New-MinimalValidatorEnvironment {
    return New-AllowlistedAmbientEnvironment -Names @('SystemRoot', 'WINDIR', 'TEMP', 'TMP', 'ComSpec')
}

function Get-CanonicalEnvironmentDigest {
    param($Environment)

    $keys = [string[]]@($Environment.Keys)
    [System.Array]::Sort($keys, [System.StringComparer]::OrdinalIgnoreCase)
    $utf8 = New-Object System.Text.UTF8Encoding($false, $true)
    $sha256 = [System.Security.Cryptography.SHA256]::Create()
    try {
        Update-Sha256 -Hash $sha256 -Bytes $utf8.GetBytes("OMEGA-PCSX2-ENVIRONMENT-V1`0")
        foreach ($key in $keys) {
            $canonicalKey = $key.ToUpperInvariant()
            $nameBytes = $utf8.GetBytes($canonicalKey)
            $valueBytes = $utf8.GetBytes([string]$Environment[$key])
            Update-Sha256 -Hash $sha256 -Bytes (Get-U32LittleEndian ([UInt32]$nameBytes.Length))
            Update-Sha256 -Hash $sha256 -Bytes $nameBytes
            Update-Sha256 -Hash $sha256 -Bytes (Get-U32LittleEndian ([UInt32]$valueBytes.Length))
            Update-Sha256 -Hash $sha256 -Bytes $valueBytes
        }
        $empty = New-Object byte[] 0
        [void]$sha256.TransformFinalBlock($empty, 0, 0)
        return ConvertTo-Hexadecimal ([byte[]]$sha256.Hash.Clone())
    }
    finally {
        $sha256.Dispose()
    }
}

function New-Pcsx2ChildEnvironment {
    param([hashtable]$PrivateValues, $RetainedAmbient)

    $environment = New-Object 'System.Collections.Generic.Dictionary[string,string]' ([System.StringComparer]::OrdinalIgnoreCase)
    $ambientAllowed = New-Object 'System.Collections.Generic.HashSet[string]' ([System.StringComparer]::OrdinalIgnoreCase)
    $privateAllowed = New-Object 'System.Collections.Generic.HashSet[string]' ([System.StringComparer]::OrdinalIgnoreCase)
    foreach ($name in $script:Pcsx2AmbientEnvironmentAllowlist) { [void]$ambientAllowed.Add($name) }
    foreach ($name in $script:Pcsx2PrivateEnvironmentAllowlist) { [void]$privateAllowed.Add($name) }
    foreach ($entry in $RetainedAmbient.GetEnumerator()) {
        $name = [string]$entry.Key
        if (-not $ambientAllowed.Contains($name)) {
            throw 'The retained PCSX2 environment contains a non-allowlisted ambient value.'
        }
        $environment.Add($name, [string]$entry.Value)
    }
    foreach ($entry in $PrivateValues.GetEnumerator()) {
        $name = [string]$entry.Key
        if (-not $privateAllowed.Contains($name)) {
            throw 'The private PCSX2 environment contains a non-allowlisted value.'
        }
        $environment.Add($name, [string]$entry.Value)
    }
    foreach ($name in $environment.Keys) {
        if (-not $ambientAllowed.Contains($name) -and -not $privateAllowed.Contains($name)) {
            throw 'The PCSX2 child environment escaped its closed allowlist.'
        }
    }
    return ,$environment
}

function Invoke-JobOwnedProcess {
    param(
        [string]$Executable,
        [string[]]$Arguments,
        [string]$WorkingDirectory,
        $Environment,
        [int]$TimeoutMilliseconds,
        [object[]]$Identities = @(),
        $InheritedFiles = @{}
    )

    foreach ($identity in $Identities) {
        $identity.Verify()
    }
    $owner = [OmegaFrontendTraceRunner.JobProcessLauncher]::Create()
    $exitCode = $null
    $childFailure = $null
    $ownershipProven = $false
    try {
        $owner.Start($Executable, $Arguments, $WorkingDirectory, $Environment, $InheritedFiles)
        $exitCode = $owner.WaitForExit($TimeoutMilliseconds)
    }
    catch {
        $childFailure = $_
    }
    finally {
        try {
            $owner.TerminateOwnership(30000)
            $ownershipProven = $true
        }
        finally {
            $owner.Dispose()
        }
    }
    if (-not $ownershipProven) {
        throw 'Bounded Job Object process-tree termination could not be proven.'
    }
    foreach ($identity in $Identities) {
        $identity.Verify()
    }
    return [pscustomobject]@{
        ExitCode = $exitCode
        Failure = $childFailure
    }
}

function Invoke-PrivatePartValidator {
    param(
        [string]$Python,
        [string]$Validator,
        $PartIdentity,
        [string]$RuntimeConfigDigest,
        [int]$Scenario,
        [int]$Trial,
        [int]$ExpectedInputFrame,
        [object[]]$Identities
    )

    foreach ($identity in $Identities) {
        $identity.Verify()
    }
    $arguments = [string[]]@(
        '-I',
        '-E',
        '-s',
        '-S',
        '-B',
        $Validator,
        '--part-inherited-handle',
        '--runtime-config-digest',
        $RuntimeConfigDigest,
        '--scenario',
        [string]$Scenario,
        '--trial',
        [string]$Trial,
        '--input-frame',
        [string]$ExpectedInputFrame
    )
    $result = Invoke-JobOwnedProcess `
        -Executable $Python `
        -Arguments $arguments `
        -WorkingDirectory ([System.IO.Path]::GetDirectoryName($Validator)) `
        -Environment (New-MinimalValidatorEnvironment) `
        -TimeoutMilliseconds 30000 `
        -Identities ([object[]]($Identities + @($PartIdentity))) `
        -InheritedFiles @{
            OMEGA_FRONTEND_INPUT_HANDLE_00 = $PartIdentity
        }
    if ($null -ne $result.Failure -or $result.ExitCode -ne 0) {
        throw 'A private trial fragment failed strict bounded validation.'
    }
}

function Invoke-PublicValidator {
    param(
        [string]$Python,
        [string]$BridgeValidator,
        [string]$PublicValidator,
        $ReportIdentity,
        [object[]]$Identities
    )

    foreach ($identity in $Identities) {
        $identity.Verify()
    }
    $arguments = [string[]]@(
        '-I', '-E', '-s', '-S', '-B', $BridgeValidator,
        '--validate-public-inherited-handle',
        '--public-validator', $PublicValidator
    )
    $result = Invoke-JobOwnedProcess `
        -Executable $Python `
        -Arguments $arguments `
        -WorkingDirectory ([System.IO.Path]::GetDirectoryName($BridgeValidator)) `
        -Environment (New-MinimalValidatorEnvironment) `
        -TimeoutMilliseconds 30000 `
        -Identities ([object[]]($Identities + @($ReportIdentity))) `
        -InheritedFiles @{
            OMEGA_FRONTEND_INPUT_HANDLE_00 = $ReportIdentity
        }
    if ($null -ne $result.Failure -or $result.ExitCode -ne 0) {
        throw 'The final public report failed the canonical public validator.'
    }
}

function Invoke-PrivateMatrixAssembly {
    param(
        [string]$Python,
        [string]$Validator,
        [object[]]$PartIdentities,
        $CandidateIdentity,
        [string]$RuntimeConfigDigest,
        [int]$ExpectedInputFrame,
        [object[]]$Identities
    )

    if ($PartIdentities.Length -ne 10 -or $null -eq $CandidateIdentity) {
        throw 'The canonical assembly candidate identity is unavailable.'
    }
    $CandidateIdentity.Verify()
    $argumentList = New-Object 'System.Collections.Generic.List[string]'
    foreach ($argument in @(
            '-I', '-E', '-s', '-S', '-B', $Validator, '--assemble-inherited-handle',
            '--runtime-config-digest', $RuntimeConfigDigest,
            '--input-frame', [string]$ExpectedInputFrame)) {
        $argumentList.Add([string]$argument)
    }
    $inheritedFiles = @{
        OMEGA_FRONTEND_ASSEMBLY_OUTPUT_HANDLE = $CandidateIdentity
    }
    for ($index = 0; $index -lt $PartIdentities.Length; $index++) {
        if ($null -eq $PartIdentities[$index]) {
            throw 'A retained private matrix input identity is missing.'
        }
        $inheritedFiles[('OMEGA_FRONTEND_INPUT_HANDLE_{0:D2}' -f $index)] = $PartIdentities[$index]
    }
    $result = Invoke-JobOwnedProcess `
        -Executable $Python `
        -Arguments ([string[]]$argumentList.ToArray()) `
        -WorkingDirectory ([System.IO.Path]::GetDirectoryName($Validator)) `
        -Environment (New-MinimalValidatorEnvironment) `
        -TimeoutMilliseconds 30000 `
        -Identities ([object[]]($Identities + $PartIdentities + @($CandidateIdentity))) `
        -InheritedFiles $inheritedFiles
    if ($null -ne $result.Failure -or $result.ExitCode -ne 0) {
        throw 'The strict private matrix assembler did not fill its retained candidate.'
    }
    $CandidateIdentity.SealInheritedWrite(4MB)
    $CandidateIdentity.Verify()
}

function Read-BoundedFileBytes {
    param([string]$Path, [int]$MaximumBytes, [string]$Label, $Identity = $null)

    if ($null -ne $Identity) {
        $Identity.Verify()
        return ,$Identity.ReadBoundedBytes($MaximumBytes)
    }
    $stream = [System.IO.File]::Open(
        $Path,
        [System.IO.FileMode]::Open,
        [System.IO.FileAccess]::Read,
        [System.IO.FileShare]::Read
    )
    try {
        if ($stream.Length -le 0 -or $stream.Length -gt $MaximumBytes) {
            throw "$Label is outside its byte bound."
        }
        $bytes = New-Object byte[] ([int]$stream.Length)
        $offset = 0
        while ($offset -lt $bytes.Length) {
            $read = $stream.Read($bytes, $offset, $bytes.Length - $offset)
            if ($read -le 0) {
                throw "$Label was truncated during its bounded read."
            }
            $offset += $read
        }
        if ($null -ne $Identity) { $Identity.Verify() }
        return ,$bytes
    }
    finally {
        $stream.Dispose()
    }
}

function Test-ExactByteEquality {
    param([byte[]]$Left, [byte[]]$Right)

    if ($Left.Length -ne $Right.Length) {
        return $false
    }
    [UInt32]$difference = 0
    for ($index = 0; $index -lt $Left.Length; $index++) {
        $difference = $difference -bor ([UInt32]$Left[$index] -bxor [UInt32]$Right[$index])
    }
    return $difference -eq 0
}

function Remove-ExactCandidate {
    param($Identity, $PrivateIdentity)

    $PrivateIdentity.Verify()
    $path = $Identity.Path
    $Identity.DeleteExact()
    $Identity.Dispose()
    if (Test-LexicalDirectoryEntryExists `
            -Path $path `
            -MaximumEntries $script:PrivateEnumerationMaximumEntries) {
        throw 'An exact canonical assembly candidate survived cleanup.'
    }
    $PrivateIdentity.Verify()
}

function Assert-RetainedPartsUnchanged {
    param([object[]]$PartIdentities, [string]$ExpectedNewPart, [string]$PrivateRoot, $PrivateIdentity)

    $PrivateIdentity.Verify()
    for ($ordinal = 0; $ordinal -lt 10; $ordinal++) {
        if ($null -ne $PartIdentities[$ordinal]) {
            $PartIdentities[$ordinal].Verify()
        }
    }
    for ($ordinal = 0; $ordinal -lt 10; $ordinal++) {
        $path = Get-ExpectedPartPath -PrivateRoot $PrivateRoot -Ordinal $ordinal
        if ((Test-Path -LiteralPath $path -PathType Leaf) -and
            $null -eq $PartIdentities[$ordinal] -and
            -not [System.StringComparer]::OrdinalIgnoreCase.Equals($path, $ExpectedNewPart)) {
            throw 'The child created a private fragment outside its exact matrix slot.'
        }
    }
    $PrivateIdentity.Verify()
}

function Remove-CompletedPrivateParts {
    param(
        [object[]]$PartIdentities,
        [string]$PrivateRoot,
        [string]$OutputPath,
        $PrivateIdentity,
        $OutputParentIdentity
    )

    $PrivateIdentity.Verify()
    Assert-NoPrivateTemporaries `
        -PrivateRoot $PrivateRoot `
        -OutputPath $OutputPath `
        -PrivateIdentity $PrivateIdentity `
        -OutputParentIdentity $OutputParentIdentity
    for ($ordinal = 0; $ordinal -lt 10; $ordinal++) {
        $part = Get-ExpectedPartPath -PrivateRoot $PrivateRoot -Ordinal $ordinal
        if ($null -eq $PartIdentities[$ordinal]) {
            throw 'A completed private fragment lacks an owned-launch file identity.'
        }
        $PartIdentities[$ordinal].DeleteExact()
        $PartIdentities[$ordinal].Dispose()
        $PartIdentities[$ordinal] = $null
    }
    Assert-NoPrivateTemporaries `
        -PrivateRoot $PrivateRoot `
        -OutputPath $OutputPath `
        -PrivateIdentity $PrivateIdentity `
        -OutputParentIdentity $OutputParentIdentity
    for ($ordinal = 0; $ordinal -lt 10; $ordinal++) {
        if (Test-Path -LiteralPath (Get-ExpectedPartPath -PrivateRoot $PrivateRoot -Ordinal $ordinal)) {
            throw 'A private trial fragment survived exact post-validation cleanup.'
        }
    }
    $PrivateIdentity.Verify()
}

$Pcsx2Executable = Resolve-ExistingFilePath -Path $Pcsx2Executable -Label 'The PCSX2 executable'
$RuntimeDirectory = Resolve-ExistingDirectoryPath -Path $RuntimeDirectory -Label 'The private runtime directory'
$PythonRuntimeDirectory = Resolve-ExistingDirectoryPath `
    -Path $PythonRuntimeDirectory `
    -Label 'The self-contained Python runtime directory'
$ConfigTemplateDirectory = Resolve-ExistingDirectoryPath -Path $ConfigTemplateDirectory -Label 'The immutable config-template directory'
$DiscImage = Resolve-ExistingFilePath -Path $DiscImage -Label 'The owned disc image'
$Savestate = Resolve-ExistingFilePath -Path $Savestate -Label 'The savestate'
$Output = Resolve-NewFilePath -Path $Output -Label 'The final output'
$PrivateDirectory = Resolve-ExistingDirectoryPath -Path $PrivateDirectory -Label 'The private trial directory'
$outputParent = [System.IO.Path]::GetDirectoryName($Output)

$PublicValidator = Resolve-ExistingFilePath -Path $PublicValidator -Label 'The public front-end validator'
$privatePartValidator = Resolve-ExistingFilePath `
    -Path (Join-Path -Path $PSScriptRoot -ChildPath 'validate_omega_frontend_private_part.py') `
    -Label 'The private part validator'
$jobHelperSource = Resolve-ExistingFilePath `
    -Path (Join-Path -Path $PSScriptRoot -ChildPath 'OmegaFrontendJob.cs') `
    -Label 'The Job Object process helper source'
$pythonExecutable = Resolve-ExistingFilePath `
    -Path (Join-Path -Path $PythonRuntimeDirectory -ChildPath 'python.exe') `
    -Label 'The self-contained Python interpreter'

Assert-NoReparsePointComponents -Path $Pcsx2Executable -Label 'The PCSX2 executable'
Assert-NoReparsePointComponents -Path $RuntimeDirectory -Label 'The private runtime directory'
Assert-NoReparsePointComponents -Path $PythonRuntimeDirectory -Label 'The self-contained Python runtime directory'
Assert-NoReparsePointComponents -Path $ConfigTemplateDirectory -Label 'The immutable config-template directory'
Assert-NoReparsePointComponents -Path $DiscImage -Label 'The owned disc image'
Assert-NoReparsePointComponents -Path $Savestate -Label 'The savestate'
Assert-NoReparsePointComponents -Path $PrivateDirectory -Label 'The private trial directory'
Assert-NoReparsePointComponents -Path $outputParent -Label 'The final output parent'
Assert-NoReparsePointComponents -Path $PublicValidator -Label 'The public front-end validator'
Assert-NoReparsePointComponents -Path $privatePartValidator -Label 'The private part validator'
Assert-NoReparsePointComponents -Path $jobHelperSource -Label 'The Job Object process helper source'
Assert-NoReparsePointComponents -Path $pythonExecutable -Label 'The self-contained Python interpreter'

Assert-OutsideGitWorktree -Path $RuntimeDirectory -Label 'The private runtime directory' -Directory
Assert-OutsideGitWorktree -Path $PythonRuntimeDirectory -Label 'The self-contained Python runtime directory' -Directory
Assert-OutsideGitWorktree -Path $ConfigTemplateDirectory -Label 'The immutable config-template directory' -Directory
Assert-OutsideGitWorktree -Path $DiscImage -Label 'The owned disc image'
Assert-OutsideGitWorktree -Path $Savestate -Label 'The savestate'
Assert-OutsideGitWorktree -Path $Output -Label 'The final output'
Assert-OutsideGitWorktree -Path $PrivateDirectory -Label 'The private trial directory' -Directory

if (-not (Test-PathWithinDirectory -Path $Pcsx2Executable -Directory $RuntimeDirectory)) {
    throw 'The PCSX2 executable must be contained by the pinned private runtime directory.'
}
if (-not (Test-PathWithinDirectory -Path $pythonExecutable -Directory $PythonRuntimeDirectory)) {
    throw 'The Python executable must be contained by the pinned self-contained runtime directory.'
}
Assert-DirectoriesDisjoint -Left $RuntimeDirectory -Right $PythonRuntimeDirectory `
    -Label 'The PCSX2 and Python runtime bundles'
Assert-DirectoriesDisjoint -Left $RuntimeDirectory -Right $ConfigTemplateDirectory `
    -Label 'The runtime bundle and config template'
Assert-DirectoriesDisjoint -Left $RuntimeDirectory -Right $PrivateDirectory `
    -Label 'The runtime bundle and private trial directory'
Assert-DirectoriesDisjoint -Left $ConfigTemplateDirectory -Right $PrivateDirectory `
    -Label 'The config template and private trial directory'
Assert-DirectoriesDisjoint -Left $PythonRuntimeDirectory -Right $ConfigTemplateDirectory `
    -Label 'The Python runtime and config template'
Assert-DirectoriesDisjoint -Left $PythonRuntimeDirectory -Right $PrivateDirectory `
    -Label 'The Python runtime and private trial directory'
if ((Test-PathWithinDirectory -Path $Output -Directory $RuntimeDirectory) -or
    (Test-PathWithinDirectory -Path $Output -Directory $ConfigTemplateDirectory) -or
    (Test-PathWithinDirectory -Path $Output -Directory $PythonRuntimeDirectory)) {
    throw 'The final output must not mutate a pinned runtime bundle or config template.'
}
for ($ordinal = 0; $ordinal -lt 10; $ordinal++) {
    $part = Get-ExpectedPartPath -PrivateRoot $PrivateDirectory -Ordinal $ordinal
    if ([System.StringComparer]::OrdinalIgnoreCase.Equals($Output, $part) -or
        [System.StringComparer]::OrdinalIgnoreCase.Equals($Output, "$part.tmp")) {
        throw 'The final output must not alias a private trial part or temporary sibling.'
    }
}

if ($ExpectedDiscCrc -notmatch '^[0-9A-Fa-f]{8}$' -or $ExpectedDiscCrc -eq '00000000') {
    throw 'ExpectedDiscCrc must contain exactly eight hexadecimal digits and must not be zero.'
}
if ($InputFrame -ge $FrameCount) {
    throw 'FrameCount must exceed InputFrame.'
}
if (($InputFrame + $QuietFrames) -gt $FrameCount) {
    throw 'QuietFrames must fit after InputFrame.'
}

$jobHelperBootstrapStream = [System.IO.File]::Open(
    $jobHelperSource,
    [System.IO.FileMode]::Open,
    [System.IO.FileAccess]::Read,
    [System.IO.FileShare]::Read
)
$jobHelperBootstrapBytes = $null
try {
    if ($jobHelperBootstrapStream.Length -le 0 -or $jobHelperBootstrapStream.Length -gt 2MB) {
        throw 'The Job Object helper source exceeded its bootstrap byte bound.'
    }
    $jobHelperBootstrapBytes = New-Object byte[] ([int]$jobHelperBootstrapStream.Length)
    $bootstrapOffset = 0
    while ($bootstrapOffset -lt $jobHelperBootstrapBytes.Length) {
        $read = $jobHelperBootstrapStream.Read(
            $jobHelperBootstrapBytes,
            $bootstrapOffset,
            $jobHelperBootstrapBytes.Length - $bootstrapOffset
        )
        if ($read -le 0) { throw 'The Job Object helper source was truncated during bootstrap.' }
        $bootstrapOffset += $read
    }
    $jobHelperTypeDefinition = (New-Object System.Text.UTF8Encoding($false, $true)).GetString(
        $jobHelperBootstrapBytes
    )
    Add-Type -TypeDefinition $jobHelperTypeDefinition
    $jobHelperTypeDefinition = $null
}
finally {
    if ($null -ne $jobHelperBootstrapBytes) {
        [System.Array]::Clear($jobHelperBootstrapBytes, 0, $jobHelperBootstrapBytes.Length)
        $jobHelperBootstrapBytes = $null
    }
}

$privateLockPath = Join-Path -Path $PrivateDirectory -ChildPath '.omega-frontend-trace.lock'
$outputLockPath = "$Output.omega-frontend-trace.lock"
$lockPaths = @($privateLockPath, $outputLockPath)
$privateLockLeaf = [System.IO.Path]::GetFileName($privateLockPath)
$outputLeaf = [System.IO.Path]::GetFileName($Output)
$outputLockLeaf = [System.IO.Path]::GetFileName($outputLockPath)
$locks = $null
$runtimeIdentity = $null
$pythonRuntimeIdentity = $null
$configIdentity = $null
$privateIdentity = $null
$outputParentIdentity = $null
$directoryIdentities = @()
$captureIdentities = @()
$runtimeManifest = $null
$pythonRuntimeManifest = $null
$configManifest = $null
$discImageIdentity = $null
$savestateIdentity = $null
$publicValidatorIdentity = $null
$privateValidatorIdentity = $null
$pythonIdentity = $null
$jobHelperIdentity = $null
$partIdentities = New-Object object[] 10
$attemptedOrdinals = New-Object 'System.Collections.Generic.HashSet[int]'
$launchedOrdinals = New-Object 'System.Collections.Generic.HashSet[int]'
$privateEnvironmentBase = $null
$pcsx2AmbientEnvironment = $null
$candidateA = $null
$candidateB = $null
$candidateAIdentity = $null
$candidateBIdentity = $null
$candidateABytes = $null
$candidateBBytes = $null
$postCandidateABytes = $null
$postCandidateBBytes = $null
$publicBytes = $null
$activeOwnedDatapath = $null
$emergencyOwnedDatapaths = New-Object 'System.Collections.Generic.List[object]'
$publicationSucceeded = $false

try {
    # The bootstrap stream denies mutation while Add-Type consumes the captured
    # bytes. Make strict self-identity/link validation the helper's first call;
    # no filesystem mutation or child creation precedes this bootstrap barrier.
    $jobHelperIdentity = [OmegaFrontendTraceRunner.JobProcessLauncher]::OpenFileIdentity(
        $jobHelperSource,
        [OmegaFrontendTraceRunner.FileLinkPolicy]::RequireSingleLink
    )
    $jobHelperBootstrapStream.Dispose()
    $jobHelperBootstrapStream = $null
    [OmegaFrontendTraceRunner.JobProcessLauncher]::SelfTest()

    $runtimeIdentity = [OmegaFrontendTraceRunner.JobProcessLauncher]::OpenDirectoryIdentity($RuntimeDirectory)
    $pythonRuntimeIdentity = [OmegaFrontendTraceRunner.JobProcessLauncher]::OpenDirectoryIdentity($PythonRuntimeDirectory)
    $configIdentity = [OmegaFrontendTraceRunner.JobProcessLauncher]::OpenDirectoryIdentity($ConfigTemplateDirectory)
    $privateIdentity = [OmegaFrontendTraceRunner.JobProcessLauncher]::OpenDirectoryIdentity($PrivateDirectory)
    $outputParentIdentity = [OmegaFrontendTraceRunner.JobProcessLauncher]::OpenDirectoryIdentity($outputParent)
    $directoryIdentities = [object[]]@(
        $runtimeIdentity,
        $pythonRuntimeIdentity,
        $configIdentity,
        $privateIdentity,
        $outputParentIdentity
    )
    foreach ($identity in $directoryIdentities) {
        $identity.RequireOutsideGit()
    }
    foreach ($identity in $directoryIdentities) {
        $identity.Verify()
    }
    $locks = Enter-ExclusiveLocks `
        -PrivateIdentity $privateIdentity `
        -PrivateLeaf $privateLockLeaf `
        -OutputParentIdentity $outputParentIdentity `
        -OutputLeaf $outputLockLeaf
    [OmegaFrontendTraceRunner.JobProcessLauncher]::CleanupPublishTemporaries(
        $outputParentIdentity,
        $outputLeaf
    )

    $runtimeManifest = Get-BoundedDirectoryManifest `
        -Root $RuntimeDirectory `
        -Label 'The private runtime bundle' `
        -Identity $runtimeIdentity
    $configManifest = Get-BoundedDirectoryManifest `
        -Root $ConfigTemplateDirectory `
        -Label 'The immutable config template' `
        -Identity $configIdentity
    $pythonRuntimeManifest = Get-BoundedDirectoryManifest `
        -Root $PythonRuntimeDirectory `
        -Label 'The self-contained Python runtime' `
        -Identity $pythonRuntimeIdentity
    Assert-SelfContainedPythonRuntimeManifest `
        -Manifest $pythonRuntimeManifest `
        -Root $PythonRuntimeDirectory
    $runtimeConfigDigest = Get-RuntimeConfigDigest `
        -RuntimeManifest $runtimeManifest `
        -ConfigManifest $configManifest `
        -PythonRuntimeManifest $pythonRuntimeManifest
    $producerEntries = [object[]]@($runtimeManifest.Entries | Where-Object {
        $_.Kind -eq 'F' -and [System.StringComparer]::OrdinalIgnoreCase.Equals($_.FullPath, $Pcsx2Executable)
    })
    if ($producerEntries.Length -ne 1) {
        throw 'The exact PCSX2 executable is not a retained runtime-manifest file.'
    }
    $pcsx2ExecutableIdentity = $producerEntries[0].Identity
    $pythonEntries = [object[]]@($pythonRuntimeManifest.Entries | Where-Object {
        $_.Kind -eq 'F' -and [System.StringComparer]::OrdinalIgnoreCase.Equals($_.FullPath, $pythonExecutable)
    })
    if ($pythonEntries.Length -ne 1) {
        throw 'The exact Python executable is not a retained Python-runtime manifest file.'
    }
    $pythonIdentity = $pythonEntries[0].Identity
    $discImageIdentity = [OmegaFrontendTraceRunner.JobProcessLauncher]::OpenFileIdentity(
        $DiscImage,
        [OmegaFrontendTraceRunner.FileLinkPolicy]::RequireSingleLink
    )
    $discImageIdentity.RequireOutsideGit()
    $savestateIdentity = [OmegaFrontendTraceRunner.JobProcessLauncher]::OpenFileIdentity(
        $Savestate,
        [OmegaFrontendTraceRunner.FileLinkPolicy]::RequireSingleLink
    )
    $savestateIdentity.RequireOutsideGit()
    # Public/system tools still use an explicit link policy. This producer elects
    # the stricter policy for every executable and validator, not only proprietary inputs.
    $publicValidatorIdentity = [OmegaFrontendTraceRunner.JobProcessLauncher]::OpenFileIdentity(
        $PublicValidator,
        [OmegaFrontendTraceRunner.FileLinkPolicy]::RequireSingleLink
    )
    $privateValidatorIdentity = [OmegaFrontendTraceRunner.JobProcessLauncher]::OpenFileIdentity(
        $privatePartValidator,
        [OmegaFrontendTraceRunner.FileLinkPolicy]::RequireSingleLink
    )
    $captureIdentities = [object[]]($directoryIdentities + @(
        $pcsx2ExecutableIdentity,
        $discImageIdentity,
        $savestateIdentity,
        $publicValidatorIdentity,
        $privateValidatorIdentity,
        $pythonIdentity,
        $jobHelperIdentity
    ))
    $producerIdentifier = $pcsx2ExecutableIdentity.GetSha256()
    $discImageIdentifier = $discImageIdentity.GetSha256()
    $savestateIdentifier = $savestateIdentity.GetSha256()
    $publicValidatorIdentifier = $publicValidatorIdentity.GetSha256()
    $privateValidatorIdentifier = $privateValidatorIdentity.GetSha256()
    $pythonIdentifier = $pythonIdentity.GetSha256()
    $jobHelperIdentifier = $jobHelperIdentity.GetSha256()
    $baseline = [pscustomobject]@{
        RuntimeDirectory = $RuntimeDirectory
        PythonRuntimeDirectory = $PythonRuntimeDirectory
        ConfigTemplateDirectory = $ConfigTemplateDirectory
        Pcsx2Executable = $Pcsx2Executable
        DiscImage = $DiscImage
        Savestate = $Savestate
        RuntimeManifest = $runtimeManifest
        PythonRuntimeManifest = $pythonRuntimeManifest
        ConfigManifest = $configManifest
        RuntimeIdentity = $runtimeIdentity
        PythonRuntimeIdentity = $pythonRuntimeIdentity
        ConfigIdentity = $configIdentity
        DirectoryIdentities = $directoryIdentities
        FixedFileIdentities = [object[]]@(
            $pcsx2ExecutableIdentity,
            $discImageIdentity,
            $savestateIdentity,
            $publicValidatorIdentity,
            $privateValidatorIdentity,
            $pythonIdentity,
            $jobHelperIdentity
        )
        Pcsx2ExecutableIdentity = $pcsx2ExecutableIdentity
        DiscImageIdentity = $discImageIdentity
        SavestateIdentity = $savestateIdentity
        PublicValidatorIdentity = $publicValidatorIdentity
        PrivateValidatorIdentity = $privateValidatorIdentity
        PythonIdentity = $pythonIdentity
        JobHelperIdentity = $jobHelperIdentity
        RuntimeConfigDigest = $runtimeConfigDigest
        ProducerIdentifier = $producerIdentifier
        DiscImageIdentifier = $discImageIdentifier
        SavestateIdentifier = $savestateIdentifier
        PublicValidator = $PublicValidator
        PrivateValidator = $privatePartValidator
        PythonExecutable = $pythonExecutable
        JobHelperSource = $jobHelperSource
        PublicValidatorIdentifier = $publicValidatorIdentifier
        PrivateValidatorIdentifier = $privateValidatorIdentifier
        PythonIdentifier = $pythonIdentifier
        JobHelperIdentifier = $jobHelperIdentifier
    }

    if (Test-LexicalDirectoryEntryExists -Path $Output) {
        throw 'The final output path was not empty when exclusive ownership began.'
    }
    Assert-NoPrivateTemporaries `
        -PrivateRoot $PrivateDirectory `
        -OutputPath $Output `
        -PrivateIdentity $privateIdentity `
        -OutputParentIdentity $outputParentIdentity
    Assert-PrivateDirectoryShape `
        -PrivateRoot $PrivateDirectory `
        -LockPaths $lockPaths `
        -PrivateIdentity $privateIdentity
    for ($ordinal = 0; $ordinal -lt 10; $ordinal++) {
        $existingPart = Get-ExpectedPartPath -PrivateRoot $PrivateDirectory -Ordinal $ordinal
        if (Test-LexicalDirectoryEntryExists `
                -Path $existingPart `
                -MaximumEntries $script:PrivateEnumerationMaximumEntries) {
            throw 'Pre-existing private fragments are rejected; every matrix slot must come from this run''s owned launch.'
        }
    }

    $privateEnvironmentBase = @{
        OMEGA_FRONTEND_TRACE = '1'
        OMEGA_FRONTEND_EXPECTED_DISC_CRC = $ExpectedDiscCrc
        OMEGA_FRONTEND_PRODUCER_ID = $producerIdentifier
        OMEGA_FRONTEND_RUNTIME_CONFIG_DIGEST = $runtimeConfigDigest
        OMEGA_FRONTEND_DISC_IMAGE_ID = $discImageIdentifier
        OMEGA_FRONTEND_SAVESTATE_ID = $savestateIdentifier
        OMEGA_FRONTEND_INPUT_FRAME = [string]$InputFrame
        OMEGA_FRONTEND_FRAME_COUNT = [string]$FrameCount
        OMEGA_FRONTEND_QUIET_FRAMES = [string]$QuietFrames
        OMEGA_FRONTEND_ACTION_BINDINGS = $ActionBindings
        OMEGA_FRONTEND_SITES = $Sites
    }
    $pcsx2AmbientEnvironment = New-AllowlistedAmbientEnvironment `
        -Names $script:Pcsx2AmbientEnvironmentAllowlist
    $environmentDigestInput = New-Pcsx2ChildEnvironment `
        -PrivateValues $privateEnvironmentBase `
        -RetainedAmbient $pcsx2AmbientEnvironment
    try {
        $privateEnvironmentBase.OMEGA_FRONTEND_ENVIRONMENT_DIGEST =
            Get-CanonicalEnvironmentDigest -Environment $environmentDigestInput
    }
    finally {
        $environmentDigestInput.Clear()
    }

    for ($scenarioIndex = 0; $scenarioIndex -lt $script:Scenarios.Count; $scenarioIndex++) {
        for ($trial = 0; $trial -lt 2; $trial++) {
            if (Test-LexicalDirectoryEntryExists -Path $Output) {
                throw 'An untrusted final output appeared before canonical publication.'
            }

            $ordinal = ($scenarioIndex * 2) + $trial
            $partPath = Get-ExpectedPartPath -PrivateRoot $PrivateDirectory -Ordinal $ordinal
            Assert-NoPrivateTemporaries `
                -PrivateRoot $PrivateDirectory `
                -OutputPath $Output `
                -PrivateIdentity $privateIdentity `
                -OutputParentIdentity $outputParentIdentity
            if (Test-LexicalDirectoryEntryExists `
                    -Path $partPath `
                    -MaximumEntries $script:PrivateEnumerationMaximumEntries) {
                throw 'A private trial slot appeared without this run''s owned launch.'
            }

            Assert-CaptureIdentitiesUnchanged -Baseline $baseline
            Assert-RetainedPartsUnchanged `
                -PartIdentities $partIdentities `
                -ExpectedNewPart $partPath `
                -PrivateRoot $PrivateDirectory `
                -PrivateIdentity $privateIdentity
            $privateValues = @{}
            foreach ($entry in $privateEnvironmentBase.GetEnumerator()) {
                $privateValues[$entry.Key] = $entry.Value
            }
            $privateValues.OMEGA_FRONTEND_SCENARIO = $script:Scenarios[$scenarioIndex]
            $privateValues.OMEGA_FRONTEND_TRIAL = [string]$trial
            $childEnvironment = New-Pcsx2ChildEnvironment `
                -PrivateValues $privateValues `
                -RetainedAmbient $pcsx2AmbientEnvironment

            $ownedDatapath = $null
            $childResult = $null
            try {
                $ownedDatapath = New-OwnedTrialDatapath `
                    -PrivateRoot $PrivateDirectory `
                    -Ordinal $ordinal `
                    -TemplateManifest $configManifest `
                    -PrivateIdentity $privateIdentity `
                    -TemplateIdentity $configIdentity `
                    -EmergencyOwners $emergencyOwnedDatapaths
                $activeOwnedDatapath = $ownedDatapath
                $arguments = [string[]]@(
                    '-batch',
                    '-nogui',
                    '-datapath',
                    $ownedDatapath.Path,
                    '-statefile',
                    $Savestate,
                    '--',
                    $DiscImage
                )
                $trialIdentities = [object[]]($captureIdentities + @(
                    $ownedDatapath.Identity
                ) + $ownedDatapath.DirectoryIdentities + $ownedDatapath.FileIdentities)
                $partIdentities[$ordinal] = $privateIdentity.CreateOwnedFileExclusive(
                    [System.IO.Path]::GetFileName($partPath)
                )
                $trialIdentities = [object[]]($trialIdentities + @($partIdentities[$ordinal]))
                if (-not $attemptedOrdinals.Add($ordinal)) {
                    throw 'A matrix ordinal received more than one process-start attempt.'
                }
                $childResult = Invoke-JobOwnedProcess `
                    -Executable $Pcsx2Executable `
                    -Arguments $arguments `
                    -WorkingDirectory $RuntimeDirectory `
                    -Environment $childEnvironment `
                    -TimeoutMilliseconds ($ChildTimeoutSeconds * 1000) `
                    -Identities $trialIdentities `
                    -InheritedFiles @{
                        OMEGA_FRONTEND_TRACE_OUTPUT_HANDLE = $partIdentities[$ordinal]
                    }
            }
            finally {
                $childEnvironment.Clear()
                $privateValues.Clear()
            }

            $partOpenFailure = $null
            if ($null -ne $childResult -and $null -eq $childResult.Failure -and $childResult.ExitCode -eq 0) {
                try {
                    $partIdentities[$ordinal].SealInheritedWrite(4MB)
                    if (-not $launchedOrdinals.Add($ordinal)) {
                        throw 'A matrix ordinal received more than one owned launch.'
                    }
                }
                catch {
                    $partOpenFailure = $_
                }
            }

            $postIdentityFailure = $null
            try {
                Assert-CaptureIdentitiesUnchanged -Baseline $baseline
            }
            catch {
                $postIdentityFailure = $_
            }
            $datapathCleanupFailure = $null
            if ($null -ne $ownedDatapath) {
                try {
                    Remove-OwnedTrialDatapath `
                        -OwnedDatapath $ownedDatapath `
                        -PrivateRoot $PrivateDirectory `
                        -PrivateIdentity $privateIdentity
                    $activeOwnedDatapath = $null
                }
                catch {
                    $datapathCleanupFailure = $_
                }
            }
            if ($null -ne $postIdentityFailure) {
                throw 'A fixed capture identity changed after the bounded child ended.'
            }
            if ($null -ne $datapathCleanupFailure) {
                throw 'The exact runner-owned datapath could not be removed after bounded process-tree termination.'
            }
            if ($null -eq $childResult -or $null -ne $childResult.Failure) {
                throw 'The job-owned PCSX2 process did not complete its bounded private trial.'
            }
            if ($childResult.ExitCode -ne 0) {
                throw 'The job-owned PCSX2 process returned a nonzero exit code.'
            }
            if ($null -ne $partOpenFailure) {
                throw 'The owned PCSX2 launch did not fill and seal its retained private fragment.'
            }
            Assert-NoPrivateTemporaries `
                -PrivateRoot $PrivateDirectory `
                -OutputPath $Output `
                -PrivateIdentity $privateIdentity `
                -OutputParentIdentity $outputParentIdentity
            Assert-PrivateDirectoryShape `
                -PrivateRoot $PrivateDirectory `
                -LockPaths $lockPaths `
                -PrivateIdentity $privateIdentity
            Assert-RetainedPartsUnchanged `
                -PartIdentities $partIdentities `
                -ExpectedNewPart $partPath `
                -PrivateRoot $PrivateDirectory `
                -PrivateIdentity $privateIdentity

            Invoke-PrivatePartValidator `
                -Python $pythonExecutable `
                -Validator $privatePartValidator `
                -PartIdentity $partIdentities[$ordinal] `
                -RuntimeConfigDigest $runtimeConfigDigest `
                -Scenario $scenarioIndex `
                -Trial $trial `
                -ExpectedInputFrame $InputFrame `
                -Identities $captureIdentities
        }
    }

    if (Test-LexicalDirectoryEntryExists -Path $Output) {
        throw 'An untrusted final output appeared before canonical publication.'
    }
    if ($launchedOrdinals.Count -ne 10) {
        throw 'The matrix did not execute exactly ten owned PCSX2 launches.'
    }
    for ($ordinal = 0; $ordinal -lt 10; $ordinal++) {
        if ($null -eq $partIdentities[$ordinal]) {
            throw 'The bounded matrix lacks a retained owned-launch fragment identity.'
        }
        Invoke-PrivatePartValidator `
            -Python $pythonExecutable `
            -Validator $privatePartValidator `
            -PartIdentity $partIdentities[$ordinal] `
            -RuntimeConfigDigest $runtimeConfigDigest `
            -Scenario ([Math]::Floor($ordinal / 2)) `
            -Trial ($ordinal % 2) `
            -ExpectedInputFrame $InputFrame `
            -Identities $captureIdentities
    }

    Assert-RetainedPartsUnchanged `
        -PartIdentities $partIdentities `
        -ExpectedNewPart '' `
        -PrivateRoot $PrivateDirectory `
        -PrivateIdentity $privateIdentity
    $candidateA = Join-Path -Path $PrivateDirectory -ChildPath (
        '.omega-frontend-public-a-{0}.candidate' -f ([Guid]::NewGuid().ToString('N'))
    )
    $candidateB = Join-Path -Path $PrivateDirectory -ChildPath (
        '.omega-frontend-public-b-{0}.candidate' -f ([Guid]::NewGuid().ToString('N'))
    )
    $candidateAIdentity = $privateIdentity.CreateOwnedFileExclusive(
        [System.IO.Path]::GetFileName($candidateA)
    )
    Invoke-PrivateMatrixAssembly `
        -Python $pythonExecutable `
        -Validator $privatePartValidator `
        -PartIdentities ([object[]]$partIdentities) `
        -CandidateIdentity $candidateAIdentity `
        -RuntimeConfigDigest $runtimeConfigDigest `
        -ExpectedInputFrame $InputFrame `
        -Identities $captureIdentities
    $candidateBIdentity = $privateIdentity.CreateOwnedFileExclusive(
        [System.IO.Path]::GetFileName($candidateB)
    )
    Invoke-PrivateMatrixAssembly `
        -Python $pythonExecutable `
        -Validator $privatePartValidator `
        -PartIdentities ([object[]]$partIdentities) `
        -CandidateIdentity $candidateBIdentity `
        -RuntimeConfigDigest $runtimeConfigDigest `
        -ExpectedInputFrame $InputFrame `
        -Identities ([object[]]($captureIdentities + @($candidateAIdentity)))
    $candidateABytes = Read-BoundedFileBytes `
        -Path $candidateA -MaximumBytes 4MB -Label 'The first canonical candidate' -Identity $candidateAIdentity
    $candidateBBytes = Read-BoundedFileBytes `
        -Path $candidateB -MaximumBytes 4MB -Label 'The second canonical candidate' -Identity $candidateBIdentity
    if (-not (Test-ExactByteEquality -Left $candidateABytes -Right $candidateBBytes)) {
        throw 'Two isolated canonical reconstructions did not produce identical bytes.'
    }
    Invoke-PublicValidator `
        -Python $pythonExecutable `
        -BridgeValidator $privatePartValidator `
        -PublicValidator $PublicValidator `
        -ReportIdentity $candidateAIdentity `
        -Identities ([object[]]($captureIdentities + $partIdentities + @($candidateBIdentity)))

    $postCandidateABytes = Read-BoundedFileBytes `
        -Path $candidateA -MaximumBytes 4MB -Label 'The validated canonical candidate' -Identity $candidateAIdentity
    $postCandidateBBytes = Read-BoundedFileBytes `
        -Path $candidateB -MaximumBytes 4MB -Label 'The comparison canonical candidate' -Identity $candidateBIdentity
    if (-not (Test-ExactByteEquality -Left $candidateABytes -Right $postCandidateABytes) -or
        -not (Test-ExactByteEquality -Left $candidateABytes -Right $postCandidateBBytes)) {
        throw 'A canonical candidate changed during isolated public validation.'
    }
    Assert-RetainedPartsUnchanged `
        -PartIdentities $partIdentities `
        -ExpectedNewPart '' `
        -PrivateRoot $PrivateDirectory `
        -PrivateIdentity $privateIdentity
    $publicBytes = [byte[]]$candidateABytes.Clone()

    Remove-ExactCandidate -Identity $candidateAIdentity -PrivateIdentity $privateIdentity
    $candidateAIdentity = $null
    $candidateA = $null
    Remove-ExactCandidate -Identity $candidateBIdentity -PrivateIdentity $privateIdentity
    $candidateBIdentity = $null
    $candidateB = $null
    Remove-CompletedPrivateParts `
        -PartIdentities $partIdentities `
        -PrivateRoot $PrivateDirectory `
        -OutputPath $Output `
        -PrivateIdentity $privateIdentity `
        -OutputParentIdentity $outputParentIdentity
    Assert-PrivateDirectoryShape `
        -PrivateRoot $PrivateDirectory `
        -LockPaths $lockPaths `
        -PrivateIdentity $privateIdentity
    if (Test-LexicalDirectoryEntryExists -Path $Output) {
        throw 'An untrusted final output appeared before exclusive publication.'
    }
    Assert-CaptureIdentitiesUnchanged -Baseline $baseline
    foreach ($identity in $captureIdentities) {
        $identity.Verify()
    }
    if ($null -ne $activeOwnedDatapath -or $emergencyOwnedDatapaths.Count -ne 0 -or
        $null -ne $candidateAIdentity -or $null -ne $candidateBIdentity) {
        throw 'Runner-owned private artifacts still have live cleanup authority before publication.'
    }
    foreach ($partIdentity in $partIdentities) {
        if ($null -ne $partIdentity) {
            throw 'A private fragment identity survived the pre-publication cleanup barrier.'
        }
    }
    [OmegaFrontendTraceRunner.JobProcessLauncher]::CleanupPublishTemporaries(
        $outputParentIdentity,
        $outputLeaf
    )
    Assert-NoPrivateTemporaries `
        -PrivateRoot $PrivateDirectory `
        -OutputPath $Output `
        -PrivateIdentity $privateIdentity `
        -OutputParentIdentity $outputParentIdentity
    Assert-PrivateDirectoryShape `
        -PrivateRoot $PrivateDirectory `
        -LockPaths $lockPaths `
        -PrivateIdentity $privateIdentity
    if (Test-LexicalDirectoryEntryExists -Path $Output) {
        throw 'The final output appeared during the pre-publication cleanup barrier.'
    }

    # This is deliberately the final fallible operation. It never replaces an
    # existing destination; every scan, validation, and private cleanup has
    # completed, so only nonthrowing handle disposal follows success.
    [OmegaFrontendTraceRunner.JobProcessLauncher]::PublishExclusive(
        $outputParentIdentity,
        $outputLeaf,
        $publicBytes,
        [ref]$publicationSucceeded
    )
}
finally {
    if ($publicationSucceeded) {
        # Publication is irreversible by contract. This branch only wipes
        # in-memory buffers and releases handles; every exception is suppressed.
        foreach ($bytes in @(
                $candidateABytes,
                $candidateBBytes,
                $postCandidateABytes,
                $postCandidateBBytes,
                $publicBytes)) {
            try {
                if ($null -ne $bytes) { [System.Array]::Clear($bytes, 0, $bytes.Length) }
            }
            catch {}
        }
        try { if ($null -ne $privateEnvironmentBase) { $privateEnvironmentBase.Clear() } } catch {}
        try { if ($null -ne $pcsx2AmbientEnvironment) { $pcsx2AmbientEnvironment.Clear() } } catch {}
        foreach ($identity in @(
                $jobHelperIdentity,
                $pythonIdentity,
                $privateValidatorIdentity,
                $publicValidatorIdentity,
                $savestateIdentity,
                $discImageIdentity)) {
            try { if ($null -ne $identity) { $identity.Dispose() } } catch {}
        }
        try { Close-ManifestIdentities -Manifest $configManifest } catch {}
        try { Close-ManifestIdentities -Manifest $runtimeManifest } catch {}
        try { Close-ManifestIdentities -Manifest $pythonRuntimeManifest } catch {}
        if ($null -ne $locks) {
            for ($index = $locks.Length - 1; $index -ge 0; $index--) {
                try { $locks[$index].Dispose() } catch {}
            }
        }
        for ($index = $directoryIdentities.Length - 1; $index -ge 0; $index--) {
            try { $directoryIdentities[$index].Dispose() } catch {}
        }
        try { if ($null -ne $jobHelperBootstrapStream) { $jobHelperBootstrapStream.Dispose() } } catch {}
    }
    else {
    $cleanupErrors = New-Object 'System.Collections.Generic.List[System.Exception]'
    if ($null -ne $activeOwnedDatapath -and $null -ne $privateIdentity) {
        $lastDatapathCleanupError = $null
        for ($cleanupAttempt = 0; $cleanupAttempt -lt 2 -and $null -ne $activeOwnedDatapath; $cleanupAttempt++) {
            try {
                Remove-OwnedTrialDatapath `
                    -OwnedDatapath $activeOwnedDatapath `
                    -PrivateRoot $PrivateDirectory `
                    -PrivateIdentity $privateIdentity
                $activeOwnedDatapath = $null
            }
            catch {
                $lastDatapathCleanupError = $_.Exception
            }
        }
        if ($null -ne $activeOwnedDatapath) {
            $cleanupErrors.Add([System.InvalidOperationException]::new(
                'The runner retained exact datapath authority through two failed cleanup attempts.',
                $lastDatapathCleanupError
            ))
            try { $activeOwnedDatapath.Identity.Dispose() } catch { $cleanupErrors.Add($_.Exception) }
            try { $activeOwnedDatapath.Marker.Dispose() } catch { $cleanupErrors.Add($_.Exception) }
            $activeOwnedDatapath = $null
        }
    }
    foreach ($emergencyDatapath in $emergencyOwnedDatapaths) {
        $lastEmergencyCleanupError = $null
        $emergencyRemoved = $false
        for ($cleanupAttempt = 0; $cleanupAttempt -lt 2 -and -not $emergencyRemoved; $cleanupAttempt++) {
            try {
                Remove-OwnedTrialDatapath `
                    -OwnedDatapath $emergencyDatapath `
                    -PrivateRoot $PrivateDirectory `
                    -PrivateIdentity $privateIdentity
                $emergencyRemoved = $true
            }
            catch {
                $lastEmergencyCleanupError = $_.Exception
            }
        }
        if (-not $emergencyRemoved) {
            $cleanupErrors.Add([System.InvalidOperationException]::new(
                'A failed construction retained exact datapath authority through two cleanup retries.',
                $lastEmergencyCleanupError
            ))
            try { $emergencyDatapath.Identity.Dispose() } catch { $cleanupErrors.Add($_.Exception) }
            try { $emergencyDatapath.Marker.Dispose() } catch { $cleanupErrors.Add($_.Exception) }
        }
    }
    foreach ($bytes in @(
            $candidateABytes,
            $candidateBBytes,
            $postCandidateABytes,
            $postCandidateBBytes,
            $publicBytes)) {
        if ($null -ne $bytes) {
            [System.Array]::Clear($bytes, 0, $bytes.Length)
        }
    }
    foreach ($candidateRecord in @(
            [pscustomobject]@{ Path = $candidateA; Identity = $candidateAIdentity },
            [pscustomobject]@{ Path = $candidateB; Identity = $candidateBIdentity })) {
        if (-not [string]::IsNullOrEmpty($candidateRecord.Path)) {
            try {
                $candidateIdentity = $candidateRecord.Identity
                if ($null -ne $candidateIdentity) {
                    $candidateIdentity.DeleteExact()
                    $candidateIdentity.Dispose()
                }
            }
            catch {
                $cleanupErrors.Add($_.Exception)
            }
        }
    }
    for ($ordinal = 0; $ordinal -lt 10; $ordinal++) {
        if ($null -ne $partIdentities[$ordinal]) {
            try {
                $partIdentities[$ordinal].DeleteExact()
                $partIdentities[$ordinal].Dispose()
                $partIdentities[$ordinal] = $null
            }
            catch {
                $cleanupErrors.Add($_.Exception)
            }
        }
    }
    if ($null -ne $privateEnvironmentBase) {
        $privateEnvironmentBase.Clear()
    }
    if ($null -ne $pcsx2AmbientEnvironment) {
        $pcsx2AmbientEnvironment.Clear()
    }
    foreach ($identity in @(
            $jobHelperIdentity,
            $pythonIdentity,
            $privateValidatorIdentity,
            $publicValidatorIdentity,
            $savestateIdentity,
            $discImageIdentity)) {
        if ($null -ne $identity) {
            try { $identity.Dispose() } catch { $cleanupErrors.Add($_.Exception) }
        }
    }
    try { Close-ManifestIdentities -Manifest $configManifest } catch { $cleanupErrors.Add($_.Exception) }
    try { Close-ManifestIdentities -Manifest $runtimeManifest } catch { $cleanupErrors.Add($_.Exception) }
    try { Close-ManifestIdentities -Manifest $pythonRuntimeManifest } catch { $cleanupErrors.Add($_.Exception) }
    if ($null -ne $locks) {
        for ($index = $locks.Length - 1; $index -ge 0; $index--) {
            try { $locks[$index].Dispose() } catch { $cleanupErrors.Add($_.Exception) }
        }
    }
    if ($null -ne $outputParentIdentity) {
        try {
            [OmegaFrontendTraceRunner.JobProcessLauncher]::CleanupPublishTemporaries(
                $outputParentIdentity,
                $outputLeaf
            )
        }
        catch {
            $cleanupErrors.Add($_.Exception)
        }
    }
    for ($index = $directoryIdentities.Length - 1; $index -ge 0; $index--) {
        try {
            $directoryIdentities[$index].Dispose()
        }
        catch {
            $cleanupErrors.Add($_.Exception)
        }
    }
    if ($null -ne $jobHelperBootstrapStream) {
        try { $jobHelperBootstrapStream.Dispose() } catch { $cleanupErrors.Add($_.Exception) }
    }
    if ($cleanupErrors.Count -ne 0) {
        throw [System.AggregateException]::new(
            'One or more exact handle-bound producer cleanup operations failed.',
            $cleanupErrors.ToArray()
        )
    }
}
}
