/* SPDX-License-Identifier: MIT */
#ifndef VITABAKE_GXM_H
#define VITABAKE_GXM_H

#include "vitabake.h"

#ifdef __vita__
#include <psp2/gxm.h>
#include <psp2/kernel/sysmem.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    VBAKE_MEM_CDRAM = 0, /* 128 MiB GPU-local CDRAM (fastest sampling, limited pool) */
    VBAKE_MEM_LPDDR = 1  /* 256 MiB main USER_RW mapped to GPU */
} VbakeMemDomain;

typedef struct {
    SceGxmTexture  gxm_tex;
    SceUID         data_uid;
    void          *data_ptr;
    size_t         data_size;
    SceUID         palette_uid;
    void          *palette_ptr;
    size_t         palette_size;
    VbakeMemDomain domain;
    uint16_t       width;
    uint16_t       height;
    uint8_t        mip_count;
    VbakeTexFormat format;
    uint8_t        flags;
} VbakeGxmTexture;

typedef struct {
    SceGxmShaderPatcherId patcher_id;
    void                 *program_copy; /* 16-byte aligned owned copy of .gxp */
    size_t                program_size;
    VbakeShaderStage      stage;
} VbakeGxmShader;

/** Convert VbakeTexFormat to SceGxmTextureFormat. */
SceGxmTextureFormat vbake_gxm_to_tex_format(VbakeTexFormat fmt);

/**
 * Register a shader from a VbakeShaderView into an existing SceGxmShaderPatcher.
 * Copies the .gxp into a 16-byte aligned buffer so the shader bank can be closed afterward.
 */
VbakeResult vbake_gxm_register_shader(SceGxmShaderPatcher *patcher,
                                      const VbakeShaderView *view,
                                      VbakeGxmShader *out_shader);

/** Convenience: find by name in bank and register with SceGxmShaderPatcher. */
VbakeResult vbake_gxm_register_shader_name(SceGxmShaderPatcher *patcher,
                                           const VbakeShaderBank *bank,
                                           const char *name,
                                           VbakeGxmShader *out_shader);

/** Convenience: find by 64-bit hash in bank and register with SceGxmShaderPatcher. */
VbakeResult vbake_gxm_register_shader_hash(SceGxmShaderPatcher *patcher,
                                           const VbakeShaderBank *bank,
                                           uint64_t hash,
                                           VbakeGxmShader *out_shader);

/** Unregister shader from patcher and free its owned .gxp copy. */
void vbake_gxm_unregister_shader(SceGxmShaderPatcher *patcher, VbakeGxmShader *shader);

/**
 * Stream/DMA-copy a baked .vgxt texture directly into caller-owned GPU-mapped memory
 * (ideal for pooling/sub-allocators without 256 KiB CDRAM memblock granularity).
 * `dst_gpu_ptr` must be >= entry->data_size (64-byte aligned recommended).
 * `dst_pal_ptr` must be >= entry->palette_size when entry->palette_size > 0 (64-byte aligned).
 */
VbakeResult vbake_gxm_upload_texture_into(const VbakeTexBank *bank,
                                          const VbakeTexEntry *entry,
                                          void *dst_gpu_ptr,
                                          void *dst_pal_ptr,
                                          bool use_dma,
                                          SceGxmTexture *out_gxm_tex);

/**
 * Allocate CDRAM/LPDDR memory, stream/DMA-copy a baked .vgxt texture straight into GPU memory
 * with zero CPU swizzling or mipmap generation, and initialize `out_tex->gxm_tex`.
 *
 * Note: standalone SceKernelMemBlock allocation rounds CDRAM to 256 KiB and LPDDR to 4 KiB.
 * For many small textures, prefer sub-allocating from a pool and calling vbake_gxm_upload_texture_into().
 * `use_dma`: when true, copies staged/memory bytes into GPU memory via sceDmacMemcpy.
 */
VbakeResult vbake_gxm_upload_texture(const VbakeTexBank *bank,
                                     const VbakeTexEntry *entry,
                                     VbakeMemDomain domain,
                                     bool use_dma,
                                     VbakeGxmTexture *out_tex);

/** Convenience: look up texture by name and upload to GPU memory. */
VbakeResult vbake_gxm_upload_texture_name(const VbakeTexBank *bank,
                                          const char *name,
                                          VbakeMemDomain domain,
                                          bool use_dma,
                                          VbakeGxmTexture *out_tex);

/** Unmap and free GPU memory backing a VbakeGxmTexture (ensure GPU is idle first). */
void vbake_gxm_destroy_texture(VbakeGxmTexture *tex);

#ifdef __cplusplus
}
#endif
#endif /* __vita__ */

#endif /* VITABAKE_GXM_H */
