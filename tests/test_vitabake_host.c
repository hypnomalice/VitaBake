/* SPDX-License-Identifier: MIT */
#include "vitabake/vitabake.h"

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

static void test_shader_bank(const char *path) {
    VbakeShaderBank *sb = vbake_sbank_open_file(path);
    CHECK(sb != NULL);
    if (!sb) return;

    CHECK(vbake_sbank_count(sb) == 3u);
    CHECK(vbake_sbank_flags(sb) == 0u);

    VbakeShaderView v;
    CHECK(vbake_sbank_find_name(sb, "sprite_v", &v) == VBAKE_OK);
    CHECK(v.stage == VBAKE_STAGE_VERTEX);
    CHECK(v.gxp_size >= 64u);
    CHECK(memcmp(v.gxp_data, "GXP\0", 4) == 0);
    CHECK(v.hash == vbake_fnv1a64("sprite_v"));

    VbakeShaderView f;
    CHECK(vbake_sbank_find_hash(sb, vbake_fnv1a64("sprite_f"), &f) == VBAKE_OK);
    CHECK(f.stage == VBAKE_STAGE_FRAGMENT);
    CHECK(strcmp(f.name, "sprite_f") == 0);
    CHECK(memcmp(f.gxp_data, "GXP\0", 4) == 0);

    CHECK(vbake_sbank_find_name(sb, "does_not_exist", &v) == VBAKE_ERR_NOT_FOUND);

    for (uint32_t i = 0; i < vbake_sbank_count(sb); ++i) {
        VbakeShaderView e;
        CHECK(vbake_sbank_entry_at(sb, i, &e) == VBAKE_OK);
        CHECK(e.name != NULL && e.name[0] != '\0');
        CHECK(memcmp(e.gxp_data, "GXP\0", 4) == 0);
    }
    vbake_sbank_close(sb);
}

static void test_harvest_bank(const char *path) {
    VbakeShaderBank *sb = vbake_sbank_open_file(path);
    CHECK(sb != NULL);
    if (!sb) return;

    CHECK(vbake_sbank_count(sb) == 2u);
    CHECK((vbake_sbank_flags(sb) & VBAKE_SBANK_FLAG_RAW_HASH) != 0u);

    VbakeShaderView v;
    CHECK(vbake_sbank_find_hash(sb, 0x1122334455667788ULL, &v) == VBAKE_OK);
    CHECK(v.stage == VBAKE_STAGE_VERTEX);
    CHECK(memcmp(v.gxp_data, "GXP\0", 4) == 0);

    VbakeShaderView f;
    CHECK(vbake_sbank_find_hash(sb, 0xAABBCCDDEEFF0011ULL, &f) == VBAKE_OK);
    CHECK(f.stage == VBAKE_STAGE_FRAGMENT);
    CHECK(memcmp(f.gxp_data, "GXP\0", 4) == 0);
    vbake_sbank_close(sb);
}

static void test_texture_bank(const char *path) {
    VbakeTexBank *tb = vbake_tbank_open_file(path);
    CHECK(tb != NULL);
    if (!tb) return;

    CHECK(vbake_tbank_count(tb) == 4u);

    /* 1. P4 palette texture (4 colors -> auto picks P4) */
    VbakeTexEntry e_p4;
    CHECK(vbake_tbank_find_name(tb, "ui_p4", &e_p4) == VBAKE_OK);
    CHECK(e_p4.format == VBAKE_TEX_P4_RGBA);
    CHECK(e_p4.width == 32u && e_p4.height == 32u);
    CHECK(e_p4.palette_size == 64u);
    CHECK((e_p4.flags & VBAKE_TEX_FLAG_SWIZZLED) != 0u);
    CHECK(vbake_tbank_mem_data_ptr(tb, &e_p4) == NULL); /* streaming mode */

    uint8_t pal4[64];
    CHECK(vbake_tbank_read_palette(tb, &e_p4, pal4, sizeof(pal4)) == VBAKE_OK);
    uint8_t *buf = (uint8_t *)malloc(e_p4.data_size);
    CHECK(buf != NULL);
    CHECK(vbake_tbank_read_data(tb, &e_p4, buf, e_p4.data_size) == VBAKE_OK);
    free(buf);

    /* 2. P8 palette texture (64 colors -> auto picks P8) */
    VbakeTexEntry e_p8;
    CHECK(vbake_tbank_find_name(tb, "sprite_p8", &e_p8) == VBAKE_OK);
    CHECK(e_p8.format == VBAKE_TEX_P8_RGBA);
    CHECK(e_p8.palette_size == 1024u);
    uint8_t pal8[1024];
    CHECK(vbake_tbank_read_palette(tb, &e_p8, pal8, sizeof(pal8)) == VBAKE_OK);

    /* 3. PVRT4 hardware compressed texture (gradient 64x64) */
    VbakeTexEntry e_pvrt;
    CHECK(vbake_tbank_find_name(tb, "photo_pvrt", &e_pvrt) == VBAKE_OK);
    CHECK(e_pvrt.width == 64u && e_pvrt.height == 64u);
    CHECK(e_pvrt.mip_count >= 1u);
    CHECK(e_pvrt.data_size < e_pvrt.src_bytes / 4u); /* >4x CDRAM reduction */
    CHECK(vbake_tbank_read_palette(tb, &e_pvrt, pal4, sizeof(pal4)) == VBAKE_ERR_NOT_FOUND);

    /* 4. DXT1 swizzled texture */
    VbakeTexEntry e_dxt;
    CHECK(vbake_tbank_find_name(tb, "terrain_dxt1", &e_dxt) == VBAKE_OK);
    CHECK(e_dxt.width == 32u && e_dxt.height == 32u);
    CHECK((e_dxt.flags & VBAKE_TEX_FLAG_SWIZZLED) != 0u);

    CHECK(vbake_tbank_find_name(tb, "missing_tex", &e_dxt) == VBAKE_ERR_NOT_FOUND);
    vbake_tbank_close(tb);

    /* Also verify memory-backed zero-copy mode */
    FILE *fp = fopen(path, "rb");
    CHECK(fp != NULL);
    if (fp) {
        fseek(fp, 0, SEEK_END);
        long sz = ftell(fp);
        fseek(fp, 0, SEEK_SET);
        void *mem = malloc((size_t)sz);
        CHECK(mem != NULL && fread(mem, 1, (size_t)sz, fp) == (size_t)sz);
        fclose(fp);

        VbakeTexBank *tmem = vbake_tbank_open_mem(mem, (size_t)sz, false);
        CHECK(tmem != NULL);
        if (tmem) {
            CHECK(vbake_tbank_find_name(tmem, "ui_p4", &e_p4) == VBAKE_OK);
            CHECK(vbake_tbank_mem_data_ptr(tmem, &e_p4) != NULL);
            CHECK(vbake_tbank_mem_palette_ptr(tmem, &e_p4) != NULL);
            vbake_tbank_close(tmem);
        }
        free(mem);
    }
}

int main(int argc, char **argv) {
    if (argc < 4) {
        fprintf(stderr, "Usage: %s <shaders.vgxb> <harvest.vgxb> <textures.vgxt>\n", argv[0]);
        return 2;
    }
    test_shader_bank(argv[1]);
    test_harvest_bank(argv[2]);
    test_texture_bank(argv[3]);

    if (g_failures == 0) {
        printf("test_vitabake_host: ALL CHECKS PASSED\n");
        return 0;
    }
    fprintf(stderr, "test_vitabake_host: %d FAILURE(S)\n", g_failures);
    return 1;
}
