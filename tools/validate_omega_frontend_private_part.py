#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0+
"""Strictly validate one private Omega front-end producer fragment."""

from __future__ import annotations

import argparse
import importlib.util
import json
import os
import struct
import sys
from collections.abc import Sequence
from pathlib import Path


PART_MAGIC = b"OMEGAFEPART0002\n"
SCENARIOS = ("idle", "previous", "next", "confirm", "back")
EVENT_CLASSES = ("control", "transition", "render", "resource", "other")
RESOURCE_CLASSES = ("texture", "font", "audio", "other")
MAX_PART_BYTES = 4 * 1024 * 1024
MAX_INPUT_FRAME = 120
MAX_FRAME_COUNT = 600
MAX_PRIVATE_SITES = 4_096
MAX_SITE_EVENTS = 32_768
MAX_TRANSITIONS = 1_024
MAX_CLASS_COUNT = 1_000_000
ASSEMBLY_OUTPUT_HANDLE_ENV = "OMEGA_FRONTEND_ASSEMBLY_OUTPUT_HANDLE"
INPUT_HANDLE_ENV_PREFIX = "OMEGA_FRONTEND_INPUT_HANDLE_"


class PartValidationError(ValueError):
    """A private producer fragment violates its fixed binary contract."""


class Reader:
    def __init__(self, raw: bytes) -> None:
        self.raw = raw
        self.cursor = 0

    def take(self, size: int) -> bytes:
        end = self.cursor + size
        if size < 0 or end > len(self.raw):
            raise PartValidationError("truncated private part")
        value = self.raw[self.cursor : end]
        self.cursor = end
        return value

    def u32(self) -> int:
        return struct.unpack("<I", self.take(4))[0]

    def u64(self) -> int:
        return struct.unpack("<Q", self.take(8))[0]


def parse_part(raw: bytes) -> dict[str, object]:
    """Parse and deeply validate a bounded v2 private fragment."""

    if not raw or len(raw) > MAX_PART_BYTES:
        raise PartValidationError("private part size is outside its bound")
    reader = Reader(raw)
    if reader.take(len(PART_MAGIC)) != PART_MAGIC:
        raise PartValidationError("private part magic mismatch")

    runtime_config_digest = reader.take(32)
    if not any(runtime_config_digest):
        raise PartValidationError("runtime/config digest must not be zero")
    configuration_fingerprint = reader.u64()
    input_frame = reader.u32()
    scenario = reader.u32()
    trial = reader.u32()
    frame_count = reader.u32()
    event_counts = tuple(reader.u32() for _ in EVENT_CLASSES)
    site_count = reader.u32()
    if site_count == 0 or site_count > MAX_SITE_EVENTS:
        raise PartValidationError("site-event count is outside its bound")
    site_events = tuple(
        (reader.u32(), reader.u32(), reader.u32(), reader.u32())
        for _ in range(site_count)
    )

    transition_count = reader.u32()
    if transition_count == 0 or transition_count > MAX_TRANSITIONS:
        raise PartValidationError("transition count is outside its bound")
    transitions = tuple((reader.u32(), reader.u32()) for _ in range(transition_count))
    resource_counts = tuple(reader.u32() for _ in RESOURCE_CLASSES)
    if reader.cursor != len(raw):
        raise PartValidationError("private part has trailing bytes")

    if scenario >= len(SCENARIOS) or trial not in (0, 1):
        raise PartValidationError("private part matrix position is invalid")
    if (
        input_frame < 1
        or input_frame > MAX_INPUT_FRAME
        or frame_count <= input_frame
        or frame_count > MAX_FRAME_COUNT
    ):
        raise PartValidationError("private part frame bounds are invalid")
    if any(count > MAX_CLASS_COUNT for count in event_counts + resource_counts):
        raise PartValidationError("private part aggregate exceeds its bound")

    observed_counts = [0] * len(EVENT_CLASSES)
    transition_site_histogram = [0] * frame_count
    site_classes: dict[int, int] = {}
    next_site = 0
    previous_key: tuple[int, int, int] | None = None
    for frame, site, event_class, count in site_events:
        if (
            frame >= frame_count
            or site >= MAX_PRIVATE_SITES
            or event_class >= len(EVENT_CLASSES)
            or count == 0
            or count > MAX_CLASS_COUNT
        ):
            raise PartValidationError("private site-event row is invalid")
        key = (frame, site, event_class)
        if previous_key is not None and key <= previous_key:
            raise PartValidationError("private site-event rows are not strictly ordered")
        previous_key = key
        known_class = site_classes.get(site)
        if known_class is None:
            if site != next_site:
                raise PartValidationError("private site ordinals are not normalized")
            site_classes[site] = event_class
            next_site += 1
        elif known_class != event_class:
            raise PartValidationError("a private site changed event class")
        observed_counts[event_class] += count
        if observed_counts[event_class] > MAX_CLASS_COUNT:
            raise PartValidationError("private site-event total overflowed")
        if event_class == 1:
            transition_site_histogram[frame] += count
            if transition_site_histogram[frame] > MAX_CLASS_COUNT:
                raise PartValidationError("private per-frame transition total overflowed")
    if tuple(observed_counts) != event_counts:
        raise PartValidationError("private site-event totals do not match")

    seen_ordinals: set[int] = set()
    next_ordinal = 0
    previous_frame = 0
    previous_ordinal: int | None = None
    transition_row_histogram = [0] * frame_count
    for index, (frame, ordinal) in enumerate(transitions):
        if (
            frame >= frame_count
            or ordinal >= MAX_TRANSITIONS
            or (index != 0 and frame < previous_frame)
            or ordinal == previous_ordinal
        ):
            raise PartValidationError("private transition row is invalid")
        if ordinal not in seen_ordinals:
            if ordinal != next_ordinal:
                raise PartValidationError("private transition ordinals are not normalized")
            seen_ordinals.add(ordinal)
            next_ordinal += 1
        previous_frame = frame
        previous_ordinal = ordinal
        transition_row_histogram[frame] += 1
    if len(transitions) != event_counts[1]:
        raise PartValidationError("private transition total does not match")
    if transition_site_histogram != transition_row_histogram:
        raise PartValidationError("private per-frame transition histograms do not match")
    if sum(resource_counts) != event_counts[3]:
        raise PartValidationError("private resource total does not match")

    return {
        "runtime_config_digest": runtime_config_digest,
        "configuration_fingerprint": configuration_fingerprint,
        "input_frame": input_frame,
        "scenario": scenario,
        "trial": trial,
        "frame_count": frame_count,
        "event_counts": event_counts,
        "site_events": site_events,
        "transitions": transitions,
        "resource_counts": resource_counts,
    }


def _read_bounded(path: Path) -> bytes:
    with path.open("rb") as stream:
        raw = stream.read(MAX_PART_BYTES + 1)
    if len(raw) > MAX_PART_BYTES:
        raise PartValidationError("private part exceeds its byte bound")
    return raw


def _delta_rows(
    rows: tuple[tuple[int, ...], ...], kind: str
) -> list[dict[str, object]]:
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


def _public_report(part: dict[str, object]) -> dict[str, object]:
    event_counts = part["event_counts"]
    resource_counts = part["resource_counts"]
    site_events = part["site_events"]
    transitions = part["transitions"]
    if not all(
        isinstance(value, tuple)
        for value in (event_counts, resource_counts, site_events, transitions)
    ):
        raise PartValidationError("internal private part type mismatch")
    return {
        "scenario": SCENARIOS[int(part["scenario"])],
        "trial": int(part["trial"]),
        "frame_count": int(part["frame_count"]),
        "event_class_counts": {
            name: event_counts[index] for index, name in enumerate(EVENT_CLASSES)
        },
        "site_events": _delta_rows(site_events, "site"),
        "transition_ordinals": _delta_rows(transitions, "transition"),
        "resource_class_totals": {
            name: resource_counts[index]
            for index, name in enumerate(RESOURCE_CLASSES)
        },
    }


def assemble_parts(
    raw_parts: Sequence[bytes], expected_digest: bytes, expected_input_frame: int
) -> bytes:
    """Strictly reconstruct the one canonical sanitized public byte stream."""

    if len(raw_parts) != len(SCENARIOS) * 2:
        raise PartValidationError("the private matrix must contain exactly ten parts")
    parsed = [parse_part(raw) for raw in raw_parts]
    configuration_fingerprint = parsed[0]["configuration_fingerprint"]
    reports: list[dict[str, object]] = []
    for index, part in enumerate(parsed):
        if (
            part["runtime_config_digest"] != expected_digest
            or part["configuration_fingerprint"] != configuration_fingerprint
            or part["input_frame"] != expected_input_frame
            or part["scenario"] != index // 2
            or part["trial"] != index % 2
        ):
            raise PartValidationError("the private matrix identities are inconsistent")
        report = _public_report(part)
        if index % 2 == 1:
            primary = dict(reports[index - 1])
            repeat = dict(report)
            del primary["trial"]
            del repeat["trial"]
            if primary != repeat:
                raise PartValidationError("repeat trials are not identical")
        reports.append(report)

    idle_signature = parsed[0]["transitions"]
    if all(parsed[index * 2]["transitions"] == idle_signature for index in range(1, len(SCENARIOS))):
        raise PartValidationError("no action transition signature differs from idle")

    document = {
        "schema": "omega-frontend-trace-v1",
        "input_relative_frame": expected_input_frame,
        "reports": reports,
    }
    result = json.dumps(
        document,
        ensure_ascii=True,
        allow_nan=False,
        separators=(",", ":"),
        sort_keys=False,
    ).encode("ascii") + b"\n"
    if len(result) > MAX_PART_BYTES:
        raise PartValidationError("canonical public bundle exceeds its byte bound")
    return result


def _take_inherited_handle(environment_name: str, flags: int) -> int:
    if os.name != "nt":
        raise OSError("inherited file handles require Windows")
    value = os.environ.pop(environment_name, "")
    if not value.isascii() or not value.isdecimal() or value.startswith("0"):
        raise OSError("inherited file handle is malformed")
    handle = int(value, 10)
    if handle <= 0 or handle >= 1 << (8 * struct.calcsize("P")):
        raise OSError("inherited file handle is outside the host range")

    import msvcrt

    os.set_handle_inheritable(handle, False)
    if hasattr(os, "O_BINARY"):
        flags |= os.O_BINARY
    return msvcrt.open_osfhandle(handle, flags)


def _read_inherited_input(index: int, maximum_bytes: int = MAX_PART_BYTES) -> bytes:
    descriptor = _take_inherited_handle(
        f"{INPUT_HANDLE_ENV_PREFIX}{index:02}", os.O_RDONLY
    )
    try:
        length = os.fstat(descriptor).st_size
        if length <= 0 or length > maximum_bytes:
            raise PartValidationError("inherited input size is outside its bound")
        if os.lseek(descriptor, 0, os.SEEK_SET) != 0:
            raise OSError("inherited input seek failed")
        chunks: list[bytes] = []
        remaining = length
        while remaining:
            chunk = os.read(descriptor, min(64 * 1024, remaining))
            if not chunk:
                raise PartValidationError("inherited input was truncated")
            chunks.append(chunk)
            remaining -= len(chunk)
        if os.read(descriptor, 1):
            raise PartValidationError("inherited input grew during its bounded read")
        return b"".join(chunks)
    finally:
        os.close(descriptor)


def _write_inherited_output(raw: bytes) -> None:
    descriptor = _take_inherited_handle(ASSEMBLY_OUTPUT_HANDLE_ENV, os.O_WRONLY)
    try:
        if os.fstat(descriptor).st_size != 0 or os.lseek(descriptor, 0, os.SEEK_CUR) != 0:
            raise OSError("inherited candidate output did not begin empty")
        view = memoryview(raw)
        offset = 0
        while offset < len(view):
            written = os.write(descriptor, view[offset:])
            if written <= 0:
                raise OSError("exclusive candidate write made no progress")
            offset += written
        os.fsync(descriptor)
    except BaseException:
        os.close(descriptor)
        descriptor = -1
        raise
    finally:
        if descriptor >= 0:
            os.close(descriptor)


def _validate_public_bytes(raw: bytes, validator_path: Path) -> None:
    specification = importlib.util.spec_from_file_location(
        "omega_frontend_public_validator", validator_path
    )
    if specification is None or specification.loader is None:
        raise PartValidationError("public validator could not be loaded")
    module = importlib.util.module_from_spec(specification)
    specification.loader.exec_module(module)
    parsed = module.parse_and_validate_trace(raw)
    if module.encode_trace_document(parsed) != raw:
        raise PartValidationError("public validator did not preserve canonical bytes")


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument("parts", nargs="*")
    parser.add_argument("--assemble-inherited-handle", action="store_true")
    parser.add_argument("--part-inherited-handle", action="store_true")
    parser.add_argument("--validate-public-inherited-handle", action="store_true")
    parser.add_argument("--public-validator")
    parser.add_argument("--runtime-config-digest")
    parser.add_argument("--scenario", type=int)
    parser.add_argument("--trial", type=int)
    parser.add_argument("--input-frame", type=int)
    try:
        args = parser.parse_args(list(sys.argv[1:] if argv is None else argv))
        mode_count = sum(
            (
                args.assemble_inherited_handle,
                args.part_inherited_handle,
                args.validate_public_inherited_handle,
            )
        )
        if mode_count != 1 or args.parts:
            raise PartValidationError("exactly one inherited-handle mode is required")
        if args.validate_public_inherited_handle:
            if args.public_validator is None:
                raise PartValidationError("public validator path is required")
            _validate_public_bytes(
                _read_inherited_input(0), Path(args.public_validator)
            )
            print("Inherited canonical public bytes passed the public validator.")
            return 0
        if args.runtime_config_digest is None or args.input_frame is None:
            raise PartValidationError("private validation identity is incomplete")
        if len(args.runtime_config_digest) != 64 or any(
            character not in "0123456789abcdefABCDEF"
            for character in args.runtime_config_digest
        ):
            raise PartValidationError("expected runtime/config digest is invalid")
        expected_digest = bytes.fromhex(args.runtime_config_digest)
        if len(expected_digest) != 32 or not any(expected_digest):
            raise PartValidationError("expected runtime/config digest is invalid")
        if args.assemble_inherited_handle:
            public_bytes = assemble_parts(
                [_read_inherited_input(index) for index in range(10)],
                expected_digest,
                args.input_frame,
            )
            _write_inherited_output(public_bytes)
        else:
            if ASSEMBLY_OUTPUT_HANDLE_ENV in os.environ:
                raise PartValidationError("an assembly output handle was supplied outside assembly mode")
            if not args.part_inherited_handle or args.scenario is None or args.trial is None:
                raise PartValidationError("one private slot identity is required")
            part = parse_part(_read_inherited_input(0))
            if (
                part["runtime_config_digest"] != expected_digest
                or part["scenario"] != args.scenario
                or part["trial"] != args.trial
                or part["input_frame"] != args.input_frame
            ):
                raise PartValidationError("private part identity does not match its slot")
    except (OSError, OverflowError, PartValidationError, TypeError, ValueError):
        print("Private front-end trace part validation failed.", file=sys.stderr)
        return 1
    if args.assemble_inherited_handle:
        print("Private front-end trace matrix assembled into canonical public bytes.")
    else:
        print("Private front-end trace part is bounded and matches its expected identity.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
