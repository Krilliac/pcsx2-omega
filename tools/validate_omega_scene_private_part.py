#!/usr/bin/env python3
"""Strictly validate one private bounded Omega scene producer fragment.

The command-line surface is inherited-handle-only.  It never accepts a private
path, never prints private values, and writes detailed derived observations only
through an explicitly supplied, empty inherited output handle.
"""

from __future__ import annotations

import argparse
import json
import math
import os
import struct
import sys
from collections.abc import Sequence


PART_MAGIC = b"OMEGASCNPART0001"
PART_VERSION = 1
MAX_PART_BYTES = 16 * 1024 * 1024
MAX_REPORT_BYTES = 16 * 1024 * 1024
DEFAULT_REPORT_BYTES = 4 * 1024 * 1024
DEFAULT_REPORT_ROWS = 4_096
MAX_REPORT_ROWS = 131_072

MAX_FRAMES = 600
MAX_SPANS = 16
MAX_SITES = 512
MAX_RECORDS = 16_384
MAX_CAMERA_COMPONENTS = 64
MAX_VIF_DESTINATION_EXTENTS = 32_768
MAX_INL_ROWS = 32_768
MAX_VIF_ROWS = 32_768
MAX_CAMERA_SAMPLES = MAX_FRAMES * MAX_CAMERA_COMPONENTS
MAX_GS_STATES = 4_096
MAX_DRAWS = 32_768
MAX_EDGES = 131_072

INPUT_HANDLE_ENV = "OMEGA_SCENE_INPUT_HANDLE_00"
REPORT_HANDLE_ENV = "OMEGA_SCENE_PRIVATE_REPORT_HANDLE"

COUNT_NAMES = (
    "frames",
    "spans",
    "sites",
    "records",
    "camera_components",
    "vif_destination_extents",
    "inl_rows",
    "vif_rows",
    "camera_samples",
    "gs_states",
    "draws",
    "edges",
)
COUNT_LIMITS = (
    MAX_FRAMES,
    MAX_SPANS,
    MAX_SITES,
    MAX_RECORDS,
    MAX_CAMERA_COMPONENTS,
    MAX_VIF_DESTINATION_EXTENTS,
    MAX_INL_ROWS,
    MAX_VIF_ROWS,
    MAX_CAMERA_SAMPLES,
    MAX_GS_STATES,
    MAX_DRAWS,
    MAX_EDGES,
)
PRIMITIVE_NAMES = (
    "point",
    "line",
    "line_strip",
    "triangle",
    "triangle_strip",
    "triangle_fan",
    "sprite",
)
PRIMITIVE_INDEX_COUNTS = (1, 2, 2, 3, 3, 3, 2)
TEXTURE_KINDS = ("none", "stq", "uv")
DRAW_DISPOSITIONS = ("submitted", "skipped_by_gs_state")
VIF_MODES = ("normal", "offset", "difference")
VIF_CYCLE_CLASSES = ("contiguous", "fill", "skip")
PRIVATE_REPORT_TABLE_NAMES = (
    "sites",
    "records",
    "inl_rows",
    "vif_rows",
    "camera_samples",
    "draws",
    "edges",
)

FIXED_HEADER_BYTES = len(PART_MAGIC) + 4 + 32 + len(COUNT_NAMES) * 4
FRAME_BYTES = 4
SPAN_BYTES = 4
SITE_BYTES = 12
RECORD_BYTES = 12
CAMERA_COMPONENT_BYTES = 4
VIF_DESTINATION_EXTENT_BYTES = 4
INL_ROW_BYTES = 28
VIF_ROW_BYTES = 50
CAMERA_SAMPLE_BYTES = 12
GS_STATE_BYTES = 4
OPTIONAL_RANGE_BYTES = 17
EXTREMA_BYTES = 1 + 6 * OPTIONAL_RANGE_BYTES
# OmegaSceneTrace.cpp reserves a conservative 196 bytes per draw in its
# worst-case whole-fragment bound.  SerializeModelLocked emits exactly 188:
# 3*u32 + 1*u8 + 2*u64 + 7*u64 + (1*u8 + 6*(1*u8 + 2*f64)).
DRAW_BYTES = 12 + 1 + 16 + len(PRIMITIVE_NAMES) * 8 + EXTREMA_BYTES
EDGE_BYTES = 8
ROW_WIDTHS = (
    FRAME_BYTES,
    SPAN_BYTES,
    SITE_BYTES,
    RECORD_BYTES,
    CAMERA_COMPONENT_BYTES,
    VIF_DESTINATION_EXTENT_BYTES,
    INL_ROW_BYTES,
    VIF_ROW_BYTES,
    CAMERA_SAMPLE_BYTES,
    GS_STATE_BYTES,
    DRAW_BYTES,
    EDGE_BYTES,
)


class ScenePartValidationError(ValueError):
    """A private scene fragment violates its fixed producer contract."""


class PrivateArgumentParser(argparse.ArgumentParser):
    """Argument parser which never reflects private arguments to stderr."""

    def error(self, message: str) -> None:
        del message
        raise ScenePartValidationError("private scene validator arguments are invalid")


class Reader:
    def __init__(self, raw: bytes) -> None:
        self.raw = raw
        self.cursor = 0

    def take(self, size: int) -> bytes:
        if size < 0 or size > len(self.raw) - self.cursor:
            raise ScenePartValidationError("truncated private scene fragment")
        end = self.cursor + size
        value = self.raw[self.cursor : end]
        self.cursor = end
        return value

    def u8(self) -> int:
        return self.take(1)[0]

    def u32(self) -> int:
        return struct.unpack("<I", self.take(4))[0]

    def u64(self) -> int:
        return struct.unpack("<Q", self.take(8))[0]


def _known_id(value: int, count: int) -> bool:
    return 1 <= value <= count


def _require_dense_ids(rows: Sequence[dict[str, object]], label: str) -> None:
    for index, row in enumerate(rows, 1):
        if row["id"] != index:
            raise ScenePartValidationError(f"{label} ids are not dense")


def _decode_float32(bits: int) -> float:
    value = struct.unpack("<f", struct.pack("<I", bits))[0]
    if not math.isfinite(value):
        raise ScenePartValidationError("camera sample is non-finite")
    if value == 0.0 and bits != 0:
        raise ScenePartValidationError("camera zero is not canonical")
    return value


def _decode_float64(bits: int) -> float:
    value = struct.unpack("<d", struct.pack("<Q", bits))[0]
    if not math.isfinite(value):
        raise ScenePartValidationError("draw range is non-finite")
    if value == 0.0 and bits != 0:
        raise ScenePartValidationError("draw zero is not canonical")
    return value


def _read_optional_range(reader: Reader) -> dict[str, object]:
    present = reader.u8()
    if present not in (0, 1):
        raise ScenePartValidationError("draw range presence is invalid")
    minimum_bits = reader.u64()
    maximum_bits = reader.u64()
    if not present:
        if minimum_bits != 0 or maximum_bits != 0:
            raise ScenePartValidationError("absent draw range retained values")
        return {"present": False}
    minimum = _decode_float64(minimum_bits)
    maximum = _decode_float64(maximum_bits)
    if minimum > maximum:
        raise ScenePartValidationError("draw range is reversed")
    return {"present": True, "minimum": minimum, "maximum": maximum}


def _read_extrema(reader: Reader) -> dict[str, object]:
    texture_kind = reader.u8()
    if texture_kind >= len(TEXTURE_KINDS):
        raise ScenePartValidationError("draw texture-coordinate kind is invalid")
    ranges = {
        "x": _read_optional_range(reader),
        "y": _read_optional_range(reader),
        "depth": _read_optional_range(reader),
        "texture_first": _read_optional_range(reader),
        "texture_second": _read_optional_range(reader),
        "texture_q": _read_optional_range(reader),
    }
    if not all(bool(ranges[name]["present"]) for name in ("x", "y", "depth")):
        raise ScenePartValidationError("producer draw lacks spatial extrema")
    texture_presence = tuple(
        bool(ranges[name]["present"])
        for name in ("texture_first", "texture_second", "texture_q")
    )
    expected_presence = ((False, False, False), (True, True, True), (True, True, False))
    if texture_presence != expected_presence[texture_kind]:
        raise ScenePartValidationError("draw texture extrema disagree with their kind")
    return {"texture_kind": TEXTURE_KINDS[texture_kind], **ranges}


def _expected_size(counts: Sequence[int]) -> int:
    total = FIXED_HEADER_BYTES
    for count, width in zip(counts, ROW_WIDTHS, strict=True):
        total += count * width
        if total > MAX_PART_BYTES:
            raise ScenePartValidationError("declared scene tables exceed the byte ceiling")
    return total


def parse_part(
    raw: bytes,
    *,
    expected_runtime_config_digest: bytes | None = None,
    expected_frames: int | None = None,
) -> dict[str, object]:
    """Parse and reconcile one fixed v1 private scene fragment."""

    if not raw or len(raw) > MAX_PART_BYTES:
        raise ScenePartValidationError("private scene fragment size is outside its bound")
    reader = Reader(raw)
    if reader.take(len(PART_MAGIC)) != PART_MAGIC:
        raise ScenePartValidationError("private scene fragment magic mismatch")
    if reader.u32() != PART_VERSION:
        raise ScenePartValidationError("private scene fragment version mismatch")
    runtime_config_digest = reader.take(32)
    if not any(runtime_config_digest):
        raise ScenePartValidationError("runtime/config digest must not be zero")
    if (
        expected_runtime_config_digest is not None
        and runtime_config_digest != expected_runtime_config_digest
    ):
        raise ScenePartValidationError("runtime/config digest does not match")

    counts = tuple(reader.u32() for _ in COUNT_NAMES)
    for name, count, limit in zip(COUNT_NAMES, counts, COUNT_LIMITS, strict=True):
        if count > limit:
            raise ScenePartValidationError(f"{name} count exceeds its ceiling")
    if counts[0] == 0 or counts[1] == 0 or counts[2] == 0:
        raise ScenePartValidationError("required configured scene tables are empty")
    if expected_frames is not None:
        if expected_frames < 1 or expected_frames > MAX_FRAMES:
            raise ScenePartValidationError("expected frame count is invalid")
        if counts[0] != expected_frames:
            raise ScenePartValidationError("captured frame count does not match")
    if _expected_size(counts) != len(raw):
        raise ScenePartValidationError("private scene fragment byte reconciliation failed")
    count_map = dict(zip(COUNT_NAMES, counts, strict=True))

    frames = [{"id": reader.u32()} for _ in range(count_map["frames"])]
    spans = [{"id": reader.u32()} for _ in range(count_map["spans"])]
    sites = [
        {
            "id": reader.u32(),
            "span": reader.u32(),
            "access_width_bytes": reader.u32(),
        }
        for _ in range(count_map["sites"])
    ]
    records = [
        {"id": reader.u32(), "span": reader.u32(), "byte_size": reader.u32()}
        for _ in range(count_map["records"])
    ]
    camera_components = [
        {"id": reader.u32()} for _ in range(count_map["camera_components"])
    ]
    vif_destination_extents = [
        {"id": reader.u32()} for _ in range(count_map["vif_destination_extents"])
    ]
    inl_rows = [
        {
            "frame": reader.u32(),
            "site": reader.u32(),
            "record": reader.u32(),
            "record_byte_offset": reader.u32(),
            "access_width_bytes": reader.u32(),
            "occurrences": reader.u64(),
        }
        for _ in range(count_map["inl_rows"])
    ]
    vif_rows = []
    for _ in range(count_map["vif_rows"]):
        row = {
            "frame": reader.u32(),
            "record": reader.u32(),
            "source_relative_byte_offset": reader.u32(),
            "source_word_count": reader.u32(),
            "remaining_output_element_count_before": reader.u32(),
            "buffered_prefix_bytes": reader.u32(),
            "destination_extent": reader.u32(),
            "mode": reader.u8(),
            "cycle_cl": reader.u32(),
            "cycle_wl": reader.u32(),
            "cycle_class": reader.u8(),
            "components_per_element": reader.u8(),
            "bits_per_component": reader.u8(),
            "masked": reader.u8(),
            "unsigned_values": reader.u8(),
            "occurrences": reader.u64(),
        }
        vif_rows.append(row)
    camera_samples = [
        {
            "frame": reader.u32(),
            "component": reader.u32(),
            "value": _decode_float32(reader.u32()),
        }
        for _ in range(count_map["camera_samples"])
    ]
    gs_states = [{"id": reader.u32()} for _ in range(count_map["gs_states"])]
    draws = []
    for _ in range(count_map["draws"]):
        draw = {
            "id": reader.u32(),
            "frame": reader.u32(),
            "state": reader.u32(),
            "disposition": reader.u8(),
            "index_count": reader.u64(),
            "unique_referenced_vertex_count": reader.u64(),
            "primitive_counts": tuple(
                reader.u64() for _ in range(len(PRIMITIVE_NAMES))
            ),
            "extrema": _read_extrema(reader),
        }
        draws.append(draw)
    edges = [
        {"record": reader.u32(), "draw": reader.u32()}
        for _ in range(count_map["edges"])
    ]
    if reader.cursor != len(raw):
        raise ScenePartValidationError("private scene fragment has trailing bytes")

    for rows, label in (
        (frames, "frame"),
        (spans, "span"),
        (sites, "site"),
        (records, "record"),
        (camera_components, "camera-component"),
        (vif_destination_extents, "VIF-destination"),
        (gs_states, "GS-state"),
        (draws, "draw"),
    ):
        _require_dense_ids(rows, label)

    for site in sites:
        if not _known_id(int(site["span"]), count_map["spans"]) or int(
            site["access_width_bytes"]
        ) not in (1, 2, 4, 8, 16):
            raise ScenePartValidationError("site descriptor is invalid")
    for record in records:
        if (
            not _known_id(int(record["span"]), count_map["spans"])
            or int(record["byte_size"]) == 0
            or int(record["byte_size"]) % 4 != 0
        ):
            raise ScenePartValidationError("record descriptor is invalid")

    inl_keys: set[tuple[int, int, int, int]] = set()
    for row in inl_rows:
        frame = int(row["frame"])
        site_id = int(row["site"])
        record_id = int(row["record"])
        offset = int(row["record_byte_offset"])
        width = int(row["access_width_bytes"])
        occurrences = int(row["occurrences"])
        if (
            not _known_id(frame, count_map["frames"])
            or not _known_id(site_id, count_map["sites"])
            or not _known_id(record_id, count_map["records"])
            or occurrences == 0
        ):
            raise ScenePartValidationError("INL observation row is invalid")
        site = sites[site_id - 1]
        record = records[record_id - 1]
        if (
            site["span"] != record["span"]
            or width != site["access_width_bytes"]
            or offset > int(record["byte_size"])
            or width > int(record["byte_size"]) - offset
        ):
            raise ScenePartValidationError("INL observation does not reconcile")
        key = (frame, site_id, record_id, offset)
        if key in inl_keys:
            raise ScenePartValidationError("duplicate INL observation row")
        inl_keys.add(key)

    vif_keys: set[tuple[object, ...]] = set()
    referenced_vif_extents: set[int] = set()
    for row in vif_rows:
        frame = int(row["frame"])
        record = int(row["record"])
        destination_extent = int(row["destination_extent"])
        source_word_count = int(row["source_word_count"])
        remaining = int(row["remaining_output_element_count_before"])
        prefix = int(row["buffered_prefix_bytes"])
        mode = int(row["mode"])
        cycle_cl = int(row["cycle_cl"])
        cycle_wl = int(row["cycle_wl"])
        cycle_class = int(row["cycle_class"])
        components = int(row["components_per_element"])
        bits = int(row["bits_per_component"])
        occurrences = int(row["occurrences"])
        source_offset = int(row["source_relative_byte_offset"])
        source_byte_count = source_word_count * 4 + prefix
        # Vif_Unpack normalizes raw WL zero to 256 for its fill predicate;
        # OmegaSceneTrace then chooses fill, skip, or contiguous in that order.
        normalized_cycle_wl = cycle_wl if cycle_wl else 256
        expected_cycle_class = (
            1
            if cycle_cl < normalized_cycle_wl
            else (2 if cycle_wl < cycle_cl else 0)
        )
        if (
            not _known_id(frame, count_map["frames"])
            or not _known_id(record, count_map["records"])
            or not _known_id(
                destination_extent, count_map["vif_destination_extents"]
            )
            or source_word_count == 0
            or remaining < 1
            or remaining > 256
            or prefix > 15
            or mode >= len(VIF_MODES)
            or cycle_cl > 256
            or cycle_wl > 256
            or cycle_class >= len(VIF_CYCLE_CLASSES)
            or cycle_class != expected_cycle_class
            or components < 1
            or components > 4
            or bits not in (5, 8, 16, 32)
            or (bits == 5 and components != 4)
            or int(row["masked"]) not in (0, 1)
            or int(row["unsigned_values"]) not in (0, 1)
            or occurrences == 0
            or source_byte_count > 0xFFFFFFFF
            or source_offset > 0xFFFFFFFF - source_byte_count
        ):
            raise ScenePartValidationError("VIF observation row is invalid")
        key = tuple(row[name] for name in row if name != "occurrences")
        if key in vif_keys:
            raise ScenePartValidationError("duplicate VIF observation row")
        vif_keys.add(key)
        referenced_vif_extents.add(destination_extent)
        row["mode"] = VIF_MODES[mode]
        row["cycle_class"] = VIF_CYCLE_CLASSES[cycle_class]
        row["masked"] = bool(row["masked"])
        row["unsigned_values"] = bool(row["unsigned_values"])
    if referenced_vif_extents != set(
        range(1, count_map["vif_destination_extents"] + 1)
    ):
        raise ScenePartValidationError("VIF destination extents do not reconcile")

    camera_keys: set[tuple[int, int]] = set()
    for sample in camera_samples:
        frame = int(sample["frame"])
        component = int(sample["component"])
        if not _known_id(frame, count_map["frames"]) or not _known_id(
            component, count_map["camera_components"]
        ):
            raise ScenePartValidationError("camera sample identity is invalid")
        key = (frame, component)
        if key in camera_keys:
            raise ScenePartValidationError("duplicate camera sample")
        camera_keys.add(key)

    previous_frame = 0
    referenced_states: set[int] = set()
    for draw in draws:
        frame = int(draw["frame"])
        state = int(draw["state"])
        disposition = int(draw["disposition"])
        index_count = int(draw["index_count"])
        unique_vertices = int(draw["unique_referenced_vertex_count"])
        primitive_counts = tuple(int(value) for value in draw["primitive_counts"])
        expected_indices = sum(
            count * width
            for count, width in zip(
                primitive_counts, PRIMITIVE_INDEX_COUNTS, strict=True
            )
        )
        if (
            not _known_id(frame, count_map["frames"])
            or frame < previous_frame
            or not _known_id(state, count_map["gs_states"])
            or disposition >= len(DRAW_DISPOSITIONS)
            or index_count == 0
            or expected_indices != index_count
            or unique_vertices == 0
            or unique_vertices > index_count
        ):
            raise ScenePartValidationError("draw summary is invalid")
        previous_frame = frame
        referenced_states.add(state)
        draw["disposition"] = DRAW_DISPOSITIONS[disposition]
        draw["primitive_counts"] = {
            name: primitive_counts[index]
            for index, name in enumerate(PRIMITIVE_NAMES)
        }
    if referenced_states != set(range(1, count_map["gs_states"] + 1)):
        raise ScenePartValidationError("GS-state descriptors do not reconcile")

    edge_keys: set[tuple[int, int]] = set()
    previous_draw = 0
    for edge in edges:
        record = int(edge["record"])
        draw = int(edge["draw"])
        key = (record, draw)
        if (
            not _known_id(record, count_map["records"])
            or not _known_id(draw, count_map["draws"])
            or draw < previous_draw
            or key in edge_keys
        ):
            raise ScenePartValidationError("membership edge is invalid")
        edge_keys.add(key)
        previous_draw = draw

    return {
        "schema": "omega-scene-private-part-v1",
        "runtime_config_digest": runtime_config_digest,
        "counts": count_map,
        "frames": frames,
        "spans": spans,
        "sites": sites,
        "records": records,
        "camera_components": camera_components,
        "vif_destination_extents": vif_destination_extents,
        "inl_rows": inl_rows,
        "vif_rows": vif_rows,
        "camera_samples": camera_samples,
        "gs_states": gs_states,
        "draws": draws,
        "edges": edges,
    }


def encode_private_report(
    part: dict[str, object],
    maximum_rows: int,
    maximum_bytes: int = MAX_REPORT_BYTES,
) -> bytes:
    """Encode bounded private detail without payload bytes or private source keys."""

    if maximum_rows < 0 or maximum_rows > MAX_REPORT_ROWS:
        raise ScenePartValidationError("private report row limit is invalid")
    if maximum_bytes < 1 or maximum_bytes > MAX_REPORT_BYTES:
        raise ScenePartValidationError("private report byte limit is invalid")
    tables: dict[str, object] = {}
    omitted: dict[str, int] = {}
    remaining_rows = maximum_rows
    for name in PRIVATE_REPORT_TABLE_NAMES:
        rows = part[name]
        if not isinstance(rows, list):
            raise ScenePartValidationError("internal private scene table mismatch")
        retained_rows = min(len(rows), remaining_rows)
        tables[name] = rows[:retained_rows]
        omitted[name] = len(rows) - retained_rows
        remaining_rows -= retained_rows
    document = {
        "schema": "omega-scene-private-report-v1",
        "digest_label": "runtime_config_consistency_only_not_authentication",
        "runtime_config_digest": bytes(part["runtime_config_digest"]).hex(),
        "counts": part["counts"],
        "tables": tables,
        "omitted_rows": omitted,
        "semantic_notice": (
            "anonymous correlations do not establish visibility, occlusion, "
            "ownership, or retail semantic roles"
        ),
    }
    try:
        encoder = json.JSONEncoder(
            ensure_ascii=True,
            allow_nan=False,
            separators=(",", ":"),
            sort_keys=True,
        )
        output = bytearray()
        for text in encoder.iterencode(document):
            chunk = text.encode("ascii")
            if len(output) + len(chunk) + 1 > maximum_bytes:
                raise ScenePartValidationError(
                    "private report exceeds its byte limit"
                )
            output.extend(chunk)
        output.extend(b"\n")
        return bytes(output)
    except (TypeError, ValueError) as error:
        raise ScenePartValidationError("private report encoding failed") from error


def _close_windows_handle(handle: int) -> None:
    import ctypes
    from ctypes import wintypes

    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    close_handle = kernel32.CloseHandle
    close_handle.argtypes = (wintypes.HANDLE,)
    close_handle.restype = wintypes.BOOL
    if not close_handle(wintypes.HANDLE(handle)):
        error_code = ctypes.get_last_error()
        raise OSError(error_code, "raw inherited file handle close failed")


def _take_inherited_handle(environment_name: str, flags: int) -> int:
    if os.name != "nt":
        raise OSError("inherited file handles require Windows")
    value = os.environ.pop(environment_name, "")
    if not value.isascii() or not value.isdecimal() or value.startswith("0"):
        raise OSError("inherited file handle is malformed")
    maximum_handle = (1 << (8 * struct.calcsize("P"))) - 1
    if len(value) > len(str(maximum_handle)):
        raise OSError("inherited file handle is outside the host range")
    try:
        handle = int(value, 10)
    except (OverflowError, ValueError) as error:
        raise OSError("inherited file handle is malformed") from error
    if handle <= 0 or handle > maximum_handle:
        raise OSError("inherited file handle is outside the host range")
    import msvcrt

    if hasattr(os, "O_BINARY"):
        flags |= os.O_BINARY
    try:
        os.set_handle_inheritable(handle, False)
        descriptor = msvcrt.open_osfhandle(handle, flags)
        if descriptor < 0:
            raise OSError("inherited file handle adoption failed")
        return descriptor
    except (OSError, OverflowError, ValueError) as error:
        try:
            _close_windows_handle(handle)
        except OSError as close_error:
            raise OSError(
                "inherited file handle adoption and close failed"
            ) from close_error
        raise OSError("inherited file handle adoption failed") from error


def _close_unconsumed_inherited_handle(environment_name: str, flags: int) -> bool:
    if environment_name not in os.environ:
        return True
    try:
        descriptor = _take_inherited_handle(environment_name, flags)
    except OSError:
        os.environ.pop(environment_name, None)
        return False
    try:
        os.close(descriptor)
    except OSError:
        return False
    return True


def _read_inherited_input() -> bytes:
    descriptor = _take_inherited_handle(INPUT_HANDLE_ENV, os.O_RDONLY)
    try:
        length = os.fstat(descriptor).st_size
        if length <= 0 or length > MAX_PART_BYTES:
            raise ScenePartValidationError("inherited input size is outside its bound")
        if os.lseek(descriptor, 0, os.SEEK_SET) != 0:
            raise OSError("inherited input seek failed")
        chunks: list[bytes] = []
        remaining = length
        while remaining:
            chunk = os.read(descriptor, min(64 * 1024, remaining))
            if not chunk:
                raise ScenePartValidationError("inherited input was truncated")
            chunks.append(chunk)
            remaining -= len(chunk)
        if os.read(descriptor, 1):
            raise ScenePartValidationError("inherited input grew during its read")
        return b"".join(chunks)
    finally:
        os.close(descriptor)


def _write_inherited_report(raw: bytes, maximum_bytes: int) -> None:
    descriptor = _take_inherited_handle(REPORT_HANDLE_ENV, os.O_WRONLY)
    publication_started = False
    try:
        if not raw or len(raw) > maximum_bytes:
            raise ScenePartValidationError("private report exceeds its byte limit")
        if (
            os.fstat(descriptor).st_size != 0
            or os.lseek(descriptor, 0, os.SEEK_CUR) != 0
        ):
            raise OSError("inherited private report did not begin empty")
        view = memoryview(raw)
        offset = 0
        while offset < len(view):
            publication_started = True
            written = os.write(descriptor, view[offset:])
            if written <= 0:
                raise OSError("private report write made no progress")
            offset += written
        os.fsync(descriptor)
    except (OSError, ScenePartValidationError) as error:
        if publication_started:
            try:
                os.lseek(descriptor, 0, os.SEEK_SET)
                os.ftruncate(descriptor, 0)
                os.fsync(descriptor)
            except OSError as rollback_error:
                raise OSError(
                    "private report write failed and incomplete output may remain"
                ) from rollback_error
        raise
    finally:
        os.close(descriptor)


def _parse_digest(text: str) -> bytes:
    if (
        len(text) != 64
        or not text.isascii()
        or any(character not in "0123456789abcdefABCDEF" for character in text)
    ):
        raise ScenePartValidationError("expected runtime/config digest is invalid")
    value = bytes.fromhex(text)
    if not any(value):
        raise ScenePartValidationError("expected runtime/config digest is invalid")
    return value


def main(argv: Sequence[str] | None = None) -> int:
    parser = PrivateArgumentParser(add_help=False)
    parser.add_argument("--part-inherited-handle", action="store_true")
    parser.add_argument("--private-report-inherited-handle", action="store_true")
    parser.add_argument("--runtime-config-digest")
    parser.add_argument("--expected-frames", type=int)
    parser.add_argument("--max-private-report-rows", type=int, default=DEFAULT_REPORT_ROWS)
    parser.add_argument(
        "--max-private-report-bytes", type=int, default=DEFAULT_REPORT_BYTES
    )
    success = False
    try:
        args = parser.parse_args(list(sys.argv[1:] if argv is None else argv))
        if (
            not args.part_inherited_handle
            or args.runtime_config_digest is None
            or args.expected_frames is None
        ):
            raise ScenePartValidationError(
                "the inherited scene-part validation identity is incomplete"
            )
        if not 0 <= args.max_private_report_rows <= MAX_REPORT_ROWS:
            raise ScenePartValidationError("private report row limit is invalid")
        if not 1 <= args.max_private_report_bytes <= MAX_REPORT_BYTES:
            raise ScenePartValidationError("private report byte limit is invalid")
        report_requested = bool(args.private_report_inherited_handle)
        if report_requested != (REPORT_HANDLE_ENV in os.environ):
            raise ScenePartValidationError("private report handle mode is inconsistent")
        part = parse_part(
            _read_inherited_input(),
            expected_runtime_config_digest=_parse_digest(args.runtime_config_digest),
            expected_frames=args.expected_frames,
        )
        if report_requested:
            _write_inherited_report(
                encode_private_report(
                    part,
                    args.max_private_report_rows,
                    args.max_private_report_bytes,
                ),
                args.max_private_report_bytes,
            )
        success = True
    except (
        OSError,
        OverflowError,
        ScenePartValidationError,
        TypeError,
        ValueError,
    ):
        pass
    finally:
        handles_closed = _close_unconsumed_inherited_handle(
            INPUT_HANDLE_ENV, os.O_RDONLY
        )
        handles_closed = (
            _close_unconsumed_inherited_handle(REPORT_HANDLE_ENV, os.O_WRONLY)
            and handles_closed
        )
        success = success and handles_closed
    if not success:
        print("Private scene trace fragment validation failed.", file=sys.stderr)
        return 1
    if args.private_report_inherited_handle:
        print("Private scene trace fragment and requested private report are valid.")
    else:
        print("Private scene trace fragment is structurally valid.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
