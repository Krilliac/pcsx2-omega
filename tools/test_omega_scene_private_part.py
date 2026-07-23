#!/usr/bin/env python3
"""Synthetic tests for the strict private Omega scene fragment validator."""

from __future__ import annotations

import contextlib
import copy
import importlib.util
import io
import json
import math
import os
import struct
import tempfile
import unittest
from unittest import mock
from pathlib import Path


def _load_validator():
    path = Path(__file__).resolve().with_name("validate_omega_scene_private_part.py")
    specification = importlib.util.spec_from_file_location(
        "validate_omega_scene_private_part", path
    )
    if specification is None or specification.loader is None:
        raise RuntimeError("private scene validator could not be loaded")
    module = importlib.util.module_from_spec(specification)
    specification.loader.exec_module(module)
    return module


validator = _load_validator()


DIGEST = bytes(range(1, 33))


def _optional_range(present: bool, minimum: float = 0.0, maximum: float = 0.0) -> bytes:
    if not present:
        minimum = 0.0
        maximum = 0.0
    return struct.pack("<Bdd", int(present), minimum, maximum)


def _extrema(kind: int = 2, *, invalid_q: bool = False) -> bytes:
    result = bytearray(struct.pack("<B", kind))
    result.extend(_optional_range(True, 1.0, 4.0))
    result.extend(_optional_range(True, 2.0, 5.0))
    result.extend(_optional_range(True, 3.0, 6.0))
    if kind == 0:
        presence = (False, False, False)
    elif kind == 1:
        presence = (True, True, True)
    else:
        presence = (True, True, invalid_q)
    for index, present in enumerate(presence):
        result.extend(_optional_range(present, float(index), float(index + 1)))
    return bytes(result)


def _tables() -> dict[str, list[object]]:
    return {
        "frames": [1, 2],
        "spans": [1],
        "sites": [(1, 1, 4)],
        "records": [(1, 1, 16)],
        "camera_components": [1],
        "vif_destination_extents": [1],
        "inl_rows": [(1, 1, 1, 0, 4, 2)],
        "vif_rows": [
            (
                1,  # frame
                1,  # record
                0,  # source-relative byte offset
                1,  # source word count
                1,  # remaining output elements
                0,  # buffered prefix bytes
                1,  # destination extent
                0,  # mode
                1,  # CL
                1,  # WL
                0,  # cycle class
                4,  # components
                32,  # bits
                0,  # masked
                0,  # unsigned
                1,  # occurrences
            )
        ],
        "camera_samples": [(1, 1, 1.25)],
        "gs_states": [1],
        "draws": [
            {
                "id": 1,
                "frame": 1,
                "state": 1,
                "disposition": 0,
                "index_count": 3,
                "unique_vertices": 3,
                "primitive_counts": (0, 0, 0, 1, 0, 0, 0),
                "extrema": _extrema(),
            }
        ],
        "edges": [(1, 1)],
    }


def _encode(tables: dict[str, list[object]], digest: bytes = DIGEST) -> bytes:
    output = bytearray(validator.PART_MAGIC)
    output.extend(struct.pack("<I", validator.PART_VERSION))
    output.extend(digest)
    for name in validator.COUNT_NAMES:
        output.extend(struct.pack("<I", len(tables[name])))
    for value in tables["frames"]:
        output.extend(struct.pack("<I", value))
    for value in tables["spans"]:
        output.extend(struct.pack("<I", value))
    for row in tables["sites"]:
        output.extend(struct.pack("<III", *row))
    for row in tables["records"]:
        output.extend(struct.pack("<III", *row))
    for value in tables["camera_components"]:
        output.extend(struct.pack("<I", value))
    for value in tables["vif_destination_extents"]:
        output.extend(struct.pack("<I", value))
    for row in tables["inl_rows"]:
        output.extend(struct.pack("<IIIIIQ", *row))
    for row in tables["vif_rows"]:
        output.extend(struct.pack("<IIIIIIIBIIBBBBBQ", *row))
    for frame, component, value in tables["camera_samples"]:
        output.extend(struct.pack("<IIf", frame, component, value))
    for value in tables["gs_states"]:
        output.extend(struct.pack("<I", value))
    for row in tables["draws"]:
        output.extend(
            struct.pack(
                "<IIIBQQ",
                row["id"],
                row["frame"],
                row["state"],
                row["disposition"],
                row["index_count"],
                row["unique_vertices"],
            )
        )
        output.extend(struct.pack("<7Q", *row["primitive_counts"]))
        output.extend(row["extrema"])
    for row in tables["edges"]:
        output.extend(struct.pack("<II", *row))
    return bytes(output)


def _call_main(
    raw: bytes,
    *,
    report: bool = False,
    report_rows: int = validator.DEFAULT_REPORT_ROWS,
    report_bytes: int = validator.DEFAULT_REPORT_BYTES,
) -> tuple[int, str, str, bytes]:
    if os.name != "nt":
        raise unittest.SkipTest("inherited handle tests require Windows")
    import msvcrt

    with tempfile.TemporaryDirectory() as temporary:
        root = Path(temporary)
        input_path = root / "part.bin"
        report_path = root / "report.json"
        input_path.write_bytes(raw)
        input_descriptor = os.open(input_path, os.O_RDONLY | getattr(os, "O_BINARY", 0))
        input_handle = msvcrt.get_osfhandle(input_descriptor)
        os.set_handle_inheritable(input_handle, True)
        os.environ[validator.INPUT_HANDLE_ENV] = str(input_handle)
        report_descriptor = -1
        if report:
            report_descriptor = os.open(
                report_path,
                os.O_WRONLY
                | os.O_CREAT
                | os.O_EXCL
                | getattr(os, "O_BINARY", 0),
            )
            report_handle = msvcrt.get_osfhandle(report_descriptor)
            os.set_handle_inheritable(report_handle, True)
            os.environ[validator.REPORT_HANDLE_ENV] = str(report_handle)
        arguments = [
            "--part-inherited-handle",
            "--runtime-config-digest",
            DIGEST.hex(),
            "--expected-frames",
            "2",
            "--max-private-report-rows",
            str(report_rows),
            "--max-private-report-bytes",
            str(report_bytes),
        ]
        if report:
            arguments.append("--private-report-inherited-handle")
        stdout = io.StringIO()
        stderr = io.StringIO()
        try:
            with contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr):
                result = validator.main(arguments)
            # The validator adopts and closes both OS handles.
            input_descriptor = -1
            if report:
                report_descriptor = -1
            report_raw = report_path.read_bytes() if report_path.exists() else b""
            return result, stdout.getvalue(), stderr.getvalue(), report_raw
        finally:
            os.environ.pop(validator.INPUT_HANDLE_ENV, None)
            os.environ.pop(validator.REPORT_HANDLE_ENV, None)
            if input_descriptor >= 0:
                os.close(input_descriptor)
            if report_descriptor >= 0:
                os.close(report_descriptor)


class ScenePartTests(unittest.TestCase):
    def test_valid_part_and_deterministic_private_report(self) -> None:
        raw = _encode(_tables())
        parsed = validator.parse_part(
            raw,
            expected_runtime_config_digest=DIGEST,
            expected_frames=2,
        )
        self.assertEqual(validator.FIXED_HEADER_BYTES, 100)
        self.assertEqual(validator.DRAW_BYTES, 188)
        self.assertEqual(
            len(raw),
            validator._expected_size(
                tuple(len(_tables()[name]) for name in validator.COUNT_NAMES)
            ),
        )
        self.assertEqual(parsed["counts"]["draws"], 1)
        self.assertEqual(parsed["draws"][0]["disposition"], "submitted")
        self.assertEqual(parsed["draws"][0]["extrema"]["texture_kind"], "uv")
        first = validator.encode_private_report(parsed, 32)
        second = validator.encode_private_report(parsed, 32)
        self.assertEqual(first, second)
        report = json.loads(first)
        self.assertEqual(report["schema"], "omega-scene-private-report-v1")
        self.assertEqual(report["omitted_rows"]["draws"], 0)
        self.assertNotIn(validator.PART_MAGIC, first)

    def test_private_report_marks_every_omitted_row(self) -> None:
        parsed = validator.parse_part(_encode(_tables()))
        report = json.loads(validator.encode_private_report(parsed, 0))
        self.assertEqual(report["tables"]["draws"], [])
        self.assertEqual(report["omitted_rows"]["draws"], 1)
        self.assertEqual(report["omitted_rows"]["edges"], 1)

    def test_private_report_row_limit_is_one_total_fixed_order_budget(self) -> None:
        parsed = validator.parse_part(_encode(_tables()))
        report = json.loads(validator.encode_private_report(parsed, 3))
        retained_rows = sum(
            len(report["tables"][name])
            for name in validator.PRIVATE_REPORT_TABLE_NAMES
        )
        self.assertEqual(retained_rows, 3)
        self.assertEqual(len(report["tables"]["sites"]), 1)
        self.assertEqual(len(report["tables"]["records"]), 1)
        self.assertEqual(len(report["tables"]["inl_rows"]), 1)
        self.assertEqual(report["tables"]["vif_rows"], [])
        self.assertEqual(report["omitted_rows"]["vif_rows"], 1)
        self.assertEqual(report["omitted_rows"]["edges"], 1)

    def test_fixed_header_and_byte_reconciliation_fail_closed(self) -> None:
        valid = _encode(_tables())
        candidates = {
            "empty": b"",
            "truncated": valid[:-1],
            "trailing": valid + b"\0",
            "bad_magic": b"X" + valid[1:],
            "bad_version": valid[:16] + struct.pack("<I", 2) + valid[20:],
            "zero_digest": valid[:20] + bytes(32) + valid[52:],
            "wrong_digest": valid,
        }
        for name, raw in candidates.items():
            with self.subTest(name=name), self.assertRaises(
                validator.ScenePartValidationError
            ):
                validator.parse_part(
                    raw,
                    expected_runtime_config_digest=(
                        bytes([0xAA]) * 32 if name == "wrong_digest" else DIGEST
                    ),
                    expected_frames=2,
                )

    def test_every_count_ceiling_is_checked_before_table_parsing(self) -> None:
        valid = _encode(_tables())
        for index, (name, limit) in enumerate(
            zip(validator.COUNT_NAMES, validator.COUNT_LIMITS, strict=True)
        ):
            raw = bytearray(valid)
            offset = 52 + index * 4
            raw[offset : offset + 4] = struct.pack("<I", limit + 1)
            with self.subTest(name=name), self.assertRaises(
                validator.ScenePartValidationError
            ):
                validator.parse_part(bytes(raw))

    def test_every_count_ceiling_accepts_the_exact_boundary_value(self) -> None:
        # Companion to the test above: a declared count equal to (not one past)
        # a table's ceiling must never be rejected by that table's own ceiling
        # check ("{name} count exceeds its ceiling"). The fixture still only
        # carries 1-2 real rows per table, so parsing the declared boundary
        # count legitimately fails later (byte reconciliation, or the frame
        # count mismatch for the frames table specifically) -- that failure is
        # expected and is not what this test is about. What must never happen
        # is the ceiling check itself firing for a value that is <= its limit.
        valid = _encode(_tables())
        for index, (name, limit) in enumerate(
            zip(validator.COUNT_NAMES, validator.COUNT_LIMITS, strict=True)
        ):
            raw = bytearray(valid)
            offset = 52 + index * 4
            raw[offset : offset + 4] = struct.pack("<I", limit)
            with self.subTest(name=name):
                try:
                    validator.parse_part(bytes(raw))
                except validator.ScenePartValidationError as error:
                    self.assertNotIn(
                        "count exceeds its ceiling",
                        str(error),
                        f"{name}'s ceiling check rejected its own boundary value {limit}",
                    )

    def test_output_byte_ceiling_is_strictly_greater_than(self) -> None:
        # MAX_PART_BYTES itself must accept a fragment of exactly that size
        # (rejecting only later, for an unrelated structural reason) and
        # reject only a fragment one byte past it, with a distinguishable
        # message either way.
        with self.assertRaises(validator.ScenePartValidationError) as over_limit:
            validator.parse_part(b"\x00" * (validator.MAX_PART_BYTES + 1))
        self.assertIn("size is outside its bound", str(over_limit.exception))

        try:
            validator.parse_part(b"\x00" * validator.MAX_PART_BYTES)
        except validator.ScenePartValidationError as error:
            self.assertNotIn(
                "size is outside its bound",
                str(error),
                "the byte-size ceiling rejected an exactly-at-limit fragment",
            )

        with self.assertRaises(validator.ScenePartValidationError) as empty:
            validator.parse_part(b"")
        self.assertIn("size is outside its bound", str(empty.exception))

    def test_descriptor_and_observation_reconciliation(self) -> None:
        mutations = []

        dense = _tables()
        dense["frames"][0] = 2
        mutations.append(dense)

        bad_site = _tables()
        bad_site["sites"][0] = (1, 2, 4)
        mutations.append(bad_site)

        bad_record = _tables()
        bad_record["records"][0] = (1, 1, 15)
        mutations.append(bad_record)

        bad_inl_width = _tables()
        bad_inl_width["inl_rows"][0] = (1, 1, 1, 0, 8, 1)
        mutations.append(bad_inl_width)

        duplicate_inl = _tables()
        duplicate_inl["inl_rows"].append(duplicate_inl["inl_rows"][0])
        mutations.append(duplicate_inl)

        duplicate_camera = _tables()
        duplicate_camera["camera_samples"].append(
            duplicate_camera["camera_samples"][0]
        )
        mutations.append(duplicate_camera)

        nan_camera = _tables()
        nan_camera["camera_samples"][0] = (1, 1, math.nan)
        mutations.append(nan_camera)

        infinite_camera = _tables()
        infinite_camera["camera_samples"][0] = (1, 1, math.inf)
        mutations.append(infinite_camera)

        negative_zero_camera = _tables()
        negative_zero_camera["camera_samples"][0] = (1, 1, -0.0)
        mutations.append(negative_zero_camera)

        for index, tables in enumerate(mutations):
            with self.subTest(index=index), self.assertRaises(
                validator.ScenePartValidationError
            ):
                validator.parse_part(_encode(tables))

    def test_draw_ranges_reject_nonfinite_reversed_and_noncanonical_zero(self) -> None:
        invalid_ranges = (
            struct.pack("<Bdd", 1, 1.0, math.inf),
            struct.pack("<Bdd", 1, 5.0, 1.0),
            struct.pack("<Bdd", 1, -0.0, 0.0),
            struct.pack("<Bdd", 0, 1.0, 0.0),
        )
        for index, invalid_range in enumerate(invalid_ranges):
            tables = _tables()
            extrema = bytearray(tables["draws"][0]["extrema"])
            extrema[1 : 1 + validator.OPTIONAL_RANGE_BYTES] = invalid_range
            tables["draws"][0]["extrema"] = bytes(extrema)
            with self.subTest(index=index), self.assertRaises(
                validator.ScenePartValidationError
            ):
                validator.parse_part(_encode(tables))

    def test_vif_metadata_and_extent_reconciliation(self) -> None:
        bad_mode = _tables()
        row = list(bad_mode["vif_rows"][0])
        row[7] = 3
        bad_mode["vif_rows"][0] = tuple(row)

        duplicate = _tables()
        duplicate["vif_rows"].append(duplicate["vif_rows"][0])

        missing_extent = _tables()
        missing_extent["vif_destination_extents"].append(2)

        bad_five_bit = _tables()
        row = list(bad_five_bit["vif_rows"][0])
        row[11] = 3
        row[12] = 5
        bad_five_bit["vif_rows"][0] = tuple(row)

        bad_remaining_zero = _tables()
        row = list(bad_remaining_zero["vif_rows"][0])
        row[4] = 0
        bad_remaining_zero["vif_rows"][0] = tuple(row)

        bad_remaining_large = _tables()
        row = list(bad_remaining_large["vif_rows"][0])
        row[4] = 257
        bad_remaining_large["vif_rows"][0] = tuple(row)

        contradictory_cycle_class = _tables()
        row = list(contradictory_cycle_class["vif_rows"][0])
        row[10] = 1
        contradictory_cycle_class["vif_rows"][0] = tuple(row)

        for tables in (
            bad_mode,
            duplicate,
            missing_extent,
            bad_five_bit,
            bad_remaining_zero,
            bad_remaining_large,
            contradictory_cycle_class,
        ):
            with self.assertRaises(validator.ScenePartValidationError):
                validator.parse_part(_encode(tables))

        for cycle_cl, cycle_wl, cycle_class in (
            (1, 1, 0),
            (1, 2, 1),
            (2, 1, 2),
            (1, 0, 1),
        ):
            valid_cycle = _tables()
            row = list(valid_cycle["vif_rows"][0])
            row[8] = cycle_cl
            row[9] = cycle_wl
            row[10] = cycle_class
            valid_cycle["vif_rows"][0] = tuple(row)
            validator.parse_part(_encode(valid_cycle))

        maximum_remaining = _tables()
        row = list(maximum_remaining["vif_rows"][0])
        row[4] = 256
        maximum_remaining["vif_rows"][0] = tuple(row)
        validator.parse_part(_encode(maximum_remaining))

    def test_draw_order_state_extrema_and_edge_reconciliation(self) -> None:
        invalid_draw = _tables()
        invalid_draw["draws"][0]["index_count"] = 2

        invalid_texture = _tables()
        invalid_texture["draws"][0]["extrema"] = _extrema(invalid_q=True)

        unused_state = _tables()
        unused_state["gs_states"].append(2)

        duplicate_edge = _tables()
        duplicate_edge["edges"].append((1, 1))

        descending = _tables()
        first = copy.deepcopy(descending["draws"][0])
        first["id"] = 1
        first["frame"] = 2
        second = copy.deepcopy(first)
        second["id"] = 2
        second["frame"] = 1
        descending["draws"] = [first, second]
        descending["edges"] = [(1, 1), (1, 2)]

        descending_edges = _tables()
        second = copy.deepcopy(descending_edges["draws"][0])
        second["id"] = 2
        second["frame"] = 2
        descending_edges["draws"].append(second)
        descending_edges["edges"] = [(1, 2), (1, 1)]

        for tables in (
            invalid_draw,
            invalid_texture,
            unused_state,
            duplicate_edge,
            descending,
            descending_edges,
        ):
            with self.assertRaises(validator.ScenePartValidationError):
                validator.parse_part(_encode(tables))

    def test_inherited_handle_cli_is_categorical_and_private_report_is_explicit(
        self,
    ) -> None:
        result, stdout, stderr, report_raw = _call_main(_encode(_tables()))
        self.assertEqual(result, 0)
        self.assertEqual(stdout, "Private scene trace fragment is structurally valid.\n")
        self.assertEqual(stderr, "")
        self.assertEqual(report_raw, b"")
        self.assertNotIn(DIGEST.hex(), stdout)

        result, stdout, stderr, report_raw = _call_main(
            _encode(_tables()), report=True
        )
        self.assertEqual(result, 0)
        self.assertEqual(
            stdout,
            "Private scene trace fragment and requested private report are valid.\n",
        )
        self.assertEqual(stderr, "")
        self.assertEqual(
            json.loads(report_raw)["schema"], "omega-scene-private-report-v1"
        )

    def test_cli_failure_does_not_print_private_values(self) -> None:
        result, stdout, stderr, report_raw = _call_main(b"owner-private-marker")
        self.assertEqual(result, 1)
        self.assertEqual(stdout, "")
        self.assertEqual(stderr, "Private scene trace fragment validation failed.\n")
        self.assertEqual(report_raw, b"")
        self.assertNotIn("owner-private-marker", stderr)

        stdout_stream = io.StringIO()
        stderr_stream = io.StringIO()
        with contextlib.redirect_stdout(stdout_stream), contextlib.redirect_stderr(
            stderr_stream
        ):
            result = validator.main(["owner-private-path"])
        self.assertEqual(result, 1)
        self.assertEqual(stdout_stream.getvalue(), "")
        self.assertEqual(
            stderr_stream.getvalue(),
            "Private scene trace fragment validation failed.\n",
        )
        self.assertNotIn("owner-private-path", stderr_stream.getvalue())

    def test_private_report_byte_limit_is_enforced_before_write(self) -> None:
        result, stdout, stderr, report_raw = _call_main(
            _encode(_tables()), report=True, report_bytes=1
        )
        self.assertEqual(result, 1)
        self.assertEqual(stdout, "")
        self.assertEqual(stderr, "Private scene trace fragment validation failed.\n")
        self.assertEqual(report_raw, b"")

    def test_partial_private_report_write_is_truncated_best_effort(self) -> None:
        real_write = validator.os.write
        write_calls = 0

        def short_then_fail(descriptor: int, raw: object) -> int:
            nonlocal write_calls
            write_calls += 1
            if write_calls == 1:
                view = memoryview(raw)
                return real_write(descriptor, view[: max(1, len(view) // 2)])
            raise OSError("synthetic private report write failure")

        with mock.patch.object(validator.os, "write", side_effect=short_then_fail):
            result, stdout, stderr, report_raw = _call_main(
                _encode(_tables()), report=True
            )
        self.assertEqual(result, 1)
        self.assertEqual(stdout, "")
        self.assertEqual(stderr, "Private scene trace fragment validation failed.\n")
        self.assertEqual(report_raw, b"")

    def test_malformed_unconsumed_handle_remains_categorical(self) -> None:
        private_handle_text = "9" * 5_000
        os.environ[validator.REPORT_HANDLE_ENV] = private_handle_text
        stdout = io.StringIO()
        stderr = io.StringIO()
        try:
            with contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr):
                result = validator.main([])
        finally:
            os.environ.pop(validator.REPORT_HANDLE_ENV, None)
        self.assertEqual(result, 1)
        self.assertEqual(stdout.getvalue(), "")
        self.assertEqual(
            stderr.getvalue(), "Private scene trace fragment validation failed.\n"
        )
        self.assertNotIn(private_handle_text, stderr.getvalue())

    def test_failed_handle_adoption_closes_raw_handle_once(self) -> None:
        if os.name != "nt":
            raise unittest.SkipTest("inherited handle tests require Windows")
        import msvcrt

        os.environ[validator.INPUT_HANDLE_ENV] = "123"
        with (
            mock.patch.object(
                validator.os,
                "set_handle_inheritable",
                side_effect=OSError("synthetic secure failure"),
            ),
            mock.patch.object(validator, "_close_windows_handle") as close_handle,
            self.assertRaises(OSError),
        ):
            validator._take_inherited_handle(validator.INPUT_HANDLE_ENV, os.O_RDONLY)
        close_handle.assert_called_once_with(123)

        os.environ[validator.INPUT_HANDLE_ENV] = "123"
        with (
            mock.patch.object(validator.os, "set_handle_inheritable"),
            mock.patch.object(
                msvcrt,
                "open_osfhandle",
                side_effect=OSError("synthetic adoption failure"),
            ),
            mock.patch.object(validator, "_close_windows_handle") as close_handle,
            self.assertRaises(OSError),
        ):
            validator._take_inherited_handle(validator.INPUT_HANDLE_ENV, os.O_RDONLY)
        close_handle.assert_called_once_with(123)

        os.environ[validator.INPUT_HANDLE_ENV] = "123"
        with (
            mock.patch.object(validator.os, "set_handle_inheritable"),
            mock.patch.object(msvcrt, "open_osfhandle", return_value=456),
            mock.patch.object(validator, "_close_windows_handle") as close_handle,
        ):
            self.assertEqual(
                validator._take_inherited_handle(
                    validator.INPUT_HANDLE_ENV, os.O_RDONLY
                ),
                456,
            )
        close_handle.assert_not_called()

    def test_private_report_hard_caps_and_argument_privacy(self) -> None:
        parsed = validator.parse_part(_encode(_tables()))
        full_report = validator.encode_private_report(parsed, 1)
        self.assertEqual(
            validator.encode_private_report(parsed, 1, len(full_report)),
            full_report,
        )
        with self.assertRaises(validator.ScenePartValidationError):
            validator.encode_private_report(parsed, 1, len(full_report) - 1)
        with self.assertRaises(validator.ScenePartValidationError):
            validator.encode_private_report(
                parsed, validator.MAX_REPORT_ROWS + 1
            )
        with self.assertRaises(validator.ScenePartValidationError):
            validator.encode_private_report(parsed, 1, 1)
        with self.assertRaises(validator.ScenePartValidationError):
            validator.encode_private_report(
                parsed, 1, validator.MAX_REPORT_BYTES + 1
            )

        private_argument = str(validator.MAX_REPORT_BYTES + 1)
        stdout = io.StringIO()
        stderr = io.StringIO()
        with contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr):
            result = validator.main(
                [
                    "--part-inherited-handle",
                    "--runtime-config-digest",
                    DIGEST.hex(),
                    "--expected-frames",
                    "2",
                    "--max-private-report-bytes",
                    private_argument,
                ]
            )
        self.assertEqual(result, 1)
        self.assertEqual(stdout.getvalue(), "")
        self.assertEqual(
            stderr.getvalue(),
            "Private scene trace fragment validation failed.\n",
        )
        self.assertNotIn(private_argument, stderr.getvalue())


if __name__ == "__main__":
    unittest.main()
