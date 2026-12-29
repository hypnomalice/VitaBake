#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""VitaBake — Clean-room offline shader compiler, SGX543 USSE auditor,
and pre-swizzled texture pipeline for PlayStation Vita.

Zero proprietary SDK code is embedded or shipped. Local host tools
(psp2cgc, psp2shaderperf, psp2gxpstrip, psp2pvrt64, psp2gxt) are discovered
at runtime as optional pluggable backends via --tools-dir, VITA_HOST_TOOLS,
VITABAKE_TOOLS_DIR, or SCE_PSP2_SDK_DIR.

Subcommands:
  probe      Discover available host compiler/texture backends and Python deps
  shaders    Compile .cg shaders -> strip -> USSE perf audit -> pack .vgxb bank
  harvest    Ingest a VitaLens runtime shader-miss dump -> compile -> .vgxb bank
  audit      Run SGX543 USSE & static Cg TBDR audit on .gxp, .cg, or .vgxb
  textures   Bake PNG/TGA/BMP/DDS textures into pre-swizzled .vgxt bank
  meshes     Bake .obj meshes (Forsyth 24-entry cache + quantized streams) -> .vgxm
  inspect    Inspect and validate any .vgxb, .vgxt, or .vgxm bank
"""
from __future__ import annotations

import argparse
from collections import deque
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import math
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from dataclasses import dataclass, field, asdict
from pathlib import Path
from typing import Dict, List, Optional, Sequence, Tuple

try:
    from PIL import Image
except ImportError:
    Image = None  # type: ignore

try:
    import numpy as np
except ImportError:
    np = None  # type: ignore


# =============================================================================
# Constants & Binary Format Enums (must match include/vitabake/vitabake.h)
# =============================================================================

STAGE_UNKNOWN = 0
STAGE_VERTEX = 1
STAGE_FRAGMENT = 2

SHADER_FLAG_STRIPPED = 0x04
SBANK_FLAG_RAW_HASH = 0x01

TEX_FMT_IDS: Dict[str, int] = {
    "rgba8": 0,
    "rgb565": 1,
    "rgba4444": 2,
    "rgba5551": 3,
    "u8": 4,
    "l8a8": 5,
    "dxt1": 6,
    "dxt3": 7,
    "dxt5": 8,
    "pvrt2": 9,
    "pvrt4": 10,
    "pvrtii2": 11,
    "pvrtii4": 12,
    "p4": 13,
    "p8": 14,
}
TEX_FMT_NAMES: Dict[int, str] = {v: k.upper() for k, v in TEX_FMT_IDS.items()}

TEX_FLAG_SWIZZLED = 0x01
TEX_FLAG_SRGB = 0x02
TEX_FLAG_HAS_ALPHA = 0x04
TEX_FLAG_NPOT = 0x08

SGX_VERTEX_CACHE_SIZE = 24
MESH_LAYOUT_IDS: Dict[str, int] = {
    "compact16": 0,  # 16B: F16x3 pos + F16x2 uv + S8Nx3 nrm + U8Nx3 rgb
    "compact20": 1,  # 20B: F16x3 pos + F16x2 uv + S16Nx3 nrm + U8Nx4 rgba (default)
    "compact24": 2,  # 24B: F16x4 pos + F16x2 uv + S16Nx4 nrm + U8Nx4 rgba
}
MESH_LAYOUT_STRIDES: Dict[str, int] = {
    "compact16": 16,
    "compact20": 20,
    "compact24": 24,
}
MESH_LAYOUT_NAMES: Dict[int, str] = {v: k.upper() for k, v in MESH_LAYOUT_IDS.items()}
MESH_INDEX_U16 = 0
MESH_INDEX_U32 = 1

PVRT_TOOL_FMT_ARG: Dict[str, str] = {
    "pvrt2": "SCE_GXM_TEXTURE_FORMAT_PVRT2BPP_ABGR",
    "pvrt4": "SCE_GXM_TEXTURE_FORMAT_PVRT4BPP_ABGR",
    "pvrtii2": "SCE_GXM_TEXTURE_FORMAT_PVRTII2BPP_ABGR",
    "pvrtii4": "SCE_GXM_TEXTURE_FORMAT_PVRTII4BPP_ABGR",
}


def fnv1a64_bytes(data: bytes) -> int:
    h = 0xCBF29CE484222325
    for b in data:
        h ^= b
        h = (h * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h


def fnv1a64(text: str) -> int:
    return fnv1a64_bytes(text.encode("utf-8"))


def align_up(n: int, a: int) -> int:
    return (n + (a - 1)) & ~(a - 1)


def is_pow2(v: int) -> bool:
    return v > 0 and (v & (v - 1)) == 0


def next_pow2(v: int) -> int:
    if v <= 1:
        return 1
    return 1 << (v - 1).bit_length()


def sanitize_c_ident(name: str) -> str:
    s = re.sub(r"[^A-Za-z0-9_]", "_", name)
    if not s or s[0].isdigit():
        s = "_" + s
    return s.upper()


# =============================================================================
# Pluggable Backend Tool Discovery (zero proprietary code embedded)
# =============================================================================

@dataclass
class Toolchain:
    psp2cgc: Optional[Path] = None
    psp2shaderperf: Optional[Path] = None
    psp2gxpstrip: Optional[Path] = None
    psp2pvrt: Optional[Path] = None
    psp2gxt: Optional[Path] = None


def _find_exe(names: Sequence[str], extra_dirs: Sequence[Path]) -> Optional[Path]:
    for d in extra_dirs:
        if not d or not d.is_dir():
            continue
        for n in names:
            p = d / n
            if p.is_file():
                return p
    for n in names:
        hit = shutil.which(n)
        if hit:
            return Path(hit)
    return None


def discover_toolchain(tools_dir: Optional[str] = None) -> Toolchain:
    dirs: List[Path] = []
    if tools_dir:
        dirs.append(Path(tools_dir))
    for env_key in ("VITA_HOST_TOOLS", "VITABAKE_TOOLS_DIR"):
        val = os.environ.get(env_key)
        if val:
            dirs.append(Path(val))
    sdk_dir = os.environ.get("SCE_PSP2_SDK_DIR")
    if sdk_dir:
        dirs.append(Path(sdk_dir) / "host_tools" / "bin")

    tc = Toolchain()
    tc.psp2cgc = _find_exe(["psp2cgc.exe", "psp2cgc"], dirs)
    tc.psp2shaderperf = _find_exe(["psp2shaderperf.exe", "psp2shaderperf"], dirs)
    tc.psp2gxpstrip = _find_exe(["psp2gxpstrip.exe", "psp2gxpstrip"], dirs)
    tc.psp2pvrt = _find_exe(["psp2pvrt64.exe", "psp2pvrt.exe", "psp2pvrt64", "psp2pvrt"], dirs)
    tc.psp2gxt = _find_exe(["psp2gxt.exe", "psp2gxt"], dirs)
    return tc


# =============================================================================
# Shader Stage Detection, Compilation, Stripping & SGX543 USSE Audit
# =============================================================================

@dataclass
class ShaderPerfReport:
    name: str
    stage: str
    gxp_bytes: int
    cycles: int = -1
    exec_mode: str = "unknown"
    pa_regs: int = 0
    temp_regs: int = 0
    sa_regs: int = 0
    tex_non_dep: int = 0
    tex_dep_uncond: int = 0
    tex_dep_cond: int = 0
    alu_ops: int = 0
    mem_ops: int = 0
    tex_ops: int = 0
    fp_ops: int = 0
    int_ops: int = 0
    pack_ops: int = 0
    mov_ops: int = 0
    nop_ops: int = 0
    compiler_warnings: List[str] = field(default_factory=list)
    hints: List[str] = field(default_factory=list)
    severity_score: int = 0


def detect_shader_stage(path: Path, source_text: str) -> int:
    lower = path.name.lower()
    stem = path.stem.lower()
    if any(lower.endswith(s) for s in (".vert.cg", ".vp.cg", ".vs.cg", ".v.cg", ".vcg")):
        return STAGE_VERTEX
    if any(lower.endswith(s) for s in (".frag.cg", ".fp.cg", ".fs.cg", ".f.cg", ".fcg")):
        return STAGE_FRAGMENT
    if stem.endswith(("_v", "_vp", "_vs", "_vert", "_vertex")) or stem.startswith(("v_", "vp_", "vs_")):
        return STAGE_VERTEX
    if stem.endswith(("_f", "_fp", "_fs", "_frag", "_fragment")) or stem.startswith(("f_", "fp_", "fs_")):
        return STAGE_FRAGMENT
    # Fallback heuristics on Cg entry semantics
    has_pos_out = bool(re.search(r"\bout\b[^;)]*:\s*POSITION\b", source_text))
    has_color_ret = bool(re.search(r"\)\s*:\s*COLOR\d?\b", source_text) or
                         re.search(r"\bout\b[^;)]*:\s*COLOR\d?\b", source_text))
    if has_pos_out and not has_color_ret:
        return STAGE_VERTEX
    if has_color_ret and not has_pos_out:
        return STAGE_FRAGMENT
    if "tex2D" in source_text or "discard" in source_text:
        return STAGE_FRAGMENT
    return STAGE_VERTEX


def parse_shaderperf_output(name: str, stage_str: str, gxp_bytes: int, text: str) -> ShaderPerfReport:
    rep = ShaderPerfReport(name=name, stage=stage_str, gxp_bytes=gxp_bytes)

    m = re.search(r"Total estimated cost:\s*(\d+)\s*cycles?,\s*(.+)", text)
    if m:
        rep.cycles = int(m.group(1))
        rep.exec_mode = m.group(2).strip()

    m = re.search(r"Register count:\s*(\d+)\s*PAs?,\s*(\d+)\s*temps?,\s*(\d+)\s*SAs?", text)
    if m:
        rep.pa_regs = int(m.group(1))
        rep.temp_regs = int(m.group(2))
        rep.sa_regs = int(m.group(3))

    m = re.search(
        r"Texture reads:\s*(\d+)\s*non-dependent,\s*dependent:\s*(\d+)\s*unconditional,\s*(\d+)\s*conditional",
        text,
    )
    if m:
        rep.tex_non_dep = int(m.group(1))
        rep.tex_dep_uncond = int(m.group(2))
        rep.tex_dep_cond = int(m.group(3))

    stat_map = {
        "Number of alu ops": "alu_ops",
        "Number of mem ops": "mem_ops",
        "Number of tex ops": "tex_ops",
        "Number of floating point ops": "fp_ops",
        "Number of integer ops": "int_ops",
        "Number of pack ops": "pack_ops",
        "Number of mov ops": "mov_ops",
        "Number of nop ops": "nop_ops",
    }
    for label, attr in stat_map.items():
        sm = re.search(rf"{re.escape(label)}:\s*(\d+)", text)
        if sm:
            setattr(rep, attr, int(sm.group(1)))

    # Extract "High level analysis:" block
    hla = re.search(r"High level analysis:\s*\r?\n(.*?)(?:\r?\n\s*\r?\n|\* Please refer)", text, re.S)
    if hla:
        for line in hla.group(1).splitlines():
            line = line.strip()
            if line and line.lower() != "no warnings.":
                rep.compiler_warnings.append(line)

    # Compute SGX543 USSE actionable hints & severity score
    score = max(0, rep.cycles)
    if "per-instance" in rep.exec_mode.lower():
        score += 40 + rep.cycles  # 2x-4x throughput drop vs parallel mode
        rep.hints.append("CRITICAL: per-instance mode (loses SGX543 parallel SIMD pipe; reduce dynamic branches/discard or split uber-shader)")
    if rep.tex_dep_uncond > 0 or rep.tex_dep_cond > 0:
        dep_total = rep.tex_dep_uncond + rep.tex_dep_cond
        score += dep_total * 20
        rep.hints.append(f"Dependent texture reads ({dep_total}): hoist UV transforms to vertex shader so SGX543 pre-fetches textures before pixel execution")
    if rep.temp_regs >= 8:
        score += (rep.temp_regs - 7) * 8
        rep.hints.append(f"High temp register pressure ({rep.temp_regs} temps): reduces USSE occupancy; use half/fixed types or simplify live ranges")
    if rep.cycles >= 40 and stage_str == "frag":
        rep.hints.append(f"Heavy fragment shader ({rep.cycles} cycles): consider half/fixed math, LUT textures, or moving per-vertex terms to VS")
    if rep.nop_ops >= 4:
        score += rep.nop_ops * 2
        rep.hints.append(f"Pipeline stalls ({rep.nop_ops} NOPs): reschedule dependent instructions or enable -fastprecision")
    if rep.sa_regs >= 48:
        rep.hints.append(f"Large SA constant footprint ({rep.sa_regs} SAs): check literal/UBO bloat")
    if rep.compiler_warnings:
        score += len(rep.compiler_warnings) * 10
    rep.severity_score = score
    return rep


def run_shaderperf(tc: Toolchain, gxp_path: Path, name: str, stage_str: str) -> Optional[ShaderPerfReport]:
    if not tc.psp2shaderperf:
        return None
    proc = subprocess.run(
        [str(tc.psp2shaderperf), "-stats", "-symbols", str(gxp_path)],
        capture_output=True,
        text=True,
    )
    if proc.returncode != 0:
        return None
    return parse_shaderperf_output(name, stage_str, gxp_path.stat().st_size, proc.stdout)


def compile_cg_psp2cgc(
    tc: Toolchain,
    src_path: Path,
    out_gxp: Path,
    stage: int,
    opt_level: int = 4,
    fast_precision: bool = False,
    entry: str = "main",
    include_dirs: Sequence[str] = (),
    defines: Sequence[str] = (),
    strip: bool = True,
) -> Tuple[bytes, List[str], bool]:
    if not tc.psp2cgc:
        raise RuntimeError(
            "psp2cgc not found. Pass --tools-dir <path>, set VITA_HOST_TOOLS, or set SCE_PSP2_SDK_DIR."
        )
    profile = "sce_vp_psp2" if stage == STAGE_VERTEX else "sce_fp_psp2"
    cmd = [
        str(tc.psp2cgc),
        "-profile", profile,
        f"-O{opt_level}",
        "-Wperf",
        "-nocolor",
        "-entry", entry,
        "-o", str(out_gxp),
    ]
    if fast_precision:
        cmd.append("-fastprecision")
    for inc in include_dirs:
        cmd.append(f"-I{inc}")
    for d in defines:
        cmd.append(f"-D{d}")
    cmd.append(str(src_path))

    proc = subprocess.run(cmd, capture_output=True, text=True)
    diag = [ln.strip() for ln in (proc.stdout + "\n" + proc.stderr).splitlines() if ln.strip()]
    if proc.returncode != 0 or not out_gxp.is_file():
        raise RuntimeError(f"psp2cgc failed on {src_path.name} ({profile}):\n" + "\n".join(diag))

    if strip and tc.psp2gxpstrip:
        stripped = out_gxp.with_suffix(".stripped.gxp")
        sp = subprocess.run([str(tc.psp2gxpstrip), "-o", str(stripped), str(out_gxp)], capture_output=True, text=True)
        if sp.returncode == 0 and stripped.is_file():
            data = stripped.read_bytes()
            stripped.unlink(missing_ok=True)
            return data, diag, True

    return out_gxp.read_bytes(), diag, False


def pack_vgxb(
    entries: List[Tuple[int, str, bytes, int]],
    out_path: Path,
    bank_flags: int = 0,
) -> None:
    """Pack compiled .gxp shaders into a VitaGXM-compatible VGXB v1 bank.

    Each entry is (hash64, name, gxp_bytes, entry_flags).
    """
    seen: Dict[int, str] = {}
    for h, name, _, _ in entries:
        if h in seen:
            raise ValueError(f"Shader hash collision/duplicate 0x{h:016x}: {name} vs {seen[h]}")
        seen[h] = name

    entries_sorted = sorted(entries, key=lambda e: e[0])
    header_size = 16
    dir_size = len(entries_sorted) * 24
    str_base = header_size + dir_size

    str_blob = bytearray()
    name_offsets: List[int] = []
    for _, name, _, _ in entries_sorted:
        name_offsets.append(str_base + len(str_blob))
        str_blob.extend(name.encode("utf-8") + b"\x00")

    payload_base = align_up(str_base + len(str_blob), 16)
    str_pad = payload_base - (str_base + len(str_blob))

    payload_blob = bytearray()
    data_offsets: List[int] = []
    for _, _, data, _ in entries_sorted:
        data_offsets.append(payload_base + len(payload_blob))
        payload_blob.extend(data)
        pad = align_up(len(payload_blob), 16) - len(payload_blob)
        if pad:
            payload_blob.extend(b"\x00" * pad)

    out_path.parent.mkdir(parents=True, exist_ok=True)
    with out_path.open("wb") as f:
        f.write(struct.pack("<4sIII", b"VGXB", 1, len(entries_sorted), bank_flags))
        for (h, _, data, eflags), noff, doff in zip(entries_sorted, name_offsets, data_offsets):
            f.write(struct.pack("<QIIII", h, noff, doff, len(data), eflags))
        f.write(str_blob)
        if str_pad:
            f.write(b"\x00" * str_pad)
        f.write(payload_blob)


def emit_shader_header(entries: Sequence[Tuple[int, str, bytes, int]], header_path: Path, prefix: str = "VBAKE_SH") -> None:
    guard = sanitize_c_ident(header_path.name)
    lines = [
        "/* Auto-generated by VitaBake — do not edit by hand */",
        f"#ifndef {guard}",
        f"#define {guard}",
        "#include <stdint.h>",
        "",
    ]
    for h, name, _, _ in sorted(entries, key=lambda e: e[1]):
        cid = sanitize_c_ident(name)
        lines.append(f'#define {prefix}_NAME_{cid} "{name}"')
        lines.append(f"#define {prefix}_HASH_{cid} 0x{h:016X}ULL")
    lines.append("")
    lines.append(f"#endif /* {guard} */")
    header_path.parent.mkdir(parents=True, exist_ok=True)
    header_path.write_text("\n".join(lines) + "\n", encoding="utf-8")


def _strip_cg_comments(src: str) -> str:
    """Strip C/C++ style comments from Cg source without collapsing line boundaries."""
    no_block = re.sub(r"/\*.*?\*/", " ", src, flags=re.DOTALL)
    return re.sub(r"//[^\n]*", "", no_block)


def audit_cg_source(name: str, src_text: str, stage: int) -> ShaderPerfReport:
    """Static SGX543 TBDR & FP32 ALU source audit for .cg shaders (zero external tools required)."""
    stage_str = "vert" if stage == STAGE_VERTEX else ("frag" if stage == STAGE_FRAGMENT else "cg")
    rep = ShaderPerfReport(
        name=name,
        stage=stage_str,
        gxp_bytes=len(src_text.encode("utf-8")),
        cycles=0,
        exec_mode="static-cg",
    )
    clean = _strip_cg_comments(src_text)

    if stage == STAGE_FRAGMENT:
        # Collect declared uniform names (e.g. uniform float4 u_fog_color)
        uniform_names = set(re.findall(
            r"\buniform\s+[A-Za-z_][A-Za-z0-9_]*\s+([A-Za-z_][A-Za-z0-9_]*)",
            clean,
        ))

        # 1. Flag FP32 fragment ALU usage (float4/float3 or float return/locals in fragment shader)
        #    Note: float2 TEXCOORD UV inputs are standard precision and not penalized alone.
        fp32_vec_hits = re.findall(r"\bfloat[34]\b", clean)
        fp32_ret_hit = bool(re.search(r"\bfloat4?\s+main\s*\(", clean))
        # Strip parameter list to inspect body for FP32 scalar/float2 locals & casts
        body_start = clean.find("{")
        body = clean[body_start:] if body_start >= 0 else clean
        fp32_body_hits = re.findall(r"\bfloat[234]?\b", body)
        if fp32_vec_hits or fp32_ret_hit or fp32_body_hits:
            rep.fp_ops = len(fp32_vec_hits) + len(fp32_body_hits)
            rep.hints.append(
                f"FP32 fragment ALU usage ({len(fp32_vec_hits)} float3/4, {len(fp32_body_hits)} body float ops): "
                "use half4/fixed4 in fragment shaders for 2x SGX543 USSE2 throughput"
            )
            rep.severity_score += 20

        # 2. Flag static discard / clip() — especially when guarded by runtime uniforms (TBDR HSR killer)
        has_discard = bool(re.search(r"\bdiscard\s*;", clean))
        has_clip = bool(re.search(r"\bclip\s*\(", clean))
        if has_discard or has_clip:
            uniform_guarded = False
            # Check `if (<cond>) { ... discard; }` or `if (<cond>) discard;`
            for m in re.finditer(
                r"\bif\s*\(([^)]*)\)\s*(?:\{[^}]*\bdiscard\s*;[^}]*\}|\bdiscard\s*;)",
                clean,
                flags=re.DOTALL,
            ):
                cond = m.group(1)
                if any(re.search(rf"\b{re.escape(u)}\b", cond) for u in uniform_names) or re.search(r"\bu_[A-Za-z0-9_]+\b", cond):
                    uniform_guarded = True
                    break
            # Check `clip(<expr>)` referencing a uniform
            if not uniform_guarded and has_clip:
                for m in re.finditer(r"\bclip\s*\(([^;]*)\)", clean):
                    expr = m.group(1)
                    if any(re.search(rf"\b{re.escape(u)}\b", expr) for u in uniform_names) or re.search(r"\bu_[A-Za-z0-9_]+\b", expr):
                        uniform_guarded = True
                        break

            if uniform_guarded:
                rep.hints.append(
                    "TBDR HSR killer: static discard/clip guarded by runtime uniform disables SGX543 "
                    "ISP Tag-Write for opaque draws; split into opaque + alpha-test variants (--split-alphatest)"
                )
                rep.severity_score += 40
            else:
                rep.hints.append(
                    "Fragment shader uses discard/clip (disables SGX543 early-Z/HSR); restrict to alpha-cutout draws"
                )
                rep.severity_score += 15

        # 3. Redundant normalize() in texCUBE()
        if re.search(r"\btexCUBE\s*\([^,]+,\s*normalize\s*\(", clean):
            rep.hints.append(
                "Redundant normalize() inside texCUBE(): SGX543 cubemap hardware projects automatically"
            )
            rep.severity_score += 10

    return rep


def generate_opaque_alphatest_variant(src_text: str) -> Optional[str]:
    """Generate a zero-discard opaque variant from an alpha-tested Cg fragment shader.

    Returns the transformed source string if discard/clip was cleanly removed, or None
    if the shader has no discard/clip statements.
    """
    clean = _strip_cg_comments(src_text)
    if not (re.search(r"\bdiscard\s*;", clean) or re.search(r"\bclip\s*\(", clean)):
        return None

    out = src_text
    # Remove braced `if (...) { discard; }`
    out = re.sub(
        r"\bif\s*\([^)]*\)\s*\{\s*discard\s*;\s*\}",
        "/* alpha-test stripped by VitaBake --split-alphatest */",
        out,
        flags=re.DOTALL,
    )
    # Remove single-statement `if (...) discard;`
    out = re.sub(
        r"\bif\s*\([^)]*\)\s*discard\s*;",
        "/* alpha-test stripped by VitaBake --split-alphatest */",
        out,
        flags=re.DOTALL,
    )
    # Remove `clip(...);`
    out = re.sub(
        r"\bclip\s*\([^;]*\)\s*;",
        "/* alpha-test stripped by VitaBake --split-alphatest */",
        out,
    )

    # Verify zero remaining active discard/clip in comment-stripped output
    post_clean = _strip_cg_comments(out)
    if re.search(r"\bdiscard\s*;", post_clean) or re.search(r"\bclip\s*\(", post_clean):
        return None
    return out


def write_audit_reports(
    reports: Sequence[ShaderPerfReport],
    md_path: Optional[Path] = None,
    json_path: Optional[Path] = None,
) -> None:
    ranked = sorted(reports, key=lambda r: (-r.severity_score, -r.cycles, r.name))
    if not ranked:
        return

    print("\n=== SGX543 USSE Shader Performance Audit (Worst First) ===")
    print(f"{'Shader':<30} {'Stg':<4} {'Cyc':>4} {'Mode':<12} {'PA/T/SA':<11} {'DepTex':>6} {'Size':>6}  Notes")
    print("-" * 100)
    for r in ranked:
        dep = r.tex_dep_uncond + r.tex_dep_cond
        mode_short = "PER-INST!" if "per-instance" in r.exec_mode.lower() else ("parallel" if "parallel" in r.exec_mode.lower() else r.exec_mode[:10])
        note = r.hints[0] if r.hints else "OK"
        if len(note) > 42:
            note = note[:39] + "..."
        print(f"{r.name[:30]:<30} {r.stage:<4} {r.cycles:>4} {mode_short:<12} {r.pa_regs:>2}/{r.temp_regs:>2}/{r.sa_regs:<3}  {dep:>6} {r.gxp_bytes:>6}  {note}")

    if md_path:
        md = [
            "# VitaBake SGX543 USSE Shader Performance Audit",
            "",
            f"Audited **{len(ranked)}** compiled `.gxp` shader(s).",
            "",
            "| Shader | Stage | Cycles | Mode | PA / Temp / SA | Tex (NonDep / Dep) | ALU / FP / NOP | Bytes | Severity |",
            "|---|---|---:|---|---|---|---|---:|---:|",
        ]
        for r in ranked:
            dep = r.tex_dep_uncond + r.tex_dep_cond
            md.append(
                f"| `{r.name}` | `{r.stage}` | {r.cycles} | {r.exec_mode} | "
                f"{r.pa_regs} / {r.temp_regs} / {r.sa_regs} | {r.tex_non_dep} / {dep} | "
                f"{r.alu_ops} / {r.fp_ops} / {r.nop_ops} | {r.gxp_bytes} | {r.severity_score} |"
            )
        flagged = [r for r in ranked if r.hints or r.compiler_warnings]
        if flagged:
            md.extend(["", "## Actionable SGX543 Optimization Findings", ""])
            for r in flagged:
                md.append(f"### `{r.name}` ({r.stage}, {r.cycles} cycles, {r.exec_mode})")
                for h in r.hints:
                    md.append(f"- {h}")
                for w in r.compiler_warnings:
                    md.append(f"- Compiler: {w}")
                md.append("")
        md_path.parent.mkdir(parents=True, exist_ok=True)
        md_path.write_text("\n".join(md) + "\n", encoding="utf-8")

    if json_path:
        json_path.parent.mkdir(parents=True, exist_ok=True)
        json_path.write_text(json.dumps([asdict(r) for r in ranked], indent=2) + "\n", encoding="utf-8")


# =============================================================================
# Hardware-Exact SGX543 Morton Swizzling & Clean-Room Texture Encoders
# =============================================================================

def _morton_spread_scalar(v: int) -> int:
    v &= 0xFFFF
    v = (v | (v << 8)) & 0x00FF00FF
    v = (v | (v << 4)) & 0x0F0F0F0F
    v = (v | (v << 2)) & 0x33333333
    v = (v | (v << 1)) & 0x55555555
    return v


def _sgx_swizzle_indices_np(w: int, h: int, pw: int, ph: int):
    """Return flattened SGX543 Morton destination indices for every (y, x) in [0..h)x[0..w)."""
    min_dim = min(pw, ph)
    min_bits = (min_dim - 1).bit_length()
    low_mask = min_dim - 1
    high_shift = min_bits * 2

    def spread(arr):
        a = arr.astype(np.uint32) & 0xFFFF
        a = (a | (a << 8)) & 0x00FF00FF
        a = (a | (a << 4)) & 0x0F0F0F0F
        a = (a | (a << 2)) & 0x33333333
        a = (a | (a << 1)) & 0x55555555
        return a

    ys = np.arange(h, dtype=np.uint32)
    xs = np.arange(w, dtype=np.uint32)
    sy = spread(ys & low_mask)
    if pw < ph:
        sy = sy | ((ys >> min_bits) << high_shift)
    sx = spread(xs & low_mask) << 1
    if pw > ph:
        sx = sx | ((xs >> min_bits) << high_shift)
    return (sy[:, None] | sx[None, :]).ravel()


def swizzle_to_sgx(src_bytes: bytes, w: int, h: int, elem_size: int) -> bytes:
    """Swizzle a linear (w x h) array of `elem_size`-byte elements into SGX543 Morton layout.

    Verified byte-for-byte against psp2gxt: Y occupies even bits, X occupies odd bits
    up to min(pw, ph); upper bits of the larger dimension concatenate linearly above.
    """
    pw = next_pow2(w)
    ph = next_pow2(h)
    if np is not None:
        src = np.frombuffer(src_bytes, dtype=np.uint8).reshape(w * h, elem_size)
        dst = np.zeros((pw * ph, elem_size), dtype=np.uint8)
        idx = _sgx_swizzle_indices_np(w, h, pw, ph)
        dst[idx] = src
        return dst.tobytes()

    min_dim = min(pw, ph)
    min_bits = (min_dim - 1).bit_length()
    low_mask = min_dim - 1
    high_shift = min_bits * 2
    dst = bytearray(pw * ph * elem_size)
    for y in range(h):
        sy = _morton_spread_scalar(y & low_mask) | (((y >> min_bits) << high_shift) if pw < ph else 0)
        row_off = y * w * elem_size
        for x in range(w):
            sx = (_morton_spread_scalar(x & low_mask) << 1) | (((x >> min_bits) << high_shift) if pw > ph else 0)
            di = (sy | sx) * elem_size
            si = row_off + x * elem_size
            dst[di:di + elem_size] = src_bytes[si:si + elem_size]
    return bytes(dst)


def swizzle_p4_to_sgx(indices_u8: bytes, w: int, h: int) -> bytes:
    """Swizzle 1-byte-per-pixel 4-bit indices [0..15] into packed SGX543 Morton P4 (low nibble = even idx)."""
    pw = next_pow2(w)
    ph = next_pow2(h)
    total_px = pw * ph
    if np is not None:
        src = np.frombuffer(indices_u8, dtype=np.uint8) & 0x0F
        twid = np.zeros(total_px, dtype=np.uint8)
        twid[_sgx_swizzle_indices_np(w, h, pw, ph)] = src
        if total_px & 1:
            twid = np.concatenate([twid, np.zeros(1, dtype=np.uint8)])
        packed = (twid[0::2] | (twid[1::2] << 4)).astype(np.uint8)
        return packed.tobytes()

    twid = bytearray(total_px + (total_px & 1))
    min_dim = min(pw, ph)
    min_bits = (min_dim - 1).bit_length()
    low_mask = min_dim - 1
    high_shift = min_bits * 2
    for y in range(h):
        sy = _morton_spread_scalar(y & low_mask) | (((y >> min_bits) << high_shift) if pw < ph else 0)
        for x in range(w):
            sx = (_morton_spread_scalar(x & low_mask) << 1) | (((x >> min_bits) << high_shift) if pw > ph else 0)
            twid[sy | sx] = indices_u8[y * w + x] & 0x0F
    out = bytearray(len(twid) // 2)
    for i in range(len(out)):
        out[i] = twid[2 * i] | (twid[2 * i + 1] << 4)
    return bytes(out)


def encode_dxt1_rgba(rgba_bytes: bytes, w: int, h: int) -> bytes:
    """Clean-room fast BC1/DXT1 encoder (4x4 blocks -> 8 bytes/block, linear block order)."""
    if np is None:
        raise RuntimeError("DXT1 encoding from PNG/TGA requires numpy (or provide a pre-compressed .dds).")
    arr = np.frombuffer(rgba_bytes, dtype=np.uint8).reshape(h, w, 4)
    bw = (w + 3) // 4
    bh = (h + 3) // 4
    pad_w = bw * 4
    pad_h = bh * 4
    if pad_w != w or pad_h != h:
        padded = np.zeros((pad_h, pad_w, 4), dtype=np.uint8)
        padded[:h, :w] = arr
        if pad_w > w:
            padded[:h, w:] = arr[:, w - 1:w]
        if pad_h > h:
            padded[h:, :] = padded[h - 1:h, :]
        arr = padded

    # Reshape into (N_blocks, 16, 4)
    blocks = arr.reshape(bh, 4, bw, 4, 4).transpose(0, 2, 1, 3, 4).reshape(-1, 16, 4)
    rgb = blocks[:, :, :3].astype(np.float32)
    alpha = blocks[:, :, 3]
    opaque = alpha >= 128
    has_punch = (~opaque).any(axis=1)
    has_opaque = opaque.any(axis=1)

    # Bounding-box endpoints computed strictly from opaque pixels (exclude transparent pixels)
    rgb_min_in = np.where(opaque[:, :, None], rgb, 255.0)
    rgb_max_in = np.where(opaque[:, :, None], rgb, 0.0)
    cmin = np.where(has_opaque[:, None], rgb_min_in.min(axis=1), 0.0)
    cmax = np.where(has_opaque[:, None], rgb_max_in.max(axis=1), 0.0)
    # Inset slightly to reduce quantization error
    inset = (cmax - cmin) * (1.0 / 16.0)
    cmin = np.clip(cmin + inset, 0, 255)
    cmax = np.clip(cmax - inset, 0, 255)

    def to_rgb565(c):
        r = np.clip(np.round(c[:, 0] * (31.0 / 255.0)), 0, 31).astype(np.uint16)
        g = np.clip(np.round(c[:, 1] * (63.0 / 255.0)), 0, 63).astype(np.uint16)
        b = np.clip(np.round(c[:, 2] * (31.0 / 255.0)), 0, 31).astype(np.uint16)
        return (r << 11) | (g << 5) | b

    def from_rgb565(v):
        r = ((v >> 11) & 31).astype(np.float32) * (255.0 / 31.0)
        g = ((v >> 5) & 63).astype(np.float32) * (255.0 / 63.0)
        b = (v & 31).astype(np.float32) * (255.0 / 31.0)
        return np.stack([r, g, b], axis=-1)

    c0 = to_rgb565(cmax)
    c1 = to_rgb565(cmin)

    # Opaque blocks require c0 > c1 (4-color mode); punch-through alpha requires c0 <= c1
    swap_opaque = (~has_punch) & (c0 < c1)
    c0_new = np.where(swap_opaque, c1, c0)
    c1_new = np.where(swap_opaque, c0, c1)
    c0, c1 = c0_new, c1_new

    swap_punch = has_punch & (c0 > c1)
    c0_new = np.where(swap_punch, c1, c0)
    c1_new = np.where(swap_punch, c0, c1)
    c0, c1 = c0_new, c1_new

    p0 = from_rgb565(c0)
    p1 = from_rgb565(c1)
    # Build 4-entry palette per block
    p2 = np.where(has_punch[:, None], 0.5 * (p0 + p1), (2.0 * p0 + p1) / 3.0)
    p3 = np.where(has_punch[:, None], np.zeros_like(p0), (p0 + 2.0 * p1) / 3.0)
    pal = np.stack([p0, p1, p2, p3], axis=1)  # (N, 4, 3)

    # Distance from each of 16 pixels to 4 palette entries
    diff = rgb[:, :, None, :] - pal[:, None, :, :]  # (N, 16, 4, 3)
    dist = (diff * diff).sum(axis=-1)               # (N, 16, 4)
    # For punch-through blocks, forbid index 3 for opaque pixels and force index 3 for transparent pixels
    dist = np.where(has_punch[:, None, None] & (np.arange(4)[None, None, :] == 3), 1e12, dist)
    idx = dist.argmin(axis=-1).astype(np.uint32)    # (N, 16)
    idx = np.where(has_punch[:, None] & (alpha < 128), np.uint32(3), idx)

    # Pack 16 x 2-bit indices into uint32
    shifts = (np.arange(16, dtype=np.uint32) * 2)[None, :]
    bits = (idx << shifts).sum(axis=1, dtype=np.uint32)

    out = np.empty((len(blocks),), dtype=[("c0", "<u2"), ("c1", "<u2"), ("bits", "<u4")])
    out["c0"] = c0
    out["c1"] = c1
    out["bits"] = bits
    return out.tobytes()


def convert_uncompressed_pixels(rgba_bytes: bytes, fmt: str) -> Tuple[bytes, int]:
    """Convert RGBA8 bytes to target uncompressed format and return (bytes, elem_size)."""
    if fmt == "rgba8":
        return rgba_bytes, 4
    if np is None:
        raise RuntimeError(f"Format '{fmt}' conversion requires numpy.")
    px = np.frombuffer(rgba_bytes, dtype=np.uint8).reshape(-1, 4)
    r, g, b, a = px[:, 0], px[:, 1], px[:, 2], px[:, 3]
    if fmt == "rgb565":
        v = ((r.astype(np.uint16) >> 3) << 11) | ((g.astype(np.uint16) >> 2) << 5) | (b.astype(np.uint16) >> 3)
        return v.astype("<u2").tobytes(), 2
    if fmt == "rgba4444":
        # SCE_GXM_TEXTURE_FORMAT_U4U4U4U4_ABGR: A in top nibble, R in low nibble
        v = ((a.astype(np.uint16) >> 4) << 12) | ((b.astype(np.uint16) >> 4) << 8) | \
            ((g.astype(np.uint16) >> 4) << 4) | (r.astype(np.uint16) >> 4)
        return v.astype("<u2").tobytes(), 2
    if fmt == "rgba5551":
        # SCE_GXM_TEXTURE_FORMAT_U1U5U5U5_ABGR: A in bit 15, B in 14..10, G in 9..5, R in 4..0
        v = ((a.astype(np.uint16) >> 7) << 15) | ((b.astype(np.uint16) >> 3) << 10) | \
            ((g.astype(np.uint16) >> 3) << 5) | (r.astype(np.uint16) >> 3)
        return v.astype("<u2").tobytes(), 2
    if fmt == "u8":
        lum = ((r.astype(np.uint16) * 77 + g.astype(np.uint16) * 150 + b.astype(np.uint16) * 29) >> 8).astype(np.uint8)
        return lum.tobytes(), 1
    if fmt == "l8a8":
        lum = ((r.astype(np.uint16) * 77 + g.astype(np.uint16) * 150 + b.astype(np.uint16) * 29) >> 8).astype(np.uint8)
        out = np.empty((len(lum), 2), dtype=np.uint8)
        out[:, 0] = lum
        out[:, 1] = a
        return out.tobytes(), 2
    raise ValueError(f"Unsupported uncompressed format: {fmt}")


def parse_dds_dxt(dds_bytes: bytes) -> Tuple[str, int, int, List[Tuple[int, int, bytes]]]:
    """Parse a DXT1/DXT3/DXT5 DDS file into (fmt_name, w, h, [(lw, lh, block_bytes), ...])."""
    if len(dds_bytes) < 128 or dds_bytes[:4] != b"DDS ":
        raise ValueError("Not a valid DDS file")
    _, _flags, h, w, _pitch, _depth, mip_count = struct.unpack_from("<7I", dds_bytes, 4)
    fourcc = dds_bytes[84:88]
    if fourcc == b"DXT1":
        fmt, blk = "dxt1", 8
    elif fourcc == b"DXT3":
        fmt, blk = "dxt3", 16
    elif fourcc == b"DXT5":
        fmt, blk = "dxt5", 16
    else:
        raise ValueError(f"Unsupported DDS FourCC: {fourcc!r}")

    mips = max(1, mip_count)
    off = 128
    levels: List[Tuple[int, int, bytes]] = []
    lw, lh = w, h
    for _ in range(mips):
        sz = max(1, (lw + 3) // 4) * max(1, (lh + 3) // 4) * blk
        if off + sz > len(dds_bytes):
            break
        levels.append((lw, lh, dds_bytes[off:off + sz]))
        off += sz
        if lw == 1 and lh == 1:
            break
        lw, lh = max(1, lw // 2), max(1, lh // 2)
    return fmt, w, h, levels


def bake_pvrt_via_host_tools(
    tc: Toolchain,
    img,
    fmt: str,
    generate_mips: bool,
) -> Tuple[bytes, int, int, int]:
    """Encode image to SGX543-ready PVRTC via local psp2pvrt64 + psp2gxt."""
    if not (tc.psp2pvrt and tc.psp2gxt):
        raise RuntimeError(
            f"Format '{fmt}' requires local psp2pvrt64 + psp2gxt (pass --tools-dir) or choose p8/p4/dxt1/rgba4444."
        )
    w, h = img.size
    pw, ph = max(8, next_pow2(w)), max(8, next_pow2(h))
    if fmt in ("pvrt2", "pvrtii2"):
        pw = max(16, pw)
    if (pw, ph) != (w, h):
        img = img.resize((pw, ph), Image.Resampling.LANCZOS)
        w, h = pw, ph

    with tempfile.TemporaryDirectory(prefix="vbake_pvrt_") as td:
        td_path = Path(td)
        tga_p = td_path / "in.tga"
        pvr_p = td_path / "mid.pvr"
        gxt_p = td_path / "out.gxt"
        img.convert("RGBA").save(tga_p)

        pvrt_cmd = [
            str(tc.psp2pvrt),
            "-i", str(tga_p),
            "-o", str(pvr_p),
            "-f", PVRT_TOOL_FMT_ARG[fmt],
            "-m", "-1" if generate_mips else "0",
        ]
        r1 = subprocess.run(pvrt_cmd, capture_output=True, text=True)
        if r1.returncode != 0 or not pvr_p.is_file():
            raise RuntimeError(f"psp2pvrt failed:\n{r1.stdout}\n{r1.stderr}")

        r2 = subprocess.run([str(tc.psp2gxt), "-i", str(pvr_p), "-o", str(gxt_p)], capture_output=True, text=True)
        if r2.returncode != 0 or not gxt_p.is_file():
            raise RuntimeError(f"psp2gxt failed:\n{r2.stdout}\n{r2.stderr}")

        gxt = gxt_p.read_bytes()
        if gxt[:4] != b"GXT\x00":
            raise RuntimeError("Unexpected GXT output header")
        off, sz, _pidx, _flags, _ttype, _gfmt, gw, gh, mips, _pad = struct.unpack_from("<6IHHHH", gxt, 32)
        return gxt[off:off + sz], gw, gh, max(1, mips)


def pad_linear_rows(raw_bytes: bytes, w: int, h: int, elem_size: int) -> bytes:
    """Pad linear SGX543 texture rows to an 8-pixel stride alignment."""
    stride_px = align_up(w, 8)
    if stride_px == w:
        return raw_bytes
    row_in = w * elem_size
    row_out = stride_px * elem_size
    out = bytearray(row_out * h)
    for y in range(h):
        out[y * row_out:y * row_out + row_in] = raw_bytes[y * row_in:(y + 1) * row_in]
    return bytes(out)


def pack_linear_p4(idx_bytes: bytes, w: int, h: int) -> bytes:
    """Pack linear P4 nibbles with SGX543 8-pixel row stride alignment (low nibble = even X)."""
    stride_px = align_up(w, 8)
    row_bytes = stride_px // 2
    out = bytearray(row_bytes * h)
    for y in range(h):
        src_row = y * w
        dst_row = y * row_bytes
        for x in range(0, w, 2):
            lo = idx_bytes[src_row + x] & 0x0F
            hi = (idx_bytes[src_row + x + 1] & 0x0F) if (x + 1) < w else 0
            out[dst_row + (x >> 1)] = lo | (hi << 4)
    return bytes(out)


@dataclass
class BakedTexture:
    name: str
    hash64: int
    width: int
    height: int
    mip_count: int
    fmt_name: str
    flags: int
    src_bytes: int
    pixel_data: bytes
    palette_data: bytes = b""


def choose_auto_format(img, tc: Toolchain) -> str:
    """Pick the most CDRAM-efficient SGX543 format without unnecessary quality loss."""
    rgba = img if img.mode == "RGBA" else img.convert("RGBA")
    w, h = rgba.size
    has_alpha = rgba.getchannel("A").getextrema()[0] < 255
    colors = rgba.getcolors(maxcolors=257)
    uniq_count = len(colors) if colors is not None else 257

    if uniq_count <= 16:
        return "p4"
    if uniq_count <= 256:
        return "p8"
    if tc.psp2pvrt and tc.psp2gxt and is_pow2(w) and is_pow2(h) and w >= 8 and h >= 8:
        return "pvrt4"
    if not has_alpha and np is not None and w >= 4 and h >= 4:
        return "dxt1"
    return "p8"


def bake_single_texture(
    path: Path,
    name: str,
    fmt: str,
    tc: Toolchain,
    generate_mips: bool = True,
    srgb: bool = False,
    swizzle: bool = True,
) -> BakedTexture:
    h64 = fnv1a64(name)
    # Fast path for pre-compressed .dds DXT1/3/5 inputs
    if path.suffix.lower() == ".dds" and fmt in ("auto", "dxt1", "dxt3", "dxt5"):
        raw_dds = path.read_bytes()
        try:
            dds_fmt, w, h, levels = parse_dds_dxt(raw_dds)
            if fmt == "auto" or fmt == dds_fmt:
                if not swizzle:
                    raise ValueError(f"Linear layout (--linear) is not supported for compressed format '{dds_fmt}' on SGX543.")
                blk_size = 8 if dds_fmt == "dxt1" else 16
                blob = bytearray()
                for lw, lh, blk_bytes in levels:
                    bw, bh = max(1, (lw + 3) // 4), max(1, (lh + 3) // 4)
                    blob.extend(swizzle_to_sgx(blk_bytes, bw, bh, blk_size))
                pad = align_up(len(blob), 16) - len(blob)
                if pad:
                    blob.extend(b"\x00" * pad)
                flags = TEX_FLAG_SWIZZLED | (TEX_FLAG_SRGB if srgb else 0)
                if dds_fmt in ("dxt3", "dxt5"):
                    flags |= TEX_FLAG_HAS_ALPHA
                if not (is_pow2(w) and is_pow2(h)):
                    flags |= TEX_FLAG_NPOT
                return BakedTexture(
                    name=name, hash64=h64, width=w, height=h, mip_count=len(levels),
                    fmt_name=dds_fmt, flags=flags, src_bytes=w * h * 4, pixel_data=bytes(blob),
                )
        except ValueError as exc:
            if "Linear layout" in str(exc):
                raise
            pass  # Fall through to Pillow if uncompressed DDS

    if Image is None:
        raise RuntimeError("Pillow (PIL) is required to bake PNG/TGA/BMP images. Install with: pip install pillow")

    img = Image.open(path).convert("RGBA")
    w, h = img.size
    src_bytes = w * h * 4
    has_alpha = img.getchannel("A").getextrema()[0] < 255

    actual_fmt = choose_auto_format(img, tc) if fmt == "auto" else fmt.lower()
    if actual_fmt not in TEX_FMT_IDS:
        raise ValueError(f"Unknown texture format '{actual_fmt}'")
    if not swizzle and actual_fmt in ("dxt1", "dxt3", "dxt5", "pvrt2", "pvrt4", "pvrtii2", "pvrtii4"):
        raise ValueError(f"Linear layout (--linear) is not supported for compressed format '{actual_fmt}' on SGX543.")

    flags = (TEX_FLAG_SRGB if srgb else 0) | (TEX_FLAG_HAS_ALPHA if has_alpha else 0)

    # 1. Hardware PVRTC via psp2pvrt64 + psp2gxt
    if actual_fmt in PVRT_TOOL_FMT_ARG:
        blob, gw, gh, mips = bake_pvrt_via_host_tools(tc, img, actual_fmt, generate_mips)
        flags |= TEX_FLAG_SWIZZLED
        if not (is_pow2(gw) and is_pow2(gh)):
            flags |= TEX_FLAG_NPOT
        return BakedTexture(
            name=name, hash64=h64, width=gw, height=gh, mip_count=mips,
            fmt_name=actual_fmt, flags=flags, src_bytes=src_bytes, pixel_data=blob,
        )

    # 2. Native SGX543 Paletted P4 / P8 (quantize once, share palette across mip levels!)
    if actual_fmt in ("p4", "p8"):
        max_colors = 16 if actual_fmt == "p4" else 256
        # Quantize RGBA using Fast Octree (preserves alpha!)
        q_method = Image.Quantize.FASTOCTREE
        q0 = img.quantize(colors=max_colors, method=q_method, dither=Image.Dither.NONE)
        # Extract full RGBA palette: Pillow FASTOCTREE on RGBA images produces an RGBA palette
        # where getpalette("RGBA") returns [R,G,B,A,...], whereas getpalette() drops alpha!
        pal_rgba = bytearray(max_colors * 4)
        if q0.palette is not None and getattr(q0.palette, "mode", None) == "RGBA":
            raw_pal = q0.getpalette("RGBA") or []
            n_copy = min(len(raw_pal), max_colors * 4)
            pal_rgba[:n_copy] = bytes(raw_pal[:n_copy])
            for i in range(n_copy // 4, max_colors):
                pal_rgba[i * 4 + 3] = 255
        else:
            raw_pal = q0.getpalette() or []
            trans = q0.info.get("transparency")
            for i in range(max_colors):
                r = raw_pal[i * 3] if (i * 3 + 2) < len(raw_pal) else 0
                g = raw_pal[i * 3 + 1] if (i * 3 + 2) < len(raw_pal) else 0
                b = raw_pal[i * 3 + 2] if (i * 3 + 2) < len(raw_pal) else 0
                if isinstance(trans, (bytes, bytearray)) and i < len(trans):
                    a = trans[i]
                elif isinstance(trans, int) and i == trans:
                    a = 0
                else:
                    a = 255
                pal_rgba[i * 4:i * 4 + 4] = bytes([r, g, b, a])

        # Hoist palette float32 matrix and squared norms out of the mip loop
        pal_f32 = None
        pal_norm2 = None
        if np is not None:
            pal_f32 = np.frombuffer(pal_rgba, dtype=np.uint8).reshape(max_colors, 4).astype(np.float32)
            pal_norm2 = (pal_f32 * pal_f32).sum(axis=1)  # (K,)

        # Build mip chain mapped to the same shared palette
        # Note: SGX543 swizzled mipmaps work best on POT; for NPOT disable mips unless requested
        do_mips = generate_mips and is_pow2(w) and is_pow2(h)
        blob = bytearray()
        lw, lh = w, h
        cur_img = img
        mips = 0
        while True:
            if mips == 0:
                idx_bytes = q0.tobytes()
            else:
                # Map downsampled RGBA mip pixels to nearest entry in pal_rgba via BLAS SGEMM
                if np is not None and pal_f32 is not None and pal_norm2 is not None:
                    px = np.asarray(cur_img, dtype=np.float32).reshape(-1, 4)
                    out_idx = np.empty(len(px), dtype=np.uint8)
                    pal_t = pal_f32.T
                    for start in range(0, len(px), 8192):
                        chunk = px[start:start + 8192]
                        scores = pal_norm2[None, :] - 2.0 * (chunk @ pal_t)
                        out_idx[start:start + 8192] = scores.argmin(axis=1).astype(np.uint8)
                    idx_bytes = out_idx.tobytes()
                else:
                    idx_bytes = cur_img.quantize(palette=q0, dither=Image.Dither.NONE).tobytes()

            if actual_fmt == "p4":
                if swizzle:
                    blob.extend(swizzle_p4_to_sgx(idx_bytes, lw, lh))
                else:
                    blob.extend(pack_linear_p4(idx_bytes, lw, lh))
            else:
                blob.extend(swizzle_to_sgx(idx_bytes, lw, lh, 1) if swizzle else pad_linear_rows(idx_bytes, lw, lh, 1))

            mips += 1
            if not do_mips or (lw == 1 and lh == 1):
                break
            lw, lh = max(1, lw // 2), max(1, lh // 2)
            cur_img = cur_img.resize((lw, lh), Image.Resampling.BOX)

        pad = align_up(len(blob), 16) - len(blob)
        if pad:
            blob.extend(b"\x00" * pad)
        if swizzle:
            flags |= TEX_FLAG_SWIZZLED
        if not (is_pow2(w) and is_pow2(h)):
            flags |= TEX_FLAG_NPOT
        return BakedTexture(
            name=name, hash64=h64, width=w, height=h, mip_count=mips,
            fmt_name=actual_fmt, flags=flags, src_bytes=src_bytes,
            pixel_data=bytes(blob), palette_data=bytes(pal_rgba),
        )

    # 3. DXT1 from PNG/TGA (clean-room numpy BC1 + SGX543 Morton block swizzle)
    if actual_fmt == "dxt1":
        do_mips = generate_mips and is_pow2(w) and is_pow2(h)
        blob = bytearray()
        lw, lh = w, h
        cur_img = img
        mips = 0
        while True:
            blk = encode_dxt1_rgba(cur_img.tobytes(), lw, lh)
            bw, bh = max(1, (lw + 3) // 4), max(1, (lh + 3) // 4)
            blob.extend(swizzle_to_sgx(blk, bw, bh, 8) if swizzle else blk)
            mips += 1
            if not do_mips or (lw == 1 and lh == 1):
                break
            lw, lh = max(1, lw // 2), max(1, lh // 2)
            cur_img = cur_img.resize((lw, lh), Image.Resampling.BOX)
        pad = align_up(len(blob), 16) - len(blob)
        if pad:
            blob.extend(b"\x00" * pad)
        if swizzle:
            flags |= TEX_FLAG_SWIZZLED
        if not (is_pow2(w) and is_pow2(h)):
            flags |= TEX_FLAG_NPOT
        return BakedTexture(
            name=name, hash64=h64, width=w, height=h, mip_count=mips,
            fmt_name="dxt1", flags=flags, src_bytes=src_bytes, pixel_data=bytes(blob),
        )

    if actual_fmt in ("dxt3", "dxt5"):
        raise RuntimeError(f"Encoding '{actual_fmt}' from PNG/TGA requires pre-compressed .dds input; use pvrt4, dxt1, p8, or rgba4444.")

    # 4. Uncompressed SGX543 formats (RGBA8, RGB565, RGBA4444, RGBA5551, U8, L8A8)
    do_mips = generate_mips and is_pow2(w) and is_pow2(h)
    blob = bytearray()
    lw, lh = w, h
    cur_img = img
    mips = 0
    while True:
        conv, bpp = convert_uncompressed_pixels(cur_img.tobytes(), actual_fmt)
        blob.extend(swizzle_to_sgx(conv, lw, lh, bpp) if swizzle else pad_linear_rows(conv, lw, lh, bpp))
        mips += 1
        if not do_mips or (lw == 1 and lh == 1):
            break
        lw, lh = max(1, lw // 2), max(1, lh // 2)
        cur_img = cur_img.resize((lw, lh), Image.Resampling.BOX)

    pad = align_up(len(blob), 16) - len(blob)
    if pad:
        blob.extend(b"\x00" * pad)
    if swizzle:
        flags |= TEX_FLAG_SWIZZLED
    if not (is_pow2(w) and is_pow2(h)):
        flags |= TEX_FLAG_NPOT
    return BakedTexture(
        name=name, hash64=h64, width=w, height=h, mip_count=mips,
        fmt_name=actual_fmt, flags=flags, src_bytes=src_bytes, pixel_data=bytes(blob),
    )


def pack_vgxt(textures: List[BakedTexture], out_path: Path) -> None:
    """Pack pre-swizzled textures into a 64-byte aligned VitaBake .vgxt bank.

    Note: VitaBake's multi-texture bank uses magic "VGXT" v1 (with directory table),
    distinct from VitaGXM's single-texture .vgxt binary format.
    """
    seen: Dict[int, str] = {}
    for t in textures:
        if t.hash64 in seen:
            raise ValueError(f"Texture hash collision/duplicate 0x{t.hash64:016x}: {t.name} vs {seen[t.hash64]}")
        seen[t.hash64] = t.name

    items = sorted(textures, key=lambda t: t.hash64)
    hdr_size = 32
    dir_size = len(items) * 48
    str_offset = hdr_size + dir_size

    str_blob = bytearray()
    name_offsets: List[int] = []
    for t in items:
        name_offsets.append(str_offset + len(str_blob))
        str_blob.extend(t.name.encode("utf-8") + b"\x00")

    data_base = align_up(str_offset + len(str_blob), 64)
    str_pad = data_base - (str_offset + len(str_blob))

    payload = bytearray()
    tex_offsets: List[int] = []
    pal_offsets: List[int] = []
    for t in items:
        # 64-byte align each texture payload for DMA / CDRAM efficiency
        p0 = align_up(len(payload), 64)
        if p0 > len(payload):
            payload.extend(b"\x00" * (p0 - len(payload)))
        tex_offsets.append(data_base + len(payload))
        payload.extend(t.pixel_data)

        if t.palette_data:
            pp = align_up(len(payload), 64)
            if pp > len(payload):
                payload.extend(b"\x00" * (pp - len(payload)))
            pal_offsets.append(data_base + len(payload))
            payload.extend(t.palette_data)
        else:
            pal_offsets.append(0)

    dir_fmt = "<QIIIIIHHBBBBIII"
    assert struct.calcsize(dir_fmt) == 48
    out_path.parent.mkdir(parents=True, exist_ok=True)
    with out_path.open("wb") as f:
        f.write(struct.pack("<4sIIIIIII", b"VGXT", 1, len(items), 0, hdr_size, str_offset, data_base, 0))
        for t, noff, doff, poff in zip(items, name_offsets, tex_offsets, pal_offsets):
            f.write(struct.pack(
                dir_fmt,
                t.hash64,
                noff,
                doff,
                len(t.pixel_data),
                poff,
                len(t.palette_data),
                t.width,
                t.height,
                t.mip_count,
                TEX_FMT_IDS[t.fmt_name],
                t.flags,
                0,
                t.src_bytes,
                0,
                0,
            ))
        f.write(str_blob)
        if str_pad:
            f.write(b"\x00" * str_pad)
        f.write(payload)


# =============================================================================
# Offline .vgxm Mesh Baker (Forsyth 24-Entry SGX543 Cache + Quantized Streams)
# =============================================================================

@dataclass
class BakedMesh:
    name: str
    hash64: int
    vertex_count: int
    index_count: int
    vertex_stride: int
    layout: str
    index_format: int
    acmr_before: float
    acmr_after: float
    aabb_min: Tuple[float, float, float]
    aabb_max: Tuple[float, float, float]
    sphere: Tuple[float, float, float, float]
    vertex_data: bytes
    index_data: bytes


def _clamp(v: float, lo: float, hi: float) -> float:
    return lo if v < lo else (hi if v > hi else v)


def _pack_f16(v: float) -> bytes:
    return struct.pack("<e", _clamp(float(v), -65504.0, 65504.0))


def _pack_s16n(v: float) -> int:
    return int(round(_clamp(float(v), -1.0, 1.0) * 32767.0))


def _pack_s8n(v: float) -> int:
    return int(round(_clamp(float(v), -1.0, 1.0) * 127.0))


def _pack_u8n(v: float) -> int:
    return int(round(_clamp(float(v), 0.0, 1.0) * 255.0))


def compute_acmr(indices: Sequence[int], cache_size: int = SGX_VERTEX_CACHE_SIZE) -> float:
    """Simulate a post-transform FIFO vertex cache of `cache_size` entries and return ACMR."""
    tri_count = len(indices) // 3
    if tri_count == 0:
        return 0.0
    fifo: deque[int] = deque(maxlen=cache_size)
    in_cache = set()
    misses = 0
    for idx in indices:
        if idx not in in_cache:
            misses += 1
            if len(fifo) == cache_size:
                evicted = fifo.popleft()
                in_cache.discard(evicted)
            fifo.append(idx)
            in_cache.add(idx)
    return misses / float(tri_count)


def forsyth_optimize_indices(
    indices: Sequence[int],
    vertex_count: int,
    cache_size: int = SGX_VERTEX_CACHE_SIZE,
) -> List[int]:
    """Tom Forsyth linear-speed vertex-cache optimization tuned for SGX543 (24-entry cache)."""
    tri_count = len(indices) // 3
    if tri_count <= 1 or vertex_count <= 0:
        return list(indices)

    # Precompute cache position & valence score tables
    cache_decay_power = 1.5
    last_tri_score = 0.75
    valence_boost_scale = 2.0
    valence_boost_power = -0.5

    cache_scores = [0.0] * cache_size
    for i in range(cache_size):
        if i < 3:
            cache_scores[i] = last_tri_score
        else:
            scaler = 1.0 / float(max(1, cache_size - 3))
            s = 1.0 - float(i - 3) * scaler
            cache_scores[i] = max(0.0, s) ** cache_decay_power

    def calc_vscore(cache_pos: int, active_tris: int) -> float:
        if active_tris <= 0:
            return -1.0
        score = 0.0
        if 0 <= cache_pos < cache_size:
            score = cache_scores[cache_pos]
        score += valence_boost_scale * (float(active_tris) ** valence_boost_power)
        return score

    # Build vertex -> triangle adjacency
    vert_tris: List[List[int]] = [[] for _ in range(vertex_count)]
    tri_verts: List[Tuple[int, int, int]] = []
    for t in range(tri_count):
        v0 = int(indices[t * 3])
        v1 = int(indices[t * 3 + 1])
        v2 = int(indices[t * 3 + 2])
        tri_verts.append((v0, v1, v2))
        vert_tris[v0].append(t)
        if v1 != v0:
            vert_tris[v1].append(t)
        if v2 != v0 and v2 != v1:
            vert_tris[v2].append(t)

    v_active = [len(ts) for ts in vert_tris]
    v_cache_pos = [-1] * vertex_count
    v_score = [calc_vscore(-1, v_active[v]) for v in range(vertex_count)]

    tri_emitted = [False] * tri_count
    tri_score = [v_score[a] + v_score[b] + v_score[c] for (a, b, c) in tri_verts]

    cache: List[int] = []
    out_indices: List[int] = []
    scan_cursor = 0

    # Pick initial best triangle
    best_tri = max(range(tri_count), key=lambda t: tri_score[t])

    for _ in range(tri_count):
        if best_tri < 0 or tri_emitted[best_tri]:
            # Fallback scan for next highest-scoring unemitted triangle
            while scan_cursor < tri_count and tri_emitted[scan_cursor]:
                scan_cursor += 1
            best_tri = scan_cursor
            best_s = -1.0
            for t in range(scan_cursor, tri_count):
                if not tri_emitted[t] and tri_score[t] > best_s:
                    best_s = tri_score[t]
                    best_tri = t

        tri_emitted[best_tri] = True
        a, b, c = tri_verts[best_tri]
        out_indices.extend((a, b, c))

        # Move triangle's vertices to front of LRU cache & decrement active valence
        touched_verts = []
        for v in (a, b, c):
            if v not in touched_verts:
                touched_verts.append(v)
                v_active[v] -= 1
                if v_cache_pos[v] >= 0:
                    cache.remove(v)
        cache = touched_verts + cache

        # Evict anything beyond cache_size
        evicted: List[int] = []
        if len(cache) > cache_size:
            evicted = cache[cache_size:]
            cache = cache[:cache_size]

        # Recompute scores for cached + evicted vertices and update adjacent triangle scores
        next_best_tri = -1
        next_best_score = -1.0

        for pos, v in enumerate(cache):
            v_cache_pos[v] = pos
            old_s = v_score[v]
            new_s = calc_vscore(pos, v_active[v])
            v_score[v] = new_s
            delta = new_s - old_s
            for t in vert_tris[v]:
                if not tri_emitted[t]:
                    ts = tri_score[t] + delta
                    tri_score[t] = ts
                    if ts > next_best_score:
                        next_best_score = ts
                        next_best_tri = t

        for v in evicted:
            v_cache_pos[v] = -1
            old_s = v_score[v]
            new_s = calc_vscore(-1, v_active[v])
            v_score[v] = new_s
            delta = new_s - old_s
            if delta != 0.0:
                for t in vert_tris[v]:
                    if not tri_emitted[t]:
                        tri_score[t] += delta

        best_tri = next_best_tri

    return out_indices


def optimize_vertex_fetch(
    positions: Sequence[Tuple[float, float, float]],
    normals: Sequence[Tuple[float, float, float]],
    uvs: Sequence[Tuple[float, float]],
    colors: Sequence[Tuple[float, float, float, float]],
    indices: Sequence[int],
):
    """Reorder vertices sequentially by first appearance in `indices` for linear GPU fetches."""
    remap: Dict[int, int] = {}
    new_pos: List[Tuple[float, float, float]] = []
    new_nrm: List[Tuple[float, float, float]] = []
    new_uv: List[Tuple[float, float]] = []
    new_col: List[Tuple[float, float, float, float]] = []
    new_idx: List[int] = []

    for old_i in indices:
        ni = remap.get(old_i)
        if ni is None:
            ni = len(new_pos)
            remap[old_i] = ni
            new_pos.append(positions[old_i])
            new_nrm.append(normals[old_i])
            new_uv.append(uvs[old_i])
            new_col.append(colors[old_i])
        new_idx.append(ni)
    return new_pos, new_nrm, new_uv, new_col, new_idx


def quantize_vertices(
    positions: Sequence[Tuple[float, float, float]],
    normals: Sequence[Tuple[float, float, float]],
    uvs: Sequence[Tuple[float, float]],
    colors: Sequence[Tuple[float, float, float, float]],
    layout: str = "compact20",
) -> bytes:
    """Pack vertices into a compact SGX543 hardware-decodable vertex stream (16B, 20B, or 24B)."""
    if layout not in MESH_LAYOUT_IDS:
        raise ValueError(f"Unsupported mesh layout: {layout}")
    out = bytearray()
    if layout == "compact16":
        # 16B: F16x3 pos (6B) + F16x2 uv (4B) + S8Nx3 nrm (3B) + U8Nx3 rgb (3B)
        for p, n, uv, c in zip(positions, normals, uvs, colors):
            out.extend(struct.pack(
                "<eeeeebbbBBB",
                _clamp(p[0], -65504.0, 65504.0),
                _clamp(p[1], -65504.0, 65504.0),
                _clamp(p[2], -65504.0, 65504.0),
                _clamp(uv[0], -65504.0, 65504.0),
                _clamp(uv[1], -65504.0, 65504.0),
                _pack_s8n(n[0]), _pack_s8n(n[1]), _pack_s8n(n[2]),
                _pack_u8n(c[0]), _pack_u8n(c[1]), _pack_u8n(c[2]),
            ))
    elif layout == "compact20":
        # 20B: F16x3 pos (6B) + F16x2 uv (4B) + S16Nx3 nrm (6B) + U8Nx4 rgba (4B)
        for p, n, uv, c in zip(positions, normals, uvs, colors):
            out.extend(struct.pack(
                "<eeeeehhhBBBB",
                _clamp(p[0], -65504.0, 65504.0),
                _clamp(p[1], -65504.0, 65504.0),
                _clamp(p[2], -65504.0, 65504.0),
                _clamp(uv[0], -65504.0, 65504.0),
                _clamp(uv[1], -65504.0, 65504.0),
                _pack_s16n(n[0]), _pack_s16n(n[1]), _pack_s16n(n[2]),
                _pack_u8n(c[0]), _pack_u8n(c[1]), _pack_u8n(c[2]), _pack_u8n(c[3]),
            ))
    else:
        # compact24 (24B): F16x4 pos (8B) + F16x2 uv (4B) + S16Nx4 nrm (8B) + U8Nx4 rgba (4B)
        for p, n, uv, c in zip(positions, normals, uvs, colors):
            out.extend(struct.pack(
                "<eeeeeehhhhBBBB",
                _clamp(p[0], -65504.0, 65504.0),
                _clamp(p[1], -65504.0, 65504.0),
                _clamp(p[2], -65504.0, 65504.0),
                1.0,
                _clamp(uv[0], -65504.0, 65504.0),
                _clamp(uv[1], -65504.0, 65504.0),
                _pack_s16n(n[0]), _pack_s16n(n[1]), _pack_s16n(n[2]), 0,
                _pack_u8n(c[0]), _pack_u8n(c[1]), _pack_u8n(c[2]), _pack_u8n(c[3]),
            ))
    return bytes(out)


def dequantize_vertices(vb_bytes: bytes, vertex_count: int, layout: str = "compact20"):
    """Decode quantized .vgxm vertex bytes back to float tuples (for inspection & round-trip tests)."""
    stride = MESH_LAYOUT_STRIDES[layout]
    positions: List[Tuple[float, float, float]] = []
    normals: List[Tuple[float, float, float]] = []
    uvs: List[Tuple[float, float]] = []
    colors: List[Tuple[float, float, float, float]] = []

    for i in range(vertex_count):
        off = i * stride
        if layout == "compact16":
            px, py, pz, u, v, nx, ny, nz, r, g, b = struct.unpack_from("<eeeeebbbBBB", vb_bytes, off)
            positions.append((float(px), float(py), float(pz)))
            uvs.append((float(u), float(v)))
            normals.append((nx / 127.0, ny / 127.0, nz / 127.0))
            colors.append((r / 255.0, g / 255.0, b / 255.0, 1.0))
        elif layout == "compact20":
            px, py, pz, u, v, nx, ny, nz, r, g, b, a = struct.unpack_from("<eeeeehhhBBBB", vb_bytes, off)
            positions.append((float(px), float(py), float(pz)))
            uvs.append((float(u), float(v)))
            normals.append((nx / 32767.0, ny / 32767.0, nz / 32767.0))
            colors.append((r / 255.0, g / 255.0, b / 255.0, a / 255.0))
        else:
            px, py, pz, _pw, u, v, nx, ny, nz, _nw, r, g, b, a = struct.unpack_from("<eeeeeehhhhBBBB", vb_bytes, off)
            positions.append((float(px), float(py), float(pz)))
            uvs.append((float(u), float(v)))
            normals.append((nx / 32767.0, ny / 32767.0, nz / 32767.0))
            colors.append((r / 255.0, g / 255.0, b / 255.0, a / 255.0))
    return positions, normals, uvs, colors


def compute_mesh_bounds(
    positions: Sequence[Tuple[float, float, float]],
) -> Tuple[Tuple[float, float, float], Tuple[float, float, float], Tuple[float, float, float, float]]:
    if not positions:
        return (0.0, 0.0, 0.0), (0.0, 0.0, 0.0), (0.0, 0.0, 0.0, 0.0)
    min_x = min(p[0] for p in positions)
    min_y = min(p[1] for p in positions)
    min_z = min(p[2] for p in positions)
    max_x = max(p[0] for p in positions)
    max_y = max(p[1] for p in positions)
    max_z = max(p[2] for p in positions)
    cx = (min_x + max_x) * 0.5
    cy = (min_y + max_y) * 0.5
    cz = (min_z + max_z) * 0.5
    r2 = 0.0
    for px, py, pz in positions:
        dx = px - cx
        dy = py - cy
        dz = pz - cz
        d2 = dx * dx + dy * dy + dz * dz
        if d2 > r2:
            r2 = d2
    return (min_x, min_y, min_z), (max_x, max_y, max_z), (cx, cy, cz, math.sqrt(r2))


def parse_obj_mesh(path: Path):
    """Parse Wavefront .obj geometry into deduplicated vertex arrays + triangle indices."""
    raw_pos: List[Tuple[float, float, float]] = []
    raw_col: List[Tuple[float, float, float, float]] = []
    raw_uv: List[Tuple[float, float]] = []
    raw_nrm: List[Tuple[float, float, float]] = []
    raw_faces: List[List[Tuple[int, int, int]]] = []

    def resolve_idx(tok: str, count: int) -> int:
        if not tok:
            return -1
        idx = int(tok)
        return (count + idx) if idx < 0 else (idx - 1)

    for raw_line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        line = raw_line.strip()
        if not line or line.startswith("#"):
            continue
        parts = line.split()
        tag = parts[0]
        if tag == "v" and len(parts) >= 4:
            raw_pos.append((float(parts[1]), float(parts[2]), float(parts[3])))
            if len(parts) >= 7:
                a = float(parts[7]) if len(parts) >= 8 else 1.0
                raw_col.append((float(parts[4]), float(parts[5]), float(parts[6]), a))
            else:
                raw_col.append((1.0, 1.0, 1.0, 1.0))
        elif tag == "vt" and len(parts) >= 3:
            raw_uv.append((float(parts[1]), float(parts[2])))
        elif tag == "vn" and len(parts) >= 4:
            nx, ny, nz = float(parts[1]), float(parts[2]), float(parts[3])
            mag = math.sqrt(nx * nx + ny * ny + nz * nz)
            if mag > 1e-8:
                nx /= mag
                ny /= mag
                nz /= mag
            else:
                nx, ny, nz = 0.0, 1.0, 0.0
            raw_nrm.append((nx, ny, nz))
        elif tag == "f" and len(parts) >= 4:
            poly: List[Tuple[int, int, int]] = []
            for vtok in parts[1:]:
                comps = vtok.split("/")
                vi = resolve_idx(comps[0], len(raw_pos))
                ti = resolve_idx(comps[1], len(raw_uv)) if len(comps) > 1 else -1
                ni = resolve_idx(comps[2], len(raw_nrm)) if len(comps) > 2 else -1
                poly.append((vi, ti, ni))
            for k in range(1, len(poly) - 1):
                raw_faces.append([poly[0], poly[k], poly[k + 1]])

    if not raw_faces:
        raise ValueError(f"OBJ contains no faces: {path}")

    # Compute area-weighted smooth normals per position if any face lacks normals
    needs_auto_nrm = any(ni < 0 or ni >= len(raw_nrm) for tri in raw_faces for _, _, ni in tri)
    auto_nrm = [[0.0, 0.0, 0.0] for _ in range(len(raw_pos))]
    if needs_auto_nrm:
        for tri in raw_faces:
            p0 = raw_pos[tri[0][0]]
            p1 = raw_pos[tri[1][0]]
            p2 = raw_pos[tri[2][0]]
            ux, uy, uz = p1[0] - p0[0], p1[1] - p0[1], p1[2] - p0[2]
            vx, vy, vz = p2[0] - p0[0], p2[1] - p0[1], p2[2] - p0[2]
            fnx = uy * vz - uz * vy
            fny = uz * vx - ux * vz
            fnz = ux * vy - uy * vx
            for vi, _, _ in tri:
                auto_nrm[vi][0] += fnx
                auto_nrm[vi][1] += fny
                auto_nrm[vi][2] += fnz
        for acc in auto_nrm:
            mag = math.sqrt(acc[0] * acc[0] + acc[1] * acc[1] + acc[2] * acc[2])
            if mag > 1e-8:
                acc[0] /= mag
                acc[1] /= mag
                acc[2] /= mag
            else:
                acc[0], acc[1], acc[2] = 0.0, 1.0, 0.0

    vert_map: Dict[Tuple[int, int, int], int] = {}
    positions: List[Tuple[float, float, float]] = []
    normals: List[Tuple[float, float, float]] = []
    uvs: List[Tuple[float, float]] = []
    colors: List[Tuple[float, float, float, float]] = []
    indices: List[int] = []

    for tri in raw_faces:
        for vi, ti, ni in tri:
            key = (vi, ti, ni)
            out_i = vert_map.get(key)
            if out_i is None:
                out_i = len(positions)
                vert_map[key] = out_i
                positions.append(raw_pos[vi])
                colors.append(raw_col[vi])
                uvs.append(raw_uv[ti] if 0 <= ti < len(raw_uv) else (0.0, 0.0))
                if 0 <= ni < len(raw_nrm):
                    normals.append(raw_nrm[ni])
                else:
                    an = auto_nrm[vi]
                    normals.append((an[0], an[1], an[2]))
            indices.append(out_i)

    return positions, normals, uvs, colors, indices


def bake_single_mesh(
    path: Path,
    name: str,
    layout: str = "compact20",
    optimize_cache: bool = True,
) -> BakedMesh:
    positions, normals, uvs, colors, indices = parse_obj_mesh(path)
    acmr_before = compute_acmr(indices, SGX_VERTEX_CACHE_SIZE)
    if optimize_cache:
        indices = forsyth_optimize_indices(indices, len(positions), SGX_VERTEX_CACHE_SIZE)
        positions, normals, uvs, colors, indices = optimize_vertex_fetch(
            positions, normals, uvs, colors, indices
        )
    acmr_after = compute_acmr(indices, SGX_VERTEX_CACHE_SIZE)
    aabb_min, aabb_max, sphere = compute_mesh_bounds(positions)
    vb = quantize_vertices(positions, normals, uvs, colors, layout=layout)

    if len(positions) <= 65535:
        idx_fmt = MESH_INDEX_U16
        ib = struct.pack(f"<{len(indices)}H", *indices)
    else:
        idx_fmt = MESH_INDEX_U32
        ib = struct.pack(f"<{len(indices)}I", *indices)

    return BakedMesh(
        name=name,
        hash64=fnv1a64(name),
        vertex_count=len(positions),
        index_count=len(indices),
        vertex_stride=MESH_LAYOUT_STRIDES[layout],
        layout=layout,
        index_format=idx_fmt,
        acmr_before=acmr_before,
        acmr_after=acmr_after,
        aabb_min=aabb_min,
        aabb_max=aabb_max,
        sphere=sphere,
        vertex_data=vb,
        index_data=ib,
    )


def pack_vgxm(meshes: List[BakedMesh], out_path: Path) -> None:
    """Pack Forsyth-optimized, quantized meshes into a 64-byte aligned .vgxm mesh bank."""
    seen: Dict[int, str] = {}
    for m in meshes:
        if m.hash64 in seen:
            raise ValueError(f"Mesh hash collision/duplicate 0x{m.hash64:016x}: {m.name} vs {seen[m.hash64]}")
        seen[m.hash64] = m.name

    items = sorted(meshes, key=lambda m: m.hash64)
    hdr_size = 32
    dir_fmt = "<QIIIIIIIHBBHH3f3f4f3I"
    dir_entry_size = struct.calcsize(dir_fmt)
    assert dir_entry_size == 96, f"Expected 96B VGXM dir entry, got {dir_entry_size}"
    dir_size = len(items) * dir_entry_size
    str_offset = hdr_size + dir_size

    str_blob = bytearray()
    name_offsets: List[int] = []
    for m in items:
        name_offsets.append(str_offset + len(str_blob))
        str_blob.extend(m.name.encode("utf-8") + b"\x00")

    data_base = align_up(str_offset + len(str_blob), 64)
    str_pad = data_base - (str_offset + len(str_blob))

    payload = bytearray()
    vb_offsets: List[int] = []
    ib_offsets: List[int] = []
    for m in items:
        p_vb = align_up(len(payload), 64)
        if p_vb > len(payload):
            payload.extend(b"\x00" * (p_vb - len(payload)))
        vb_offsets.append(data_base + len(payload))
        payload.extend(m.vertex_data)

        p_ib = align_up(len(payload), 64)
        if p_ib > len(payload):
            payload.extend(b"\x00" * (p_ib - len(payload)))
        ib_offsets.append(data_base + len(payload))
        payload.extend(m.index_data)

    out_path.parent.mkdir(parents=True, exist_ok=True)
    with out_path.open("wb") as f:
        f.write(struct.pack("<4sIIIIIII", b"VGXM", 1, len(items), 0, hdr_size, str_offset, data_base, 0))
        for m, noff, vboff, iboff in zip(items, name_offsets, vb_offsets, ib_offsets):
            acmr_u16 = min(65535, int(round(m.acmr_after * 1000.0)))
            f.write(struct.pack(
                dir_fmt,
                m.hash64,
                noff,
                vboff,
                len(m.vertex_data),
                iboff,
                len(m.index_data),
                m.vertex_count,
                m.index_count,
                m.vertex_stride,
                MESH_LAYOUT_IDS[m.layout],
                m.index_format,
                acmr_u16,
                0,
                m.aabb_min[0], m.aabb_min[1], m.aabb_min[2],
                m.aabb_max[0], m.aabb_max[1], m.aabb_max[2],
                m.sphere[0], m.sphere[1], m.sphere[2], m.sphere[3],
                0, 0, 0,
            ))
        f.write(str_blob)
        if str_pad:
            f.write(b"\x00" * str_pad)
        f.write(payload)


# =============================================================================
# CLI Subcommands
# =============================================================================

def cmd_probe(args: argparse.Namespace) -> int:
    tc = discover_toolchain(args.tools_dir)
    rows = [
        ("psp2cgc (offline Cg->GXP)", tc.psp2cgc),
        ("psp2shaderperf (SGX543 USSE audit)", tc.psp2shaderperf),
        ("psp2gxpstrip (GXP symbol stripper)", tc.psp2gxpstrip),
        ("psp2pvrt64 (PVRTC2/4 compressor)", tc.psp2pvrt),
        ("psp2gxt (GXT hardware swizzler)", tc.psp2gxt),
    ]
    print("=== VitaBake Toolchain Probe ===")
    for label, p in rows:
        status = str(p) if p else "not found"
        print(f"  {label:<36} : {status}")
    print(f"  {'Python Pillow (PIL)':<36} : {'available' if Image is not None else 'missing'}")
    print(f"  {'Python NumPy (fast swizzle/DXT1)':<36} : {'available' if np is not None else 'missing'}")
    return 0


def _collect_shader_inputs(inputs: Sequence[str]) -> List[Tuple[Path, str]]:
    found: List[Tuple[Path, str]] = []
    exts = {".cg", ".vcg", ".fcg"}
    for item in inputs:
        p = Path(item)
        if p.is_dir():
            for f in sorted(p.rglob("*")):
                if f.is_file() and f.suffix.lower() in exts:
                    rel = f.relative_to(p).with_suffix("").as_posix()
                    found.append((f, rel))
        elif p.is_file():
            found.append((p, p.stem))
        else:
            raise FileNotFoundError(f"Shader input not found: {item}")
    return found


_INCLUDE_RE = re.compile(r'^\s*#\s*include\s*[<"]([^">]+)[">]', re.MULTILINE)


def _hash_shader_includes(
    src: Path,
    src_text: str,
    include_dirs: Sequence[str],
    visited: Optional[set] = None,
    depth: int = 0,
) -> str:
    if depth > 16:
        return ""
    if visited is None:
        visited = {src.resolve()}
    h = hashlib.sha256()
    search_roots = [src.parent] + [Path(d) for d in include_dirs]
    for inc_name in _INCLUDE_RE.findall(src_text):
        for root in search_roots:
            cand = root / inc_name
            if cand.is_file():
                rp = cand.resolve()
                if rp not in visited:
                    visited.add(rp)
                    inc_text = cand.read_text(encoding="utf-8", errors="replace")
                    h.update(str(rp).encode("utf-8"))
                    h.update(b"\x00")
                    h.update(inc_text.encode("utf-8"))
                    h.update(_hash_shader_includes(cand, inc_text, include_dirs, visited, depth + 1).encode("ascii"))
                break
    return h.hexdigest()


def cmd_shaders(args: argparse.Namespace) -> int:
    tc = discover_toolchain(args.tools_dir)
    files = _collect_shader_inputs(args.inputs)
    if not files:
        print("No .cg shader files found.", file=sys.stderr)
        return 1

    cache_dir = Path(args.cache_dir) if args.cache_dir else None
    if cache_dir:
        cache_dir.mkdir(parents=True, exist_ok=True)

    inc_dirs = tuple(args.include or ())
    defines = tuple(args.define or ())
    want_audit = bool(args.audit or args.audit_md or args.audit_json)
    split_alphatest = bool(getattr(args, "split_alphatest", False))

    # Optional --split-alphatest: synthesize zero-discard `<name>_opaque` sibling variants
    # for alpha-tested fragment shaders to preserve SGX543 TBDR Hidden Surface Removal.
    existing_names = {name for _, name in files}
    compile_items: List[Tuple[Path, str, Optional[str]]] = [(src, name, None) for src, name in files]
    if split_alphatest:
        extra_items: List[Tuple[Path, str, Optional[str]]] = []
        for src, name in files:
            src_text = src.read_text(encoding="utf-8", errors="replace")
            if detect_shader_stage(src, src_text) == STAGE_FRAGMENT:
                opaque_name = f"{name}_opaque"
                if opaque_name not in existing_names:
                    opaque_src = generate_opaque_alphatest_variant(src_text)
                    if opaque_src is not None:
                        existing_names.add(opaque_name)
                        extra_items.append((src, opaque_name, opaque_src))
        compile_items.extend(extra_items)

    def build_one(job_args: Tuple[int, Path, str, Optional[str], Path]):
        idx, src, name, override_text, td_path = job_args
        src_text = override_text if override_text is not None else src.read_text(encoding="utf-8", errors="replace")
        stage = detect_shader_stage(src, src_text)
        stage_str = "vert" if stage == STAGE_VERTEX else "frag"
        inc_hash = _hash_shader_includes(src, src_text, inc_dirs)

        cache_key = hashlib.sha256(
            f"{src_text}|{inc_hash}|{stage}|{args.opt}|{args.fast_precision}|{args.entry}|{args.strip}|{bool(tc.psp2gxpstrip)}|{inc_dirs}|{defines}".encode("utf-8")
        ).hexdigest()[:24]
        cached_gxp = (cache_dir / f"{cache_key}.gxp") if cache_dir else None
        cached_meta = (cache_dir / f"{cache_key}.meta") if cache_dir else None
        tmp_gxp = td_path / f"{idx}_{sanitize_c_ident(name)}.gxp"
        compile_src = src
        if override_text is not None:
            compile_src = td_path / f"{idx}_{sanitize_c_ident(name)}.cg"
            compile_src.write_text(override_text, encoding="utf-8")

        hit = False
        diag: List[str] = []
        if cached_gxp and cached_gxp.is_file():
            gxp_bytes = cached_gxp.read_bytes()
            was_stripped = (
                cached_meta.read_text(encoding="ascii").strip() == "1"
                if (cached_meta and cached_meta.is_file())
                else False
            )
            tmp_gxp.write_bytes(gxp_bytes)
            hit = True
        else:
            gxp_bytes, diag, was_stripped = compile_cg_psp2cgc(
                tc, compile_src, tmp_gxp, stage,
                opt_level=args.opt,
                fast_precision=args.fast_precision,
                entry=args.entry,
                include_dirs=inc_dirs,
                defines=defines,
                strip=args.strip,
            )
            tmp_gxp.write_bytes(gxp_bytes)
            if cached_gxp and cached_meta:
                cached_gxp.write_bytes(gxp_bytes)
                cached_meta.write_text("1" if was_stripped else "0", encoding="ascii")

        eflags = stage | (SHADER_FLAG_STRIPPED if was_stripped else 0)
        h64 = fnv1a64(name)
        rep = run_shaderperf(tc, tmp_gxp, name, stage_str) if want_audit else None
        if want_audit and rep is None:
            rep = audit_cg_source(name, src_text, stage)
        return (h64, name, gxp_bytes, eflags), rep, hit, diag

    bank_entries: List[Tuple[int, str, bytes, int]] = []
    reports: List[ShaderPerfReport] = []
    cache_hits = 0
    jobs = max(1, int(getattr(args, "jobs", 1) or 1))

    with tempfile.TemporaryDirectory(prefix="vbake_sh_") as td:
        td_path = Path(td)
        work = [(idx, src, name, ov, td_path) for idx, (src, name, ov) in enumerate(compile_items)]
        if jobs > 1 and len(work) > 1:
            with ThreadPoolExecutor(max_workers=min(jobs, len(work))) as ex:
                results = list(ex.map(build_one, work))
        else:
            results = [build_one(w) for w in work]

        for entry, rep, hit, diag in results:
            bank_entries.append(entry)
            if hit:
                cache_hits += 1
            if args.verbose and diag:
                for ln in diag:
                    print(f"  [{entry[1]}] {ln}")
            if rep:
                reports.append(rep)

    out_path = Path(args.output)
    pack_vgxb(bank_entries, out_path, bank_flags=0)
    print(f"Baked {len(bank_entries)} shaders ({cache_hits} cached) -> {out_path} ({out_path.stat().st_size:,} bytes)")

    if args.emit_header:
        emit_shader_header(bank_entries, Path(args.emit_header))
        print(f"Emitted C header -> {args.emit_header}")

    if reports:
        write_audit_reports(
            reports,
            md_path=Path(args.audit_md) if args.audit_md else None,
            json_path=Path(args.audit_json) if args.audit_json else None,
        )
    return 0


def cmd_harvest(args: argparse.Namespace) -> int:
    """Ingest a VitaLens runtime shader-miss dump (shaders/manifest.tsv + *.cg)."""
    tc = discover_toolchain(args.tools_dir)
    dump_dir = Path(args.dump_dir)
    manifest = dump_dir / "manifest.tsv"
    if not manifest.is_file():
        print(f"VitaLens manifest.tsv not found in {dump_dir}", file=sys.stderr)
        return 1

    rows: List[Tuple[int, str, Path]] = []
    seen_hashes = set()
    for line in manifest.read_text(encoding="utf-8", errors="replace").splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        parts = line.split("\t")
        if len(parts) < 2:
            continue
        try:
            h64 = int(parts[0], 16)
        except ValueError:
            continue
        if h64 in seen_hashes:
            continue
        seen_hashes.add(h64)
        ext = parts[1].strip() or "cg"
        src = dump_dir / f"{parts[0]}.{ext}"
        if src.is_file():
            rows.append((h64, ext, src))

    if not rows:
        print("No valid harvested shaders found in manifest.tsv.", file=sys.stderr)
        return 1

    bank_entries: List[Tuple[int, str, bytes, int]] = []
    reports: List[ShaderPerfReport] = []
    raw_hash_mode = (args.key_mode == "raw-hash")

    with tempfile.TemporaryDirectory(prefix="vbake_harv_") as td:
        td_path = Path(td)
        for idx, (h64, ext, src) in enumerate(rows):
            src_text = src.read_text(encoding="utf-8", errors="replace")
            if ext.lower() in ("vp", "vs", "vert", "vcg"):
                stage = STAGE_VERTEX
            elif ext.lower() in ("fp", "fs", "frag", "fcg"):
                stage = STAGE_FRAGMENT
            else:
                stage = detect_shader_stage(src, src_text)
            stage_str = "vert" if stage == STAGE_VERTEX else "frag"
            prefix = "v" if stage == STAGE_VERTEX else "f"
            name = f"{prefix}_{h64:016x}"
            tmp_gxp = td_path / f"{idx}_{name}.gxp"

            gxp_bytes, _, was_stripped = compile_cg_psp2cgc(
                tc, src, tmp_gxp, stage,
                opt_level=args.opt,
                fast_precision=args.fast_precision,
                strip=args.strip,
            )
            tmp_gxp.write_bytes(gxp_bytes)
            eflags = stage | (SHADER_FLAG_STRIPPED if was_stripped else 0)
            entry_hash = h64 if raw_hash_mode else fnv1a64(name)
            bank_entries.append((entry_hash, name, gxp_bytes, eflags))

            if args.audit or args.audit_md or args.audit_json:
                rep = run_shaderperf(tc, tmp_gxp, name, stage_str)
                if rep:
                    reports.append(rep)

    out_path = Path(args.output)
    pack_vgxb(bank_entries, out_path, bank_flags=(SBANK_FLAG_RAW_HASH if raw_hash_mode else 0))
    print(f"Harvested & baked {len(bank_entries)} runtime shaders -> {out_path} ({out_path.stat().st_size:,} bytes, key_mode={args.key_mode})")
    if reports:
        write_audit_reports(
            reports,
            md_path=Path(args.audit_md) if args.audit_md else None,
            json_path=Path(args.audit_json) if args.audit_json else None,
        )
    return 0


def cmd_audit(args: argparse.Namespace) -> int:
    tc = discover_toolchain(args.tools_dir)
    reports: List[ShaderPerfReport] = []
    needs_shaderperf = False

    with tempfile.TemporaryDirectory(prefix="vbake_audit_") as td:
        td_path = Path(td)
        for item in args.inputs:
            p = Path(item)
            if p.is_file() and p.suffix.lower() in (".cg", ".vcg", ".fcg"):
                src_text = p.read_text(encoding="utf-8", errors="replace")
                stage = detect_shader_stage(p, src_text)
                reports.append(audit_cg_source(p.stem, src_text, stage))
            elif p.is_file() and p.suffix.lower() in (".vgxb", ".gxb"):
                needs_shaderperf = True
                if tc.psp2shaderperf:
                    blob = p.read_bytes()
                    if len(blob) < 16 or blob[:4] != b"VGXB":
                        raise ValueError(f"Not a valid VGXB bank: {p}")
                    _, ver, count, _ = struct.unpack_from("<4sIII", blob, 0)
                    for i in range(count):
                        _, noff, doff, dsz, eflags = struct.unpack_from("<QIIII", blob, 16 + i * 24)
                        end = blob.index(b"\x00", noff)
                        name = blob[noff:end].decode("utf-8", errors="replace")
                        stage_id = eflags & 0x03
                        stage_str = "vert" if stage_id == STAGE_VERTEX else ("frag" if stage_id == STAGE_FRAGMENT else "gxp")
                        tmp = td_path / f"b_{i}.gxp"
                        tmp.write_bytes(blob[doff:doff + dsz])
                        rep = run_shaderperf(tc, tmp, name, stage_str)
                        if rep:
                            reports.append(rep)
            elif p.is_dir():
                for f in sorted(p.rglob("*.cg")):
                    rel = f.relative_to(p).with_suffix("").as_posix()
                    src_text = f.read_text(encoding="utf-8", errors="replace")
                    stage = detect_shader_stage(f, src_text)
                    reports.append(audit_cg_source(rel, src_text, stage))
                for f in sorted(p.rglob("*.gxp")):
                    needs_shaderperf = True
                    if tc.psp2shaderperf:
                        rep = run_shaderperf(tc, f, f.stem, "gxp")
                        if rep:
                            reports.append(rep)
            elif p.is_file():
                needs_shaderperf = True
                if tc.psp2shaderperf:
                    rep = run_shaderperf(tc, p, p.stem, "gxp")
                    if rep:
                        reports.append(rep)

    if not reports:
        if needs_shaderperf and not tc.psp2shaderperf:
            print("psp2shaderperf not found. Pass --tools-dir <path> or set VITA_HOST_TOOLS (or pass .cg sources for static audit).", file=sys.stderr)
        else:
            print("No .cg or .gxp shaders audited.", file=sys.stderr)
        return 1

    write_audit_reports(
        reports,
        md_path=Path(args.md) if args.md else None,
        json_path=Path(args.json) if args.json else None,
    )
    return 0


def cmd_textures(args: argparse.Namespace) -> int:
    tc = discover_toolchain(args.tools_dir)
    img_exts = {".png", ".tga", ".bmp", ".dds", ".jpg", ".jpeg"}
    files: List[Tuple[Path, str]] = []

    for item in args.inputs:
        p = Path(item)
        if p.is_dir():
            for f in sorted(p.rglob("*")):
                if f.is_file() and f.suffix.lower() in img_exts:
                    rel = f.relative_to(p).with_suffix("").as_posix()
                    files.append((f, rel))
        elif p.is_file():
            files.append((p, p.stem))
        else:
            raise FileNotFoundError(f"Texture input not found: {item}")

    if not files:
        print("No input textures found.", file=sys.stderr)
        return 1

    jobs = max(1, int(getattr(args, "jobs", 1) or 1))

    def bake_one(item: Tuple[Path, str]) -> BakedTexture:
        f, name = item
        return bake_single_texture(
            f, name, args.format, tc,
            generate_mips=not args.no_mips,
            srgb=args.srgb,
            swizzle=not args.linear,
        )

    if jobs > 1 and len(files) > 1:
        with ThreadPoolExecutor(max_workers=min(jobs, len(files))) as ex:
            baked = list(ex.map(bake_one, files))
    else:
        baked = [bake_one(item) for item in files]

    total_src = 0
    total_dst = 0
    for bt in baked:
        total_src += bt.src_bytes
        total_dst += len(bt.pixel_data) + len(bt.palette_data)
        if args.verbose:
            ratio = (1.0 - (len(bt.pixel_data) + len(bt.palette_data)) / max(1, bt.src_bytes)) * 100.0
            print(f"  {bt.name:<28} {bt.width:>4}x{bt.height:<4} mips={bt.mip_count:<2} {bt.fmt_name.upper():<8} "
                  f"{len(bt.pixel_data):>8,}B (pal {len(bt.palette_data):>4}B)  saved {ratio:5.1f}%")

    out_path = Path(args.output)
    pack_vgxt(baked, out_path)
    savings = (1.0 - total_dst / max(1, total_src)) * 100.0
    print(
        f"Baked {len(baked)} textures -> {out_path} ({out_path.stat().st_size:,} bytes) | "
        f"CDRAM: {total_src / 1024:.1f} KiB RGBA8 -> {total_dst / 1024:.1f} KiB baked ({savings:.1f}% saved)"
    )

    if args.emit_header:
        hdr_path = Path(args.emit_header)
        guard = sanitize_c_ident(hdr_path.name)
        lines = [
            "/* Auto-generated by VitaBake — do not edit by hand */",
            f"#ifndef {guard}",
            f"#define {guard}",
            "#include <stdint.h>",
            "",
        ]
        for t in sorted(baked, key=lambda x: x.name):
            cid = sanitize_c_ident(t.name)
            lines.append(f'#define VBAKE_TEX_NAME_{cid} "{t.name}"')
            lines.append(f"#define VBAKE_TEX_HASH_{cid} 0x{t.hash64:016X}ULL")
        lines.extend(["", f"#endif /* {guard} */"])
        hdr_path.parent.mkdir(parents=True, exist_ok=True)
        hdr_path.write_text("\n".join(lines) + "\n", encoding="utf-8")
    return 0


def cmd_meshes(args: argparse.Namespace) -> int:
    files: List[Tuple[Path, str]] = []
    for item in args.inputs:
        p = Path(item)
        if p.is_dir():
            for f in sorted(p.rglob("*.obj")):
                if f.is_file():
                    rel = f.relative_to(p).with_suffix("").as_posix()
                    files.append((f, rel))
        elif p.is_file():
            files.append((p, p.stem))
        else:
            raise FileNotFoundError(f"Mesh input not found: {item}")

    if not files:
        print("No .obj mesh inputs found.", file=sys.stderr)
        return 1

    baked: List[BakedMesh] = []
    total_fp32 = 0
    total_compact = 0
    for f, name in files:
        bm = bake_single_mesh(
            f, name,
            layout=args.layout,
            optimize_cache=not args.no_optimize,
        )
        baked.append(bm)
        total_fp32 += bm.vertex_count * 64 + bm.index_count * 4
        total_compact += len(bm.vertex_data) + len(bm.index_data)
        if args.verbose:
            print(
                f"  {bm.name:<28} v={bm.vertex_count:>6} idx={bm.index_count:>7} "
                f"{bm.layout.upper():<9} ({bm.vertex_stride}B/v) "
                f"ACMR {bm.acmr_before:.3f}->{bm.acmr_after:.3f} "
                f"r={bm.sphere[3]:.2f}"
            )

    out_path = Path(args.output)
    pack_vgxm(baked, out_path)
    savings = (1.0 - total_compact / max(1, total_fp32)) * 100.0
    print(
        f"Baked {len(baked)} mesh(es) -> {out_path} ({out_path.stat().st_size:,} bytes) | "
        f"Stream: {total_fp32 / 1024:.1f} KiB FP32 -> {total_compact / 1024:.1f} KiB {args.layout} ({savings:.1f}% saved)"
    )

    if args.emit_header:
        hdr_path = Path(args.emit_header)
        guard = sanitize_c_ident(hdr_path.name)
        lines = [
            "/* Auto-generated by VitaBake — do not edit by hand */",
            f"#ifndef {guard}",
            f"#define {guard}",
            "#include <stdint.h>",
            "",
        ]
        for m in sorted(baked, key=lambda x: x.name):
            cid = sanitize_c_ident(m.name)
            lines.append(f'#define VBAKE_MESH_NAME_{cid} "{m.name}"')
            lines.append(f"#define VBAKE_MESH_HASH_{cid} 0x{m.hash64:016X}ULL")
        lines.extend(["", f"#endif /* {guard} */"])
        hdr_path.parent.mkdir(parents=True, exist_ok=True)
        hdr_path.write_text("\n".join(lines) + "\n", encoding="utf-8")
    return 0


def cmd_inspect(args: argparse.Namespace) -> int:
    p = Path(args.bank)
    blob = p.read_bytes()
    if len(blob) < 16:
        print("File too small.", file=sys.stderr)
        return 1
    magic = blob[:4]
    if magic == b"VGXB":
        _, ver, count, flags = struct.unpack_from("<4sIII", blob, 0)
        print(f"VGXB Shader Bank: {p} | version={ver} entries={count} flags=0x{flags:x} size={len(blob):,}B")
        for i in range(count):
            h, noff, doff, dsz, eflags = struct.unpack_from("<QIIII", blob, 16 + i * 24)
            end = blob.index(b"\x00", noff)
            name = blob[noff:end].decode("utf-8", errors="replace")
            stg = {0: "unk", 1: "vert", 2: "frag"}.get(eflags & 3, "unk")
            gxp_ok = (blob[doff:doff + 4] == b"GXP\x00")
            print(f"  [{i:>3}] 0x{h:016x}  {stg:<4}  {dsz:>7,}B  gxp={'OK' if gxp_ok else 'BAD'}  {name}")
        return 0

    if magic == b"VGXT":
        _, ver, count, flags, dir_off, str_off, data_off, _ = struct.unpack_from("<4sIIIIIII", blob, 0)
        print(f"VGXT Texture Bank: {p} | version={ver} entries={count} dir={dir_off} str={str_off} data={data_off} size={len(blob):,}B")
        for i in range(count):
            h, noff, doff, dsz, poff, psz, w, hgt, mips, fmt, tflags, _, src_b, _, _ = struct.unpack_from(
                "<QIIIIIHHBBBBIII", blob, dir_off + i * 48
            )
            end = blob.index(b"\x00", noff)
            name = blob[noff:end].decode("utf-8", errors="replace")
            fname = TEX_FMT_NAMES.get(fmt, f"FMT{fmt}")
            swz = "SWZ" if (tflags & TEX_FLAG_SWIZZLED) else "LIN"
            print(f"  [{i:>3}] 0x{h:016x}  {w:>4}x{hgt:<4} m={mips:<2} {fname:<8} {swz}  {dsz:>8,}B (pal {psz:>4}B)  {name}")
        return 0

    if magic == b"VGXM":
        _, ver, count, flags, dir_off, str_off, data_off, _ = struct.unpack_from("<4sIIIIIII", blob, 0)
        print(f"VGXM Mesh Bank: {p} | version={ver} entries={count} dir={dir_off} str={str_off} data={data_off} size={len(blob):,}B")
        dir_fmt = "<QIIIIIIIHBBHH3f3f4f3I"
        for i in range(count):
            fields = struct.unpack_from(dir_fmt, blob, dir_off + i * 96)
            h, noff, vboff, vbsz, iboff, ibsz, vcnt, icnt, stride, lid, ifmt, acmr_u16 = fields[:12]
            sphere = fields[19:23]
            end = blob.index(b"\x00", noff)
            name = blob[noff:end].decode("utf-8", errors="replace")
            lname = MESH_LAYOUT_NAMES.get(lid, f"L{lid}")
            iname = "U16" if ifmt == MESH_INDEX_U16 else "U32"
            print(
                f"  [{i:>3}] 0x{h:016x}  v={vcnt:>6} i={icnt:>7} {lname:<9} ({stride}B/{iname}) "
                f"ACMR={acmr_u16 / 1000.0:.3f} vb@{vboff}(64B={'OK' if vboff % 64 == 0 else 'BAD'}) "
                f"ib@{iboff}(64B={'OK' if iboff % 64 == 0 else 'BAD'}) r={sphere[3]:.2f}  {name}"
            )
        return 0

    print(f"Unknown bank magic: {magic!r}", file=sys.stderr)
    return 1


def build_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(prog="vitabake", description="VitaBake offline shader & texture pipeline for PS Vita")
    ap.add_argument("--tools-dir", help="Optional path to host tools (psp2cgc, psp2shaderperf, psp2pvrt64, psp2gxt)")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_probe = sub.add_parser("probe", help="Check available local backends and Python dependencies")
    p_probe.set_defaults(func=cmd_probe)

    p_sh = sub.add_parser("shaders", help="Compile .cg shaders and pack into a .vgxb bank")
    p_sh.add_argument("inputs", nargs="+", help="Input .cg files or directories")
    p_sh.add_argument("-o", "--output", required=True, help="Output .vgxb shader bank path")
    p_sh.add_argument("-O", "--opt", type=int, default=4, choices=range(0, 5), help="Optimization level (0-4, default 4)")
    p_sh.add_argument("--fast-precision", action="store_true", help="Pass -fastprecision to psp2cgc")
    p_sh.add_argument("--entry", default="main", help="Shader entry function (default: main)")
    p_sh.add_argument("-I", "--include", action="append", help="Include search path")
    p_sh.add_argument("-D", "--define", action="append", help="Preprocessor macro definition")
    p_sh.add_argument("--no-strip", dest="strip", action="store_false", default=True, help="Disable psp2gxpstrip")
    p_sh.add_argument("--cache-dir", default=".vitabake_cache", help="Incremental compile cache directory")
    p_sh.add_argument("--audit", action="store_true", help="Run SGX543 USSE performance audit")
    p_sh.add_argument("--audit-md", help="Write Markdown USSE audit report")
    p_sh.add_argument("--audit-json", help="Write JSON USSE audit report")
    p_sh.add_argument("--split-alphatest", action="store_true",
                      help="Auto-generate zero-discard `<name>_opaque` variants for alpha-tested fragment shaders")
    p_sh.add_argument("--emit-header", help="Emit C header with shader name/hash macros")
    default_jobs = min(4, os.cpu_count() or 1)
    p_sh.add_argument("-j", "--jobs", type=int, default=default_jobs,
                      help=f"Parallel worker threads (default: {default_jobs})")
    p_sh.add_argument("-v", "--verbose", action="store_true")
    p_sh.set_defaults(func=cmd_shaders)

    p_harv = sub.add_parser("harvest", help="Bake a VitaLens runtime shader-miss dump into a .vgxb bank")
    p_harv.add_argument("dump_dir", help="Directory containing VitaLens manifest.tsv and *.cg files")
    p_harv.add_argument("-o", "--output", required=True, help="Output .vgxb shader bank path")
    p_harv.add_argument("--key-mode", choices=("raw-hash", "name"), default="raw-hash",
                        help="Key bank by raw 64-bit runtime hash (default) or FNV-1a(v_<hash>/f_<hash>)")
    p_harv.add_argument("-O", "--opt", type=int, default=4, choices=range(0, 5))
    p_harv.add_argument("--fast-precision", action="store_true")
    p_harv.add_argument("--no-strip", dest="strip", action="store_false", default=True)
    p_harv.add_argument("--audit", action="store_true")
    p_harv.add_argument("--audit-md")
    p_harv.add_argument("--audit-json")
    p_harv.set_defaults(func=cmd_harvest)

    p_aud = sub.add_parser("audit", help="Run SGX543 USSE / static Cg TBDR audit on .cg, .gxp, dirs, or .vgxb banks")
    p_aud.add_argument("inputs", nargs="+", help=".cg sources, .gxp files, directories, or .vgxb banks")
    p_aud.add_argument("--md", help="Write Markdown report")
    p_aud.add_argument("--json", help="Write JSON report")
    p_aud.set_defaults(func=cmd_audit)

    p_mesh = sub.add_parser("meshes", help="Bake .obj meshes into a 64B-aligned .vgxm bank (Forsyth 24-entry cache + quantized streams)")
    p_mesh.add_argument("inputs", nargs="+", help="Input .obj files or directories")
    p_mesh.add_argument("-o", "--output", required=True, help="Output .vgxm mesh bank path")
    p_mesh.add_argument("--layout", default="compact20", choices=tuple(MESH_LAYOUT_IDS.keys()),
                        help="Quantized vertex layout: compact16 (16B), compact20 (20B, default), compact24 (24B)")
    p_mesh.add_argument("--no-optimize", action="store_true", help="Disable Forsyth 24-entry cache optimization")
    p_mesh.add_argument("--emit-header", help="Emit C header with mesh name/hash macros")
    p_mesh.add_argument("-v", "--verbose", action="store_true")
    p_mesh.set_defaults(func=cmd_meshes)

    p_tex = sub.add_parser("textures", help="Bake PNG/TGA/BMP/DDS textures into a pre-swizzled .vgxt bank")
    p_tex.add_argument("inputs", nargs="+", help="Input texture files or directories")
    p_tex.add_argument("-o", "--output", required=True, help="Output .vgxt texture bank path")
    p_tex.add_argument("-f", "--format", default="auto",
                       choices=("auto",) + tuple(TEX_FMT_IDS.keys()),
                       help="Target SGX543 texture format (default: auto)")
    p_tex.add_argument("--no-mips", action="store_true", help="Disable mipmap chain generation")
    p_tex.add_argument("--linear", action="store_true", help="Keep linear layout instead of SGX543 Morton swizzle")
    p_tex.add_argument("--srgb", action="store_true", help="Mark baked textures as sRGB")
    p_tex.add_argument("--emit-header", help="Emit C header with texture name/hash macros")
    p_tex.add_argument("-j", "--jobs", type=int, default=default_jobs,
                       help=f"Parallel worker threads (default: {default_jobs})")
    p_tex.add_argument("-v", "--verbose", action="store_true")
    p_tex.set_defaults(func=cmd_textures)

    p_ins = sub.add_parser("inspect", help="Inspect and verify a .vgxb or .vgxt bank")
    p_ins.add_argument("bank", help="Path to .vgxb or .vgxt file")
    p_ins.set_defaults(func=cmd_inspect)

    return ap


def main(argv: Optional[Sequence[str]] = None) -> int:
    ap = build_parser()
    args = ap.parse_args(argv)
    return int(args.func(args))


if __name__ == "__main__":
    raise SystemExit(main())
