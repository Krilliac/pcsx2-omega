#!/usr/bin/env python3
"""Verify the bounded Omega scene producer's cross-thread hook contract."""

from __future__ import annotations

import importlib.util
import re
import sys
from pathlib import Path


sys.dont_write_bytecode = True


def require(source: str, marker: str, label: str) -> int:
    position = source.find(marker)
    if position < 0:
        raise RuntimeError(f"{label} is missing required marker {marker}")
    return position


def function_body(source: str, signature: str, next_signature: str | None) -> str:
    start = require(source, signature, signature)
    end = len(source) if next_signature is None else require(
        source[start + len(signature) :], next_signature, signature
    ) + start + len(signature)
    return source[start:end]


def extract_constexpr_int(source: str, type_keyword: str, name: str) -> int:
    """Extract a `constexpr <type_keyword> <name> = <literal>;` value.

    The literal may be a bare integer or a `*`-separated chain of integer
    literals (e.g. `16 * 1024 * 1024`); no eval() is used.
    """

    pattern = rf"constexpr {re.escape(type_keyword)} {re.escape(name)} = ([0-9 \t*]+);"
    match = re.search(pattern, source)
    if match is None:
        raise RuntimeError(
            f"scene producer constant {type_keyword} {name} not found in expected form"
        )
    value = 1
    for factor in match.group(1).split("*"):
        value *= int(factor.strip())
    return value


def load_private_part_validator(root: Path):
    path = root / "tools" / "validate_omega_scene_private_part.py"
    specification = importlib.util.spec_from_file_location(
        "validate_omega_scene_private_part_contract", path
    )
    if specification is None or specification.loader is None:
        raise RuntimeError("private scene-part validator could not be loaded")
    module = importlib.util.module_from_spec(specification)
    specification.loader.exec_module(module)
    return module


def verify_private_part_wire_layout(root: Path, service: str, model_header: str) -> None:
    """Mechanically keep the private validator aligned with the C++ serializer."""

    validator = load_private_part_validator(root)
    expected_count_names = (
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
    if validator.PART_MAGIC != b"OMEGASCNPART0001" or validator.PART_VERSION != 1:
        raise RuntimeError("private validator fragment identity drifted")
    if validator.COUNT_NAMES != expected_count_names:
        raise RuntimeError("private validator count order drifted")
    if validator.FIXED_HEADER_BYTES != 100:
        raise RuntimeError("private validator fixed header is not 100 bytes")

    serializer = function_body(
        service, "bool SerializeModelLocked", "bool WriteRetainedOutputHandle"
    )
    count_accessors = (
        "model.Frames()",
        "model.Spans()",
        "model.EeSites()",
        "model.Records()",
        "model.CameraComponents()",
        "model.VifDestinationExtents()",
        "model.InlRows()",
        "model.VifRows()",
        "model.CameraSamples()",
        "model.GsStateKeys()",
        "model.Draws()",
        "model.Edges()",
    )
    count_block = serializer[
        : require(serializer, "for (const FrameDescriptor& row", "scene serializer")
    ]
    previous = -1
    for accessor in count_accessors:
        position = require(
            count_block, f"AppendCount(output, {accessor})", "scene count order"
        )
        if position <= previous:
            raise RuntimeError("scene serializer count order drifted")
        previous = position

    loop_markers = (
        "for (const FrameDescriptor& row : model.Frames())",
        "for (const SpanDescriptor& row : model.Spans())",
        "for (const EeSiteDescriptor& row : model.EeSites())",
        "for (const RecordDescriptor& row : model.Records())",
        "for (const CameraComponentDescriptor& row : model.CameraComponents())",
        "for (const VifDestinationExtentDescriptor& row : model.VifDestinationExtents())",
        "for (const InlObservationRow& row : model.InlRows())",
        "for (const VifMetadataRow& row : model.VifRows())",
        "for (const CameraSample& row : model.CameraSamples())",
        "for (const GsStateDescriptor& row : model.GsStateKeys())",
        "for (const DrawSummary& row : model.Draws())",
        "for (const MembershipEdge& row : model.Edges())",
    )
    loop_positions = [
        require(serializer, marker, "scene table order") for marker in loop_markers
    ]
    if loop_positions != sorted(loop_positions) or len(set(loop_positions)) != len(
        loop_positions
    ):
        raise RuntimeError("scene serializer table order drifted")
    table_blocks = [
        serializer[
            loop_positions[index] : (
                loop_positions[index + 1]
                if index + 1 < len(loop_positions)
                else len(serializer)
            )
        ]
        for index in range(len(loop_positions))
    ]

    # Source-level append counts independently derive all fixed row widths.
    expected_append_calls = (
        (1, 0, 0),
        (1, 0, 0),
        (3, 0, 0),
        (3, 0, 0),
        (1, 0, 0),
        (1, 0, 0),
        (5, 1, 0),
        (9, 1, 6),
        (3, 0, 0),
        (1, 0, 0),
        (3, 3, 1),
        (2, 0, 0),
    )
    for name, block, expected in zip(
        expected_count_names, table_blocks, expected_append_calls, strict=True
    ):
        actual = (
            block.count("AppendU32(output"),
            block.count("AppendU64(output"),
            block.count("AppendU8(output"),
        )
        if actual != expected:
            raise RuntimeError(
                f"scene serializer {name} append structure drifted: {actual}"
            )

    append_range = function_body(service, "bool AppendRange", "bool AppendExtrema")
    append_extrema = function_body(service, "bool AppendExtrema", "template <typename T>")
    if (
        append_range.count("AppendU8(output") != 1
        or append_range.count("AppendDouble(output") != 2
        or append_extrema.count("AppendU8(output") != 1
        or append_extrema.count("AppendRange(output") != 6
    ):
        raise RuntimeError("scene extrema serializer layout drifted")

    primitive_enum = function_body(
        model_header, "enum class PrimitiveKind", "inline constexpr std::size_t"
    )
    primitive_open = require(primitive_enum, "{", "scene primitive enum")
    primitive_close = require(
        primitive_enum[primitive_open + 1 :], "}", "scene primitive enum"
    ) + primitive_open + 1
    primitive_body = primitive_enum[primitive_open + 1 : primitive_close]
    primitive_body = re.sub(r"/\*.*?\*/", "", primitive_body, flags=re.DOTALL)
    primitive_body = re.sub(r"//[^\r\n]*", "", primitive_body)
    primitive_entries = tuple(
        entry.strip() for entry in primitive_body.split(",") if entry.strip()
    )
    expected_primitive_entries = (
        "Point",
        "Line",
        "LineStrip",
        "Triangle",
        "TriangleStrip",
        "TriangleFan",
        "Sprite",
        "Count",
    )
    if primitive_entries != expected_primitive_entries:
        raise RuntimeError(
            "scene primitive enum must contain exactly seven kinds followed by Count"
        )
    primitive_markers = expected_primitive_entries[:-1]

    extrema_bytes = 1 + 6 * (1 + 2 * 8)
    producer_row_widths = (
        4,
        4,
        12,
        12,
        4,
        4,
        28,
        50,
        12,
        4,
        3 * 4 + 1 + 2 * 8 + len(primitive_markers) * 8 + extrema_bytes,
        8,
    )
    if producer_row_widths[-2] != 188:
        raise RuntimeError("scene draw wire width derivation is not 188 bytes")
    if validator.ROW_WIDTHS != producer_row_widths or validator.DRAW_BYTES != 188:
        raise RuntimeError("private validator row widths disagree with the producer")
    # MAX_FIXED_OUTPUT_BYTES deliberately reserves 196 bytes per draw.  It is a
    # conservative whole-output ceiling, not the serialized DrawSummary width.
    require(service, "MAX_DRAWS * 196ULL", "scene conservative output bound")

    # Mechanically reconcile every hard ceiling instead of trusting two
    # independently hand-maintained literals to stay in sync (see
    # OmegaSceneTrace.md, "Hard ceilings are ...").
    ceiling_names_and_python_values = (
        ("MAX_FRAMES", "u32", validator.MAX_FRAMES),
        ("MAX_SPANS", "u32", validator.MAX_SPANS),
        ("MAX_SITES", "u32", validator.MAX_SITES),
        ("MAX_RECORDS", "u32", validator.MAX_RECORDS),
        ("MAX_CAMERA_COMPONENTS", "u32", validator.MAX_CAMERA_COMPONENTS),
        ("MAX_INL_ROWS", "u32", validator.MAX_INL_ROWS),
        ("MAX_VIF_ROWS", "u32", validator.MAX_VIF_ROWS),
        ("MAX_DRAWS", "u32", validator.MAX_DRAWS),
        ("MAX_EDGES", "u32", validator.MAX_EDGES),
        ("MAX_GS_STATE_KEYS", "u32", validator.MAX_GS_STATES),
    )
    for cpp_name, type_keyword, python_value in ceiling_names_and_python_values:
        cpp_value = extract_constexpr_int(service, type_keyword, cpp_name)
        if cpp_value != python_value:
            raise RuntimeError(
                f"scene ceiling drifted: producer {cpp_name}={cpp_value} "
                f"vs validator={python_value}"
            )

    cpp_output_bytes = extract_constexpr_int(service, "size_t", "MAX_OUTPUT_BYTES")
    if cpp_output_bytes != validator.MAX_PART_BYTES:
        raise RuntimeError(
            f"scene output byte ceiling drifted: producer MAX_OUTPUT_BYTES="
            f"{cpp_output_bytes} vs validator MAX_PART_BYTES={validator.MAX_PART_BYTES}"
        )

    # vif_destination_extents has no separate ceiling field on the producer
    # side; it deliberately shares MAX_VIF_ROWS (see OmegaSceneTraceModel.cpp
    # InternVifDestinationExtent and OmegaSceneTrace.md's "Flat span/site/
    # record model" section). The validator names it separately, so pin the
    # two together explicitly rather than leaving it a coincidence.
    vif_rows_value = extract_constexpr_int(service, "u32", "MAX_VIF_ROWS")
    if validator.MAX_VIF_DESTINATION_EXTENTS != vif_rows_value:
        raise RuntimeError(
            "scene MAX_VIF_DESTINATION_EXTENTS no longer matches the producer's "
            "MAX_VIF_ROWS-derived ceiling"
        )


def verify(root: Path) -> None:
    pcsx2 = root / "pcsx2"
    header = (pcsx2 / "OmegaSceneTrace.h").read_text(encoding="utf-8")
    service = (pcsx2 / "OmegaSceneTrace.cpp").read_text(encoding="utf-8")
    model_header = (pcsx2 / "OmegaSceneTraceModel.h").read_text(encoding="utf-8")
    cmake = (pcsx2 / "CMakeLists.txt").read_text(encoding="utf-8")
    vcxproj = (pcsx2 / "pcsx2.vcxproj").read_text(encoding="utf-8")
    vcxproj_filters = (pcsx2 / "pcsx2.vcxproj.filters").read_text(encoding="utf-8")
    vm = (pcsx2 / "VMManager.cpp").read_text(encoding="utf-8")
    dispatcher = (pcsx2 / "R5900.cpp").read_text(encoding="utf-8")
    recompiler = (pcsx2 / "x86" / "ix86-32" / "iR5900.cpp").read_text(
        encoding="utf-8"
    )
    vif = (pcsx2 / "Vif_Unpack.cpp").read_text(encoding="utf-8")
    mtgs_header = (pcsx2 / "MTGS.h").read_text(encoding="utf-8")
    mtgs = (pcsx2 / "MTGS.cpp").read_text(encoding="utf-8")
    gs_state = (pcsx2 / "GS" / "GSState.cpp").read_text(encoding="utf-8")
    gs = (pcsx2 / "GS" / "GS.cpp").read_text(encoding="utf-8")

    verify_private_part_wire_layout(root, service, model_header)

    for marker in (
        "IsCpuArmed()",
        "IsGsArmed()",
        "PrepareAfterSavestateLoad()",
        "CommitPreparedArm()",
        "AbortSavestateArm()",
        "OnVmResetStarted()",
        "RegisterEeAccessSite(u32 guest_pc, u32 width, bool store)",
        "CurrentSubmissionTag()",
        "OnGsSubmissionTag(u32 anonymous_record_tag)",
        "OnGsVertexAccepted(u32 private_buffer_index, u32 private_vertex_index)",
        "OnGsVertexCopied(u32 source_buffer_index, u32 source_vertex_index",
        "OnGsPrimitive(const GsPrimitiveSample& sample)",
        "OnGsDraw(bool submitted, u64 private_state_key)",
        "NeedsGsBoundaryFlush()",
        "OnGsVSync()",
        "OnGsSoftReset()",
    ):
        require(header, marker, "scene header")

    for marker in ("OmegaSceneTrace.cpp", "OmegaSceneTrace.h"):
        require(cmake, marker, "PCSX2 CMake source list")
        require(vcxproj, marker, "PCSX2 MSBuild source list")
        require(vcxproj_filters, marker, "PCSX2 MSBuild filters")
    require(vcxproj, "OmegaSceneTraceModel.cpp", "PCSX2 MSBuild source list")
    require(vcxproj, "OmegaSceneTraceModel.h", "PCSX2 MSBuild source list")
    for marker in (
        "InterlockedExchange64(",
        "No unconsumed process-entry output handle was available.",
        "omega_scene_trace_process_entry_output_guard",
        'comment(linker, "/include:omega_scene_trace_process_entry_output_guard")',
        "MAX_FIXED_OUTPUT_BYTES",
        "static_assert(MAX_FIXED_OUTPUT_BYTES <= MAX_OUTPUT_BYTES)",
        "sample.finite",
        "BuildRecordJoinIndexLocked()",
        "MAX_GS_VERTEX_BUFFERS",
        "private_vertex_tags",
        "model_sample.contributor_tags[index]",
    ):
        require(service, marker, "scene service")
    if "CreateFile" in service or "OMEGA_SCENE_TRACE_OUTPUT\"" in service:
        raise RuntimeError("scene service accepts or creates an output path")

    serializer = function_body(
        service, "bool SerializeModelLocked", "bool WriteRetainedOutputHandle"
    )
    for forbidden in ("guest_pc", "span.base", "private_", "vu_destination"):
        if forbidden in serializer:
            raise RuntimeError(f"scene serializer exposes private field {forbidden}")

    join_prepare = function_body(
        service, "bool BuildRecordJoinIndexLocked", "bool SpanUsesAliasLocked"
    )
    if "eeMem" in join_prepare:
        raise RuntimeError("scene alias preparation scans a possibly released raw buffer")

    load = function_body(vm, "bool VMManager::DoLoadState", "void VMManager::DoSaveState")
    prepares = [
        require(load, "OmegaVumReadTrace::PrepareAfterSavestateLoad()", "state load"),
        require(load, "OmegaFrontendTrace::PrepareAfterSavestateLoad()", "state load"),
        require(load, "OmegaSceneTrace::PrepareAfterSavestateLoad()", "state load"),
    ]
    commits = [
        require(load, "OmegaVumReadTrace::CommitPreparedArm()", "state load"),
        require(load, "OmegaFrontendTrace::CommitPreparedArm()", "state load"),
        require(load, "OmegaSceneTrace::CommitPreparedArm()", "state load"),
    ]
    if max(prepares) >= min(commits):
        raise RuntimeError("a scene transaction commit precedes prepare-all")
    if load.count("OmegaSceneTrace::AbortSavestateArm()") != 2:
        raise RuntimeError("the scene producer is not aborted on both transaction failures")

    shutdown = function_body(vm, "void VMManager::Shutdown", "void VMManager::Reset")
    scene_shutdown = require(shutdown, "OmegaSceneTrace::Shutdown()", "shutdown")
    if scene_shutdown <= require(shutdown, "MTGS::WaitGS()", "shutdown"):
        raise RuntimeError("scene shutdown occurs before the GS drain")
    reset = function_body(vm, "void VMManager::Reset()", "bool SaveStateBase::vmFreeze")
    if require(reset, "OmegaSceneTrace::OnVmResetStarted()", "reset") >= require(
        reset, "vu1Thread.WaitVU()", "reset"
    ):
        raise RuntimeError("scene reset notification occurs after subsystem clearing starts")

    require(dispatcher, "OmegaSceneTrace::WantsEeAccessSite(addr)", "EE dispatcher")
    require(dispatcher, "OmegaSceneTrace::OnOrdinaryMemcheckDetected()", "EE dispatcher")
    for marker in (
        "const u64 packed_trace_tokens",
        "static_cast<u64>(scene_site_token) << 32",
        "xMOV64(xRegister64(edx), packed_trace_tokens)",
        "OmegaSceneTrace::RegisterEeAccessSite(site_pc, bits / 8, store)",
        "OmegaSceneTrace::OnEeAccess(standardized_address, scene_token)",
        "OmegaSceneTrace::OnUnsupportedEeAccess(site_pc)",
    ):
        require(recompiler, marker, "EE recompiler")

    vif_hook = require(vif, "OmegaSceneTrace::OnVif1Unpack(scene_sample)", "VIF1")
    partial_mutation = require(vif, "if (ret == vif.tag.size)", "VIF1")
    if vif_hook >= partial_mutation:
        raise RuntimeError("VIF1 metadata is sampled after partial-buffer mutation")
    for marker in (
        "buffered_prefix_bytes",
        "vu_destination",
        "scene_sample.vn",
        "scene_sample.vl",
        "scene_sample.mode",
        "scene_sample.fill",
    ):
        require(vif, marker, "VIF1 metadata hook")

    require(mtgs_header, "OmegaSceneTag", "MTGS command enum")
    require(mtgs, "OmegaSceneTrace::OnGsSubmissionTag(tag.data[0])", "MTGS consumer")
    main_loop = function_body(mtgs, "void MTGS::MainLoop()", "void MTGS::WaitGS")
    scene_soft_reset = require(
        main_loop, "OmegaSceneTrace::OnGsSoftReset()", "MTGS soft reset"
    )
    gs_soft_reset = require(main_loop, "GSgifSoftReset(mask)", "MTGS soft reset")
    if scene_soft_reset >= gs_soft_reset:
        raise RuntimeError("scene trace sees GS soft reset after parser state is discarded")
    for signature, next_signature in (
        ("void Gif_AddGSPacketMTVU", "void Gif_AddCompletedGSPacket"),
        ("void Gif_AddCompletedGSPacket", "void Gif_AddBlankGSPacket"),
        ("void Gif_AddBlankGSPacket", "void Gif_MTGS_Wait"),
    ):
        body = function_body(mtgs, signature, next_signature)
        tag = require(body, "Command::OmegaSceneTag", signature)
        packet_candidates = [
            position
            for marker in ("Command::MTVUGSPacket", "PrepDataPacket(path", "Command::GSPacket")
            if (position := body.find(marker)) >= 0
        ]
        if not packet_candidates or tag >= min(packet_candidates):
            raise RuntimeError(f"{signature} does not queue the scene tag before its GS packet")

    vertex_kick = function_body(
        gs_state,
        "__forceinline void GSState::VertexKick",
        "/// Checks if region repeat",
    )
    accepted = require(
        vertex_kick, "OmegaSceneTrace::OnGsVertexAccepted", "VertexKick"
    )
    incomplete_return = require(vertex_kick, "if (m < n)", "VertexKick")
    if accepted >= incomplete_return:
        raise RuntimeError("GS vertices are tagged only after primitive completion")
    if require(vertex_kick, "OmegaSceneTrace::OnGsPrimitive(sample)", "VertexKick") <= require(
        vertex_kick, "m_index->tail +=", "VertexKick"
    ):
        raise RuntimeError("primitive aggregation occurs before accepted indices are committed")
    require(vertex_kick, "sample.private_vertex_buffer_index", "VertexKick")
    require(vertex_kick, "OmegaSceneTrace::OnGsVertexCopied", "VertexKick strip carry")

    for signature, next_signature in (
        ("void GSState::ResetDrawBufferIdx", "void GSState::FlushBuffers"),
        ("void GSState::PushBuffer", "bool GSState::CanBufferNewDraw"),
        ("bool GSState::CanBufferNewDraw", "void GSState::SetDrawBufferEnv"),
    ):
        buffer_body = function_body(gs_state, signature, next_signature)
        require(buffer_body, "OmegaSceneTrace::OnGsVertexCopied", signature)
    flush = function_body(gs_state, "void GSState::FlushPrim", "GSVector4i GSState::GetTEX0Rect")
    require(flush, "OmegaSceneTrace::OnGsVertexCopied", "FlushPrim carry")
    draw_summary = require(flush, "OmegaSceneTrace::OnGsDraw", "FlushPrim")
    renderer_draw = require(flush, "Draw();", "FlushPrim")
    if draw_summary >= renderer_draw:
        raise RuntimeError("draw summary is finalized after renderer-specific drawing")

    vsync = function_body(gs, "void GSvsync", "int GSfreeze")
    flush_position = require(vsync, "Flush(GSState::VSYNC)", "GSvsync")
    pending_position = require(
        vsync, "OmegaSceneTrace::NeedsGsBoundaryFlush()", "GSvsync"
    )
    boundary_flush_position = require(vsync, "Flush(GSState::UNKNOWN)", "GSvsync")
    close_position = require(vsync, "OmegaSceneTrace::OnGsVSync()", "GSvsync")
    present_position = require(vsync, "->VSync(", "GSvsync")
    if not (
        flush_position
        < pending_position
        < boundary_flush_position
        < close_position
        < present_position
    ):
        raise RuntimeError("GS frame closure is not between renderer flush and presentation")

    # The packet ABI remains untouched; tags use a separate ring command.
    gs_packet_locations = list(pcsx2.rglob("*.h"))
    for path in gs_packet_locations:
        text = path.read_text(encoding="utf-8", errors="ignore")
        if "struct GS_Packet" in text:
            block = text[text.index("struct GS_Packet") :]
            block = block[: block.find("};") + 2]
            if "Omega" in block:
                raise RuntimeError("GS_Packet was expanded with Omega-only state")
            break
    else:
        raise RuntimeError("GS_Packet definition was not found")


def main(argv: list[str] | None = None) -> int:
    args = list(sys.argv[1:] if argv is None else argv)
    if len(args) > 1:
        print("usage: test_omega_scene_trace_contract.py [PCSX2_ROOT]", file=sys.stderr)
        return 2
    root = Path(args[0]).resolve() if args else Path(__file__).resolve().parent.parent
    verify(root)
    print("Omega scene trace hook contract passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
