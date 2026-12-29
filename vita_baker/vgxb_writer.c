/* SPDX-License-Identifier: MIT */
#include "vgxb_writer.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VGXB_MAGIC_BYTES "VGXB"
#define VGXB_VERSION     1u
#define VGXB_HDR_SIZE    16u
#define VGXB_DIR_SIZE    24u
#define VGXB_ALIGN       16u

typedef struct {
    uint64_t hash;
    char    *name;
    size_t   name_len;
    uint8_t *gxp_data;
    size_t   gxp_size;
    uint32_t flags;
} VgxbEntry;

struct VgxbWriter {
    uint32_t   bank_flags;
    VgxbEntry *entries;
    uint32_t   count;
    uint32_t   capacity;
};

static size_t align_up_sz(size_t v, size_t align) {
    return (v + (align - 1u)) & ~(align - 1u);
}

static void wr32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void wr64_le(uint8_t *p, uint64_t v) {
    wr32_le(p, (uint32_t)(v & 0xFFFFFFFFu));
    wr32_le(p + 4, (uint32_t)(v >> 32));
}

VgxbWriter *vgxb_writer_create(uint32_t bank_flags) {
    VgxbWriter *w = (VgxbWriter *)calloc(1, sizeof(VgxbWriter));
    if (!w) return NULL;
    w->bank_flags = bank_flags;
    return w;
}

void vgxb_writer_destroy(VgxbWriter *writer) {
    if (!writer) return;
    for (uint32_t i = 0; i < writer->count; ++i) {
        free(writer->entries[i].name);
        free(writer->entries[i].gxp_data);
    }
    free(writer->entries);
    free(writer);
}

uint32_t vgxb_writer_count(const VgxbWriter *writer) {
    return writer ? writer->count : 0u;
}

VbakeResult vgxb_writer_add_hashed(VgxbWriter *writer,
                                   uint64_t hash,
                                   const char *name,
                                   const void *gxp_data,
                                   size_t gxp_size,
                                   VbakeShaderStage stage,
                                   uint32_t extra_flags) {
    if (!writer || !name || name[0] == '\0' || !gxp_data || gxp_size == 0u) {
        return VBAKE_ERR_INVALID_ARG;
    }
    if (gxp_size > UINT32_MAX) {
        return VBAKE_ERR_INVALID_ARG;
    }

    for (uint32_t i = 0; i < writer->count; ++i) {
        if (writer->entries[i].hash == hash) {
            return VBAKE_ERR_INVALID_ARG;
        }
    }

    if (writer->count == writer->capacity) {
        uint32_t new_cap = (writer->capacity == 0u) ? 16u : (writer->capacity * 2u);
        if (new_cap < writer->capacity) return VBAKE_ERR_OOM;
        VgxbEntry *grown = (VgxbEntry *)realloc(writer->entries, (size_t)new_cap * sizeof(VgxbEntry));
        if (!grown) return VBAKE_ERR_OOM;
        writer->entries = grown;
        writer->capacity = new_cap;
    }

    size_t name_len = strlen(name);
    char *name_copy = (char *)malloc(name_len + 1u);
    uint8_t *data_copy = (uint8_t *)malloc(gxp_size);
    if (!name_copy || !data_copy) {
        free(name_copy);
        free(data_copy);
        return VBAKE_ERR_OOM;
    }
    memcpy(name_copy, name, name_len + 1u);
    memcpy(data_copy, gxp_data, gxp_size);

    uint32_t eflags = (extra_flags & ~VBAKE_SHADER_FLAG_STAGE_MASK) |
                      ((uint32_t)stage & VBAKE_SHADER_FLAG_STAGE_MASK);

    VgxbEntry *e = &writer->entries[writer->count++];
    e->hash = hash;
    e->name = name_copy;
    e->name_len = name_len;
    e->gxp_data = data_copy;
    e->gxp_size = gxp_size;
    e->flags = eflags;
    return VBAKE_OK;
}

VbakeResult vgxb_writer_add(VgxbWriter *writer,
                            const char *name,
                            const void *gxp_data,
                            size_t gxp_size,
                            VbakeShaderStage stage,
                            uint32_t extra_flags) {
    if (!name) return VBAKE_ERR_INVALID_ARG;
    return vgxb_writer_add_hashed(writer, vbake_fnv1a64(name), name, gxp_data, gxp_size, stage, extra_flags);
}

static int cmp_entry_ptr(const void *a, const void *b) {
    const VgxbEntry *ea = *(const VgxbEntry *const *)a;
    const VgxbEntry *eb = *(const VgxbEntry *const *)b;
    if (ea->hash < eb->hash) return -1;
    if (ea->hash > eb->hash) return 1;
    return 0;
}

VbakeResult vgxb_writer_serialize(const VgxbWriter *writer,
                                  uint8_t **out_buf,
                                  size_t *out_size) {
    if (!writer || !out_buf || !out_size) return VBAKE_ERR_INVALID_ARG;
    *out_buf = NULL;
    *out_size = 0u;

    uint32_t count = writer->count;
    const VgxbEntry **sorted = NULL;
    if (count > 0u) {
        sorted = (const VgxbEntry **)malloc((size_t)count * sizeof(const VgxbEntry *));
        if (!sorted) return VBAKE_ERR_OOM;
        for (uint32_t i = 0; i < count; ++i) {
            sorted[i] = &writer->entries[i];
        }
        qsort(sorted, (size_t)count, sizeof(const VgxbEntry *), cmp_entry_ptr);
    }

    size_t str_base = (size_t)VGXB_HDR_SIZE + (size_t)count * (size_t)VGXB_DIR_SIZE;
    size_t str_bytes = 0u;
    for (uint32_t i = 0; i < count; ++i) {
        str_bytes += sorted[i]->name_len + 1u;
    }

    size_t payload_base = align_up_sz(str_base + str_bytes, VGXB_ALIGN);
    size_t payload_bytes = 0u;
    for (uint32_t i = 0; i < count; ++i) {
        size_t padded = align_up_sz(sorted[i]->gxp_size, VGXB_ALIGN);
        if (payload_bytes > SIZE_MAX - padded) {
            free(sorted);
            return VBAKE_ERR_OOM;
        }
        payload_bytes += padded;
    }

    size_t total_size = payload_base + payload_bytes;
    if (total_size > UINT32_MAX) {
        free(sorted);
        return VBAKE_ERR_FORMAT;
    }

    uint8_t *blob = (uint8_t *)calloc(1, total_size);
    if (!blob) {
        free(sorted);
        return VBAKE_ERR_OOM;
    }

    /* Header (16 bytes) */
    memcpy(blob, VGXB_MAGIC_BYTES, 4);
    wr32_le(blob + 4, VGXB_VERSION);
    wr32_le(blob + 8, count);
    wr32_le(blob + 12, writer->bank_flags);

    /* Directory, string table, and 16-byte-aligned payloads */
    size_t cur_str = str_base;
    size_t cur_data = payload_base;
    for (uint32_t i = 0; i < count; ++i) {
        const VgxbEntry *e = sorted[i];
        uint8_t *dir = blob + VGXB_HDR_SIZE + (size_t)i * VGXB_DIR_SIZE;

        wr64_le(dir + 0, e->hash);
        wr32_le(dir + 8, (uint32_t)cur_str);
        wr32_le(dir + 12, (uint32_t)cur_data);
        wr32_le(dir + 16, (uint32_t)e->gxp_size);
        wr32_le(dir + 20, e->flags);

        memcpy(blob + cur_str, e->name, e->name_len + 1u);
        cur_str += e->name_len + 1u;

        memcpy(blob + cur_data, e->gxp_data, e->gxp_size);
        cur_data += align_up_sz(e->gxp_size, VGXB_ALIGN);
    }

    free(sorted);
    *out_buf = blob;
    *out_size = total_size;
    return VBAKE_OK;
}

VbakeResult vgxb_writer_write_file(const VgxbWriter *writer, const char *path) {
    if (!writer || !path) return VBAKE_ERR_INVALID_ARG;
    uint8_t *blob = NULL;
    size_t size = 0u;
    VbakeResult r = vgxb_writer_serialize(writer, &blob, &size);
    if (r != VBAKE_OK) return r;

    FILE *fp = fopen(path, "wb");
    if (!fp) {
        free(blob);
        return VBAKE_ERR_IO;
    }
    size_t written = fwrite(blob, 1, size, fp);
    int close_rc = fclose(fp);
    free(blob);
    if (written != size || close_rc != 0) {
        return VBAKE_ERR_IO;
    }
    return VBAKE_OK;
}

/* =========================================================================
 * Stage Detection & Stem Helpers
 * ========================================================================= */

static bool ends_with_ci(const char *str, const char *suffix) {
    size_t slen = strlen(str);
    size_t tlen = strlen(suffix);
    if (tlen > slen) return false;
    const char *p = str + (slen - tlen);
    for (size_t i = 0; i < tlen; ++i) {
        if (tolower((unsigned char)p[i]) != tolower((unsigned char)suffix[i])) {
            return false;
        }
    }
    return true;
}

static bool starts_with_ci(const char *str, const char *prefix) {
    for (size_t i = 0; prefix[i] != '\0'; ++i) {
        if (str[i] == '\0') return false;
        if (tolower((unsigned char)str[i]) != tolower((unsigned char)prefix[i])) {
            return false;
        }
    }
    return true;
}

static bool is_ident_char(char c) {
    unsigned char uc = (unsigned char)c;
    return isalnum(uc) || uc == '_';
}

static const char *base_name_ptr(const char *path) {
    const char *s1 = strrchr(path, '/');
    const char *s2 = strrchr(path, '\\');
    const char *sep = (s1 > s2) ? s1 : s2;
    return sep ? (sep + 1) : path;
}

void vgxb_shader_stem(const char *rel_path, char *out_stem, size_t out_cap) {
    if (!out_stem || out_cap == 0u) return;
    out_stem[0] = '\0';
    if (!rel_path) return;

    size_t len = strlen(rel_path);
    if (ends_with_ci(rel_path, ".vcg") || ends_with_ci(rel_path, ".fcg")) {
        len -= 4u;
    } else if (ends_with_ci(rel_path, ".cg")) {
        len -= 3u;
    }
    if (len >= out_cap) len = out_cap - 1u;

    for (size_t i = 0; i < len; ++i) {
        out_stem[i] = (rel_path[i] == '\\') ? '/' : rel_path[i];
    }
    out_stem[len] = '\0';
}

/* Strip C/C++ comments from `src` into a malloc'd copy (preserving newlines). */
static char *strip_cg_comments(const char *src) {
    size_t len = strlen(src);
    char *out = (char *)malloc(len + 1u);
    if (!out) return NULL;

    size_t i = 0u, o = 0u;
    while (i < len) {
        if (src[i] == '/' && i + 1u < len && src[i + 1u] == '*') {
            i += 2u;
            out[o++] = ' ';
            while (i + 1u < len && !(src[i] == '*' && src[i + 1u] == '/')) {
                if (src[i] == '\n') out[o++] = '\n';
                i++;
            }
            if (i + 1u < len) i += 2u;
            else i = len;
        } else if (src[i] == '/' && i + 1u < len && src[i + 1u] == '/') {
            i += 2u;
            while (i < len && src[i] != '\n') i++;
        } else {
            out[o++] = src[i++];
        }
    }
    out[o] = '\0';
    return out;
}

static bool has_semantic_token(const char *clean, const char *semantic) {
    size_t sem_len = strlen(semantic);
    const char *p = clean;
    while ((p = strchr(p, ':')) != NULL) {
        p++;
        while (*p == ' ' || *p == '\t') p++;
        if (strncmp(p, semantic, sem_len) == 0) {
            char next = p[sem_len];
            if (!is_ident_char(next) || (strcmp(semantic, "COLOR") == 0 && isdigit((unsigned char)next) && !is_ident_char(p[sem_len + 1]))) {
                return true;
            }
        }
    }
    return false;
}

VbakeShaderStage vgxb_detect_shader_stage(const char *filename, const char *source_text) {
    if (filename && filename[0] != '\0') {
        const char *base = base_name_ptr(filename);

        /* Compound extensions first */
        static const char *const kVertExts[] = { ".vert.cg", ".vp.cg", ".vs.cg", ".v.cg", ".vcg" };
        static const char *const kFragExts[] = { ".frag.cg", ".fp.cg", ".fs.cg", ".f.cg", ".fcg" };
        for (size_t i = 0; i < sizeof(kVertExts) / sizeof(kVertExts[0]); ++i) {
            if (ends_with_ci(base, kVertExts[i])) return VBAKE_STAGE_VERTEX;
        }
        for (size_t i = 0; i < sizeof(kFragExts) / sizeof(kFragExts[0]); ++i) {
            if (ends_with_ci(base, kFragExts[i])) return VBAKE_STAGE_FRAGMENT;
        }

        /* Stem suffixes & prefixes */
        char stem[256];
        vgxb_shader_stem(base, stem, sizeof(stem));

        static const char *const kVertSuffixes[] = { "_v", "_vp", "_vs", "_vert", "_vertex" };
        static const char *const kFragSuffixes[] = { "_f", "_fp", "_fs", "_frag", "_fragment" };
        for (size_t i = 0; i < sizeof(kVertSuffixes) / sizeof(kVertSuffixes[0]); ++i) {
            if (ends_with_ci(stem, kVertSuffixes[i])) return VBAKE_STAGE_VERTEX;
        }
        for (size_t i = 0; i < sizeof(kFragSuffixes) / sizeof(kFragSuffixes[0]); ++i) {
            if (ends_with_ci(stem, kFragSuffixes[i])) return VBAKE_STAGE_FRAGMENT;
        }

        static const char *const kVertPrefixes[] = { "v_", "vp_", "vs_" };
        static const char *const kFragPrefixes[] = { "f_", "fp_", "fs_" };
        for (size_t i = 0; i < sizeof(kVertPrefixes) / sizeof(kVertPrefixes[0]); ++i) {
            if (starts_with_ci(stem, kVertPrefixes[i])) return VBAKE_STAGE_VERTEX;
        }
        for (size_t i = 0; i < sizeof(kFragPrefixes) / sizeof(kFragPrefixes[0]); ++i) {
            if (starts_with_ci(stem, kFragPrefixes[i])) return VBAKE_STAGE_FRAGMENT;
        }
    }

    /* Fallback heuristics on Cg source */
    if (source_text && source_text[0] != '\0') {
        char *clean = strip_cg_comments(source_text);
        if (clean) {
            bool has_pos = has_semantic_token(clean, "POSITION");
            bool has_col = has_semantic_token(clean, "COLOR");
            bool has_frag_hint = (strstr(clean, "tex2D") != NULL) ||
                                 (strstr(clean, "discard") != NULL) ||
                                 (strstr(clean, "clip(") != NULL);
            free(clean);
            if (has_col && !has_pos) return VBAKE_STAGE_FRAGMENT;
            if (has_pos && !has_col && !has_frag_hint) return VBAKE_STAGE_VERTEX;
            if (has_frag_hint) return VBAKE_STAGE_FRAGMENT;
        }
    }
    return VBAKE_STAGE_VERTEX;
}

/* =========================================================================
 * Opaque Alpha-Test Variant Splitter (matches vitabake.py --split-alphatest)
 * ========================================================================= */

static size_t skip_ws_and_comments(const char *s, size_t pos, size_t len) {
    while (pos < len) {
        if (isspace((unsigned char)s[pos])) {
            pos++;
        } else if (s[pos] == '/' && pos + 1u < len && s[pos + 1u] == '*') {
            pos += 2u;
            while (pos + 1u < len && !(s[pos] == '*' && s[pos + 1u] == '/')) pos++;
            pos = (pos + 1u < len) ? (pos + 2u) : len;
        } else if (s[pos] == '/' && pos + 1u < len && s[pos + 1u] == '/') {
            pos += 2u;
            while (pos < len && s[pos] != '\n') pos++;
        } else {
            break;
        }
    }
    return pos;
}

static bool match_keyword_at(const char *s, size_t pos, size_t len, const char *kw) {
    size_t klen = strlen(kw);
    if (pos + klen > len) return false;
    if (pos > 0u && is_ident_char(s[pos - 1u])) return false;
    if (memcmp(s + pos, kw, klen) != 0) return false;
    if (pos + klen < len && is_ident_char(s[pos + klen])) return false;
    return true;
}

/* Advance from `pos` (which must point to '(') past the matching ')'.
 * Returns index immediately after matching ')', or 0 on failure. */
static size_t skip_balanced_parens(const char *s, size_t pos, size_t len) {
    if (pos >= len || s[pos] != '(') return 0u;
    int depth = 0;
    while (pos < len) {
        char c = s[pos];
        if (c == '/' && pos + 1u < len && s[pos + 1u] == '*') {
            pos += 2u;
            while (pos + 1u < len && !(s[pos] == '*' && s[pos + 1u] == '/')) pos++;
            pos = (pos + 1u < len) ? (pos + 2u) : len;
            continue;
        }
        if (c == '/' && pos + 1u < len && s[pos + 1u] == '/') {
            pos += 2u;
            while (pos < len && s[pos] != '\n') pos++;
            continue;
        }
        if (c == '(') {
            depth++;
        } else if (c == ')') {
            depth--;
            if (depth == 0) return pos + 1u;
        }
        pos++;
    }
    return 0u;
}

static bool has_active_discard_or_clip(const char *src) {
    char *clean = strip_cg_comments(src);
    if (!clean) return false;
    size_t len = strlen(clean);
    bool found = false;

    for (size_t i = 0; i < len && !found; ++i) {
        if (match_keyword_at(clean, i, len, "discard")) {
            size_t p = skip_ws_and_comments(clean, i + 7u, len);
            if (p < len && clean[p] == ';') {
                found = true;
            }
        } else if (match_keyword_at(clean, i, len, "clip")) {
            size_t p = skip_ws_and_comments(clean, i + 4u, len);
            if (p < len && clean[p] == '(') {
                found = true;
            }
        }
    }
    free(clean);
    return found;
}

typedef struct {
    char  *buf;
    size_t len;
    size_t cap;
} StrBuf;

static bool sb_append(StrBuf *sb, const char *data, size_t n) {
    if (sb->len + n + 1u > sb->cap) {
        size_t next = (sb->cap == 0u) ? 256u : sb->cap;
        while (next < sb->len + n + 1u) {
            if (next > SIZE_MAX / 2u) return false;
            next *= 2u;
        }
        char *grown = (char *)realloc(sb->buf, next);
        if (!grown) return false;
        sb->buf = grown;
        sb->cap = next;
    }
    memcpy(sb->buf + sb->len, data, n);
    sb->len += n;
    sb->buf[sb->len] = '\0';
    return true;
}

char *vgxb_generate_opaque_variant(const char *src_text) {
    if (!src_text) return NULL;
    if (strstr(src_text, "VITABAKE_NO_OPAQUE") != NULL) return NULL;
    if (!has_active_discard_or_clip(src_text)) return NULL;

    static const char kReplacement[] = "/* alpha-test stripped by VitaBake */";
    size_t len = strlen(src_text);
    StrBuf sb = { NULL, 0u, 0u };
    if (!sb_append(&sb, "", 0u)) return NULL;

    size_t i = 0u;
    while (i < len) {
        /* Copy block comments verbatim */
        if (src_text[i] == '/' && i + 1u < len && src_text[i + 1u] == '*') {
            size_t start = i;
            i += 2u;
            while (i + 1u < len && !(src_text[i] == '*' && src_text[i + 1u] == '/')) i++;
            i = (i + 1u < len) ? (i + 2u) : len;
            if (!sb_append(&sb, src_text + start, i - start)) { free(sb.buf); return NULL; }
            continue;
        }
        /* Copy line comments verbatim */
        if (src_text[i] == '/' && i + 1u < len && src_text[i + 1u] == '/') {
            size_t start = i;
            i += 2u;
            while (i < len && src_text[i] != '\n') i++;
            if (!sb_append(&sb, src_text + start, i - start)) { free(sb.buf); return NULL; }
            continue;
        }

        /* Match `if (<cond>) { discard; }` or `if (<cond>) discard;` */
        if (match_keyword_at(src_text, i, len, "if")) {
            size_t p = skip_ws_and_comments(src_text, i + 2u, len);
            size_t after_cond = skip_balanced_parens(src_text, p, len);
            if (after_cond > 0u) {
                size_t body = skip_ws_and_comments(src_text, after_cond, len);
                size_t match_end = 0u;

                if (body < len && src_text[body] == '{') {
                    size_t inner = skip_ws_and_comments(src_text, body + 1u, len);
                    if (match_keyword_at(src_text, inner, len, "discard")) {
                        size_t after_d = skip_ws_and_comments(src_text, inner + 7u, len);
                        if (after_d < len && src_text[after_d] == ';') {
                            size_t after_semi = skip_ws_and_comments(src_text, after_d + 1u, len);
                            if (after_semi < len && src_text[after_semi] == '}') {
                                match_end = after_semi + 1u;
                            }
                        }
                    }
                } else if (match_keyword_at(src_text, body, len, "discard")) {
                    size_t after_d = skip_ws_and_comments(src_text, body + 7u, len);
                    if (after_d < len && src_text[after_d] == ';') {
                        match_end = after_d + 1u;
                    }
                }

                if (match_end > 0u) {
                    if (!sb_append(&sb, kReplacement, sizeof(kReplacement) - 1u)) {
                        free(sb.buf);
                        return NULL;
                    }
                    i = match_end;
                    continue;
                }
            }
        }

        /* Match `clip(<expr>);` */
        if (match_keyword_at(src_text, i, len, "clip")) {
            size_t p = skip_ws_and_comments(src_text, i + 4u, len);
            size_t after_args = skip_balanced_parens(src_text, p, len);
            if (after_args > 0u) {
                size_t after_ws = skip_ws_and_comments(src_text, after_args, len);
                if (after_ws < len && src_text[after_ws] == ';') {
                    if (!sb_append(&sb, kReplacement, sizeof(kReplacement) - 1u)) {
                        free(sb.buf);
                        return NULL;
                    }
                    i = after_ws + 1u;
                    continue;
                }
            }
        }

        if (!sb_append(&sb, &src_text[i], 1u)) {
            free(sb.buf);
            return NULL;
        }
        i++;
    }

    /* Confirm zero active discard/clip remain */
    if (has_active_discard_or_clip(sb.buf)) {
        free(sb.buf);
        return NULL;
    }
    return sb.buf;
}
