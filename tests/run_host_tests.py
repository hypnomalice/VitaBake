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

    # 3. Textures + Python pipeline assertions
    textures_vgxt = verify_vitabake_python(vb, work)

    if exe_arg == "--python-only":
        print("run_host_tests.py (--python-only): ALL PYTHON CHECKS PASSED")
        return 0

    # 4. Run C host test executable
    proc = subprocess.run([str(Path(exe_arg)), str(shaders_vgxb), str(harvest_vgxb), str(textures_vgxt)])
    return proc.returncode


if __name__ == "__main__":
    raise SystemExit(main())
