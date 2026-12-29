/* SPDX-License-Identifier: MIT */
#include "vbake_internal.h"

#ifdef __vita__
#include "vitabake/vitabake_gxm.h"

#include <malloc.h>
#include <psp2/kernel/dmac.h>

#define VBAKE_CDRAM_ALIGN  (256u * 1024u)
#define VBAKE_LPDDR_ALIGN  (4u * 1024u)
#define VBAKE_STAGE_BYTES  (64u * 1024u)

static bool is_pow2_u32(uint32_t v) {
    return v != 0u && (v & (v - 1u)) == 0u;
}

SceGxmTextureFormat vbake_gxm_to_tex_format(VbakeTexFormat fmt) {
    switch (fmt) {
    case VBAKE_TEX_RGBA8:    return SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR;
    case VBAKE_TEX_RGB565:   return SCE_GXM_TEXTURE_FORMAT_U5U6U5_RGB;
    case VBAKE_TEX_RGBA4444: return SCE_GXM_TEXTURE_FORMAT_U4U4U4U4_ABGR;
    case VBAKE_TEX_RGBA5551: return SCE_GXM_TEXTURE_FORMAT_U1U5U5U5_ABGR;
    case VBAKE_TEX_U8:       return SCE_GXM_TEXTURE_FORMAT_U8_R;
    case VBAKE_TEX_L8A8:     return SCE_GXM_TEXTURE_FORMAT_L8A8;
    case VBAKE_TEX_DXT1:     return SCE_GXM_TEXTURE_FORMAT_UBC1_ABGR;
    case VBAKE_TEX_DXT3:     return SCE_GXM_TEXTURE_FORMAT_UBC2_ABGR;
    case VBAKE_TEX_DXT5:     return SCE_GXM_TEXTURE_FORMAT_UBC3_ABGR;
    case VBAKE_TEX_PVRT2:    return SCE_GXM_TEXTURE_FORMAT_PVRT2BPP_ABGR;
    case VBAKE_TEX_PVRT4:    return SCE_GXM_TEXTURE_FORMAT_PVRT4BPP_ABGR;
    case VBAKE_TEX_PVRTII2:  return SCE_GXM_TEXTURE_FORMAT_PVRTII2BPP_ABGR;
    case VBAKE_TEX_PVRTII4:  return SCE_GXM_TEXTURE_FORMAT_PVRTII4BPP_ABGR;
    case VBAKE_TEX_P4_RGBA:  return SCE_GXM_TEXTURE_FORMAT_P4_ABGR;
    case VBAKE_TEX_P8_RGBA:  return SCE_GXM_TEXTURE_FORMAT_P8_ABGR;
    default:                 return SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR;
    }
}

VbakeResult vbake_gxm_register_shader(SceGxmShaderPatcher *patcher,
                                      const VbakeShaderView *view,
                                      VbakeGxmShader *out_shader) {
    if (!patcher || !view || !view->gxp_data || view->gxp_size < 16u || !out_shader) {
        return VBAKE_ERR_INVALID_ARG;
    }
    memset(out_shader, 0, sizeof(*out_shader));

    size_t alloc_sz = vbake_align_up(view->gxp_size, 16u);
    void *copy = memalign(16u, alloc_sz);
    if (!copy) return VBAKE_ERR_OOM;
    memcpy(copy, view->gxp_data, view->gxp_size);

    const SceGxmProgram *prog = (const SceGxmProgram *)copy;
    if (sceGxmProgramCheck(prog) < 0) {
        free(copy);
        return VBAKE_ERR_FORMAT;
    }

    SceGxmShaderPatcherId id = NULL;
    if (sceGxmShaderPatcherRegisterProgram(patcher, prog, &id) < 0) {
        free(copy);
        return VBAKE_ERR_GXM;
    }

    out_shader->patcher_id   = id;
    out_shader->program_copy = copy;
    out_shader->program_size = view->gxp_size;
    out_shader->stage        = view->stage;
    return VBAKE_OK;
}

VbakeResult vbake_gxm_register_shader_name(SceGxmShaderPatcher *patcher,
                                           const VbakeShaderBank *bank,
                                           const char *name,
                                           VbakeGxmShader *out_shader) {
    VbakeShaderView view;
    VbakeResult r = vbake_sbank_find_name(bank, name, &view);
    if (r != VBAKE_OK) return r;
    return vbake_gxm_register_shader(patcher, &view, out_shader);
}

VbakeResult vbake_gxm_register_shader_hash(SceGxmShaderPatcher *patcher,
                                           const VbakeShaderBank *bank,
                                           uint64_t hash,
                                           VbakeGxmShader *out_shader) {
    VbakeShaderView view;
    VbakeResult r = vbake_sbank_find_hash(bank, hash, &view);
    if (r != VBAKE_OK) return r;
    return vbake_gxm_register_shader(patcher, &view, out_shader);
}

void vbake_gxm_unregister_shader(SceGxmShaderPatcher *patcher, VbakeGxmShader *shader) {
    if (!shader) return;
    if (patcher && shader->patcher_id) {
        sceGxmShaderPatcherUnregisterProgram(patcher, shader->patcher_id);
    }
    free(shader->program_copy);
    memset(shader, 0, sizeof(*shader));
}

static VbakeResult gpu_alloc_block(VbakeMemDomain domain, size_t size, const char *name,
                                   SceUID *out_uid, void **out_ptr) {
    SceKernelMemBlockType mtype = (domain == VBAKE_MEM_CDRAM)
        ? SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW
        : SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE;
    size_t align = (domain == VBAKE_MEM_CDRAM) ? VBAKE_CDRAM_ALIGN : VBAKE_LPDDR_ALIGN;
    size_t req_sz = (size > 0u) ? size : 64u;
    if (req_sz > SIZE_MAX - (align - 1u)) return VBAKE_ERR_OOM;
    size_t alloc_sz = vbake_align_up(req_sz, align);

    SceUID uid = sceKernelAllocMemBlock(name, mtype, (int)alloc_sz, NULL);
    if (uid < 0) return VBAKE_ERR_OOM;

    void *ptr = NULL;
    if (sceKernelGetMemBlockBase(uid, &ptr) < 0 || !ptr) {
        sceKernelFreeMemBlock(uid);
        return VBAKE_ERR_OOM;
    }
    if (sceGxmMapMemory(ptr, alloc_sz, SCE_GXM_MEMORY_ATTRIB_READ) < 0) {
        sceKernelFreeMemBlock(uid);
        return VBAKE_ERR_GXM;
    }

    *out_uid = uid;
    *out_ptr = ptr;
    return VBAKE_OK;
}

static void gpu_free_block(SceUID uid, void *ptr) {
    if (ptr) sceGxmUnmapMemory(ptr);
    if (uid >= 0) sceKernelFreeMemBlock(uid);
}

static VbakeResult copy_blob_to_gpu(const void *src, void *dst, size_t size, bool use_dma) {
    if (use_dma && size >= 256u) {
        sceDmacMemcpy(dst, src, size);
    } else {
        memcpy(dst, src, size);
    }
    return VBAKE_OK;
}

VbakeResult vbake_gxm_upload_texture_into(const VbakeTexBank *bank,
                                          const VbakeTexEntry *entry,
                                          void *dst_gpu_ptr,
                                          void *dst_pal_ptr,
                                          bool use_dma,
                                          SceGxmTexture *out_gxm_tex) {
    if (!bank || !entry || !dst_gpu_ptr || !out_gxm_tex) return VBAKE_ERR_INVALID_ARG;
    if (entry->palette_size > 0u && !dst_pal_ptr) return VBAKE_ERR_INVALID_ARG;

    const void *mem_data = vbake_tbank_mem_data_ptr(bank, entry);
    if (mem_data) {
        copy_blob_to_gpu(mem_data, dst_gpu_ptr, entry->data_size, use_dma);
    } else if (use_dma) {
        /* Stage in bounded 64 KiB chunks so sceIoPread avoids slow uncached CDRAM writes
         * without allocating entry->data_size on heap. */
        size_t stage_sz = (entry->data_size < VBAKE_STAGE_BYTES) ? entry->data_size : VBAKE_STAGE_BYTES;
        uint8_t *stage = (uint8_t *)malloc(stage_sz ? stage_sz : 1u);
        if (!stage) return VBAKE_ERR_OOM;
        uint32_t done = 0u;
        uint8_t *dst_bytes = (uint8_t *)dst_gpu_ptr;
        while (done < entry->data_size) {
            uint32_t chunk = entry->data_size - done;
            if (chunk > (uint32_t)stage_sz) chunk = (uint32_t)stage_sz;
            VbakeResult r = vbake_tbank_read_range_internal(
                bank, entry->data_offset + done, chunk, stage, stage_sz);
            if (r != VBAKE_OK) {
                free(stage);
                return r;
            }
            copy_blob_to_gpu(stage, dst_bytes + done, chunk, true);
            done += chunk;
        }
        free(stage);
    } else {
        VbakeResult r = vbake_tbank_read_data(bank, entry, dst_gpu_ptr, entry->data_size);
        if (r != VBAKE_OK) return r;
    }

    if (entry->palette_size > 0u) {
        const void *mem_pal = vbake_tbank_mem_palette_ptr(bank, entry);
        if (mem_pal) {
            copy_blob_to_gpu(mem_pal, dst_pal_ptr, entry->palette_size, false);
        } else {
            uint8_t pal_stage[1024];
            if (entry->palette_size > sizeof(pal_stage)) return VBAKE_ERR_FORMAT;
            VbakeResult r = vbake_tbank_read_palette(bank, entry, pal_stage, sizeof(pal_stage));
            if (r != VBAKE_OK) return r;
            memcpy(dst_pal_ptr, pal_stage, entry->palette_size);
        }
    }

    SceGxmTextureFormat gxm_fmt = vbake_gxm_to_tex_format(entry->format);
    uint32_t gxm_mips = (entry->mip_count > 1u) ? (uint32_t)entry->mip_count : 0u;
    bool swizzled = (entry->flags & VBAKE_TEX_FLAG_SWIZZLED) != 0u;
    int rc;
    if (swizzled) {
        if (is_pow2_u32(entry->width) && is_pow2_u32(entry->height)) {
            rc = sceGxmTextureInitSwizzled(out_gxm_tex, dst_gpu_ptr, gxm_fmt,
                                           entry->width, entry->height, gxm_mips);
        } else {
            rc = sceGxmTextureInitSwizzledArbitrary(out_gxm_tex, dst_gpu_ptr, gxm_fmt,
                                                    entry->width, entry->height, gxm_mips);
        }
    } else {
        rc = sceGxmTextureInitLinear(out_gxm_tex, dst_gpu_ptr, gxm_fmt,
                                     entry->width, entry->height, gxm_mips);
    }
    if (rc < 0) return VBAKE_ERR_GXM;

    if (entry->palette_size > 0u) {
        sceGxmTextureSetPalette(out_gxm_tex, dst_pal_ptr);
    }
    if (entry->flags & VBAKE_TEX_FLAG_SRGB) {
        sceGxmTextureSetGammaMode(out_gxm_tex, SCE_GXM_TEXTURE_GAMMA_BGR);
    }
    sceGxmTextureSetMinFilter(out_gxm_tex, SCE_GXM_TEXTURE_FILTER_LINEAR);
    sceGxmTextureSetMagFilter(out_gxm_tex, SCE_GXM_TEXTURE_FILTER_LINEAR);
    sceGxmTextureSetMipFilter(out_gxm_tex, (entry->mip_count > 1u)
        ? SCE_GXM_TEXTURE_MIP_FILTER_ENABLED
        : SCE_GXM_TEXTURE_MIP_FILTER_DISABLED);
    return VBAKE_OK;
}

VbakeResult vbake_gxm_upload_texture(const VbakeTexBank *bank,
                                     const VbakeTexEntry *entry,
                                     VbakeMemDomain domain,
                                     bool use_dma,
                                     VbakeGxmTexture *out_tex) {
    if (!bank || !entry || !out_tex) return VBAKE_ERR_INVALID_ARG;
    memset(out_tex, 0, sizeof(*out_tex));
    out_tex->data_uid    = -1;
    out_tex->palette_uid = -1;

    VbakeResult r = gpu_alloc_block(domain, entry->data_size, "vbake_tex",
                                    &out_tex->data_uid, &out_tex->data_ptr);
    if (r != VBAKE_OK) return r;
    out_tex->data_size = entry->data_size;

    if (entry->palette_size > 0u) {
        /* Palettes are tiny (64B or 1024B); place in 4 KiB LPDDR to avoid burning 256 KiB CDRAM */
        r = gpu_alloc_block(VBAKE_MEM_LPDDR, entry->palette_size, "vbake_pal",
                            &out_tex->palette_uid, &out_tex->palette_ptr);
        if (r != VBAKE_OK) {
            vbake_gxm_destroy_texture(out_tex);
            return r;
        }
        out_tex->palette_size = entry->palette_size;
    }

    r = vbake_gxm_upload_texture_into(bank, entry, out_tex->data_ptr, out_tex->palette_ptr,
                                      use_dma, &out_tex->gxm_tex);
    if (r != VBAKE_OK) {
        vbake_gxm_destroy_texture(out_tex);
        return r;
    }

    out_tex->domain    = domain;
    out_tex->width     = entry->width;
    out_tex->height    = entry->height;
    out_tex->mip_count = entry->mip_count;
    out_tex->format    = entry->format;
    out_tex->flags     = entry->flags;
    return VBAKE_OK;
}

VbakeResult vbake_gxm_upload_texture_name(const VbakeTexBank *bank,
                                          const char *name,
                                          VbakeMemDomain domain,
                                          bool use_dma,
                                          VbakeGxmTexture *out_tex) {
    VbakeTexEntry entry;
    VbakeResult r = vbake_tbank_find_name(bank, name, &entry);
    if (r != VBAKE_OK) return r;
    return vbake_gxm_upload_texture(bank, &entry, domain, use_dma, out_tex);
}

void vbake_gxm_destroy_texture(VbakeGxmTexture *tex) {
    if (!tex) return;
    gpu_free_block(tex->palette_uid, tex->palette_ptr);
    gpu_free_block(tex->data_uid, tex->data_ptr);
    memset(tex, 0, sizeof(*tex));
    tex->data_uid    = -1;
    tex->palette_uid = -1;
}

#endif /* __vita__ */
