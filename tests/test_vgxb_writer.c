/* SPDX-License-Identifier: MIT */
#include "vitabake/vitabake.h"
#include "vgxb_writer.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failures = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
            g_failures++;                                                        \
        }                                                                        \
    } while (0)

static void make_fake_gxp(uint8_t *buf, size_t len, uint8_t seed) {
    buf[0] = 'G';
    buf[1] = 'X';
    buf[2] = 'P';
    buf[3] = '\0';
    for (size_t i = 4; i < len; ++i) {
        buf[i] = (uint8_t)((seed + i * 13u) & 0xFFu);
    }
}

static void test_writer_and_roundtrip(const char *out_bank_path, const char *out_raw_path) {
    uint8_t gxp_v[67];  /* deliberately non-16-byte-aligned length */
    uint8_t gxp_f[73];
    uint8_t gxp_o[64];
    make_fake_gxp(gxp_v, sizeof(gxp_v), 0x11u);
    make_fake_gxp(gxp_f, sizeof(gxp_f), 0x22u);
    make_fake_gxp(gxp_o, sizeof(gxp_o), 0x33u);

    VgxbWriter *w = vgxb_writer_create(0u);
    CHECK(w != NULL);
    if (!w) return;

    /* Invalid arguments rejected */
    CHECK(vgxb_writer_add(w, NULL, gxp_v, sizeof(gxp_v), VBAKE_STAGE_VERTEX, 0u) == VBAKE_ERR_INVALID_ARG);
    CHECK(vgxb_writer_add(w, "", gxp_v, sizeof(gxp_v), VBAKE_STAGE_VERTEX, 0u) == VBAKE_ERR_INVALID_ARG);
    CHECK(vgxb_writer_add(w, "bad", NULL, 16u, VBAKE_STAGE_VERTEX, 0u) == VBAKE_ERR_INVALID_ARG);
    CHECK(vgxb_writer_add(w, "bad", gxp_v, 0u, VBAKE_STAGE_VERTEX, 0u) == VBAKE_ERR_INVALID_ARG);

    /* Add in unsorted order to exercise hash sorting */
    CHECK(vgxb_writer_add(w, "sub/material_f_opaque", gxp_o, sizeof(gxp_o), VBAKE_STAGE_FRAGMENT, 0u) == VBAKE_OK);
    CHECK(vgxb_writer_add(w, "sprite_v", gxp_v, sizeof(gxp_v), VBAKE_STAGE_VERTEX, 0u) == VBAKE_OK);
    CHECK(vgxb_writer_add(w, "sub/material_f", gxp_f, sizeof(gxp_f), VBAKE_STAGE_FRAGMENT, VBAKE_SHADER_FLAG_STRIPPED) == VBAKE_OK);
    CHECK(vgxb_writer_count(w) == 3u);

    /* Duplicate name / hash rejected */
    CHECK(vgxb_writer_add(w, "sprite_v", gxp_v, sizeof(gxp_v), VBAKE_STAGE_VERTEX, 0u) == VBAKE_ERR_INVALID_ARG);

    /* Serialize to memory and verify 16-byte alignment */
    uint8_t *blob = NULL;
    size_t blob_sz = 0u;
    CHECK(vgxb_writer_serialize(w, &blob, &blob_sz) == VBAKE_OK);
    CHECK(blob != NULL && blob_sz >= 16u);
    CHECK((blob_sz % 16u) == 0u);

    if (blob) {
        VbakeShaderBank *mb = vbake_sbank_open_mem(blob, blob_sz, false);
        CHECK(mb != NULL);
        if (mb) {
            CHECK(vbake_sbank_count(mb) == 3u);
            CHECK(vbake_sbank_flags(mb) == 0u);

            for (uint32_t i = 0; i < 3u; ++i) {
                VbakeShaderView e;
                CHECK(vbake_sbank_entry_at(mb, i, &e) == VBAKE_OK);
                size_t data_off = (size_t)((const uint8_t *)e.gxp_data - blob);
                CHECK((data_off % 16u) == 0u);
            }
            vbake_sbank_close(mb);
        }
        free(blob);
    }

    /* Write to file and verify via VitaBakeRT file loader */
    CHECK(vgxb_writer_write_file(w, out_bank_path) == VBAKE_OK);
    vgxb_writer_destroy(w);

    VbakeShaderBank *sb = vbake_sbank_open_file(out_bank_path);
    CHECK(sb != NULL);
    if (sb) {
        CHECK(vbake_sbank_count(sb) == 3u);

        VbakeShaderView v;
        CHECK(vbake_sbank_find_name(sb, "sprite_v", &v) == VBAKE_OK);
        CHECK(v.stage == VBAKE_STAGE_VERTEX);
        CHECK(v.hash == vbake_fnv1a64("sprite_v"));
        CHECK(v.gxp_size == sizeof(gxp_v));
        CHECK(memcmp(v.gxp_data, gxp_v, sizeof(gxp_v)) == 0);

        VbakeShaderView f;
        CHECK(vbake_sbank_find_name(sb, "sub/material_f", &f) == VBAKE_OK);
        CHECK(f.stage == VBAKE_STAGE_FRAGMENT);
        CHECK((f.flags & VBAKE_SHADER_FLAG_STRIPPED) != 0u);
        CHECK(f.gxp_size == sizeof(gxp_f));
        CHECK(memcmp(f.gxp_data, gxp_f, sizeof(gxp_f)) == 0);

        VbakeShaderView o;
        CHECK(vbake_sbank_find_hash(sb, vbake_fnv1a64("sub/material_f_opaque"), &o) == VBAKE_OK);
        CHECK(o.stage == VBAKE_STAGE_FRAGMENT);
        CHECK(strcmp(o.name, "sub/material_f_opaque") == 0);
        CHECK(o.gxp_size == sizeof(gxp_o));
        CHECK(memcmp(o.gxp_data, gxp_o, sizeof(gxp_o)) == 0);

        CHECK(vbake_sbank_find_name(sb, "missing_shader", &v) == VBAKE_ERR_NOT_FOUND);
        vbake_sbank_close(sb);
    }

    /* Also test raw-hash bank mode */
    VgxbWriter *rw = vgxb_writer_create(VBAKE_SBANK_FLAG_RAW_HASH);
    CHECK(rw != NULL);
    if (rw) {
        CHECK(vgxb_writer_add_hashed(rw, 0xCAFEBABE12345678ULL, "raw_f", gxp_f, sizeof(gxp_f), VBAKE_STAGE_FRAGMENT, 0u) == VBAKE_OK);
        CHECK(vgxb_writer_add_hashed(rw, 0x0011223344556677ULL, "raw_v", gxp_v, sizeof(gxp_v), VBAKE_STAGE_VERTEX, 0u) == VBAKE_OK);
        CHECK(vgxb_writer_write_file(rw, out_raw_path) == VBAKE_OK);
        vgxb_writer_destroy(rw);

        VbakeShaderBank *rb = vbake_sbank_open_file(out_raw_path);
        CHECK(rb != NULL);
        if (rb) {
            CHECK((vbake_sbank_flags(rb) & VBAKE_SBANK_FLAG_RAW_HASH) != 0u);
            VbakeShaderView rv;
            CHECK(vbake_sbank_find_hash(rb, 0x0011223344556677ULL, &rv) == VBAKE_OK);
            CHECK(rv.stage == VBAKE_STAGE_VERTEX);
            CHECK(strcmp(rv.name, "raw_v") == 0);
            CHECK(vbake_sbank_find_name(rb, "raw_f", &rv) == VBAKE_OK);
            CHECK(rv.hash == 0xCAFEBABE12345678ULL);
            vbake_sbank_close(rb);
        }
    }
}

static void test_stage_detection_and_stems(void) {
    CHECK(vgxb_detect_shader_stage("sprite_v.cg", NULL) == VBAKE_STAGE_VERTEX);
    CHECK(vgxb_detect_shader_stage("dir/mesh_vp.cg", NULL) == VBAKE_STAGE_VERTEX);
    CHECK(vgxb_detect_shader_stage("sky.vert.cg", NULL) == VBAKE_STAGE_VERTEX);
    CHECK(vgxb_detect_shader_stage("v_skinned.cg", NULL) == VBAKE_STAGE_VERTEX);

    CHECK(vgxb_detect_shader_stage("sprite_f.cg", NULL) == VBAKE_STAGE_FRAGMENT);
    CHECK(vgxb_detect_shader_stage("dir/water_fp.cg", NULL) == VBAKE_STAGE_FRAGMENT);
    CHECK(vgxb_detect_shader_stage("bloom.frag.cg", NULL) == VBAKE_STAGE_FRAGMENT);
    CHECK(vgxb_detect_shader_stage("f_toon.cg", NULL) == VBAKE_STAGE_FRAGMENT);

    /* Fallback heuristics */
    CHECK(vgxb_detect_shader_stage("mystery.cg",
          "void main(float3 p : POSITION, out float4 o : POSITION) { o = float4(p, 1); }") == VBAKE_STAGE_VERTEX);
    CHECK(vgxb_detect_shader_stage("mystery.cg",
          "half4 main(float2 uv : TEXCOORD0, uniform sampler2D t) : COLOR { return (half4)tex2D(t, uv); }") == VBAKE_STAGE_FRAGMENT);

    char stem[128];
    vgxb_shader_stem("sub\\nested\\sprite_v.cg", stem, sizeof(stem));
    CHECK(strcmp(stem, "sub/nested/sprite_v") == 0);
    vgxb_shader_stem("flat_f.FCG", stem, sizeof(stem));
    CHECK(strcmp(stem, "flat_f") == 0);
}

static void test_opaque_variant_splitter(void) {
    /* 1. Braced if (...) { discard; } */
    const char *s1 =
        "half4 main(float2 uv : TEXCOORD0, uniform sampler2D u_tex, uniform float4 u_ref) : COLOR {\n"
        "    half4 c = (half4)tex2D(u_tex, uv);\n"
        "    if (c.a < u_ref.x) { discard; }\n"
        "    return c;\n"
        "}\n";
    char *o1 = vgxb_generate_opaque_variant(s1);
    CHECK(o1 != NULL);
    if (o1) {
        CHECK(strstr(o1, "discard") == NULL);
        CHECK(strstr(o1, "return c;") != NULL);
        free(o1);
    }

    /* 2. Single-statement if (...) discard; with nested parens */
    const char *s2 =
        "half4 main(float2 uv : TEXCOORD0, uniform sampler2D u_tex) : COLOR {\n"
        "    if (tex2D(u_tex, uv).a < 0.5h) discard;\n"
        "    return half4(1, 1, 1, 1);\n"
        "}\n";
    char *o2 = vgxb_generate_opaque_variant(s2);
    CHECK(o2 != NULL);
    if (o2) {
        CHECK(strstr(o2, "discard") == NULL);
        CHECK(strstr(o2, "return half4") != NULL);
        free(o2);
    }

    /* 3. clip(...); statement */
    const char *s3 =
        "half4 main(float2 uv : TEXCOORD0, uniform sampler2D u_tex) : COLOR {\n"
        "    half4 c = (half4)tex2D(u_tex, uv);\n"
        "    clip(c.a - 0.5h);\n"
        "    return c;\n"
        "}\n";
    char *o3 = vgxb_generate_opaque_variant(s3);
    CHECK(o3 != NULL);
    if (o3) {
        CHECK(strstr(o3, "clip(") == NULL);
        CHECK(strstr(o3, "return c;") != NULL);
        free(o3);
    }

    /* 4. Opt-out marker VITABAKE_NO_OPAQUE */
    const char *s4 =
        "/* VITABAKE_NO_OPAQUE */\n"
        "half4 main(half4 c : COLOR0) : COLOR {\n"
        "    if (c.a < 0.5h) discard;\n"
        "    return c;\n"
        "}\n";
    CHECK(vgxb_generate_opaque_variant(s4) == NULL);

    /* 5. No active discard/clip (only in comments or identifier names) */
    const char *s5 =
        "/* do not discard; or clip(x); here */\n"
        "half4 main(half4 c : COLOR0) : COLOR {\n"
        "    half clip_val = c.a;\n"
        "    return half4(c.rgb, clip_val);\n"
        "}\n";
    CHECK(vgxb_generate_opaque_variant(s5) == NULL);

    /* 6. Unsafe multi-statement block containing discard must NOT partially strip */
    const char *s6 =
        "half4 main(half4 c : COLOR0) : COLOR {\n"
        "    if (c.a < 0.5h) { c.r = 0; discard; }\n"
        "    return c;\n"
        "}\n";
    CHECK(vgxb_generate_opaque_variant(s6) == NULL);
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "Usage: %s <out_bank.vgxb> <out_raw.vgxb>\n", argv[0]);
        return 2;
    }

    test_writer_and_roundtrip(argv[1], argv[2]);
    test_stage_detection_and_stems();
    test_opaque_variant_splitter();

    if (g_failures == 0) {
        printf("test_vgxb_writer: ALL CHECKS PASSED\n");
        return 0;
    }
    fprintf(stderr, "test_vgxb_writer: %d FAILURE(S)\n", g_failures);
    return 1;
}
