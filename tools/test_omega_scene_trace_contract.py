#!/usr/bin/env python3
"""Verify the bounded Omega scene producer's cross-thread hook contract."""

from __future__ import annotations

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


def verify(root: Path) -> None:
    pcsx2 = root / "pcsx2"
    header = (pcsx2 / "OmegaSceneTrace.h").read_text(encoding="utf-8")
    service = (pcsx2 / "OmegaSceneTrace.cpp").read_text(encoding="utf-8")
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
