# VitaBake

Clean-room MIT offline shader compiler, SGX543 USSE performance auditor, pre-swizzled texture baker, and zero-plugin C11 runtime loader (`libVitaBakeRT.a`) for PlayStation Vita homebrew ports and static recompilations.

## Why VitaBake?

- **Zero-Plugin Shipped VPKs:** Compiles `.cg` shaders offline into `VitaGXM`-compatible `.vgxb` banks, removing `libshacccg.suprx` runtime dependencies, multi-second compile hitches, 4 MiB stack workarounds, and 8 MiB+ compiler RAM spikes.
- **SGX543 USSE Static Performance Audit:** Ranks compiled `.gxp` shaders by estimated USSE cycles, flagging `per-instance mode` (2x–4x fragment throughput loss vs `parallel mode`), dependent texture reads, temp register pressure, and pipeline NOPs.
- **Closes the `VitaLens -> VitaBake` Loop:** Directly ingests `VitaLens` runtime shader-miss dumps (`shaders/manifest.tsv` + `*.cg`) via `vitabake harvest` and bakes them into hash-indexed `.vgxb` banks.
- **4x–8x Less CDRAM & Zero Load-Time Stalls:** Pre-Morton-swizzles textures and mip chains offline into streaming `.vgxt` banks (`PVRTC2`/`PVRTC4`/`PVRTII`, `DXT1`/`3`/`5`, native SGX543 `P4`/`P8` palettes, `RGB565`/`RGBA4444`/`RGBA5551`/`RGBA8`). Runtime loads straight into CDRAM/LPDDR via `sceIoPread` + `sceDmacMemcpy` with **zero CPU swizzling** and **zero mipgen stalls**.
- **Clean-Room Licensing:** Zero proprietary SDK headers or binaries are embedded or shipped. Local host tools (`psp2cgc`, `psp2shaderperf`, `psp2gxpstrip`, `psp2pvrt64`, `psp2gxt`, `PVRTexToolCLI`, or `vita-agent`) are discovered dynamically as optional pluggable host backends.

---

## Quick Start (Host CLI)

```bash
# 1. Check detected local backends and Python dependencies (Pillow / NumPy)
python tools/vitabake.py probe

# 2. Compile .cg shaders -> strip -> USSE audit -> pack .vgxb bank
python tools/vitabake.py shaders shaders/ -o build/shaders.vgxb \
    --audit --audit-md build/shader_audit.md --emit-header build/shader_ids.h

# 3. Harvest a VitaLens runtime shader-miss dump directly into a hash-indexed .vgxb bank
python tools/vitabake.py harvest path/to/vitalens/shaders/ -o build/harvest.vgxb --audit

# 4. Audit any existing .gxp directory or .vgxb bank for SGX543 USSE bottlenecks
python tools/vitabake.py audit build/shaders.vgxb --md build/usse_audit.md

# 5. Bake textures into a pre-swizzled, mipmapped .vgxt bank (auto picks P4/P8/PVRT4/DXT1)
python tools/vitabake.py textures assets/textures/ -o build/textures.vgxt -f auto -v

# 6. Inspect and validate any .vgxb or .vgxt bank
python tools/vitabake.py inspect build/textures.vgxt
```

Point `VitaBake` to local host tools via `--tools-dir <path>` or environment variable `VITA_HOST_TOOLS`.

---

## Runtime Integration (Zero-Plugin VitaSDK)

### CMake

```cmake
find_package(VitaBake REQUIRED)

# Optional build-time baking targets
vitabake_add_shader_bank(game_shaders
    OUTPUT   "${CMAKE_CURRENT_BINARY_DIR}/shaders.vgxb"
    SOURCES  shaders/world_v.cg shaders/world_f.cg
    AUDIT_MD "${CMAKE_CURRENT_BINARY_DIR}/shader_audit.md"
)

vitabake_add_texture_bank(game_textures
    OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/textures.vgxt"
    INPUTS "${CMAKE_CURRENT_SOURCE_DIR}/assets/textures"
    FORMAT auto
)

target_link_libraries(my_vita_port PRIVATE VitaBake::VitaBakeRT)
add_dependencies(my_vita_port game_shaders game_textures)
```

### Raw `SceGxm` Loading (`#include <vitabake/vitabake_gxm.h>`)

```c
#include <vitabake/vitabake_gxm.h>

/* Shaders (100% compatible with VitaGXM VGXB v1 banks too!) */
VbakeShaderBank *sb = vbake_sbank_open_file("app0:shaders.vgxb");
VbakeGxmShader vs, fs;
vbake_gxm_register_shader_name(patcher, sb, "world_v", &vs);
vbake_gxm_register_shader_name(patcher, sb, "world_f", &fs);
vbake_sbank_close(sb);

/* Textures (streaming file mode keeps only the tiny directory in RAM) */
VbakeTexBank *tb = vbake_tbank_open_file("app0:textures.vgxt");
VbakeGxmTexture tex;
vbake_gxm_upload_texture_name(tb, "hero_diffuse", VBAKE_MEM_CDRAM, true /* DMA */, &tex);
/* Or upload directly into your own CDRAM sub-allocator pool: */
/* vbake_gxm_upload_texture_into(tb, &entry, my_pool_ptr, my_pal_ptr, true, &gxm_tex); */
vbake_tbank_close(tb);
```

### `VitaGXM` Interop (`#include <vitabake/vitabake_vgxm.h>`)

`.vgxb` banks produced by `VitaBake` can be opened directly by `vgxm_bank_load_file()`, or via `vbake_vgxm_get_shader()` / `vbake_vgxm_get_shader_hash()` for harvested runtime shader banks.

---

## Building & Installing `libVitaBakeRT.a`

```bash
# VitaSDK static library + CMake package install
cmake -B build-vita \
    -DCMAKE_TOOLCHAIN_FILE="$VITASDK/share/vita.toolchain.cmake" \
    -DCMAKE_INSTALL_PREFIX="$VITASDK/arm-vita-eabi" \
    -DCMAKE_BUILD_TYPE=Release
cmake --build build-vita -j
cmake --install build-vita
```

## License

MIT License — see [LICENSE](LICENSE).
