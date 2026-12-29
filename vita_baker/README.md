# VitaBake Shader Baker (On-Vita `libshacccg` Offline Compiler)

Clean-room MIT PlayStation Vita companion app (`VBAK00001`) that compiles `.cg` shaders natively on real PS Vita hardware using `vitaShaRK` + `libshacccg.suprx`, generating individual `.gxp` binaries and a VitaGXM-compatible `VGXB` v1 shader bank (`shaders.vgxb`) — no host `psp2cgc` required.

## Prerequisites on PS Vita

- `libshacccg.suprx` installed at `ur0:data/libshacccg.suprx` (or `ux0:data/libshacccg.suprx`).
- Install `vitabake_shader_baker.vpk` via VitaShell or your deployment tool.

## Folder Layout (`ux0:data/vitabake/`)

```text
ux0:data/vitabake/
├── auto_exit                 # Optional empty marker file: exit automatically when done
├── in/
│   ├── manifest.txt          # Optional explicit shader list (otherwise scans recursively)
│   ├── sprite_v.cg           # Vertex shader (*_v.cg, *_vp.cg, .vert.cg, etc.)
│   ├── sprite_f.cg           # Fragment shader (*_f.cg, *_fp.cg, .frag.cg, etc.)
│   └── sub/material_f.cg     # Nested folders become "sub/material_f" in shaders.vgxb
└── out/
    ├── baker.log             # Full compilation log & libshacccg diagnostics
    ├── shaders.vgxb          # Packed VGXB v1 bank (verified on-device via VitaBakeRT)
    └── gxp/
        ├── sprite_v.gxp
        ├── sprite_f.gxp
        └── sprite_f_opaque.gxp  # Auto-generated when fragment shader uses discard/clip()
```

## Stage Detection & Opaque Alpha-Test Splitting

- **Vertex stage**: filenames ending with `_v.cg`, `_vp.cg`, `_vs.cg`, `_vert.cg`, `.vert.cg`, `.vp.cg`, `.vs.cg`, `.v.cg`, `.vcg` (or prefixed `v_`, `vp_`, `vs_`).
- **Fragment stage**: filenames ending with `_f.cg`, `_fp.cg`, `_fs.cg`, `_frag.cg`, `.frag.cg`, `.fp.cg`, `.fs.cg`, `.f.cg`, `.fcg` (or prefixed `f_`, `fp_`, `fs_`).
- **Opaque variant generation**: Any fragment shader containing active `discard;` or `clip(...);` automatically generates and compiles a `<name>_opaque` zero-discard variant (matching `vitabake.py --split-alphatest`) to preserve SGX543 TBDR early-Z / HSR on opaque draws. Add `/* VITABAKE_NO_OPAQUE */` anywhere in a shader to opt out.

## Optional `manifest.txt` Format

If `ux0:data/vitabake/in/manifest.txt` exists, the baker compiles only the listed entries in order instead of scanning `in/` recursively. Blank lines and `#` comments are ignored:

```text
# <relative_path> [vert|frag|auto] [custom_bank_name]
sprite_v.cg
sprite_f.cg frag
materials/water.cg frag water_f
```

## Workflow

1. Copy your `.cg` shaders to `ux0:data/vitabake/in/`.
2. Launch **VitaBake Shader Baker** (`VBAK00001`) on your PS Vita.
3. Watch live per-shader compile times and sizes on screen; press **Cross** or **Start** to exit (or create `ux0:data/vitabake/auto_exit` for unattended runs).
4. Pull `ux0:data/vitabake/out/shaders.vgxb` (and optionally `out/gxp/*.gxp` / `out/baker.log`) back to your host PC and inspect with `python tools/vitabake.py inspect shaders.vgxb`.

## Building from Source (VitaSDK)

```bash
# 1. Build and install VitaBakeRT into your VitaSDK sysroot
cmake -S /path/to/VitaBake -B /tmp/build-vitabake-vita \
    -DCMAKE_TOOLCHAIN_FILE="$VITASDK/share/vita.toolchain.cmake" \
    -DCMAKE_BUILD_TYPE=Release
cmake --build /tmp/build-vitabake-vita -j
cmake --install /tmp/build-vitabake-vita

# 2. Build vitabake_shader_baker.vpk
cmake -S /path/to/VitaBake/vita_baker -B /tmp/build-vitabake-baker \
    -DCMAKE_TOOLCHAIN_FILE="$VITASDK/share/vita.toolchain.cmake" \
    -DCMAKE_BUILD_TYPE=Release
cmake --build /tmp/build-vitabake-baker -j
```
