/* SPDX-License-Identifier: MIT */
#ifndef VITABAKE_VGXB_WRITER_H
#define VITABAKE_VGXB_WRITER_H

#include "vitabake/vitabake.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct VgxbWriter VgxbWriter;

/** Create an empty VGXB v1 shader bank builder. */
VgxbWriter *vgxb_writer_create(uint32_t bank_flags);

/** Destroy a VGXB builder and free all owned memory. */
void vgxb_writer_destroy(VgxbWriter *writer);

/** Return number of shader entries currently staged. */
uint32_t vgxb_writer_count(const VgxbWriter *writer);

/**
 * Add a compiled .gxp shader keyed by FNV-1a 64-bit hash of `name`.
 * Copies both `name` and `gxp_data`. Rejects duplicate hashes.
 */
VbakeResult vgxb_writer_add(VgxbWriter *writer,
                            const char *name,
                            const void *gxp_data,
                            size_t gxp_size,
                            VbakeShaderStage stage,
                            uint32_t extra_flags);

/**
 * Add a compiled .gxp shader with an explicit 64-bit hash (e.g. raw-hash banks).
 * Copies both `name` and `gxp_data`. Rejects duplicate hashes.
 */
VbakeResult vgxb_writer_add_hashed(VgxbWriter *writer,
                                   uint64_t hash,
                                   const char *name,
                                   const void *gxp_data,
                                   size_t gxp_size,
                                   VbakeShaderStage stage,
                                   uint32_t extra_flags);

/**
 * Serialize the staged entries into a VGXB v1 binary blob.
 * Entries are sorted ascending by hash; payloads are 16-byte aligned.
 * Caller owns `*out_buf` and must free() it.
 */
VbakeResult vgxb_writer_serialize(const VgxbWriter *writer,
                                  uint8_t **out_buf,
                                  size_t *out_size);

/** Serialize and write the VGXB v1 binary bank directly to `path`. */
VbakeResult vgxb_writer_write_file(const VgxbWriter *writer, const char *path);

/**
 * Infer shader stage from filename suffix/prefix and optional Cg source fallback.
 * Matches tools/vitabake.py:detect_shader_stage().
 */
VbakeShaderStage vgxb_detect_shader_stage(const char *filename, const char *source_text);

/**
 * Derive a bank shader stem name from a relative path (strips .cg/.vcg/.fcg suffix,
 * normalizes '\\' to '/').
 */
void vgxb_shader_stem(const char *rel_path, char *out_stem, size_t out_cap);

/**
 * Generate a zero-discard opaque variant from an alpha-tested Cg fragment shader,
 * matching `vitabake.py --split-alphatest`.
 *
 * Returns a newly malloc'd string (caller must free()) if active `discard;` or
 * `clip(...);` statements were found and cleanly removed, or NULL if:
 *  - `src_text` contains `VITABAKE_NO_OPAQUE`
 *  - no active `discard;` / `clip(` exists outside comments
 *  - any active `discard;` / `clip(` remains after safe statement stripping
 */
char *vgxb_generate_opaque_variant(const char *src_text);

#ifdef __cplusplus
}
#endif

#endif /* VITABAKE_VGXB_WRITER_H */
