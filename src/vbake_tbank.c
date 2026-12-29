/* SPDX-License-Identifier: MIT */
#if !defined(_WIN32) && !defined(__vita__)
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include "vbake_internal.h"

#include <stdio.h>

#ifdef __vita__
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#elif defined(_WIN32)
#include <windows.h>
#else
#include <pthread.h>
#endif

struct VbakeTexBank {
    uint32_t       count;
    uint32_t       flags;
    uint32_t       dir_offset;
    uint32_t       str_offset;
    uint32_t       data_offset;
    size_t         total_size;

    /* Compact metadata view [0 .. data_offset): points directly into mem_blob when memory-backed,
     * or owned_meta when file-backed (avoids redundant copy on open_mem). */
    const uint8_t *meta_buf;
    uint8_t       *owned_meta;
    size_t         meta_size;

    /* Memory-backed mode (non-NULL when opened via vbake_tbank_open_mem) */
    const uint8_t *mem_blob;
    uint8_t       *owned_mem;

    /* File-backed streaming mode */
#ifdef __vita__
    SceUID         io_fd;
#else
    FILE          *fp;
#if defined(_WIN32)
    CRITICAL_SECTION fp_mtx;
#else
    pthread_mutex_t fp_mtx;
#endif
    bool           fp_mtx_ok;
#endif
};

static bool parse_tex_entry(const VbakeTexBank *bank, uint32_t idx, VbakeTexEntry *out) {
    const uint8_t *ent = bank->meta_buf + bank->dir_offset + (size_t)idx * VBAKE_TBANK_DIR_SIZE;
    uint64_t hash     = vbake_rd64(ent + 0);
    uint32_t name_off = vbake_rd32(ent + 8);
    uint32_t data_off = vbake_rd32(ent + 12);
    uint32_t data_sz  = vbake_rd32(ent + 16);
    uint32_t pal_off  = vbake_rd32(ent + 20);
    uint32_t pal_sz   = vbake_rd32(ent + 24);
    uint16_t width    = vbake_rd16(ent + 28);
    uint16_t height   = vbake_rd16(ent + 30);
    uint8_t  mips     = ent[32];
    uint8_t  fmt      = ent[33];
    uint8_t  tflags   = ent[34];
    uint32_t src_b    = vbake_rd32(ent + 36);

    if (fmt > (uint8_t)VBAKE_TEX_P8_RGBA) return false;
    if (name_off >= bank->meta_size) return false;
    if ((size_t)data_sz > bank->total_size || (size_t)data_off > bank->total_size - (size_t)data_sz) {
        return false;
    }
    if (pal_sz > 0u &&
        ((size_t)pal_sz > bank->total_size || (size_t)pal_off > bank->total_size - (size_t)pal_sz)) {
        return false;
    }

    const uint8_t *name_ptr = bank->meta_buf + name_off;
    if (memchr(name_ptr, '\0', bank->meta_size - name_off) == NULL) return false;

    out->hash           = hash;
    out->name           = (const char *)name_ptr;
    out->data_offset    = data_off;
    out->data_size      = data_sz;
    out->palette_offset = pal_off;
    out->palette_size   = pal_sz;
    out->width          = width;
    out->height         = height;
    out->mip_count      = mips;
    out->format         = (VbakeTexFormat)fmt;
    out->flags          = tflags;
    out->src_bytes      = src_b;
    return true;
}

static bool validate_tbank_header(const uint8_t *hdr, size_t total_size, VbakeTexBank *bank) {
    if (memcmp(hdr, VBAKE_TBANK_MAGIC, 4) != 0) return false;
    uint32_t ver      = vbake_rd32(hdr + 4);
    uint32_t count    = vbake_rd32(hdr + 8);
    uint32_t flags    = vbake_rd32(hdr + 12);
    uint32_t dir_off  = vbake_rd32(hdr + 16);
    uint32_t str_off  = vbake_rd32(hdr + 20);
    uint32_t data_off = vbake_rd32(hdr + 24);

    if (ver != VBAKE_TBANK_VERSION) return false;
    if (dir_off < VBAKE_TBANK_HDR_SIZE || str_off < dir_off || data_off < str_off) return false;
    if ((size_t)data_off > total_size) return false;
    if ((size_t)count > (size_t)(str_off - dir_off) / VBAKE_TBANK_DIR_SIZE) return false;

    bank->count       = count;
    bank->flags       = flags;
    bank->dir_offset  = dir_off;
    bank->str_offset  = str_off;
    bank->data_offset = data_off;
    bank->total_size  = total_size;
    return true;
}

VbakeTexBank *vbake_tbank_open_mem(const void *data, size_t bytes, bool copy_buffer) {
    if (!data || bytes < VBAKE_TBANK_HDR_SIZE) return NULL;
    VbakeTexBank *bank = (VbakeTexBank *)calloc(1, sizeof(VbakeTexBank));
    if (!bank) return NULL;
#ifdef __vita__
    bank->io_fd = -1;
#endif

    if (!validate_tbank_header((const uint8_t *)data, bytes, bank)) {
        free(bank);
        return NULL;
    }

    if (copy_buffer) {
        bank->owned_mem = (uint8_t *)malloc(bytes);
        if (!bank->owned_mem) {
            free(bank);
            return NULL;
        }
        memcpy(bank->owned_mem, data, bytes);
        bank->mem_blob = bank->owned_mem;
    } else {
        bank->mem_blob = (const uint8_t *)data;
    }

    /* Zero redundant metadata copy: mem_blob stays valid for the lifetime of bank */
    bank->meta_buf  = bank->mem_blob;
    bank->meta_size = bank->data_offset;
    return bank;
}

VbakeTexBank *vbake_tbank_open_file(const char *path) {
    if (!path) return NULL;
    VbakeTexBank *bank = (VbakeTexBank *)calloc(1, sizeof(VbakeTexBank));
    if (!bank) return NULL;

    uint8_t hdr[VBAKE_TBANK_HDR_SIZE];
    size_t file_size = 0u;

#ifdef __vita__
    bank->io_fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (bank->io_fd < 0) {
        free(bank);
        return NULL;
    }
    SceIoStat st;
    if (sceIoGetstatByFd(bank->io_fd, &st) < 0 ||
        st.st_size < (SceOff)VBAKE_TBANK_HDR_SIZE ||
        (uint64_t)st.st_size > (uint64_t)SIZE_MAX) {
        sceIoClose(bank->io_fd);
        free(bank);
        return NULL;
    }
    file_size = (size_t)st.st_size;
    if (sceIoPread(bank->io_fd, hdr, VBAKE_TBANK_HDR_SIZE, 0) != (int)VBAKE_TBANK_HDR_SIZE) {
        sceIoClose(bank->io_fd);
        free(bank);
        return NULL;
    }
#else
    bank->fp = fopen(path, "rb");
    if (!bank->fp) {
        free(bank);
        return NULL;
    }
#if defined(_WIN32)
    InitializeCriticalSection(&bank->fp_mtx);
    bank->fp_mtx_ok = true;
#else
    if (pthread_mutex_init(&bank->fp_mtx, NULL) != 0) {
        fclose(bank->fp);
        free(bank);
        return NULL;
    }
    bank->fp_mtx_ok = true;
#endif
    if (fseek(bank->fp, 0, SEEK_END) != 0) { vbake_tbank_close(bank); return NULL; }
    long sz = ftell(bank->fp);
    if (sz < (long)VBAKE_TBANK_HDR_SIZE || fseek(bank->fp, 0, SEEK_SET) != 0) {
        vbake_tbank_close(bank);
        return NULL;
    }
    file_size = (size_t)sz;
    if (fread(hdr, 1, VBAKE_TBANK_HDR_SIZE, bank->fp) != VBAKE_TBANK_HDR_SIZE) {
        vbake_tbank_close(bank);
        return NULL;
    }
#endif

    if (!validate_tbank_header(hdr, file_size, bank)) {
        vbake_tbank_close(bank);
        return NULL;
    }

    bank->owned_meta = (uint8_t *)malloc(bank->data_offset);
    if (!bank->owned_meta) {
        vbake_tbank_close(bank);
        return NULL;
    }
    bank->meta_buf  = bank->owned_meta;
    bank->meta_size = bank->data_offset;

#ifdef __vita__
    uint32_t done = 0u;
    while (done < bank->data_offset) {
        int n = sceIoPread(bank->io_fd, bank->owned_meta + done,
                           bank->data_offset - done, (SceOff)done);
        if (n <= 0) {
            vbake_tbank_close(bank);
            return NULL;
        }
        done += (uint32_t)n;
    }
#else
    if (fseek(bank->fp, 0, SEEK_SET) != 0 ||
        fread(bank->owned_meta, 1, bank->data_offset, bank->fp) != bank->data_offset) {
        vbake_tbank_close(bank);
        return NULL;
    }
#endif
    return bank;
}

void vbake_tbank_close(VbakeTexBank *bank) {
    if (!bank) return;
#ifdef __vita__
    if (bank->io_fd >= 0) sceIoClose(bank->io_fd);
#else
    if (bank->fp) fclose(bank->fp);
    if (bank->fp_mtx_ok) {
#if defined(_WIN32)
        DeleteCriticalSection(&bank->fp_mtx);
#else
        pthread_mutex_destroy(&bank->fp_mtx);
#endif
    }
#endif
    free(bank->owned_meta);
    free(bank->owned_mem);
    free(bank);
}

uint32_t vbake_tbank_count(const VbakeTexBank *bank) {
    return bank ? bank->count : 0u;
}

VbakeResult vbake_tbank_entry_at(const VbakeTexBank *bank, uint32_t index,
                                 VbakeTexEntry *out_entry) {
    if (!bank || !out_entry || index >= bank->count) return VBAKE_ERR_INVALID_ARG;
    return parse_tex_entry(bank, index, out_entry) ? VBAKE_OK : VBAKE_ERR_FORMAT;
}

VbakeResult vbake_tbank_find_hash(const VbakeTexBank *bank, uint64_t hash,
                                  VbakeTexEntry *out_entry) {
    if (!bank || !out_entry) return VBAKE_ERR_INVALID_ARG;
    uint32_t lo = 0u, hi = bank->count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        const uint8_t *ent = bank->meta_buf + bank->dir_offset + (size_t)mid * VBAKE_TBANK_DIR_SIZE;
        uint64_t h = vbake_rd64(ent);
        if (h < hash) {
            lo = mid + 1u;
        } else if (h > hash) {
            hi = mid;
        } else {
            return parse_tex_entry(bank, mid, out_entry) ? VBAKE_OK : VBAKE_ERR_FORMAT;
        }
    }
    return VBAKE_ERR_NOT_FOUND;
}

VbakeResult vbake_tbank_find_name(const VbakeTexBank *bank, const char *name,
                                  VbakeTexEntry *out_entry) {
    if (!bank || !name || !out_entry) return VBAKE_ERR_INVALID_ARG;
    VbakeResult r = vbake_tbank_find_hash(bank, vbake_fnv1a64(name), out_entry);
    if (r == VBAKE_OK && strcmp(out_entry->name, name) != 0) {
        return VBAKE_ERR_NOT_FOUND;
    }
    return r;
}

VbakeResult vbake_tbank_read_range_internal(const VbakeTexBank *bank, uint32_t offset,
                                            uint32_t size, void *dst, size_t dst_capacity) {
    if (!bank || !dst || dst_capacity < (size_t)size) return VBAKE_ERR_INVALID_ARG;
    if ((size_t)size > bank->total_size || (size_t)offset > bank->total_size - (size_t)size) {
        return VBAKE_ERR_FORMAT;
    }
    if (size == 0u) return VBAKE_OK;

    if (bank->mem_blob) {
        memcpy(dst, bank->mem_blob + offset, size);
        return VBAKE_OK;
    }
#ifdef __vita__
    if (bank->io_fd < 0) return VBAKE_ERR_IO;
    uint8_t *out = (uint8_t *)dst;
    uint32_t done = 0u;
    while (done < size) {
        int n = sceIoPread(bank->io_fd, out + done, size - done,
                           (SceOff)offset + (SceOff)done);
        if (n <= 0) return VBAKE_ERR_IO;
        done += (uint32_t)n;
    }
    return VBAKE_OK;
#else
    if (!bank->fp) return VBAKE_ERR_IO;
    VbakeTexBank *mut = (VbakeTexBank *)bank;
    if (mut->fp_mtx_ok) {
#if defined(_WIN32)
        EnterCriticalSection(&mut->fp_mtx);
#else
        pthread_mutex_lock(&mut->fp_mtx);
#endif
    }
    VbakeResult res = VBAKE_OK;
    if (fseek(mut->fp, (long)offset, SEEK_SET) != 0 ||
        fread(dst, 1, size, mut->fp) != size) {
        res = VBAKE_ERR_IO;
    }
    if (mut->fp_mtx_ok) {
#if defined(_WIN32)
        LeaveCriticalSection(&mut->fp_mtx);
#else
        pthread_mutex_unlock(&mut->fp_mtx);
#endif
    }
    return res;
#endif
}

VbakeResult vbake_tbank_read_data(const VbakeTexBank *bank, const VbakeTexEntry *entry,
                                  void *dst, size_t dst_capacity) {
    if (!bank || !entry) return VBAKE_ERR_INVALID_ARG;
    return vbake_tbank_read_range_internal(bank, entry->data_offset, entry->data_size, dst, dst_capacity);
}

VbakeResult vbake_tbank_read_palette(const VbakeTexBank *bank, const VbakeTexEntry *entry,
                                     void *dst, size_t dst_capacity) {
    if (!bank || !entry) return VBAKE_ERR_INVALID_ARG;
    if (entry->palette_size == 0u) return VBAKE_ERR_NOT_FOUND;
    return vbake_tbank_read_range_internal(bank, entry->palette_offset, entry->palette_size, dst, dst_capacity);
}

const void *vbake_tbank_mem_data_ptr(const VbakeTexBank *bank, const VbakeTexEntry *entry) {
    if (!bank || !entry || !bank->mem_blob) return NULL;
    if ((size_t)entry->data_size > bank->total_size ||
        (size_t)entry->data_offset > bank->total_size - (size_t)entry->data_size) return NULL;
    return bank->mem_blob + entry->data_offset;
}

const void *vbake_tbank_mem_palette_ptr(const VbakeTexBank *bank, const VbakeTexEntry *entry) {
    if (!bank || !entry || !bank->mem_blob || entry->palette_size == 0u) return NULL;
    if ((size_t)entry->palette_size > bank->total_size ||
        (size_t)entry->palette_offset > bank->total_size - (size_t)entry->palette_size) return NULL;
    return bank->mem_blob + entry->palette_offset;
}

const char *vbake_tex_format_name(VbakeTexFormat fmt) {
    switch (fmt) {
    case VBAKE_TEX_RGBA8:    return "RGBA8";
    case VBAKE_TEX_RGB565:   return "RGB565";
    case VBAKE_TEX_RGBA4444: return "RGBA4444";
    case VBAKE_TEX_RGBA5551: return "RGBA5551";
    case VBAKE_TEX_U8:       return "U8";
    case VBAKE_TEX_L8A8:     return "L8A8";
    case VBAKE_TEX_DXT1:     return "DXT1";
    case VBAKE_TEX_DXT3:     return "DXT3";
    case VBAKE_TEX_DXT5:     return "DXT5";
    case VBAKE_TEX_PVRT2:    return "PVRT2";
    case VBAKE_TEX_PVRT4:    return "PVRT4";
    case VBAKE_TEX_PVRTII2:  return "PVRTII2";
    case VBAKE_TEX_PVRTII4:  return "PVRTII4";
    case VBAKE_TEX_P4_RGBA:  return "P4_RGBA";
    case VBAKE_TEX_P8_RGBA:  return "P8_RGBA";
    default:                 return "UNKNOWN";
    }
}
