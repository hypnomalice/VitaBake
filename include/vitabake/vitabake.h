/* SPDX-License-Identifier: MIT */
#ifndef VITABAKE_H
#define VITABAKE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VITABAKE_VERSION_MAJOR 1
#define VITABAKE_VERSION_MINOR 0
#define VITABAKE_VERSION_PATCH 0

/* =========================================================================
 * Common Result Codes & Hashing
 * ========================================================================= */

typedef enum {
    VBAKE_OK              =  0,
    VBAKE_ERR_INVALID_ARG = -1,
    VBAKE_ERR_IO          = -2,
    VBAKE_ERR_FORMAT      = -3,
    VBAKE_ERR_NOT_FOUND   = -4,
    VBAKE_ERR_OOM         = -5,
    VBAKE_ERR_GXM         = -6,
    VBAKE_ERR_UNSUPPORTED = -7
} VbakeResult;

/** Compute 64-bit FNV-1a hash of arbitrary bytes (matches VitaGXM & VitaLens). */
static inline uint64_t vbake_fnv1a64_bytes(const void *data, size_t len) {
    uint64_t h = 0xCBF29CE484222325ULL;
    const uint8_t *p = (const uint8_t *)data;
    for (size_t i = 0; i < len; ++i) {
        h ^= (uint64_t)p[i];
        h *= 0x100000001B3ULL;
    }
    return h;
}

/** Compute 64-bit FNV-1a hash of a NUL-terminated UTF-8 string. */
static inline uint64_t vbake_fnv1a64(const char *str) {
    uint64_t h = 0xCBF29CE484222325ULL;
    if (!str) return h;
    for (const unsigned char *p = (const unsigned char *)str; *p; ++p) {
        h ^= (uint64_t)(*p);
        h *= 0x100000001B3ULL;
    }
    return h;
}

/* =========================================================================
 * Shader Bank (.vgxb) — 100% Compatible with VitaGXM VGXB v1
 * ========================================================================= */

typedef enum {
    VBAKE_STAGE_UNKNOWN  = 0,
    VBAKE_STAGE_VERTEX   = 1,
    VBAKE_STAGE_FRAGMENT = 2
} VbakeShaderStage;

/* Entry flags packed into VGXB directory entry's reserved uint32 field */
#define VBAKE_SHADER_FLAG_STAGE_MASK 0x00000003u
#define VBAKE_SHADER_FLAG_STRIPPED   0x00000004u

/* Bank header flags packed into VGXB header's reserved uint32 field */
#define VBAKE_SBANK_FLAG_RAW_HASH    0x00000001u /* Entry hashes are raw keys, not FNV-1a(name) */

typedef struct VbakeShaderBank VbakeShaderBank;

typedef struct {
    uint64_t         hash;
    const char      *name;
    const void      *gxp_data;
    size_t           gxp_size;
    VbakeShaderStage stage;
    uint32_t         flags;
} VbakeShaderView;

/** Load a .vgxb shader bank from disk into memory. */
VbakeShaderBank *vbake_sbank_open_file(const char *path);

/**
 * Open a .vgxb shader bank from an existing memory buffer.
 * If `copy_buffer` is false, `data` must stay alive until vbake_sbank_close()
 * and must be at least 16-byte aligned for direct SceGxmProgram use.
 */
VbakeShaderBank *vbake_sbank_open_mem(const void *data, size_t bytes, bool copy_buffer);

/** Close and release a loaded shader bank. */
void vbake_sbank_close(VbakeShaderBank *bank);

/** Return number of shader entries in the bank. */
uint32_t vbake_sbank_count(const VbakeShaderBank *bank);

/** Return bank header flags (e.g. VBAKE_SBANK_FLAG_RAW_HASH). */
uint32_t vbake_sbank_flags(const VbakeShaderBank *bank);

/** Look up a shader entry by stem name (O(log N) binary search). */
VbakeResult vbake_sbank_find_name(const VbakeShaderBank *bank, const char *name,
                                  VbakeShaderView *out_view);

/** Look up a shader entry directly by 64-bit hash (O(log N) binary search). */
VbakeResult vbake_sbank_find_hash(const VbakeShaderBank *bank, uint64_t hash,
                                  VbakeShaderView *out_view);

/** Retrieve shader entry by index [0 .. vbake_sbank_count(bank) - 1]. */
VbakeResult vbake_sbank_entry_at(const VbakeShaderBank *bank, uint32_t index,
                                 VbakeShaderView *out_view);

/* =========================================================================
 * Texture Bank (.vgxt) — Pre-Swizzled SGX543 Hardware-Ready Textures
 * ========================================================================= */

typedef enum {
    VBAKE_TEX_RGBA8    = 0,  /* SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR */
    VBAKE_TEX_RGB565   = 1,  /* SCE_GXM_TEXTURE_FORMAT_U5U6U5_RGB */
    VBAKE_TEX_RGBA4444 = 2,  /* SCE_GXM_TEXTURE_FORMAT_U4U4U4U4_ABGR */
    VBAKE_TEX_RGBA5551 = 3,  /* SCE_GXM_TEXTURE_FORMAT_U1U5U5U5_ABGR */
    VBAKE_TEX_U8       = 4,  /* SCE_GXM_TEXTURE_FORMAT_U8_R */
    VBAKE_TEX_L8A8     = 5,  /* SCE_GXM_TEXTURE_FORMAT_L8A8 */
    VBAKE_TEX_DXT1     = 6,  /* SCE_GXM_TEXTURE_FORMAT_UBC1_ABGR */
    VBAKE_TEX_DXT3     = 7,  /* SCE_GXM_TEXTURE_FORMAT_UBC2_ABGR */
    VBAKE_TEX_DXT5     = 8,  /* SCE_GXM_TEXTURE_FORMAT_UBC3_ABGR */
    VBAKE_TEX_PVRT2    = 9,  /* SCE_GXM_TEXTURE_FORMAT_PVRT2BPP_ABGR */
    VBAKE_TEX_PVRT4    = 10, /* SCE_GXM_TEXTURE_FORMAT_PVRT4BPP_ABGR */
    VBAKE_TEX_PVRTII2  = 11, /* SCE_GXM_TEXTURE_FORMAT_PVRTII2BPP_ABGR */
    VBAKE_TEX_PVRTII4  = 12, /* SCE_GXM_TEXTURE_FORMAT_PVRTII4BPP_ABGR */
    VBAKE_TEX_P4_RGBA  = 13, /* SCE_GXM_TEXTURE_FORMAT_P4_ABGR (16-color RGBA8 palette) */
    VBAKE_TEX_P8_RGBA  = 14  /* SCE_GXM_TEXTURE_FORMAT_P8_ABGR (256-color RGBA8 palette) */
} VbakeTexFormat;

#define VBAKE_TEX_FLAG_SWIZZLED   0x01u /* Already SGX543 Morton-swizzled */
#define VBAKE_TEX_FLAG_SRGB       0x02u /* Gamma-encoded sRGB color data */
#define VBAKE_TEX_FLAG_HAS_ALPHA  0x04u /* Contains non-opaque alpha */
#define VBAKE_TEX_FLAG_NPOT       0x08u /* Non-power-of-two dimensions */

typedef struct VbakeTexBank VbakeTexBank;

typedef struct {
    uint64_t       hash;
    const char    *name;
    uint32_t       data_offset;
    uint32_t       data_size;
    uint32_t       palette_offset;
    uint32_t       palette_size;
    uint16_t       width;
    uint16_t       height;
    uint8_t        mip_count;
    VbakeTexFormat format;
    uint8_t        flags;
    uint32_t       src_bytes; /* Original uncompressed RGBA8 footprint for telemetry */
} VbakeTexEntry;

/**
 * Open a .vgxt texture bank for low-RAM streaming reads.
 * Loads only the header, directory, and string table into RAM (~a few KB),
 * streaming texture payloads on demand via sceIoPread (Vita) or fseek/fread (host).
 */
VbakeTexBank *vbake_tbank_open_file(const char *path);

/**
 * Open a .vgxt texture bank backed by an in-memory buffer.
 * If `copy_buffer` is false, `data` must stay alive until vbake_tbank_close().
 */
VbakeTexBank *vbake_tbank_open_mem(const void *data, size_t bytes, bool copy_buffer);

/** Close a texture bank and release its directory/handle. */
void vbake_tbank_close(VbakeTexBank *bank);

/** Return number of texture entries in the bank. */
uint32_t vbake_tbank_count(const VbakeTexBank *bank);

/** Look up texture metadata by name (O(log N)). */
VbakeResult vbake_tbank_find_name(const VbakeTexBank *bank, const char *name,
                                  VbakeTexEntry *out_entry);

/** Look up texture metadata by 64-bit hash (O(log N)). */
VbakeResult vbake_tbank_find_hash(const VbakeTexBank *bank, uint64_t hash,
                                  VbakeTexEntry *out_entry);

/** Retrieve texture metadata by index [0 .. vbake_tbank_count(bank) - 1]. */
VbakeResult vbake_tbank_entry_at(const VbakeTexBank *bank, uint32_t index,
                                 VbakeTexEntry *out_entry);

/**
 * Read a texture's baked pixel/mip payload into `dst` (must be >= entry->data_size).
 * Zero CPU swizzling or decompression; copies/streams the SGX543-ready blob directly.
 */
VbakeResult vbake_tbank_read_data(const VbakeTexBank *bank, const VbakeTexEntry *entry,
                                  void *dst, size_t dst_capacity);

/**
 * Read a paletted texture's RGBA8 palette into `dst` (64B for P4, 1024B for P8).
 * Returns VBAKE_ERR_NOT_FOUND if the entry has no palette.
 */
VbakeResult vbake_tbank_read_palette(const VbakeTexBank *bank, const VbakeTexEntry *entry,
                                     void *dst, size_t dst_capacity);

/**
 * Zero-copy pointer access for memory-backed .vgxt banks (returns NULL on file-backed banks).
 */
const void *vbake_tbank_mem_data_ptr(const VbakeTexBank *bank, const VbakeTexEntry *entry);
const void *vbake_tbank_mem_palette_ptr(const VbakeTexBank *bank, const VbakeTexEntry *entry);

/** Human-readable format name (e.g. "PVRT4", "P8_RGBA", "DXT1"). */
const char *vbake_tex_format_name(VbakeTexFormat fmt);

#ifdef __cplusplus
}
#endif

#endif /* VITABAKE_H */
