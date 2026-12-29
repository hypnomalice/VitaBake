#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host CTest runner for vita_baker/vgxb_writer.

Runs test_vgxb_writer, verifies `vitabake.py inspect` parses its outputs,
and checks byte-for-byte identity against `vitabake.py:pack_vgxb()`.
"""
from __future__ import annotations

import importlib.util
import shutil
import subprocess
import sys
from pathlib import Path


def make_fake_gxp(length: int, seed: int) -> bytes:
    out = bytearray(b"GXP\x00")
    for i in range(4, length):
        out.append((seed + i * 13) & 0xFF)
    return bytes(out)


def main() -> int:
    if len(sys.argv) < 3:
        print(f"Usage: {sys.argv[0]} <test_vgxb_writer_exe> <work_dir>", file=sys.stderr)
        return 2

    exe = Path(sys.argv[1])
    work = Path(sys.argv[2])
    repo_root = Path(__file__).resolve().parent.parent
    vitabake_py = repo_root / "tools" / "vitabake.py"

    if work.exists():
        shutil.rmtree(work)
    work.mkdir(parents=True, exist_ok=True)

    c_bank = work / "writer_bank.vgxb"
    c_raw = work / "writer_raw.vgxb"

    # 1. Run compiled C unit test (also validates with vbake_sbank_open_file/mem + splitter tests)
    proc = subprocess.run([str(exe), str(c_bank), str(c_raw)])
    if proc.returncode != 0:
        return proc.returncode

    # 2. Verify `vitabake.py inspect` parses both banks cleanly
    for bank_path in (c_bank, c_raw):
        insp = subprocess.run(
            [sys.executable, str(vitabake_py), "inspect", str(bank_path)],
            capture_output=True,
            text=True,
        )
        if insp.returncode != 0:
            print(f"vitabake.py inspect failed on {bank_path}:\n{insp.stderr}", file=sys.stderr)
            return 1
        assert "gxp=OK" in insp.stdout, f"Expected gxp=OK in inspect output:\n{insp.stdout}"
        assert "gxp=BAD" not in insp.stdout, f"Found gxp=BAD in inspect output:\n{insp.stdout}"

    # 3. Byte-for-byte comparison against tools/vitabake.py:pack_vgxb()
    spec = importlib.util.spec_from_file_location("vitabake", vitabake_py)
    assert spec is not None and spec.loader is not None
    vb = importlib.util.module_from_spec(spec)
    sys.modules["vitabake"] = vb
    spec.loader.exec_module(vb)

    py_bank = work / "py_bank.vgxb"
    vb.pack_vgxb(
        [
            (vb.fnv1a64("sprite_v"), "sprite_v", make_fake_gxp(67, 0x11), vb.STAGE_VERTEX),
            (vb.fnv1a64("sub/material_f"), "sub/material_f", make_fake_gxp(73, 0x22), vb.STAGE_FRAGMENT | vb.SHADER_FLAG_STRIPPED),
            (vb.fnv1a64("sub/material_f_opaque"), "sub/material_f_opaque", make_fake_gxp(64, 0x33), vb.STAGE_FRAGMENT),
        ],
        py_bank,
        bank_flags=0,
    )
    assert c_bank.read_bytes() == py_bank.read_bytes(), (
        f"Byte-for-byte mismatch between C vgxb_writer ({c_bank.stat().st_size}B) "
        f"and Python pack_vgxb ({py_bank.stat().st_size}B)!"
    )

    py_raw = work / "py_raw.vgxb"
    vb.pack_vgxb(
        [
            (0x0011223344556677, "raw_v", make_fake_gxp(67, 0x11), vb.STAGE_VERTEX),
            (0xCAFEBABE12345678, "raw_f", make_fake_gxp(73, 0x22), vb.STAGE_FRAGMENT),
        ],
        py_raw,
        bank_flags=vb.SBANK_FLAG_RAW_HASH,
    )
    assert c_raw.read_bytes() == py_raw.read_bytes(), "Byte-for-byte mismatch on raw-hash VGXB bank!"

    print("run_vgxb_writer_test.py: PASSED (VitaBakeRT round-trip + vitabake.py inspect + byte-for-byte VGXB match)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
