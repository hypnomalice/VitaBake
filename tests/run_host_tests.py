#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Self-contained host CTest runner for VitaBake.

Generates synthetic .vgxb shader banks and .vgxt texture banks (using full
Pillow/NumPy baking + P4/P8 alpha & DXT1 checks when Pillow is installed, or
pure-stdlib pack_vgxt fallback when Pillow is absent), then runs the compiled
C test_vitabake_host binary against them.
"""
from __future__ import annotations

import importlib.util
import shutil
import subprocess
import sys
from pathlib import Path


def load_vitabake(repo_root: Path):
    spec = importlib.util.spec_from_file_location("vitabake", repo_root / "tools" / "vitabake.py")
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    sys.modules["vitabake"] = mod
    spec.loader.exec_module(mod)
    return mod


def verify_vitabake_python(vb, work: Path) -> Path:
    """Build textures.vgxt and run vitabake.py unit checks."""
    textures_vgxt = work / "textures.vgxt"

    # Subdir shader collection & include-hash checks (pure stdlib)
    sh_dir = work / "sh_sub"
    (sh_dir / "a").mkdir(parents=True, exist_ok=True)
    (sh_dir / "b").mkdir(parents=True, exist_ok=True)
    (sh_dir / "common.cginc").write_text("static const float K = 1.0;\n", encoding="utf-8")
    (sh_dir / "a" / "quad_f.cg").write_text('#include "../common.cginc"\nfloat4 main() : COLOR { return K; }\n', encoding="utf-8")
    (sh_dir / "b" / "quad_f.cg").write_text("float4 main() : COLOR { return 0; }\n", encoding="utf-8")
    collected = vb._collect_shader_inputs([str(sh_dir)])
    names = [name for _, name in collected]
    assert names == ["a/quad_f", "b/quad_f"], f"Unexpected subdir shader names: {names}"
    h1 = vb._hash_shader_includes(sh_dir / "a" / "quad_f.cg", (sh_dir / "a" / "quad_f.cg").read_text(), ())
    (sh_dir / "common.cginc").write_text("static const float K = 2.0;\n", encoding="utf-8")
    h2 = vb._hash_shader_includes(sh_dir / "a" / "quad_f.cg", (sh_dir / "a" / "quad_f.cg").read_text(), ())
    assert h1 != h2, "Include hash did not change when included header changed"

    if vb.Image is not None:
        Image = vb.Image
        tex_dir = work / "tex_src"
        tex_dir.mkdir(parents=True, exist_ok=True)

        # ui_p4: 32x32, 4 distinct RGBA colors INCLUDING transparent (a=0) and semi-transparent (a=128)
        img_p4 = Image.new("RGBA", (32, 32))
        palette4 = [(255, 0, 0, 255), (0, 255, 0, 128), (0, 0, 255, 0), (255, 255, 0, 200)]
        for y in range(32):
            for x in range(32):
                img_p4.putpixel((x, y), palette4[((x // 8) + (y // 8)) % 4])
        img_p4.save(tex_dir / "ui_p4.png")

        # sprite_p8: 32x32, 64 distinct RGBA colors with varying alpha
        img_p8 = Image.new("RGBA", (32, 32))
        for y in range(32):
            for x in range(32):
                idx = ((y // 4) * 8 + (x // 4)) % 64
                img_p8.putpixel((x, y), ((idx * 4) % 256, (idx * 7) % 256, (255 - idx * 3) % 256, 64 + (idx % 4) * 63))
        img_p8.save(tex_dir / "sprite_p8.png")

        # photo_pvrt: 64x64 opaque rich gradient (>256 colors -> pvrt4 or dxt1, >4x reduction)
        img_grad = Image.new("RGBA", (64, 64))
        for y in range(64):
            for x in range(64):
                img_grad.putpixel((x, y), (x * 4, y * 4, ((x + y) * 2) % 256, 255))
        img_grad.save(tex_dir / "photo_pvrt.png")

        # terrain_dxt1: 32x32 opaque gradient baked as dxt1
        img_dxt = Image.new("RGBA", (32, 32))
        for y in range(32):
            for x in range(32):
                img_dxt.putpixel((x, y), (x * 8, y * 8, ((x ^ y) * 8) % 256, 255))
        img_dxt.save(tex_dir / "terrain_dxt1.png")

        # Verify P4 & P8 alpha preservation directly!
        tc = vb.Toolchain()
        bt_p4 = vb.bake_single_texture(tex_dir / "ui_p4.png", "ui_p4", "p4", tc, generate_mips=True)
        assert bt_p4.fmt_name == "p4"
        alphas_p4 = {bt_p4.palette_data[i * 4 + 3] for i in range(16)}
        assert 0 in alphas_p4 and 128 in alphas_p4 and 200 in alphas_p4, f"P4 alpha lost! got {sorted(alphas_p4)}"

        bt_p8 = vb.bake_single_texture(tex_dir / "sprite_p8.png", "sprite_p8", "p8", tc, generate_mips=True)
        assert bt_p8.fmt_name == "p8"
        alphas_p8 = {bt_p8.palette_data[i * 4 + 3] for i in range(256)}
        assert 64 in alphas_p8 and 127 in alphas_p8 and 190 in alphas_p8, f"P8 alpha lost! got {sorted(alphas_p8)}"

        # Verify DXT1 punch-through excludes transparent (0,0,0,0) from opaque white endpoints
        if vb.np is not None:
            punch = Image.new("RGBA", (4, 4), (255, 255, 255, 255))
            punch.putpixel((0, 0), (0, 0, 0, 0))
            dxt_blk = vb.encode_dxt1_rgba(punch.tobytes(), 4, 4)
            import struct
            c0, c1, _bits = struct.unpack("<HHI", dxt_blk)
            assert c0 == 0xFFFF and c1 == 0xFFFF, f"Transparent pixel polluted DXT1 endpoints: c0=0x{c0:x} c1=0x{c1:x}"

        # Verify --linear is rejected on DXT1
        try:
            vb.bake_single_texture(tex_dir / "terrain_dxt1.png", "terrain_dxt1", "dxt1", tc, swizzle=False)
            raise AssertionError("Expected ValueError for linear DXT1")
        except ValueError:
            pass

        # Verify linear 8-pixel row stride padding on 5x4 RGBA8
        lin_img = Image.new("RGBA", (5, 4), (10, 20, 30, 255))
        lin_p = tex_dir / "lin5x4.png"
        lin_img.save(lin_p)
        bt_lin = vb.bake_single_texture(lin_p, "lin5x4", "rgba8", tc, generate_mips=False, swizzle=False)
        assert len(bt_lin.pixel_data) == 8 * 4 * 4, f"Expected 8px-padded stride (128B), got {len(bt_lin.pixel_data)}"

        # Verify CLI cmd_textures + nested --emit-header + parallel jobs
        hdr_out = work / "nested" / "gen" / "tex_ids.h"
        rc = vb.main([
            "textures",
            str(tex_dir / "ui_p4.png"),
            str(tex_dir / "sprite_p8.png"),
            str(tex_dir / "photo_pvrt.png"),
            str(tex_dir / "terrain_dxt1.png"),
            "-o", str(textures_vgxt),
            "--emit-header", str(hdr_out),
            "-j", "2",
        ])
        assert rc == 0 and textures_vgxt.is_file() and hdr_out.is_file()
        assert vb.main(["inspect", str(textures_vgxt)]) == 0
    else:
        print("[note] Pillow not installed in this Python; packing synthetic .vgxt fixtures for C host test")
        vb.pack_vgxt(
            [
                vb.BakedTexture("ui_p4", vb.fnv1a64("ui_p4"), 32, 32, 1, "p4",
                                vb.TEX_FLAG_SWIZZLED | vb.TEX_FLAG_HAS_ALPHA, 32 * 32 * 4,
                                bytes(512), bytes([255, 0, 0, 255, 0, 255, 0, 128] + [0] * 56)),
                vb.BakedTexture("sprite_p8", vb.fnv1a64("sprite_p8"), 32, 32, 1, "p8",
                                vb.TEX_FLAG_SWIZZLED, 32 * 32 * 4, bytes(1024), bytes(1024)),
                vb.BakedTexture("photo_pvrt", vb.fnv1a64("photo_pvrt"), 64, 64, 1, "pvrt4",
                                vb.TEX_FLAG_SWIZZLED, 64 * 64 * 4, bytes(2048)),
                vb.BakedTexture("terrain_dxt1", vb.fnv1a64("terrain_dxt1"), 32, 32, 1, "dxt1",
                                vb.TEX_FLAG_SWIZZLED, 32 * 32 * 4, bytes(512)),
            ],
            textures_vgxt,
        )
    return textures_vgxt


def verify_vitabake_meshes_and_audit(vb, work: Path) -> None:
    """Verify Wave 2A .vgxm Forsyth baking, quantization round-trip, and shader audit rules."""
    import json
    import math
    import struct

    # 1. Build a 12x12 subdivided grid .obj with vertex colors, UVs, and deliberately scrambled triangles
    #    so post-transform FIFO cache locality starts poor and Forsyth 24-entry optimization improves ACMR.
    mesh_dir = work / "mesh_src"
    mesh_dir.mkdir(parents=True, exist_ok=True)
    grid_n = 12
    obj_lines = ["# Synthetic 12x12 grid mesh for Forsyth & quantization testing"]
    for j in range(grid_n + 1):
        for i in range(grid_n + 1):
            x = (i / float(grid_n)) * 4.0 - 2.0
            y = math.sin(x) * 0.5 + math.cos((j / float(grid_n)) * 3.0) * 0.25
            z = (j / float(grid_n)) * 4.0 - 2.0
            r = i / float(grid_n)
            g = j / float(grid_n)
            b = 0.5
            obj_lines.append(f"v {x:.6f} {y:.6f} {z:.6f} {r:.4f} {g:.4f} {b:.4f}")
            obj_lines.append(f"vt {i / float(grid_n):.6f} {j / float(grid_n):.6f}")
            # Slightly tilted unit normal
            nx, ny, nz = 0.2, 0.96, -0.195959
            mag = math.sqrt(nx * nx + ny * ny + nz * nz)
            obj_lines.append(f"vn {nx / mag:.6f} {ny / mag:.6f} {nz / mag:.6f}")

    tris = []
    stride = grid_n + 1
    for j in range(grid_n):
        for i in range(grid_n):
            v00 = j * stride + i + 1
            v10 = v00 + 1
            v01 = (j + 1) * stride + i + 1
            v11 = v01 + 1
            tris.append((v00, v10, v11))
            tris.append((v00, v11, v01))

    # Deterministic strided permutation to destroy natural row-order locality
    perm_step = 37
    scrambled = [tris[(k * perm_step) % len(tris)] for k in range(len(tris))]
    for a, b, c in scrambled:
        obj_lines.append(f"f {a}/{a}/{a} {b}/{b}/{b} {c}/{c}/{c}")

    grid_obj = mesh_dir / "terrain_grid.obj"
    grid_obj.write_text("\n".join(obj_lines) + "\n", encoding="utf-8")

    # Bake & check Forsyth 24-entry cache optimization
    bm20 = vb.bake_single_mesh(grid_obj, "terrain_grid", layout="compact20", optimize_cache=True)
    assert bm20.vertex_count == (grid_n + 1) * (grid_n + 1)
    assert bm20.index_count == len(tris) * 3
    assert bm20.vertex_stride == 20
    assert bm20.acmr_before > 1.5, f"Expected scrambled ACMR > 1.5, got {bm20.acmr_before:.3f}"
    assert bm20.acmr_after < bm20.acmr_before * 0.65, (
        f"Forsyth 24-entry cache optimization did not sufficiently reduce ACMR: "
        f"{bm20.acmr_before:.3f} -> {bm20.acmr_after:.3f}"
    )
    assert bm20.acmr_after < 1.0, f"Expected optimized grid ACMR < 1.0, got {bm20.acmr_after:.3f}"

    # Verify exact triangle set preservation (same geometry before & after Forsyth + fetch reorder)
    orig_pos, orig_nrm, orig_uv, orig_col, orig_idx = vb.parse_obj_mesh(grid_obj)
    opt_idx_list = list(struct.unpack(f"<{bm20.index_count}H", bm20.index_data))
    dq_pos, dq_nrm, dq_uv, dq_col = vb.dequantize_vertices(bm20.vertex_data, bm20.vertex_count, "compact20")

    def tri_key_set(pos_arr, idx_arr):
        s = set()
        for t in range(0, len(idx_arr), 3):
            tri_pts = tuple(
                tuple(round(c, 2) for c in pos_arr[idx_arr[t + k]])
                for k in range(3)
            )
            s.add(frozenset(tri_pts))
        return s

    assert tri_key_set(orig_pos, orig_idx) == tri_key_set(dq_pos, opt_idx_list), (
        "Forsyth optimization altered triangle geometry set!"
    )

    # Verify quantization round-trip across all 3 compact layouts (compact16, compact20, compact24)
    sample_pos = [(-1.5, 0.25, 3.75), (0.0, -2.0, 1.125)]
    sample_nrm = [(0.0, 1.0, 0.0), (0.57735, -0.57735, 0.57735)]
    sample_uv = [(0.25, 0.75), (1.0, 0.0)]
    sample_col = [(1.0, 0.5, 0.25, 0.75), (0.0, 1.0, 0.0, 1.0)]

    for layout, expected_stride, nrm_tol in (("compact16", 16, 0.02), ("compact20", 20, 0.001), ("compact24", 24, 0.001)):
        raw_vb = vb.quantize_vertices(sample_pos, sample_nrm, sample_uv, sample_col, layout=layout)
        assert len(raw_vb) == len(sample_pos) * expected_stride
        rp, rn, ru, rc = vb.dequantize_vertices(raw_vb, len(sample_pos), layout=layout)
        for i in range(len(sample_pos)):
            for c in range(3):
                assert abs(rp[i][c] - sample_pos[i][c]) < 0.01, f"{layout} pos mismatch"
                assert abs(rn[i][c] - sample_nrm[i][c]) < nrm_tol, f"{layout} nrm mismatch"
                assert abs(rc[i][c] - sample_col[i][c]) < 0.01, f"{layout} col mismatch"
            for c in range(2):
                assert abs(ru[i][c] - sample_uv[i][c]) < 0.01, f"{layout} uv mismatch"

    # Verify AABB and bounding sphere enclose every vertex tightly
    cx, cy, cz, rad = bm20.sphere
    for px, py, pz in dq_pos:
        assert bm20.aabb_min[0] - 0.01 <= px <= bm20.aabb_max[0] + 0.01
        assert bm20.aabb_min[1] - 0.01 <= py <= bm20.aabb_max[1] + 0.01
        assert bm20.aabb_min[2] - 0.01 <= pz <= bm20.aabb_max[2] + 0.01
        dist = math.sqrt((px - cx) ** 2 + (py - cy) ** 2 + (pz - cz) ** 2)
        assert dist <= rad + 0.02, f"Vertex outside bounding sphere: dist={dist} > r={rad}"

    # Verify CLI `vitabake meshes` + 64B alignment + `vitabake inspect` + `--emit-header`
    vgxm_out = work / "meshes.vgxm"
    mesh_hdr = work / "mesh_ids.h"
    assert vb.main(["meshes", str(grid_obj), "-o", str(vgxm_out), "--layout", "compact20", "--emit-header", str(mesh_hdr), "-v"]) == 0
    assert vgxm_out.is_file() and mesh_hdr.is_file()
    blob = vgxm_out.read_bytes()
    magic, ver, cnt, _flags, dir_off, _str_off, data_off, _res = struct.unpack_from("<4sIIIIIII", blob, 0)
    assert magic == b"VGXM" and ver == 1 and cnt == 1 and (data_off % 64 == 0)
    ent = struct.unpack_from("<QIIIIIIIHBBHH3f3f4f3I", blob, dir_off)
    vb_off, vb_sz, ib_off, ib_sz = ent[2], ent[3], ent[4], ent[5]
    assert vb_off % 64 == 0 and ib_off % 64 == 0, f"Unaligned VGXM buffers: vb={vb_off}, ib={ib_off}"
    assert vb_sz == bm20.vertex_count * 20 and ib_sz == bm20.index_count * 2
    assert vb.main(["inspect", str(vgxm_out)]) == 0

    # 2. Verify Wave 2A static .cg shader audit rules & --split-alphatest
    audit_dir = work / "audit_cg"
    audit_dir.mkdir(parents=True, exist_ok=True)
    bad_f = audit_dir / "bad_uber_f.cg"
    bad_f.write_text(
        "float4 main(float2 v_uv : TEXCOORD0, uniform sampler2D u_tex : TEXUNIT0, uniform float4 u_alpha_ref) : COLOR {\n"
        "    float4 c = tex2D(u_tex, v_uv);\n"
        "    if (c.a < u_alpha_ref.x) { discard; }\n"
        "    return c;\n"
        "}\n",
        encoding="utf-8",
    )
    good_f = audit_dir / "clean_opaque_f.cg"
    good_f.write_text(
        "/* zero discard, half4 ALU */\n"
        "half4 main(float2 v_uv : TEXCOORD0, uniform sampler2D u_tex : TEXUNIT0, uniform half4 u_tint) : COLOR {\n"
        "    return (half4)tex2D(u_tex, v_uv) * u_tint;\n"
        "}\n",
        encoding="utf-8",
    )
    cube_f = audit_dir / "bad_cube_f.cg"
    cube_f.write_text(
        "half4 main(half3 v_dir : TEXCOORD0, uniform samplerCUBE u_cube : TEXUNIT0) : COLOR {\n"
        "    return (half4)texCUBE(u_cube, normalize(v_dir));\n"
        "}\n",
        encoding="utf-8",
    )

    rep_bad = vb.audit_cg_source("bad_uber_f", bad_f.read_text(), vb.STAGE_FRAGMENT)
    assert any("FP32 fragment ALU" in h for h in rep_bad.hints), f"Missing FP32 ALU hint: {rep_bad.hints}"
    assert any("TBDR HSR killer" in h for h in rep_bad.hints), f"Missing TBDR HSR discard hint: {rep_bad.hints}"
    assert rep_bad.severity_score >= 60

    rep_good = vb.audit_cg_source("clean_opaque_f", good_f.read_text(), vb.STAGE_FRAGMENT)
    assert not rep_good.hints and rep_good.severity_score == 0, f"Unexpected hints on clean shader: {rep_good.hints}"

    rep_cube = vb.audit_cg_source("bad_cube_f", cube_f.read_text(), vb.STAGE_FRAGMENT)
    assert any("texCUBE" in h for h in rep_cube.hints), f"Missing redundant texCUBE normalize hint: {rep_cube.hints}"

    # Verify CLI `vitabake audit` on .cg directory works standalone without psp2shaderperf
    audit_json = work / "cg_audit.json"
    assert vb.main(["audit", str(audit_dir), "--json", str(audit_json)]) == 0
    parsed = json.loads(audit_json.read_text(encoding="utf-8"))
    assert len(parsed) == 3

    # Verify --split-alphatest opaque variant generation
    opaque_src = vb.generate_opaque_alphatest_variant(bad_f.read_text())
    assert opaque_src is not None and "discard;" not in vb._strip_cg_comments(opaque_src)
    assert vb.generate_opaque_alphatest_variant(good_f.read_text()) is None
    print("verify_vitabake_meshes_and_audit: PASSED (Forsyth 24-entry, quantize 16/20/24B, VGXM 64B, Cg audit, split-alphatest)")


def main() -> int:
    if len(sys.argv) < 3:
        print(f"Usage: {sys.argv[0]} <test_vitabake_host_exe|--python-only> <work_dir>", file=sys.stderr)
        return 2

    exe_arg = sys.argv[1]
    work = Path(sys.argv[2])
    repo_root = Path(__file__).resolve().parent.parent
    vb = load_vitabake(repo_root)

    if work.exists():
        shutil.rmtree(work)
    work.mkdir(parents=True, exist_ok=True)

    # 1. Synthetic VGXB shader bank (3 entries: sprite_v, sprite_f, uber_heavy_f)
    fake_gxp = b"GXP\x00" + bytes(range(60))
    shaders_vgxb = work / "shaders.vgxb"
    vb.pack_vgxb(
        [
            (vb.fnv1a64("sprite_v"), "sprite_v", fake_gxp, vb.STAGE_VERTEX),
            (vb.fnv1a64("sprite_f"), "sprite_f", fake_gxp, vb.STAGE_FRAGMENT),
            (vb.fnv1a64("uber_heavy_f"), "uber_heavy_f", fake_gxp, vb.STAGE_FRAGMENT),
        ],
        shaders_vgxb,
        bank_flags=0,
    )

    # 2. Synthetic harvest VGXB bank (raw 64-bit hashes)
    harvest_vgxb = work / "harvest.vgxb"
    vb.pack_vgxb(
        [
            (0x1122334455667788, "v_1122334455667788", fake_gxp, vb.STAGE_VERTEX),
            (0xAABBCCDDEEFF0011, "f_aabbccddeeff0011", fake_gxp, vb.STAGE_FRAGMENT),
        ],
        harvest_vgxb,
        bank_flags=vb.SBANK_FLAG_RAW_HASH,
    )

    # 3. Textures + Meshes + Shader Audit Python pipeline assertions
    textures_vgxt = verify_vitabake_python(vb, work)
    verify_vitabake_meshes_and_audit(vb, work)

    if exe_arg == "--python-only":
        print("run_host_tests.py (--python-only): ALL PYTHON CHECKS PASSED")
        return 0

    # 4. Run C host test executable
    proc = subprocess.run([str(Path(exe_arg)), str(shaders_vgxb), str(harvest_vgxb), str(textures_vgxt)])
    return proc.returncode


if __name__ == "__main__":
    raise SystemExit(main())
