/* SPDX-License-Identifier: MIT */
#ifndef VBAKE_INTERNAL_H
#define VBAKE_INTERNAL_H

#include "vitabake/vitabake.h"

#include <stdlib.h>
#include <string.h>

#define VBAKE_SBANK_MAGIC     "VGXB"
#define VBAKE_SBANK_VERSION   1u
#define VBAKE_SBANK_HDR_SIZE  16u
#define VBAKE_SBANK_DIR_SIZE  24u

/* Note: VitaBake's multi-texture bank uses magic "VGXT" (header v1 with directory table),
 * distinct from VitaGXM's single-texture .vgxt binary format. */
#define VBAKE_TBANK_MAGIC     "VGXT"
#define VBAKE_TBANK_VERSION   1u
#define VBAKE_TBANK_HDR_SIZE  32u
#define VBAKE_TBANK_DIR_SIZE  48u

VbakeResult vbake_tbank_read_range_internal(const VbakeTexBank *bank, uint32_t offset,
                                            uint32_t size, void *dst, size_t dst_capacity);

static inline uint16_t vbake_rd16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t vbake_rd32(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static inline uint64_t vbake_rd64(const uint8_t *p) {
    return (uint64_t)vbake_rd32(p) | ((uint64_t)vbake_rd32(p + 4) << 32);
}

static inline size_t vbake_align_up(size_t v, size_t align) {
    return (v + (align - 1u)) & ~(align - 1u);
}

#endif /* VBAKE_INTERNAL_H */
