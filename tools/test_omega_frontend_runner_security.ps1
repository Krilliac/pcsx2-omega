# SPDX-License-Identifier: GPL-3.0+

param(
    [Parameter(Mandatory = $true)]
    [ValidateNotNullOrEmpty()]
    [string]$PublicValidator
)

Set-StrictMode -Version 3.0
$ErrorActionPreference = 'Stop'

$scratchLeaf = 'OmegaRunnerSecurityTest-' + [Guid]::NewGuid().ToString('N')
$scratch = Join-Path -Path ([System.IO.Path]::GetPathRoot($PSScriptRoot)) -ChildPath $scratchLeaf
$runtime = Join-Path -Path $scratch -ChildPath 'runtime'
$pythonRuntime = Join-Path -Path $scratch -ChildPath 'python-runtime'
$config = Join-Path -Path $scratch -ChildPath 'config'
$private = Join-Path -Path $scratch -ChildPath 'private'
$outputDirectory = Join-Path -Path $scratch -ChildPath 'out'
$output = Join-Path -Path $outputDirectory -ChildPath 'report.json'
$executable = Join-Path -Path $runtime -ChildPath 'pcsx2.exe'
$disc = Join-Path -Path $scratch -ChildPath 'disc.iso'
$savestate = Join-Path -Path $scratch -ChildPath 'menu.p2s'
$part = Join-Path -Path $private -ChildPath 'omega-frontend-00.part'
$staleTemporary = $output + '.' + [Guid]::NewGuid().ToString('N') + '.publish.tmp'
$pythonExecutable = Join-Path -Path $pythonRuntime -ChildPath 'python.exe'
$injectionNames = @(
    'OMEGA_FRONTEND_TRACE_OUTPUT_HANDLE',
    'OMEGA_UNTRUSTED_OVERRIDE',
    'QT_PLUGIN_PATH',
    'VK_LAYER_PATH',
    '_NT_SYMBOL_PATH',
    'COR_ENABLE_PROFILING'
)
$savedInjectionValues = @{}

function Invoke-SyntheticRunner {
    $savedPreference = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        $diagnostic = & powershell -NoProfile -File (Join-Path $PSScriptRoot 'omega_frontend_trace_runner.ps1') `
            -Pcsx2Executable $executable `
            -RuntimeDirectory $runtime `
            -PythonRuntimeDirectory $pythonRuntime `
            -ConfigTemplateDirectory $config `
            -DiscImage $disc `
            -Savestate $savestate `
            -Output $output `
            -PrivateDirectory $private `
            -ExpectedDiscCrc '1234ABCD' `
            -Sites '00100000:4:transition:-:site' `
            -PublicValidator $PublicValidator 2>&1 | Out-String
        return [pscustomobject]@{ ExitCode = $LASTEXITCODE; Diagnostic = $diagnostic }
    }
    finally {
        $ErrorActionPreference = $savedPreference
    }
}

try {
    foreach ($name in $injectionNames) {
        $savedInjectionValues[$name] = [System.Environment]::GetEnvironmentVariable($name)
        [System.Environment]::SetEnvironmentVariable($name, 'synthetic-injection-must-not-propagate')
    }
    foreach ($directory in @(
            $scratch,
            $runtime,
            $pythonRuntime,
            (Join-Path $pythonRuntime 'DLLs'),
            (Join-Path $pythonRuntime 'Lib'),
            $config,
            $private,
            $outputDirectory)) {
        [void][System.IO.Directory]::CreateDirectory($directory)
    }
    [System.IO.File]::WriteAllBytes($executable, [byte[]](1, 2, 3))
    [System.IO.File]::WriteAllBytes((Join-Path $runtime 'runtime.dll'), [byte[]](4, 5))
    [System.IO.File]::WriteAllBytes($pythonExecutable, [byte[]](14, 15))
    $pythonDll = Join-Path $pythonRuntime 'python312.dll'
    [System.IO.File]::WriteAllBytes($pythonDll, [byte[]](16, 17))
    [System.IO.File]::WriteAllBytes((Join-Path $pythonRuntime 'DLLs\extension.pyd'), [byte[]](18))
    [System.IO.File]::WriteAllBytes((Join-Path $pythonRuntime 'Lib\module.py'), [byte[]](19))
    [System.IO.File]::WriteAllBytes((Join-Path $config 'PCSX2.ini'), [byte[]](6, 7))
    [System.IO.File]::WriteAllBytes($disc, [byte[]](8, 9))
    [System.IO.File]::WriteAllBytes($savestate, [byte[]](10, 11))
    [System.IO.File]::WriteAllBytes($part, [byte[]](12))
    [System.IO.File]::WriteAllBytes($staleTemporary, [byte[]](13))

    $pythonHardLink = Join-Path $pythonRuntime 'python-runtime-hardlink.dll'
    [void](New-Item -ItemType HardLink -Path $pythonHardLink -Target $pythonDll)
    $hardLinkResult = Invoke-SyntheticRunner
    if ($hardLinkResult.ExitCode -eq 0 -or $hardLinkResult.Diagnostic -notmatch 'hard-link policy') {
        throw "A multiple-link Python runtime member was not rejected: $($hardLinkResult.Diagnostic)"
    }
    Remove-Item -LiteralPath $pythonHardLink -Force

    $capFixtures = New-Object 'System.Collections.Generic.List[string]'
    for ($index = 0; $index -le 256; $index++) {
        $fixture = Join-Path $private ('bounded-entry-{0:D3}.bin' -f $index)
        [System.IO.File]::WriteAllBytes($fixture, [byte[]](20))
        $capFixtures.Add($fixture)
    }
    $capResult = Invoke-SyntheticRunner
    if ($capResult.ExitCode -eq 0 -or $capResult.Diagnostic -notmatch 'bounded enumeration limit') {
        throw "The private-directory enumeration cap was not enforced: $($capResult.Diagnostic)"
    }
    foreach ($fixture in $capFixtures) {
        Remove-Item -LiteralPath $fixture -Force
    }

    $preseedResult = Invoke-SyntheticRunner

    if ($preseedResult.ExitCode -eq 0) {
        throw 'A preseeded fragment bypassed the owned-launch requirement.'
    }
    if ($preseedResult.Diagnostic -notmatch 'Pre-existing private fragments are rejected') {
        throw "The runner returned an unexpected preseed diagnostic: $($preseedResult.Diagnostic)"
    }
    if ([System.IO.File]::Exists($staleTemporary)) {
        throw 'A stale GUID publication temporary survived startup cleanup.'
    }
    if ([System.IO.File]::Exists($output)) {
        throw 'The rejected synthetic run published a final output.'
    }
    if ([System.IO.File]::Exists((Join-Path $private '.omega-frontend-trace.lock')) -or
        [System.IO.File]::Exists($output + '.omega-frontend-trace.lock')) {
        throw 'A handle-owned producer lock survived teardown.'
    }

    Write-Output 'Synthetic hard-link, enumeration-cap, exact child environment, preseed, GUID cleanup, and lock teardown checks passed.'
}
finally {
    foreach ($name in $injectionNames) {
        [System.Environment]::SetEnvironmentVariable($name, $savedInjectionValues[$name])
    }
    $fullScratch = [System.IO.Path]::GetFullPath($scratch)
    $expectedParent = [System.IO.Path]::GetPathRoot($fullScratch)
    if (-not [System.StringComparer]::OrdinalIgnoreCase.Equals(
            [System.IO.Path]::GetDirectoryName($fullScratch),
            $expectedParent) -or
        [System.IO.Path]::GetFileName($fullScratch) -notmatch '^OmegaRunnerSecurityTest-[0-9a-f]{32}$') {
        throw "Refusing unsafe synthetic scratch cleanup target: $fullScratch"
    }
    if ([System.IO.Directory]::Exists($fullScratch)) {
        [System.IO.Directory]::Delete($fullScratch, $true)
    }
}
