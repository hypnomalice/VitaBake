/* SPDX-License-Identifier: MIT */
#if !defined(_WIN32) && !defined(__vita__)
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include "vbake_internal.h"

#include <stdio.h>
#ifdef __vita__
#include <malloc.h>
#endif

struct VbakeShaderBank {
    const uint8_t *blob;
    uint8_t       *owned_blob;
    size_t         size;
    uint32_t       count;
    uint32_t       flags;
};

static void *alloc_aligned16(size_t size) {
    if (size > SIZE_MAX - 15u) return NULL;
    size_t aligned = vbake_align_up(size, 16u);
    if (aligned == 0u) aligned = 16u;
#ifdef __vita__
    return memalign(16u, aligned);
#elif defined(_WIN32)
    return _aligned_malloc(aligned, 16u);
#else
    void *ptr = NULL;
    if (posix_memalign(&ptr, 16u, aligned) != 0) return NULL;
    return ptr;
#endif
}

static void free_aligned16(void *ptr) {
    if (!ptr) return;
#if defined(_WIN32) && !defined(__vita__)
    _aligned_free(ptr);
#else
    free(ptr);
#endif
}

static bool parse_entry(const VbakeShaderBank *bank, uint32_t idx, VbakeShaderView *out) {
    const uint8_t *ent = bank->blob + VBAKE_SBANK_HDR_SIZE + (size_t)idx * VBAKE_SBANK_DIR_SIZE;
    uint64_t hash     = vbake_rd64(ent + 0);
    uint32_t name_off = vbake_rd32(ent + 8);
    uint32_t data_off = vbake_rd32(ent + 12);
    uint32_t data_sz  = vbake_rd32(ent + 16);
    uint32_t eflags   = vbake_rd32(ent + 20);

    if (name_off >= bank->size ||
        (size_t)data_sz > bank->size ||
        (size_t)data_off > bank->size - (size_t)data_sz) {
        return false;
    }
    /* Ensure NUL terminator exists inside blob */
    const uint8_t *name_ptr = bank->blob + name_off;
    size_t max_name = bank->size - name_off;
    if (memchr(name_ptr, '\0', max_name) == NULL) {
        return false;
    }

    out->hash     = hash;
    out->name     = (const char *)name_ptr;
    out->gxp_data = bank->blob + data_off;
    out->gxp_size = (size_t)data_sz;
    out->stage    = (VbakeShaderStage)(eflags & VBAKE_SHADER_FLAG_STAGE_MASK);
    out->flags    = eflags;
    return true;
}

VbakeShaderBank *vbake_sbank_open_mem(const void *data, size_t bytes, bool copy_buffer) {
    if (!data || bytes < VBAKE_SBANK_HDR_SIZE) return NULL;
    const uint8_t *raw = (const uint8_t *)data;
    if (memcmp(raw, VBAKE_SBANK_MAGIC, 4) != 0) return NULL;

    uint32_t version = vbake_rd32(raw + 4);
    uint32_t count   = vbake_rd32(raw + 8);
    uint32_t flags   = vbake_rd32(raw + 12);
    if (version != VBAKE_SBANK_VERSION) return NULL;
    if ((size_t)count > (bytes - VBAKE_SBANK_HDR_SIZE) / VBAKE_SBANK_DIR_SIZE) return NULL;

    VbakeShaderBank *bank = (VbakeShaderBank *)calloc(1, sizeof(VbakeShaderBank));
    if (!bank) return NULL;

    if (copy_buffer) {
        bank->owned_blob = (uint8_t *)alloc_aligned16(bytes);
        if (!bank->owned_blob) {
            free(bank);
            return NULL;
        }
        memcpy(bank->owned_blob, data, bytes);
        bank->blob = bank->owned_blob;
    } else {
        bank->blob = raw;
    }

    bank->size  = bytes;
    bank->count = count;
    bank->flags = flags;
    return bank;
}

VbakeShaderBank *vbake_sbank_open_file(const char *path) {
    if (!path) return NULL;
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return NULL; }
    long sz = ftell(fp);
    if (sz < (long)VBAKE_SBANK_HDR_SIZE || fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return NULL;
    }

    uint8_t *buf = (uint8_t *)alloc_aligned16((size_t)sz);
    if (!buf) { fclose(fp); return NULL; }
    size_t got = fread(buf, 1, (size_t)sz, fp);
    fclose(fp);
    if (got != (size_t)sz) {
        free_aligned16(buf);
        return NULL;
    }

    VbakeShaderBank *bank = vbake_sbank_open_mem(buf, (size_t)sz, false);
    if (!bank) {
        free_aligned16(buf);
        return NULL;
    }
    bank->owned_blob = buf;
    return bank;
}

void vbake_sbank_close(VbakeShaderBank *bank) {
    if (!bank) return;
    free_aligned16(bank->owned_blob);
    free(bank);
}

uint32_t vbake_sbank_count(const VbakeShaderBank *bank) {
    return bank ? bank->count : 0u;
}

uint32_t vbake_sbank_flags(const VbakeShaderBank *bank) {
    return bank ? bank->flags : 0u;
}

VbakeResult vbake_sbank_entry_at(const VbakeShaderBank *bank, uint32_t index,
                                 VbakeShaderView *out_view) {
    if (!bank || !out_view || index >= bank->count) return VBAKE_ERR_INVALID_ARG;
    return parse_entry(bank, index, out_view) ? VBAKE_OK : VBAKE_ERR_FORMAT;
}

VbakeResult vbake_sbank_find_hash(const VbakeShaderBank *bank, uint64_t hash,
                                  VbakeShaderView *out_view) {
    if (!bank || !out_view) return VBAKE_ERR_INVALID_ARG;
    uint32_t lo = 0u, hi = bank->count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        const uint8_t *ent = bank->blob + VBAKE_SBANK_HDR_SIZE + (size_t)mid * VBAKE_SBANK_DIR_SIZE;
        uint64_t h = vbake_rd64(ent);
        if (h < hash) {
            lo = mid + 1u;
        } else if (h > hash) {
            hi = mid;
        } else {
            return parse_entry(bank, mid, out_view) ? VBAKE_OK : VBAKE_ERR_FORMAT;
        }
    }
    return VBAKE_ERR_NOT_FOUND;
}

VbakeResult vbake_sbank_find_name(const VbakeShaderBank *bank, const char *name,
                                  VbakeShaderView *out_view) {
    if (!bank || !name || !out_view) return VBAKE_ERR_INVALID_ARG;
    if ((bank->flags & VBAKE_SBANK_FLAG_RAW_HASH) == 0u) {
        uint64_t target = vbake_fnv1a64(name);
        VbakeResult r = vbake_sbank_find_hash(bank, target, out_view);
        if (r == VBAKE_OK && strcmp(out_view->name, name) == 0) {
            return VBAKE_OK;
        }
        return (r == VBAKE_OK) ? VBAKE_ERR_NOT_FOUND : r;
    }
    /* Raw-hash keyed bank: fall back to linear name match */
    for (uint32_t i = 0; i < bank->count; ++i) {
        VbakeShaderView v;
        if (parse_entry(bank, i, &v) && strcmp(v.name, name) == 0) {
            *out_view = v;
            return VBAKE_OK;
        }
    }
    return VBAKE_ERR_NOT_FOUND;
}
