#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0+
"""Exercise the private part layout against the public front-end validator."""

from __future__ import annotations

import importlib.util
import contextlib
import io
import json
import os
import struct
import sys
import tempfile
from pathlib import Path
from types import ModuleType


sys.dont_write_bytecode = True


PART_MAGIC = b"OMEGAFEPART0002\n"
SCENARIOS = ("idle", "previous", "next", "confirm", "back")
EVENT_CLASSES = ("control", "transition", "render", "resource", "other")
RESOURCE_CLASSES = ("texture", "font", "audio", "other")
MAX_PART_BYTES = 4 * 1024 * 1024
MAX_SITE_EVENTS = 32_768
MAX_TRANSITIONS = 1_024
MAX_CLASS_COUNT = 1_000_000
SYNTHETIC_FINGERPRINT = 0x0123456789ABCDEF
SYNTHETIC_RUNTIME_CONFIG_DIGEST = bytes(range(1, 33))


class PartError(ValueError):
    """A synthetic private part violates the producer's binary contract."""


class Reader:
    def __init__(self, raw: bytes) -> None:
        self.raw = raw
        self.cursor = 0

    def take(self, size: int) -> bytes:
        end = self.cursor + size
        if size < 0 or end > len(self.raw):
            raise PartError("truncated private part")
        value = self.raw[self.cursor : end]
        self.cursor = end
        return value

    def u32(self) -> int:
        return struct.unpack("<I", self.take(4))[0]

    def u64(self) -> int:
        return struct.unpack("<Q", self.take(8))[0]


def encode_part(
    scenario: int,
    trial: int,
    site_events: tuple[tuple[int, int, int, int], ...],
    transitions: tuple[tuple[int, int], ...],
    runtime_config_digest: bytes = SYNTHETIC_RUNTIME_CONFIG_DIGEST,
    fingerprint: int = SYNTHETIC_FINGERPRINT,
) -> bytes:
    if len(runtime_config_digest) != 32:
        raise PartError("synthetic runtime/config digest must contain 32 bytes")
    event_counts = (0, len(transitions), 0, 0, 0)
    chunks = [
        PART_MAGIC,
        runtime_config_digest,
        struct.pack("<QIIII", fingerprint, 30, scenario, trial, 90),
        struct.pack("<IIIII", *event_counts),
        struct.pack("<I", len(site_events)),
    ]
    chunks.extend(struct.pack("<IIII", *row) for row in site_events)
    chunks.append(struct.pack("<I", len(transitions)))
    chunks.extend(struct.pack("<II", *row) for row in transitions)
    chunks.append(struct.pack("<IIII", 0, 0, 0, 0))
    return b"".join(chunks)


def parse_part(raw: bytes) -> dict[str, object]:
    if not raw or len(raw) > MAX_PART_BYTES:
        raise PartError("private part size is outside its bound")

    reader = Reader(raw)
    if reader.take(len(PART_MAGIC)) != PART_MAGIC:
        raise PartError("private part magic mismatch")

    runtime_config_digest = reader.take(32)
    if not any(runtime_config_digest):
        raise PartError("runtime/config digest must not be zero")
    fingerprint = reader.u64()
    input_frame = reader.u32()
    scenario = reader.u32()
    trial = reader.u32()
    frame_count = reader.u32()
    event_counts = tuple(reader.u32() for _ in EVENT_CLASSES)
    site_count = reader.u32()
    if site_count == 0 or site_count > MAX_SITE_EVENTS:
        raise PartError("site-event count is outside its bound")
    site_events = tuple(
        (reader.u32(), reader.u32(), reader.u32(), reader.u32())
        for _ in range(site_count)
    )

    transition_count = reader.u32()
    if transition_count == 0 or transition_count > MAX_TRANSITIONS:
        raise PartError("transition count is outside its bound")
    transitions = tuple((reader.u32(), reader.u32()) for _ in range(transition_count))
    resource_counts = tuple(reader.u32() for _ in RESOURCE_CLASSES)
    if reader.cursor != len(raw):
        raise PartError("private part has trailing bytes")

    if scenario >= len(SCENARIOS) or trial not in (0, 1):
        raise PartError("private part position is invalid")
    if input_frame < 1 or input_frame > 120 or frame_count <= input_frame or frame_count > 600:
        raise PartError("private part frame bounds are invalid")
    if any(count > MAX_CLASS_COUNT for count in event_counts + resource_counts):
        raise PartError("private part aggregate exceeds its bound")
    observed_counts = [0] * len(EVENT_CLASSES)
    transition_site_histogram = [0] * frame_count
    previous_site_key: tuple[int, int, int] | None = None
    site_classes: dict[int, int] = {}
    next_site = 0
    for frame, site, event_class, count in site_events:
        key = (frame, site, event_class)
        if (
            frame >= frame_count
            or site >= 4_096
            or event_class >= len(EVENT_CLASSES)
            or count <= 0
            or count > MAX_CLASS_COUNT
            or (previous_site_key is not None and key <= previous_site_key)
        ):
            raise PartError("private part site-event row is invalid")
        previous_site_key = key
        known_class = site_classes.get(site)
        if known_class is None:
            if site != next_site:
                raise PartError("private part sites are not normalized")
            site_classes[site] = event_class
            next_site += 1
        elif known_class != event_class:
            raise PartError("private part site changed class")
        observed_counts[event_class] += count
        if event_class == 1:
            transition_site_histogram[frame] += count
    if tuple(observed_counts) != event_counts:
        raise PartError("private part site-event totals do not match")
    if len(transitions) != event_counts[1]:
        raise PartError("private part transition total does not match")
    transition_row_histogram = [0] * frame_count
    for frame, _ordinal in transitions:
        if frame >= frame_count:
            raise PartError("private part transition row is invalid")
        transition_row_histogram[frame] += 1
    if transition_site_histogram != transition_row_histogram:
        raise PartError("private part transition frame histograms do not match")
    if sum(resource_counts) != event_counts[3]:
        raise PartError("private part resource total does not match")

    return {
        "runtime_config_digest": runtime_config_digest,
        "fingerprint": fingerprint,
        "input_frame": input_frame,
        "scenario": scenario,
        "trial": trial,
        "frame_count": frame_count,
        "event_counts": event_counts,
        "site_events": site_events,
        "transitions": transitions,
        "resource_counts": resource_counts,
    }


def delta_rows(rows: tuple[tuple[int, ...], ...], kind: str) -> list[dict[str, object]]:
    result: list[dict[str, object]] = []
    previous_frame = 0
    for index, row in enumerate(rows):
        frame_delta = row[0] if index == 0 else row[0] - previous_frame
        if kind == "site":
            result.append(
                {
                    "frame_delta": frame_delta,
                    "site": row[1],
                    "event_class": EVENT_CLASSES[row[2]],
                    "count": row[3],
                }
            )
        else:
            result.append({"frame_delta": frame_delta, "ordinal": row[1]})
        previous_frame = row[0]
    return result


def public_report(part: dict[str, object]) -> dict[str, object]:
    event_counts = part["event_counts"]
    resource_counts = part["resource_counts"]
    if not isinstance(event_counts, tuple) or not isinstance(resource_counts, tuple):
        raise PartError("internal synthetic type mismatch")
    site_events = part["site_events"]
    transitions = part["transitions"]
    if not isinstance(site_events, tuple) or not isinstance(transitions, tuple):
        raise PartError("internal synthetic type mismatch")
    return {
        "scenario": SCENARIOS[int(part["scenario"])],
        "trial": int(part["trial"]),
        "frame_count": int(part["frame_count"]),
        "event_class_counts": {
            name: event_counts[index] for index, name in enumerate(EVENT_CLASSES)
        },
        "site_events": delta_rows(site_events, "site"),
        "transition_ordinals": delta_rows(transitions, "transition"),
        "resource_class_totals": {
            name: resource_counts[index] for index, name in enumerate(RESOURCE_CLASSES)
        },
    }


def assemble(parts: list[bytes]) -> bytes:
    if len(parts) != len(SCENARIOS) * 2:
        raise PartError("the synthetic bundle must contain ten parts")
    parsed = [parse_part(part) for part in parts]
    fingerprint = parsed[0]["fingerprint"]
    runtime_config_digest = parsed[0]["runtime_config_digest"]
    input_frame = parsed[0]["input_frame"]
    reports: list[dict[str, object]] = []
    for index, part in enumerate(parsed):
        if (
            part["runtime_config_digest"] != runtime_config_digest
            or part["fingerprint"] != fingerprint
            or part["input_frame"] != input_frame
            or part["scenario"] != index // 2
            or part["trial"] != index % 2
        ):
            raise PartError("synthetic part matrix is inconsistent")
        report = public_report(part)
        if index % 2 == 1:
            primary = dict(reports[index - 1])
            repeat = dict(report)
            primary.pop("trial")
            repeat.pop("trial")
            if primary != repeat:
                raise PartError("synthetic repeat reports differ")
        reports.append(report)

    document = {
        "schema": "omega-frontend-trace-v1",
        "input_relative_frame": input_frame,
        "reports": reports,
    }
    return (
        json.dumps(
            document,
            ensure_ascii=True,
            allow_nan=False,
            separators=(",", ":"),
            sort_keys=False,
        ).encode("ascii")
        + b"\n"
    )


def load_validator(path: Path) -> ModuleType:
    spec = importlib.util.spec_from_file_location("omega_public_frontend_validator", path)
    if spec is None or spec.loader is None:
        raise RuntimeError("public validator could not be loaded")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def load_private_validator(path: Path) -> ModuleType:
    spec = importlib.util.spec_from_file_location("omega_private_part_validator", path)
    if spec is None or spec.loader is None:
        raise RuntimeError("private part validator could not be loaded")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def require_rejected(operation: object, label: str) -> None:
    if not callable(operation):
        raise TypeError("adversarial operation is not callable")
    try:
        operation()
    except (PartError, ValueError):
        return
    raise PartError(f"adversarial contract accepted {label}")


def assert_runner_helper_contract(tools_directory: Path) -> None:
    runner = (tools_directory / "omega_frontend_trace_runner.ps1").read_text(
        encoding="utf-8"
    )
    helper = (tools_directory / "OmegaFrontendJob.cs").read_text(encoding="utf-8")
    runner_security_test = (
        tools_directory / "test_omega_frontend_runner_security.ps1"
    ).read_text(encoding="utf-8")
    producer_directory = tools_directory.parent / "pcsx2"
    producer = (producer_directory / "OmegaFrontendTrace.cpp").read_text(
        encoding="utf-8"
    )
    producer_header = (producer_directory / "OmegaFrontendTrace.h").read_text(
        encoding="utf-8"
    )
    vum_producer = (producer_directory / "OmegaVumReadTrace.cpp").read_text(
        encoding="utf-8"
    )
    vum_header = (producer_directory / "OmegaVumReadTrace.h").read_text(
        encoding="utf-8"
    )
    scene_header = (producer_directory / "OmegaSceneTrace.h").read_text(
        encoding="utf-8"
    )
    vm_manager = (producer_directory / "VMManager.cpp").read_text(encoding="utf-8")
    dispatcher = (producer_directory / "R5900.cpp").read_text(encoding="utf-8")
    recompiler = (
        producer_directory / "x86" / "ix86-32" / "iR5900.cpp"
    ).read_text(encoding="utf-8")

    for forbidden in ("Start-Process", "Stop-Process", "taskkill", "Remove-Item"):
        if forbidden.casefold() in runner.casefold():
            raise RuntimeError(f"runner retained forbidden fallback {forbidden}")
    for required in (
        "OrdinalIgnoreCase",
        "Assert-NoReparsePointComponents",
        "Get-BoundedDirectoryManifest",
        "OMEGA_FRONTEND_RUNTIME_CONFIG_DIGEST",
        "New-OwnedTrialDatapath",
        "'-datapath'",
        "TerminateOwnership(30000)",
        "Assert-CaptureIdentitiesUnchanged",
        "Invoke-PrivateMatrixAssembly",
        "Invoke-PublicValidator",
        "Remove-CompletedPrivateParts",
        "PublishExclusive",
        "OpenDirectoryIdentity",
        "ManifestMaximumDepth",
        "forbidden .git sentinel descendant",
        "New-MinimalValidatorEnvironment",
        "New-Pcsx2ChildEnvironment",
        "Get-CanonicalEnvironmentDigest",
        "Pcsx2AmbientEnvironmentAllowlist",
        "Pcsx2PrivateEnvironmentAllowlist",
        "CreateDeleteOnCloseFileExclusive",
        "CreateOwnedChildDirectoryExclusive",
        "CreateOwnedFileExclusive",
        "CopyExclusiveTo",
        "DeleteTreeContents",
        "OpenFileIdentity",
        "RequireOutsideGit",
        "CleanupPublishTemporaries",
        "$attemptedOrdinals",
        "$launchedOrdinals",
        "Assert-RetainedPartsUnchanged",
        "Pre-existing private fragments are rejected",
        "[string]$PythonRuntimeDirectory",
        "$pythonRuntimeManifest = Get-BoundedDirectoryManifest",
        "OMEGA-RUNTIME-CONFIG-PYTHON-V2",
        "OpenBoundedChildFileIdentity",
        "VerifyBoundedMember",
        "PrivateEnumerationMaximumEntries = 256",
        "OutputParentEnumerationMaximumEntries = 4096",
        "Assert-SelfContainedPythonRuntimeManifest",
        "pyvenv.cfg",
        "A Python ._pth entry escapes",
        "'-I'",
        "'-S'",
        "'-B'",
    ):
        if required not in runner:
            raise RuntimeError(f"runner is missing required contract marker {required}")
    lock_call = runner.rfind("$locks = Enter-ExclusiveLocks")
    first_manifest = runner.rfind(
        "$runtimeManifest = Get-BoundedDirectoryManifest"
    )
    if lock_call < 0 or first_manifest < 0 or lock_call >= first_manifest:
        raise RuntimeError("runner does not acquire both locks before initial hashing")
    owned_child_body = runner[
        runner.index("function Invoke-JobOwnedProcess") : runner.index(
            "function Invoke-PrivatePartValidator"
        )
    ]
    if not owned_child_body.index("WaitForExit") < owned_child_body.index(
        "TerminateOwnership(30000)"
    ) < owned_child_body.index("return [pscustomobject]"):
        raise RuntimeError("runner does not prove ownership termination before use")
    main_runner = runner[runner.index("$privateLockPath") :]
    child_launch = main_runner.find("Invoke-JobOwnedProcess")
    cleanup = main_runner.find("Remove-OwnedTrialDatapath")
    rehash = main_runner.rfind("Assert-CaptureIdentitiesUnchanged -Baseline $baseline")
    if not (0 <= child_launch < cleanup < rehash):
        raise RuntimeError("runner cleanup or rehash precedes ownership proof")
    public_validation = runner.rfind("Invoke-PublicValidator")
    fragment_cleanup = runner.rfind("Remove-CompletedPrivateParts")
    final_rehash = runner.rfind("Assert-CaptureIdentitiesUnchanged -Baseline $baseline")
    publication = runner.rfind("::PublishExclusive")
    if not (0 <= public_validation < fragment_cleanup < final_rehash < publication):
        raise RuntimeError("runner removes private fragments before public validation")
    for forbidden in ("$env:", "GetEnvironmentVariables"):
        if forbidden.casefold() in runner.casefold():
            raise RuntimeError(f"runner leaks forbidden process-global state {forbidden}")
    for forbidden in (
        "QT_PLUGIN_PATH",
        "VK_LAYER_PATH",
        "VULKAN_SDK",
        "_NT_SYMBOL_PATH",
        "COR_ENABLE_PROFILING",
    ):
        if forbidden in runner:
            raise RuntimeError(f"runner copied ambient injection variable {forbidden}")
    if "$script:ManifestMaximumFiles = 50000" in runner or "[UInt64](16GB)" in runner:
        raise RuntimeError("runner retained its excessive manifest resource bounds")

    capture_check = runner[
        runner.index("function Assert-CaptureIdentitiesUnchanged") : runner.index(
            "function Copy-ConfigTemplate"
        )
    ]
    if "GetSha256" in capture_check or "Get-BoundedDirectoryManifest" in capture_check:
        raise RuntimeError("fixed capture verification still rehashes full contents")
    for required in (
        "Assert-BoundedDirectoryManifestUnchanged",
        "ByRelativePath",
        "FixedFileIdentities",
    ):
        if required not in runner:
            raise RuntimeError(f"bounded pinned-identity verification is missing {required}")

    start_body = helper[
        helper.index("public void Start") : helper.index("public int WaitForExit")
    ]
    for required in (
        "InitializeProcThreadAttributeList",
        "UpdateProcThreadAttribute",
        "PROC_THREAD_ATTRIBUTE_JOB_LIST",
        "PROC_THREAD_ATTRIBUTE_HANDLE_LIST",
        "DuplicateInheritableForChild",
        "EXTENDED_STARTUPINFO_PRESENT",
        "BuildEnvironmentBlock",
        "RtlSecureZeroMemory",
    ):
        if required not in start_body:
            raise RuntimeError(f"atomic helper start is missing {required}")
    if not start_body.index("UpdateProcThreadAttribute") < start_body.index(
        "CreateProcessW"
    ) < start_body.index("ResumeThread"):
        raise RuntimeError("helper does not establish atomic job ownership before resume")
    for forbidden in ("AssignProcessToJobObject", "TerminateProcess"):
        if forbidden in helper:
            raise RuntimeError(f"helper retained forbidden ownership fallback {forbidden}")
    terminate_start = helper.index("public void TerminateOwnership")
    terminate_body = helper[
        terminate_start : helper.index("private static IntPtr BuildEnvironmentBlock", terminate_start)
    ]
    for required in (
        "TerminateJobObject",
        "QueryInformationJobObject",
        "ActiveProcesses == 0",
        "job.Dispose()",
        "WaitForSingleObject",
    ):
        if required not in terminate_body:
            raise RuntimeError(f"helper termination proof is missing {required}")

    for required in (
        "class DirectoryIdentity",
        "class FileIdentity",
        "FILE_FLAG_OPEN_REPARSE_POINT",
        "GetFileInformationByHandle",
        "VolumeSerialNumber",
        "FileIndexHigh",
        "FILE_SHARE_READ | NativeMethods.FILE_SHARE_WRITE",
        "DeleteEmptyOwnedDirectory",
        "DeleteTreeContents",
        "CreateOwnedChildDirectoryExclusive",
        "OpenChildDirectoryIdentity",
        "CreateOwnedFileExclusive",
        "CreateDeleteOnCloseFileExclusive",
        "CopyExclusiveTo",
        "RequireOutsideGit",
        "retainedParent",
        "FileRenameInfo",
        "SetFileInformationByHandleBuffer",
        "CleanupPublishTemporaries",
        "MarkDeletePending",
        "RunFilesystemSelfTest",
        "SetFileInformationByHandle",
        "public static void PublishExclusive",
        "SealInheritedWrite",
        "ReadBoundedBytes",
        "cachedSha256",
        "Win32 exposes no supported create-directory-and-return-handle primitive",
        "Exclusive directory creation adopted a preexisting child",
        "Exact cleanup silently bypassed a nondeletable retained child",
        "A retained output admitted a path-based substitute writer",
        "FileLinkPolicy",
        "RequireSingleLink",
        "NumberOfLinks",
        "CreateHardLinkW",
        "A strict retained input accepted a multiple-link file",
        "RunProcessEnvironmentSelfTest",
        "OMEGA_FRONTEND_SELFTEST_OUTPUT_HANDLE",
        "The job-owned child received an inexact environment",
        "VerifyBoundedMember",
    ):
        if required not in helper:
            raise RuntimeError(f"filesystem helper is missing {required}")
    for forbidden in ("MoveFileExW", "DeleteFileW"):
        if forbidden in helper:
            raise RuntimeError(f"filesystem helper retained path-based primitive {forbidden}")

    publication_start = helper.index("public static void PublishExclusive")
    publication_body = helper[publication_start : helper.index("public static void SelfTest", publication_start)]
    if not publication_body.index("SetFileInformationByHandleBuffer") < publication_body.index(
        "file.Dispose()"
    ):
        raise RuntimeError("public publication closes its temporary before same-handle rename")
    for required in (
        "ReplaceIfExists = FALSE",
        "Same-handle exclusive public publication failed",
        "MarkDeletePending(file)",
        "GUID temporary could not be deleted by handle",
        "temporaryInformation.NumberOfLinks != 1",
        "This replacement-disabled rename is the final fallible action",
        "ref bool publicationSucceeded",
        "publicationSucceeded = true",
    ):
        if required not in publication_body:
            raise RuntimeError(f"public publication is missing adversarial marker {required}")
    rename_call = publication_body.index("SetFileInformationByHandleBuffer")
    renamed_commit = publication_body.index("renamed = true", rename_call)
    if renamed_commit > publication_body.index("finally", rename_call):
        raise RuntimeError("publication records success only after post-rename cleanup")
    if not renamed_commit < publication_body.index("publicationSucceeded = true", renamed_commit):
        raise RuntimeError("publication status is not committed immediately with the rename")

    output_duplicate = helper[
        helper.index("internal SafeKernelHandle DuplicateInheritableForChild") :
        helper.index("internal SafeKernelHandle DuplicateInheritableReadForChild")
    ]
    if "NativeMethods.GENERIC_WRITE | NativeMethods.FILE_READ_ATTRIBUTES" not in output_duplicate:
        raise RuntimeError("child output duplicate lacks the least-authority write/attribute mask")
    for forbidden in ("DUPLICATE_SAME_ACCESS", "NativeMethods.GENERIC_READ", "NativeMethods.DELETE"):
        if forbidden in output_duplicate:
            raise RuntimeError(f"child output duplicate retained excessive authority {forbidden}")

    bootstrap_open = runner.index("$jobHelperBootstrapStream = [System.IO.File]::Open")
    add_type = runner.index("Add-Type -TypeDefinition")
    helper_identity = runner.index("$jobHelperIdentity =")
    bootstrap_close = runner.index("$jobHelperBootstrapStream.Dispose()")
    self_test = runner.index("[OmegaFrontendTraceRunner.JobProcessLauncher]::SelfTest()")
    runtime_identity = runner.index("$runtimeIdentity = [OmegaFrontendTraceRunner.JobProcessLauncher]::OpenDirectoryIdentity")
    if not bootstrap_open < add_type < helper_identity < bootstrap_close < self_test < runtime_identity:
        raise RuntimeError(
            "trusted helper source is not retained and identity-validated before helper use"
        )
    roots_outside = runner.index("$identity.RequireOutsideGit()")
    locks = runner.index("$locks = Enter-ExclusiveLocks")
    if not roots_outside < locks:
        raise RuntimeError("outside-Git directory chains are not retained before external writes")
    if "[System.IO.File]::Delete(" in runner or "[System.IO.Directory]::Delete(" in runner:
        raise RuntimeError("runner retained path-based deletion instead of retained identity cleanup")
    if "OpenChildFileIdentity(\n                        [System.IO.Path]::GetFileName($attemptedPart)" in runner:
        raise RuntimeError("failure cleanup reopens an attempted part by predictable pathname")
    for required in (
        "OMEGA_FRONTEND_TRACE_OUTPUT_HANDLE = $partIdentities[$ordinal]",
        "OMEGA_FRONTEND_ASSEMBLY_OUTPUT_HANDLE = $CandidateIdentity",
        "--assemble-inherited-handle",
        ".SealInheritedWrite(4MB)",
    ):
        if required not in runner:
            raise RuntimeError(f"retained output-handle flow is missing {required}")
    for required in (
        "Pre-existing private fragments are rejected",
        "stale GUID publication temporary survived",
        "handle-owned producer lock survived teardown",
        "exact child environment",
        "OMEGA_UNTRUSTED_OVERRIDE",
        "QT_PLUGIN_PATH",
        "VK_LAYER_PATH",
        "preseedResult.ExitCode -eq 0",
        "hard-link policy",
        "bounded enumeration limit",
        "PythonRuntimeDirectory",
    ):
        if required.casefold() not in runner_security_test.casefold():
            raise RuntimeError(f"runner security self-test is missing {required}")
    if "ExecutionPolicy" in runner_security_test:
        raise RuntimeError("runner security self-test retained a forbidden process bypass")

    for forbidden in ("WriteExclusiveAtomic", "FILE_RENAME_INFO", "AssembleBundle", '"schema"'):
        if forbidden in producer:
            raise RuntimeError(f"private producer retained public-output logic {forbidden}")
    for required in (
        "transition_site_histogram",
        "transition_row_histogram",
        "configured_site_mismatch",
        "SecureWipeMemory",
        "SecureWipeReport",
        "SecureWipeVector(&s_state.sites)",
        "s_state.site_events.extract",
        "s_state.configured_pcs.find(config.guest_pc)",
        "!s_state.configured_pcs.insert(config.guest_pc).second",
        "OMEGA_FRONTEND_TRACE_OUTPUT_HANDLE",
        "OMEGA_FRONTEND_ENVIRONMENT_DIGEST",
        "SecureInheritedOutputAtProcessEntry",
        'pragma section(".CRT$XCT", read)',
        'extern "C" __declspec(allocate(".CRT$XCT"))',
        "/include:omega_frontend_process_entry_output_guard",
        "SetHandleInformation(output, HANDLE_FLAG_INHERIT, 0)",
        "s_process_entry_output_handle_secured",
        "WriteRetainedOutputHandle",
        "GetFileInformationByHandle",
        "FlushFileBuffers",
    ):
        if required not in producer:
            raise RuntimeError(f"private producer is missing hardening marker {required}")
    early_guard = producer[
        producer.index("[[noreturn]] void RejectProcessEntryEnvironment") :
        producer.index("enum class Phase")
    ]
    for required in (
        "GetEnvironmentVariableA",
        "GetHandleInformation",
        "SetHandleInformation",
        "RaiseFailFastException",
        "TerminateProcess",
        "InterlockedExchange",
    ):
        if required not in early_guard:
            raise RuntimeError(f"process-entry inherited-handle guard is missing {required}")
    parse_configuration = producer[
        producer.index("bool ParseConfigurationLocked") :
        producer.index("bool BindControllerActionsLocked")
    ]
    if "SetHandleInformation" in parse_configuration:
        raise RuntimeError("output inheritance is still cleared only during late producer configuration")
    if "HANDLE_FLAG_INHERIT) != 0" not in parse_configuration:
        raise RuntimeError("late producer validation does not prove inheritance remained cleared")

    success_cleanup = runner[
        runner.index("if ($publicationSucceeded) {") :
        runner.index("else {", runner.index("if ($publicationSucceeded) {"))
    ]
    for forbidden in ("CleanupPublishTemporaries", "DeleteExact", "Remove-Owned", "throw "):
        if forbidden in success_cleanup:
            raise RuntimeError(f"post-publication success path retained fallible cleanup {forbidden}")
    if "catch {}" not in success_cleanup or ".Dispose()" not in success_cleanup:
        raise RuntimeError("post-publication success path is not disposal-only and nonthrowing")
    if "[ref]$publicationSucceeded" not in runner:
        raise RuntimeError("runner publication status is assigned only after returning from rename")
    native_publish_start = producer.index("bool WriteRetainedOutputHandle")
    native_publish_end = producer.index("void AppendU32", native_publish_start)
    native_publish = producer[native_publish_start:native_publish_end]
    for forbidden in ("CreateFileW", "MoveFileExW", "DeleteFileW", "SetFileInformationByHandle"):
        if forbidden in native_publish:
            raise RuntimeError("native producer retained pathname publication or cleanup")
    if not native_publish.index("WriteFile") < native_publish.index(
        "FlushFileBuffers"
    ) < native_publish.index("CloseHandle(file)"):
        raise RuntimeError("native producer does not write and flush the retained output before close")
    parse_sites_start = producer.index("bool ParseSitesLocked")
    parse_sites_end = producer.index("bool ParseActionBindingsLocked", parse_sites_start)
    parse_sites = producer[parse_sites_start:parse_sites_end]
    duplicate_pc_guard = parse_sites.index("s_state.configured_pcs.find(config.guest_pc)")
    site_append = parse_sites.index("s_state.sites.push_back(config)")
    if duplicate_pc_guard >= site_append:
        raise RuntimeError("duplicate guest PCs are checked only after mutating site state")
    if "RegisterEeLoadSite(u32 guest_pc, u32 width, bool store)" not in producer_header:
        raise RuntimeError("configured access opcode class is absent from the producer API")
    if "RegisterEeLoadSite(site_pc, bits / 8, store)" not in recompiler:
        raise RuntimeError("the recompiler does not report configured store/width mismatches")
    if "(opcode.flags & IS_MEMORY) == 0" not in recompiler:
        raise RuntimeError("configured non-memory opcode mismatches are not terminal")
    if "OmegaFrontendTrace::WantsEeLoadSite(addr)" not in dispatcher:
        raise RuntimeError("configured PCs cannot reach terminal opcode mismatch handling")

    if "constexpr u32 EXPECTED_DISC_CRC" in vum_producer:
        raise RuntimeError("VUM producer retained a title-specific compile-time disc gate")
    for required in (
        'GetEnv("OMEGA_VUM_EXPECTED_DISC_CRC")',
        "ParseU32(disc_crc, 16, &s_state.expected_disc_crc)",
        "VMManager::GetDiscCRC() != s_state.expected_disc_crc",
        "s_state.expected_disc_crc = 0",
    ):
        if required not in vum_producer:
            raise RuntimeError(
                f"VUM producer lacks private runtime disc-gate marker {required}"
            )

    for header_name, header in (
        ("front-end", producer_header),
        ("VUM", vum_header),
        ("scene", scene_header),
    ):
        for lifecycle_method in (
            "PrepareAfterSavestateLoad()",
            "CommitPreparedArm()",
            "AbortSavestateArm()",
            "OnVmResetStarted()",
        ):
            if lifecycle_method not in header:
                raise RuntimeError(
                    f"{header_name} producer lacks coordinated lifecycle method {lifecycle_method}"
                )
        if "ArmAfterSavestateLoad()" in header:
            raise RuntimeError(f"{header_name} producer retained one-phase arming")

    load_start = vm_manager.index("bool VMManager::DoLoadState")
    load_end = vm_manager.index("void VMManager::DoSaveState", load_start)
    load_state = vm_manager[load_start:load_end]
    prepare_vum = load_state.index("OmegaVumReadTrace::PrepareAfterSavestateLoad()")
    prepare_frontend = load_state.index(
        "OmegaFrontendTrace::PrepareAfterSavestateLoad()"
    )
    prepare_scene = load_state.index("OmegaSceneTrace::PrepareAfterSavestateLoad()")
    commit_vum = load_state.index("OmegaVumReadTrace::CommitPreparedArm()")
    commit_frontend = load_state.index("OmegaFrontendTrace::CommitPreparedArm()")
    commit_scene = load_state.index("OmegaSceneTrace::CommitPreparedArm()")
    if max(prepare_vum, prepare_frontend, prepare_scene) >= min(
        commit_vum, commit_frontend, commit_scene
    ):
        raise RuntimeError("an Omega producer commits before all preparations finish")
    if load_state.count("OmegaVumReadTrace::AbortSavestateArm()") != 2:
        raise RuntimeError("VUM producer is not aborted on both transaction failures")
    if load_state.count("OmegaFrontendTrace::AbortSavestateArm()") != 2:
        raise RuntimeError("front-end producer is not aborted on both transaction failures")
    if load_state.count("OmegaSceneTrace::AbortSavestateArm()") != 2:
        raise RuntimeError("scene producer is not aborted on both transaction failures")

    for producer_name, source in (
        ("front-end", producer),
        ("VUM", vum_producer),
    ):
        prepare_start = source.index("bool PrepareAfterSavestateLoad()")
        commit_start = source.index("bool CommitPreparedArm()", prepare_start)
        prepare_body = source[prepare_start:commit_start]
        if "Phase::Prepared" not in prepare_body or "Phase::Armed" in prepare_body:
            raise RuntimeError(
                f"{producer_name} preparation can make observations visible"
            )
        if "s_shutdown_requested.store(false" in prepare_body:
            raise RuntimeError(
                f"{producer_name} preparation clears an existing shutdown request"
            )

    reset_start = vm_manager.index("void VMManager::Reset()")
    reset_end = vm_manager.index(
        "std::string VMManager::GetSaveStateFileName", reset_start
    )
    reset = vm_manager[reset_start:reset_end]
    vum_reset = reset.index("OmegaVumReadTrace::OnVmResetStarted()")
    frontend_reset = reset.index("OmegaFrontendTrace::OnVmResetStarted()")
    scene_reset = reset.index("OmegaSceneTrace::OnVmResetStarted()")
    first_state_clear = min(
        reset.index("vu1Thread.WaitVU()"),
        reset.index("Internal::ClearCPUExecutionCaches()"),
    )
    if max(vum_reset, frontend_reset, scene_reset) >= first_state_clear:
        raise RuntimeError("an Omega reset hook runs after VM/JIT state starts clearing")
    frontend_reset_start = producer.index("void OnVmResetStarted()")
    frontend_reset_end = producer.index(
        "u32 RegisterEeLoadSite", frontend_reset_start
    )
    frontend_reset_body = producer[frontend_reset_start:frontend_reset_end]
    for required in ("vm_reset_started", "FailLocked", "RequestShutdown"):
        if required not in frontend_reset_body:
            raise RuntimeError(
                f"front-end reset hook lacks fail-closed marker {required}"
            )


def main(argv: list[str] | None = None) -> int:
    args = list(sys.argv[1:] if argv is None else argv)
    if len(args) != 1:
        print("usage: test_omega_frontend_trace_contract.py VALIDATOR", file=sys.stderr)
        return 1
    validator_path = Path(args[0]).resolve()

    parts: list[bytes] = []
    for scenario in range(len(SCENARIOS)):
        transitions = ((0, 0),) if scenario == 0 else ((0, 0), (31, 1))
        site_events = tuple((frame, 0, 1, 1) for frame, _ordinal in transitions)
        for trial in range(2):
            parts.append(encode_part(scenario, trial, site_events, transitions))

    private_validator = load_private_validator(
        Path(__file__).resolve().with_name("validate_omega_frontend_private_part.py")
    )
    for part in parts:
        private_validator.parse_part(part)

    zero_digest = bytearray(parts[0])
    zero_digest[len(PART_MAGIC) : len(PART_MAGIC) + 32] = bytes(32)
    old_magic = b"OMEGAFEPART0001\n" + parts[0][len(PART_MAGIC) :]
    for invalid in (parts[0][:-1], parts[0] + b"\x00", bytes(zero_digest), old_magic):
        try:
            parse_part(invalid)
        except PartError:
            pass
        else:
            raise PartError("strict private-part parsing accepted malformed bytes")
        require_rejected(
            lambda invalid=invalid: private_validator.parse_part(invalid),
            "a malformed private fragment",
        )

    frame_histogram_mismatch = encode_part(
        0,
        0,
        ((0, 0, 1, 1),),
        ((1, 0),),
    )
    require_rejected(
        lambda: parse_part(frame_histogram_mismatch),
        "a frame-shifted transition histogram in the independent parser",
    )
    require_rejected(
        lambda: private_validator.parse_part(frame_histogram_mismatch),
        "a frame-shifted transition histogram in the private validator",
    )

    mismatched_digest = list(parts)
    mismatched_digest[1] = encode_part(
        0,
        1,
        ((0, 0, 1, 1),),
        ((0, 0),),
        bytes([0xA5]) * 32,
    )
    require_rejected(
        lambda: assemble(mismatched_digest), "a matrix-wide digest mismatch"
    )
    require_rejected(
        lambda: private_validator.assemble_parts(
            mismatched_digest, SYNTHETIC_RUNTIME_CONFIG_DIGEST, 30
        ),
        "a matrix-wide digest mismatch in the production assembler",
    )

    mismatched_fingerprint = list(parts)
    mismatched_fingerprint[1] = encode_part(
        0,
        1,
        ((0, 0, 1, 1),),
        ((0, 0),),
        fingerprint=SYNTHETIC_FINGERPRINT ^ 1,
    )
    require_rejected(
        lambda: private_validator.assemble_parts(
            mismatched_fingerprint, SYNTHETIC_RUNTIME_CONFIG_DIGEST, 30
        ),
        "a matrix-wide configuration fingerprint mismatch",
    )

    mismatched_repeat = list(parts)
    mismatched_repeat[1] = encode_part(
        0,
        1,
        ((0, 0, 1, 1), (31, 0, 1, 1)),
        ((0, 0), (31, 1)),
    )
    require_rejected(lambda: assemble(mismatched_repeat), "a repeat mismatch")
    require_rejected(
        lambda: private_validator.assemble_parts(
            mismatched_repeat, SYNTHETIC_RUNTIME_CONFIG_DIGEST, 30
        ),
        "a repeat mismatch in the production assembler",
    )

    wrong_position = list(parts)
    wrong_position[0], wrong_position[2] = wrong_position[2], wrong_position[0]
    require_rejected(lambda: assemble(wrong_position), "a reordered matrix slot")
    require_rejected(
        lambda: private_validator.assemble_parts(
            wrong_position, SYNTHETIC_RUNTIME_CONFIG_DIGEST, 30
        ),
        "a reordered production matrix slot",
    )

    no_action_delta: list[bytes] = []
    for scenario in range(len(SCENARIOS)):
        for trial in range(2):
            no_action_delta.append(
                encode_part(scenario, trial, ((0, 0, 1, 1),), ((0, 0),))
            )
    require_rejected(
        lambda: private_validator.assemble_parts(
            no_action_delta, SYNTHETIC_RUNTIME_CONFIG_DIGEST, 30
        ),
        "a matrix with no action transition delta",
    )

    assert_runner_helper_contract(Path(__file__).resolve().parent)

    canonical = assemble(parts)
    production_canonical = private_validator.assemble_parts(
        parts, SYNTHETIC_RUNTIME_CONFIG_DIGEST, 30
    )
    if production_canonical != canonical:
        raise RuntimeError("production and independent assemblers disagree on exact bytes")
    with tempfile.TemporaryDirectory(prefix="omega-frontend-contract-") as temporary:
        temporary_path = Path(temporary)
        part_paths: list[Path] = []
        for index, raw_part in enumerate(parts):
            part_path = temporary_path / f"part-{index:02}.bin"
            part_path.write_bytes(raw_part)
            part_paths.append(part_path)
        if os.name != "nt":
            raise RuntimeError("inherited-handle assembly contract requires Windows")
        import msvcrt

        candidate = temporary_path / "candidate.json"
        candidate_descriptor = os.open(candidate, os.O_RDWR | os.O_CREAT | os.O_EXCL)
        candidate_handle = msvcrt.get_osfhandle(candidate_descriptor)
        os.set_handle_inheritable(candidate_handle, True)
        assembly_arguments = [
            "--assemble-inherited-handle",
            "--runtime-config-digest",
            SYNTHETIC_RUNTIME_CONFIG_DIGEST.hex(),
            "--input-frame",
            "30",
        ]
        def install_input_handles() -> None:
            for index, part_path in enumerate(part_paths):
                descriptor = os.open(part_path, os.O_RDONLY)
                handle = msvcrt.get_osfhandle(descriptor)
                os.set_handle_inheritable(handle, True)
                os.environ[f"{private_validator.INPUT_HANDLE_ENV_PREFIX}{index:02}"] = str(handle)

        install_input_handles()
        os.environ[private_validator.ASSEMBLY_OUTPUT_HANDLE_ENV] = str(candidate_handle)
        try:
            with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(
                io.StringIO()
            ):
                if private_validator.main(assembly_arguments) != 0:
                    raise RuntimeError("production assembler CLI rejected the valid inherited output")
        finally:
            os.environ.pop(private_validator.ASSEMBLY_OUTPUT_HANDLE_ENV, None)
            # The production assembler takes ownership of the inherited handle.
            candidate_descriptor = -1
        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(
            io.StringIO()
        ):
            if private_validator.main(assembly_arguments) == 0:
                raise RuntimeError("production assembler accepted a missing inherited output")
        if candidate.read_bytes() != canonical:
            raise RuntimeError("production assembler CLI changed canonical bytes")

        nonempty = temporary_path / "nonempty.json"
        nonempty.write_bytes(b"sentinel")
        nonempty_descriptor = os.open(nonempty, os.O_RDWR)
        nonempty_handle = msvcrt.get_osfhandle(nonempty_descriptor)
        os.set_handle_inheritable(nonempty_handle, True)
        install_input_handles()
        os.environ[private_validator.ASSEMBLY_OUTPUT_HANDLE_ENV] = str(nonempty_handle)
        try:
            with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(
                io.StringIO()
            ):
                if private_validator.main(assembly_arguments) == 0:
                    raise RuntimeError("production assembler accepted a nonempty retained output")
        finally:
            os.environ.pop(private_validator.ASSEMBLY_OUTPUT_HANDLE_ENV, None)
            nonempty_descriptor = -1
        if nonempty.read_bytes() != b"sentinel":
            raise RuntimeError("failed inherited assembly altered a nonempty retained output")

        part_descriptor = os.open(part_paths[0], os.O_RDONLY)
        part_handle = msvcrt.get_osfhandle(part_descriptor)
        os.set_handle_inheritable(part_handle, True)
        os.environ[f"{private_validator.INPUT_HANDLE_ENV_PREFIX}00"] = str(part_handle)
        part_arguments = [
            "--part-inherited-handle",
            "--runtime-config-digest",
            SYNTHETIC_RUNTIME_CONFIG_DIGEST.hex(),
            "--scenario",
            "0",
            "--trial",
            "0",
            "--input-frame",
            "30",
        ]
        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(
            io.StringIO()
        ):
            if private_validator.main(part_arguments) != 0:
                raise RuntimeError("production validator rejected a retained private input")
        part_descriptor = -1

        malformed_descriptor = os.open(part_paths[0], os.O_RDONLY)
        malformed_handle = msvcrt.get_osfhandle(malformed_descriptor)
        os.set_handle_inheritable(malformed_handle, True)
        os.environ[f"{private_validator.INPUT_HANDLE_ENV_PREFIX}00"] = f"0{malformed_handle}"
        try:
            with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(
                io.StringIO()
            ):
                if private_validator.main(part_arguments) == 0:
                    raise RuntimeError("production validator accepted a noncanonical handle value")
        finally:
            os.environ.pop(f"{private_validator.INPUT_HANDLE_ENV_PREFIX}00", None)
            os.close(malformed_descriptor)

        public_descriptor = os.open(candidate, os.O_RDONLY)
        public_handle = msvcrt.get_osfhandle(public_descriptor)
        os.set_handle_inheritable(public_handle, True)
        os.environ[f"{private_validator.INPUT_HANDLE_ENV_PREFIX}00"] = str(public_handle)
        public_arguments = [
            "--validate-public-inherited-handle",
            "--public-validator",
            str(validator_path),
        ]
        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(
            io.StringIO()
        ):
            if private_validator.main(public_arguments) != 0:
                raise RuntimeError("inherited public bytes failed the public-validator bridge")
        public_descriptor = -1
    validator = load_validator(validator_path)
    validated = validator.parse_and_validate_trace(canonical)
    if validator.encode_trace_document(validated) != canonical:
        raise RuntimeError("public validator did not preserve canonical bytes")
    print("Synthetic private parts produce a canonical omega-frontend-trace-v1 bundle.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
