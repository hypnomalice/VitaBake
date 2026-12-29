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
                                   SceUID *out_uid, void **out_ptr, size_t *out_alloc_size) {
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
    if (out_alloc_size) *out_alloc_size = alloc_sz;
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

static VbakeResult init_gxm_tex_descriptor(const VbakeTexEntry *entry,
                                           void *dst_gpu_ptr,
                                           void *dst_pal_ptr,
                                           SceGxmTexture *out_gxm_tex) {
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

static VbakeResult stream_range_to_gpu(const VbakeTexBank *bank,
                                       uint32_t src_offset,
                                       uint32_t size,
                                       void *dst_gpu_ptr,
                                       bool use_dma) {
    if (size == 0u) return VBAKE_OK;
    if (!use_dma) {
        return vbake_tbank_read_range_internal(bank, src_offset, size, dst_gpu_ptr, size);
    }
    size_t stage_sz = (size < VBAKE_STAGE_BYTES) ? (size_t)size : VBAKE_STAGE_BYTES;
    uint8_t *stage = (uint8_t *)malloc(stage_sz ? stage_sz : 1u);
    if (!stage) return VBAKE_ERR_OOM;

    uint32_t done = 0u;
    uint8_t *dst_bytes = (uint8_t *)dst_gpu_ptr;
    while (done < size) {
        uint32_t chunk = size - done;
        if (chunk > (uint32_t)stage_sz) chunk = (uint32_t)stage_sz;
        VbakeResult r = vbake_tbank_read_range_internal(
            bank, src_offset + done, chunk, stage, stage_sz);
        if (r != VBAKE_OK) {
            free(stage);
            return r;
        }
        copy_blob_to_gpu(stage, dst_bytes + done, chunk, true);
        done += chunk;
    }
    free(stage);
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
    } else {
        VbakeResult r = stream_range_to_gpu(bank, entry->data_offset, entry->data_size,
                                            dst_gpu_ptr, use_dma);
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

    return init_gxm_tex_descriptor(entry, dst_gpu_ptr, dst_pal_ptr, out_gxm_tex);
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
                                    &out_tex->data_uid, &out_tex->data_ptr, NULL);
    if (r != VBAKE_OK) return r;
    out_tex->data_size = entry->data_size;

    if (entry->palette_size > 0u) {
        /* Palettes are tiny (64B or 1024B); place in 4 KiB LPDDR to avoid burning 256 KiB CDRAM */
        r = gpu_alloc_block(VBAKE_MEM_LPDDR, entry->palette_size, "vbake_pal",
                            &out_tex->palette_uid, &out_tex->palette_ptr, NULL);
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

VbakeResult vbake_gxm_upload_bank_contiguous(const VbakeTexBank *bank,
                                             VbakeMemDomain domain,
                                             bool use_dma,
                                             VbakeGxmBank *out_bank) {
    if (!bank || !out_bank) return VBAKE_ERR_INVALID_ARG;
    memset(out_bank, 0, sizeof(*out_bank));
    out_bank->mem_uid = -1;
    out_bank->domain  = domain;

    uint32_t count = vbake_tbank_count(bank);
    if (count == 0u) return VBAKE_OK;

    /* Pass 1: inspect layout to determine whether we can bulk-stream the packed .vgxt payload
     * directly in 1 contiguous read/DMA (standard pack_vgxt layout: 64B-aligned entries) or
     * sub-allocate 64B-aligned slices inside the single CDRAM/LPDDR memblock. */
    uint32_t min_off = UINT32_MAX;
    uint32_t max_end = 0u;
    size_t packed_total = 0u;
    bool bulk_aligned = true;

    for (uint32_t i = 0; i < count; ++i) {
        VbakeTexEntry ent;
        VbakeResult r = vbake_tbank_entry_at(bank, i, &ent);
        if (r != VBAKE_OK) return r;

        if (ent.data_size > 0u) {
            if (ent.data_offset < min_off) min_off = ent.data_offset;
            if (ent.data_offset > UINT32_MAX - ent.data_size) return VBAKE_ERR_FORMAT;
            uint32_t dend = ent.data_offset + ent.data_size;
            if (dend > max_end) max_end = dend;
        }
        if (ent.palette_size > 0u) {
            if (ent.palette_offset < min_off) min_off = ent.palette_offset;
            if (ent.palette_offset > UINT32_MAX - ent.palette_size) return VBAKE_ERR_FORMAT;
            uint32_t pend = ent.palette_offset + ent.palette_size;
            if (pend > max_end) max_end = pend;
        }

        packed_total = vbake_align_up(packed_total, 64u);
        if (packed_total > SIZE_MAX - ent.data_size) return VBAKE_ERR_OOM;
        packed_total += ent.data_size;
        if (ent.palette_size > 0u) {
            packed_total = vbake_align_up(packed_total, 64u);
            if (packed_total > SIZE_MAX - ent.palette_size) return VBAKE_ERR_OOM;
            packed_total += ent.palette_size;
        }
    }

    size_t span_bytes = (min_off <= max_end) ? (size_t)(max_end - min_off) : 0u;
    if (span_bytes == 0u || span_bytes > packed_total + (size_t)count * 128u) {
        bulk_aligned = false;
    } else {
        for (uint32_t i = 0; i < count; ++i) {
            VbakeTexEntry ent;
            if (vbake_tbank_entry_at(bank, i, &ent) != VBAKE_OK) return VBAKE_ERR_FORMAT;
            if (((ent.data_offset - min_off) & (SCE_GXM_TEXTURE_ALIGNMENT - 1u)) != 0u) {
                bulk_aligned = false;
                break;
            }
            if (ent.palette_size > 0u &&
                ((ent.palette_offset - min_off) & (SCE_GXM_PALETTE_ALIGNMENT - 1u)) != 0u) {
                bulk_aligned = false;
                break;
            }
        }
    }

    size_t req_bytes = bulk_aligned ? span_bytes : packed_total;
    out_bank->textures = (SceGxmTexture *)calloc(count, sizeof(SceGxmTexture));
    out_bank->hashes   = (uint64_t *)calloc(count, sizeof(uint64_t));
    if (!out_bank->textures || !out_bank->hashes) {
        vbake_gxm_free_bank_contiguous(out_bank);
        return VBAKE_ERR_OOM;
    }

    VbakeResult r = gpu_alloc_block(domain, req_bytes, "vbake_bank",
                                    &out_bank->mem_uid, &out_bank->mem_ptr, &out_bank->mem_size);
    if (r != VBAKE_OK) {
        vbake_gxm_free_bank_contiguous(out_bank);
        return r;
    }
    out_bank->used_bytes = req_bytes;
    out_bank->count      = count;

    uint8_t *base = (uint8_t *)out_bank->mem_ptr;
    if (bulk_aligned) {
        /* 1 single contiguous bulk transfer / DMA for the entire texture bank! */
        VbakeTexEntry first_ent;
        vbake_tbank_entry_at(bank, 0u, &first_ent);
        const uint8_t *mem0 = (const uint8_t *)vbake_tbank_mem_data_ptr(bank, &first_ent);
        if (mem0 && first_ent.data_offset >= min_off) {
            const uint8_t *src_base = mem0 - (size_t)(first_ent.data_offset - min_off);
            copy_blob_to_gpu(src_base, base, span_bytes, use_dma);
        } else {
            r = stream_range_to_gpu(bank, min_off, (uint32_t)span_bytes, base, use_dma);
            if (r != VBAKE_OK) {
                vbake_gxm_free_bank_contiguous(out_bank);
                return r;
            }
        }

        for (uint32_t i = 0; i < count; ++i) {
            VbakeTexEntry ent;
            r = vbake_tbank_entry_at(bank, i, &ent);
            if (r != VBAKE_OK) {
                vbake_gxm_free_bank_contiguous(out_bank);
                return r;
            }
            void *tex_ptr = base + (size_t)(ent.data_offset - min_off);
            void *pal_ptr = (ent.palette_size > 0u)
                ? (void *)(base + (size_t)(ent.palette_offset - min_off))
                : NULL;
            r = init_gxm_tex_descriptor(&ent, tex_ptr, pal_ptr, &out_bank->textures[i]);
            if (r != VBAKE_OK) {
                vbake_gxm_free_bank_contiguous(out_bank);
                return r;
            }
            out_bank->hashes[i] = ent.hash;
        }
    } else {
        /* Sub-allocate 64B-aligned slices inside the single CDRAM/LPDDR memblock */
        size_t cursor = 0u;
        for (uint32_t i = 0; i < count; ++i) {
            VbakeTexEntry ent;
            r = vbake_tbank_entry_at(bank, i, &ent);
            if (r != VBAKE_OK) {
                vbake_gxm_free_bank_contiguous(out_bank);
                return r;
            }
            cursor = vbake_align_up(cursor, 64u);
            void *tex_ptr = base + cursor;
            cursor += ent.data_size;

            void *pal_ptr = NULL;
            if (ent.palette_size > 0u) {
                cursor = vbake_align_up(cursor, 64u);
                pal_ptr = base + cursor;
                cursor += ent.palette_size;
            }
            r = vbake_gxm_upload_texture_into(bank, &ent, tex_ptr, pal_ptr, use_dma,
                                              &out_bank->textures[i]);
            if (r != VBAKE_OK) {
                vbake_gxm_free_bank_contiguous(out_bank);
                return r;
            }
            out_bank->hashes[i] = ent.hash;
        }
    }
    return VBAKE_OK;
}

const SceGxmTexture *vbake_gxm_bank_find_hash(const VbakeGxmBank *gbank, uint64_t hash) {
    if (!gbank || !gbank->hashes || !gbank->textures || gbank->count == 0u) return NULL;
    uint32_t lo = 0u, hi = gbank->count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        uint64_t h = gbank->hashes[mid];
        if (h < hash) {
            lo = mid + 1u;
        } else if (h > hash) {
            hi = mid;
        } else {
            return &gbank->textures[mid];
        }
    }
    return NULL;
}

const SceGxmTexture *vbake_gxm_bank_find_name(const VbakeGxmBank *gbank, const char *name) {
    if (!gbank || !name) return NULL;
    return vbake_gxm_bank_find_hash(gbank, vbake_fnv1a64(name));
}

void vbake_gxm_free_bank_contiguous(VbakeGxmBank *gbank) {
    if (!gbank) return;
    free(gbank->textures);
    free(gbank->hashes);
    gpu_free_block(gbank->mem_uid, gbank->mem_ptr);
    memset(gbank, 0, sizeof(*gbank));
    gbank->mem_uid = -1;
}

#endif /* __vita__ */
