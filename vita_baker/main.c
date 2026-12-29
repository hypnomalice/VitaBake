/* SPDX-License-Identifier: MIT */
/*
 * VitaBake Shader Baker — Clean-room On-Vita libshacccg Offline Shader Compiler
 *
 * Scans ux0:data/vitabake/in/ (or ux0:data/vitabake/in/manifest.txt) for .cg
 * shaders, compiles them natively on PlayStation Vita via vitaShaRK/libshacccg,
 * generates zero-discard opaque variants for alpha-tested fragment shaders,
 * writes individual .gxp binaries to ux0:data/vitabake/out/gxp/, and packs a
 * VitaGXM-compatible VGXB v1 bank at ux0:data/vitabake/out/shaders.vgxb.
 */

#include "vgxb_writer.h"
#include "vitabake/vitabake.h"

#include <psp2/ctrl.h>
#include <psp2/display.h>
#include <psp2/io/dirent.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <vitashark.h>

#include <ctype.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Reserve 64 MiB libc heap for libshacccg and staged shader binaries */
unsigned int _newlib_heap_size_user = 64 * 1024 * 1024;

/* =========================================================================
 * Self-Contained 8x8 ASCII Bitmap Font (0x20..0x7E, MSB = left pixel)
 * ========================================================================= */

static const uint8_t kFont8x8[95][8] = {
    /* 0x20 ' ' */ {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    /* 0x21 '!' */ {0x18,0x3C,0x3C,0x18,0x18,0x00,0x18,0x00},
    /* 0x22 '"' */ {0x6C,0x6C,0x24,0x00,0x00,0x00,0x00,0x00},
    /* 0x23 '#' */ {0x6C,0x6C,0xFE,0x6C,0xFE,0x6C,0x6C,0x00},
    /* 0x24 '$' */ {0x18,0x7E,0xC0,0x7C,0x06,0xFC,0x18,0x00},
    /* 0x25 '%' */ {0x00,0xC6,0xCC,0x18,0x30,0x66,0xC6,0x00},
    /* 0x26 '&' */ {0x38,0x6C,0x38,0x76,0xDC,0xCC,0x76,0x00},
    /* 0x27 ''' */ {0x18,0x18,0x30,0x00,0x00,0x00,0x00,0x00},
    /* 0x28 '(' */ {0x0C,0x18,0x30,0x30,0x30,0x18,0x0C,0x00},
    /* 0x29 ')' */ {0x30,0x18,0x0C,0x0C,0x0C,0x18,0x30,0x00},
    /* 0x2A '*' */ {0x00,0x66,0x3C,0xFF,0x3C,0x66,0x00,0x00},
    /* 0x2B '+' */ {0x00,0x18,0x18,0x7E,0x18,0x18,0x00,0x00},
    /* 0x2C ',' */ {0x00,0x00,0x00,0x00,0x00,0x18,0x18,0x30},
    /* 0x2D '-' */ {0x00,0x00,0x00,0x7E,0x00,0x00,0x00,0x00},
    /* 0x2E '.' */ {0x00,0x00,0x00,0x00,0x00,0x18,0x18,0x00},
    /* 0x2F '/' */ {0x06,0x0C,0x18,0x30,0x60,0xC0,0x80,0x00},
    /* 0x30 '0' */ {0x7C,0xC6,0xCE,0xDE,0xF6,0xE6,0x7C,0x00},
    /* 0x31 '1' */ {0x18,0x38,0x18,0x18,0x18,0x18,0x7E,0x00},
    /* 0x32 '2' */ {0x7C,0xC6,0x06,0x1C,0x30,0x66,0xFE,0x00},
    /* 0x33 '3' */ {0x7C,0xC6,0x06,0x3C,0x06,0xC6,0x7C,0x00},
    /* 0x34 '4' */ {0x1C,0x3C,0x6C,0xCC,0xFE,0x0C,0x1E,0x00},
    /* 0x35 '5' */ {0xFE,0xC0,0xFC,0x06,0x06,0xC6,0x7C,0x00},
    /* 0x36 '6' */ {0x38,0x60,0xC0,0xFC,0xC6,0xC6,0x7C,0x00},
    /* 0x37 '7' */ {0xFE,0xC6,0x0C,0x18,0x30,0x30,0x30,0x00},
    /* 0x38 '8' */ {0x7C,0xC6,0xC6,0x7C,0xC6,0xC6,0x7C,0x00},
    /* 0x39 '9' */ {0x7C,0xC6,0xC6,0x7E,0x06,0x0C,0x78,0x00},
    /* 0x3A ':' */ {0x00,0x18,0x18,0x00,0x00,0x18,0x18,0x00},
    /* 0x3B ';' */ {0x00,0x18,0x18,0x00,0x00,0x18,0x18,0x30},
    /* 0x3C '<' */ {0x0C,0x18,0x30,0x60,0x30,0x18,0x0C,0x00},
    /* 0x3D '=' */ {0x00,0x00,0x7E,0x00,0x00,0x7E,0x00,0x00},
    /* 0x3E '>' */ {0x60,0x30,0x18,0x0C,0x18,0x30,0x60,0x00},
    /* 0x3F '?' */ {0x7C,0xC6,0x0C,0x18,0x18,0x00,0x18,0x00},
    /* 0x40 '@' */ {0x7C,0xC6,0xDE,0xDE,0xDE,0xC0,0x78,0x00},
    /* 0x41 'A' */ {0x38,0x6C,0xC6,0xFE,0xC6,0xC6,0xC6,0x00},
    /* 0x42 'B' */ {0xFC,0x66,0x66,0x7C,0x66,0x66,0xFC,0x00},
    /* 0x43 'C' */ {0x3C,0x66,0xC0,0xC0,0xC0,0x66,0x3C,0x00},
    /* 0x44 'D' */ {0xF8,0x6C,0x66,0x66,0x66,0x6C,0xF8,0x00},
    /* 0x45 'E' */ {0xFE,0x62,0x68,0x78,0x68,0x62,0xFE,0x00},
    /* 0x46 'F' */ {0xFE,0x62,0x68,0x78,0x68,0x60,0xF0,0x00},
    /* 0x47 'G' */ {0x3C,0x66,0xC0,0xC0,0xCE,0x66,0x3E,0x00},
    /* 0x48 'H' */ {0xC6,0xC6,0xC6,0xFE,0xC6,0xC6,0xC6,0x00},
    /* 0x49 'I' */ {0x3C,0x18,0x18,0x18,0x18,0x18,0x3C,0x00},
    /* 0x4A 'J' */ {0x1E,0x0C,0x0C,0x0C,0xCC,0xCC,0x78,0x00},
    /* 0x4B 'K' */ {0xE6,0x66,0x6C,0x78,0x6C,0x66,0xE6,0x00},
    /* 0x4C 'L' */ {0xF0,0x60,0x60,0x60,0x62,0x66,0xFE,0x00},
    /* 0x4D 'M' */ {0xC6,0xEE,0xFE,0xFE,0xD6,0xC6,0xC6,0x00},
    /* 0x4E 'N' */ {0xC6,0xE6,0xF6,0xDE,0xCE,0xC6,0xC6,0x00},
    /* 0x4F 'O' */ {0x7C,0xC6,0xC6,0xC6,0xC6,0xC6,0x7C,0x00},
    /* 0x50 'P' */ {0xFC,0x66,0x66,0x7C,0x60,0x60,0xF0,0x00},
    /* 0x51 'Q' */ {0x7C,0xC6,0xC6,0xC6,0xD6,0xDE,0x7C,0x0E},
    /* 0x52 'R' */ {0xFC,0x66,0x66,0x7C,0x6C,0x66,0xE6,0x00},
    /* 0x53 'S' */ {0x7C,0xC6,0x60,0x38,0x0C,0xC6,0x7C,0x00},
    /* 0x54 'T' */ {0x7E,0x5A,0x18,0x18,0x18,0x18,0x3C,0x00},
    /* 0x55 'U' */ {0xC6,0xC6,0xC6,0xC6,0xC6,0xC6,0x7C,0x00},
    /* 0x56 'V' */ {0xC6,0xC6,0xC6,0xC6,0x6C,0x38,0x10,0x00},
    /* 0x57 'W' */ {0xC6,0xC6,0xC6,0xD6,0xFE,0xEE,0xC6,0x00},
    /* 0x58 'X' */ {0xC6,0x6C,0x38,0x38,0x6C,0xC6,0xC6,0x00},
    /* 0x59 'Y' */ {0x66,0x66,0x66,0x3C,0x18,0x18,0x3C,0x00},
    /* 0x5A 'Z' */ {0xFE,0xC6,0x8C,0x18,0x32,0x66,0xFE,0x00},
    /* 0x5B '[' */ {0x3C,0x30,0x30,0x30,0x30,0x30,0x3C,0x00},
    /* 0x5C '\' */ {0xC0,0x60,0x30,0x18,0x0C,0x06,0x02,0x00},
    /* 0x5D ']' */ {0x3C,0x0C,0x0C,0x0C,0x0C,0x0C,0x3C,0x00},
    /* 0x5E '^' */ {0x10,0x38,0x6C,0xC6,0x00,0x00,0x00,0x00},
    /* 0x5F '_' */ {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xFF},
    /* 0x60 '`' */ {0x30,0x18,0x0C,0x00,0x00,0x00,0x00,0x00},
    /* 0x61 'a' */ {0x00,0x00,0x78,0x0C,0x7C,0xCC,0x76,0x00},
    /* 0x62 'b' */ {0xE0,0x60,0x7C,0x66,0x66,0x66,0xDC,0x00},
    /* 0x63 'c' */ {0x00,0x00,0x7C,0xC6,0xC0,0xC6,0x7C,0x00},
    /* 0x64 'd' */ {0x1C,0x0C,0x7C,0xCC,0xCC,0xCC,0x76,0x00},
    /* 0x65 'e' */ {0x00,0x00,0x7C,0xC6,0xFE,0xC0,0x7C,0x00},
    /* 0x66 'f' */ {0x38,0x6C,0x60,0xF8,0x60,0x60,0xF0,0x00},
    /* 0x67 'g' */ {0x00,0x00,0x76,0xCC,0xCC,0x7C,0x0C,0xF8},
    /* 0x68 'h' */ {0xE0,0x60,0x6C,0x76,0x66,0x66,0xE6,0x00},
    /* 0x69 'i' */ {0x18,0x00,0x38,0x18,0x18,0x18,0x3C,0x00},
    /* 0x6A 'j' */ {0x06,0x00,0x0E,0x06,0x06,0x66,0x66,0x3C},
    /* 0x6B 'k' */ {0xE0,0x60,0x66,0x6C,0x78,0x6C,0xE6,0x00},
    /* 0x6C 'l' */ {0x38,0x18,0x18,0x18,0x18,0x18,0x3C,0x00},
    /* 0x6D 'm' */ {0x00,0x00,0xCC,0xFE,0xFE,0xD6,0xC6,0x00},
    /* 0x6E 'n' */ {0x00,0x00,0xDC,0x66,0x66,0x66,0x66,0x00},
    /* 0x6F 'o' */ {0x00,0x00,0x7C,0xC6,0xC6,0xC6,0x7C,0x00},
    /* 0x70 'p' */ {0x00,0x00,0xDC,0x66,0x66,0x7C,0x60,0xF0},
    /* 0x71 'q' */ {0x00,0x00,0x76,0xCC,0xCC,0x7C,0x0C,0x1E},
    /* 0x72 'r' */ {0x00,0x00,0xDC,0x76,0x60,0x60,0xF0,0x00},
    /* 0x73 's' */ {0x00,0x00,0x7C,0xC0,0x7C,0x06,0xFC,0x00},
    /* 0x74 't' */ {0x30,0x30,0x7C,0x30,0x30,0x36,0x1C,0x00},
    /* 0x75 'u' */ {0x00,0x00,0xCC,0xCC,0xCC,0xCC,0x76,0x00},
    /* 0x76 'v' */ {0x00,0x00,0xC6,0xC6,0xC6,0x6C,0x38,0x00},
    /* 0x77 'w' */ {0x00,0x00,0xC6,0xD6,0xFE,0xFE,0x6C,0x00},
    /* 0x78 'x' */ {0x00,0x00,0xC6,0x6C,0x38,0x6C,0xC6,0x00},
    /* 0x79 'y' */ {0x00,0x00,0xC6,0xC6,0xC6,0x7E,0x06,0xFC},
    /* 0x7A 'z' */ {0x00,0x00,0xFE,0x8C,0x18,0x62,0xFE,0x00},
    /* 0x7B '{' */ {0x0E,0x18,0x18,0x70,0x18,0x18,0x0E,0x00},
    /* 0x7C '|' */ {0x18,0x18,0x18,0x00,0x18,0x18,0x18,0x00},
    /* 0x7D '}' */ {0x70,0x18,0x18,0x0E,0x18,0x18,0x70,0x00},
    /* 0x7E '~' */ {0x76,0xDC,0x00,0x00,0x00,0x00,0x00,0x00},
};

/* =========================================================================
 * Framebuffer Console + Dual Log File Tee
 * ========================================================================= */

#define FB_WIDTH        960u
#define FB_HEIGHT       544u
#define FB_MEM_SIZE     (2u * 1024u * 1024u) /* 256 KB aligned CDRAM allocation */
#define CON_HEADER_H    36u
#define CON_MARGIN_X    12u
#define CON_CELL_W      9u
#define CON_CELL_H      12u
#define CON_MAX_COLS    104u
#define CON_MAX_ROWS    41u

#define COL_BG          0xFF1A1410u
#define COL_HDR_BG      0xFF3A281Eu
#define COL_HDR_LINE    0xFF70503Cu
#define COL_WHITE       0xFFE8ECEFu
#define COL_CYAN        0xFFFFD878u
#define COL_GREEN       0xFF72E07Au
#define COL_YELLOW      0xFF5AD8FFu
#define COL_RED         0xFF6868FFu
#define COL_DIM         0xFFB0A8A0u

typedef struct {
    char     text[CON_MAX_COLS + 1u];
    uint32_t color;
} ConsoleLine;

static SceUID      g_fb_uid = -1;
static uint32_t   *g_fb = NULL;
static ConsoleLine g_lines[CON_MAX_ROWS];
static uint32_t    g_line_count = 0u;
static FILE       *g_log_fp = NULL;

static void fb_fill_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t color) {
    if (!g_fb) return;
    if (x >= FB_WIDTH || y >= FB_HEIGHT) return;
    if (x + w > FB_WIDTH) w = FB_WIDTH - x;
    if (y + h > FB_HEIGHT) h = FB_HEIGHT - y;
    for (uint32_t row = 0; row < h; ++row) {
        uint32_t *dst = g_fb + (y + row) * FB_WIDTH + x;
        for (uint32_t col = 0; col < w; ++col) {
            dst[col] = color;
        }
    }
}

static void fb_draw_char(uint32_t x, uint32_t y, char ch, uint32_t fg, uint32_t bg, uint32_t scale) {
    if (!g_fb) return;
    unsigned char uc = (unsigned char)ch;
    if (uc < 0x20u || uc > 0x7Eu) uc = '?';
    const uint8_t *glyph = kFont8x8[uc - 0x20u];
    for (uint32_t gy = 0; gy < 8u; ++gy) {
        uint8_t bits = glyph[gy];
        for (uint32_t sy = 0; sy < scale; ++sy) {
            uint32_t py = y + gy * scale + sy;
            if (py >= FB_HEIGHT) continue;
            uint32_t *dst = g_fb + py * FB_WIDTH;
            for (uint32_t gx = 0; gx < 8u; ++gx) {
                uint32_t c = (bits & (0x80u >> gx)) ? fg : bg;
                for (uint32_t sx = 0; sx < scale; ++sx) {
                    uint32_t px = x + gx * scale + sx;
                    if (px < FB_WIDTH) dst[px] = c;
                }
            }
        }
    }
}

static void fb_draw_text(uint32_t x, uint32_t y, const char *s, uint32_t fg, uint32_t bg, uint32_t scale) {
    uint32_t step = (8u + 1u) * scale;
    for (size_t i = 0; s[i] != '\0'; ++i) {
        if (x + 8u * scale > FB_WIDTH) break;
        fb_draw_char(x, y, s[i], fg, bg, scale);
        x += step;
    }
}

static void console_redraw(void) {
    if (!g_fb) return;
    fb_fill_rect(0, 0, FB_WIDTH, CON_HEADER_H - 2u, COL_HDR_BG);
    fb_fill_rect(0, CON_HEADER_H - 2u, FB_WIDTH, 2u, COL_HDR_LINE);
    fb_draw_text(CON_MARGIN_X, 10u,
                 "VitaBake Shader Baker v1.0  |  On-Vita libshacccg Offline Compiler",
                 COL_CYAN, COL_HDR_BG, 1u);

    fb_fill_rect(0, CON_HEADER_H, FB_WIDTH, FB_HEIGHT - CON_HEADER_H, COL_BG);
    for (uint32_t i = 0; i < g_line_count; ++i) {
        uint32_t y = CON_HEADER_H + 6u + i * CON_CELL_H;
        fb_draw_text(CON_MARGIN_X, y, g_lines[i].text, g_lines[i].color, COL_BG, 1u);
    }
}

static bool console_init(void) {
    g_fb_uid = sceKernelAllocMemBlock("vbake_fb", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW,
                                      FB_MEM_SIZE, NULL);
    if (g_fb_uid < 0) return false;

    void *base = NULL;
    if (sceKernelGetMemBlockBase(g_fb_uid, &base) < 0 || !base) {
        sceKernelFreeMemBlock(g_fb_uid);
        g_fb_uid = -1;
        return false;
    }
    g_fb = (uint32_t *)base;
    memset(g_fb, 0, FB_MEM_SIZE);

    SceDisplayFrameBuf fb;
    memset(&fb, 0, sizeof(fb));
    fb.size        = sizeof(fb);
    fb.base        = g_fb;
    fb.pitch       = FB_WIDTH;
    fb.pixelformat = SCE_DISPLAY_PIXELFORMAT_A8B8G8R8;
    fb.width       = FB_WIDTH;
    fb.height      = FB_HEIGHT;
    sceDisplaySetFrameBuf(&fb, SCE_DISPLAY_SETBUF_NEXTFRAME);
    sceDisplayWaitVblankStart();

    console_redraw();
    return true;
}

static void console_shutdown(void) {
    if (g_log_fp) {
        fclose(g_log_fp);
        g_log_fp = NULL;
    }
    if (g_fb_uid >= 0) {
        sceKernelFreeMemBlock(g_fb_uid);
        g_fb_uid = -1;
        g_fb = NULL;
    }
}

static void log_line(uint32_t color, const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    if (g_log_fp) {
        fprintf(g_log_fp, "%s\n", buf);
        fflush(g_log_fp);
    }

    /* Split long lines cleanly if needed; keep single-line clipping for console clarity */
    if (g_line_count == CON_MAX_ROWS) {
        memmove(&g_lines[0], &g_lines[1], (CON_MAX_ROWS - 1u) * sizeof(ConsoleLine));
        g_line_count = CON_MAX_ROWS - 1u;
    }
    ConsoleLine *dst = &g_lines[g_line_count++];
    dst->color = color;
    size_t len = strlen(buf);
    if (len > CON_MAX_COLS) len = CON_MAX_COLS;
    memcpy(dst->text, buf, len);
    dst->text[len] = '\0';

    if (g_line_count == CON_MAX_ROWS) {
        console_redraw();
    } else if (g_fb) {
        uint32_t y = CON_HEADER_H + 6u + (g_line_count - 1u) * CON_CELL_H;
        fb_fill_rect(0, y, FB_WIDTH, CON_CELL_H, COL_BG);
        fb_draw_text(CON_MARGIN_X, y, dst->text, dst->color, COL_BG, 1u);
    }
}

/* =========================================================================
 * vitaShaRK Diagnostic Callback
 * ========================================================================= */

static uint32_t g_shark_err_count = 0u;

static void shark_log_callback(const char *msg, shark_log_level level, int line) {
    if (!msg || msg[0] == '\0') return;
    const char *tag = "INFO";
    uint32_t col = COL_DIM;
    if (level == SHARK_LOG_WARNING) {
        tag = "WARN";
        col = COL_YELLOW;
    } else if (level == SHARK_LOG_ERROR) {
        tag = "ERR ";
        col = COL_RED;
        g_shark_err_count++;
    }

    if (g_log_fp) {
        if (line >= 0) fprintf(g_log_fp, "  [shacccg %s L%d] %s\n", tag, line, msg);
        else           fprintf(g_log_fp, "  [shacccg %s] %s\n", tag, msg);
        fflush(g_log_fp);
    }
    if (level == SHARK_LOG_ERROR) {
        if (line >= 0) log_line(col, "  ! L%d: %s", line, msg);
        else           log_line(col, "  ! %s", msg);
    }
}

/* =========================================================================
 * Filesystem & Shader Discovery Helpers
 * ========================================================================= */

#define DIR_ROOT     "ux0:data/vitabake"
#define DIR_IN       "ux0:data/vitabake/in"
#define DIR_OUT      "ux0:data/vitabake/out"
#define DIR_OUT_GXP  "ux0:data/vitabake/out/gxp"
#define PATH_LOG     "ux0:data/vitabake/out/baker.log"
#define PATH_BANK    "ux0:data/vitabake/out/shaders.vgxb"
#define PATH_MANIF   "ux0:data/vitabake/in/manifest.txt"
#define PATH_AUTOEX  "ux0:data/vitabake/auto_exit"

typedef struct {
    char             rel_path[256];
    char             name[256];
    VbakeShaderStage stage; /* VBAKE_STAGE_UNKNOWN => auto-detect */
} ShaderJob;

typedef struct {
    ShaderJob *items;
    size_t     count;
    size_t     capacity;
} JobList;

static void mkdir_p(const char *path) {
    char tmp[512];
    size_t len = strlen(path);
    if (len == 0u || len >= sizeof(tmp)) return;
    memcpy(tmp, path, len + 1u);

    /* Skip device prefix like "ux0:" */
    char *start = strchr(tmp, ':');
    char *p = start ? (start + 1) : tmp;
    if (*p == '/') p++;

    for (; *p != '\0'; ++p) {
        if (*p == '/') {
            *p = '\0';
            sceIoMkdir(tmp, 0777);
            *p = '/';
        }
    }
    sceIoMkdir(tmp, 0777);
}

static bool file_exists(const char *path) {
    SceIoStat st;
    return sceIoGetstat(path, &st) >= 0;
}

static bool has_cg_ext(const char *name) {
    size_t len = strlen(name);
    if (len >= 3u) {
        const char *e3 = name + len - 3u;
        if (tolower((unsigned char)e3[0]) == '.' &&
            tolower((unsigned char)e3[1]) == 'c' &&
            tolower((unsigned char)e3[2]) == 'g') {
            return true;
        }
    }
    if (len >= 4u) {
        const char *e4 = name + len - 4u;
        if (tolower((unsigned char)e4[0]) == '.' &&
            (tolower((unsigned char)e4[1]) == 'v' || tolower((unsigned char)e4[1]) == 'f') &&
            tolower((unsigned char)e4[2]) == 'c' &&
            tolower((unsigned char)e4[3]) == 'g') {
            return true;
        }
    }
    return false;
}

static bool joblist_push(JobList *list, const char *rel_path, const char *custom_name, VbakeShaderStage stage) {
    if (!rel_path || strlen(rel_path) >= sizeof(list->items[0].rel_path)) {
        return false;
    }
    if (custom_name && strlen(custom_name) >= sizeof(list->items[0].name)) {
        return false;
    }
    if (list->count == list->capacity) {
        size_t next = (list->capacity == 0u) ? 32u : (list->capacity * 2u);
        ShaderJob *grown = (ShaderJob *)realloc(list->items, next * sizeof(ShaderJob));
        if (!grown) return false;
        list->items = grown;
        list->capacity = next;
    }
    ShaderJob *job = &list->items[list->count++];
    memset(job, 0, sizeof(*job));
    memcpy(job->rel_path, rel_path, strlen(rel_path) + 1u);
    if (custom_name && custom_name[0] != '\0') {
        memcpy(job->name, custom_name, strlen(custom_name) + 1u);
    } else {
        vgxb_shader_stem(rel_path, job->name, sizeof(job->name));
    }
    job->stage = stage;
    return true;
}

static void scan_dir_recursive(JobList *list, const char *base_dir, const char *rel_prefix, int depth) {
    if (depth > 8) return;
    char full_dir[512];
    int dn;
    if (rel_prefix && rel_prefix[0] != '\0') {
        dn = snprintf(full_dir, sizeof(full_dir), "%s/%s", base_dir, rel_prefix);
    } else {
        dn = snprintf(full_dir, sizeof(full_dir), "%s", base_dir);
    }
    if (dn < 0 || (size_t)dn >= sizeof(full_dir)) return;

    SceUID dfd = sceIoDopen(full_dir);
    if (dfd < 0) return;

    SceIoDirent ent;
    memset(&ent, 0, sizeof(ent));
    while (sceIoDread(dfd, &ent) > 0) {
        if (strcmp(ent.d_name, ".") == 0 || strcmp(ent.d_name, "..") == 0) {
            memset(&ent, 0, sizeof(ent));
            continue;
        }
        char next_rel[512];
        int rn;
        if (rel_prefix && rel_prefix[0] != '\0') {
            rn = snprintf(next_rel, sizeof(next_rel), "%s/%s", rel_prefix, ent.d_name);
        } else {
            rn = snprintf(next_rel, sizeof(next_rel), "%s", ent.d_name);
        }

        if (rn > 0 && (size_t)rn < sizeof(next_rel)) {
            if (SCE_S_ISDIR(ent.d_stat.st_mode)) {
                scan_dir_recursive(list, base_dir, next_rel, depth + 1);
            } else if (has_cg_ext(ent.d_name)) {
                joblist_push(list, next_rel, NULL, VBAKE_STAGE_UNKNOWN);
            }
        }
        memset(&ent, 0, sizeof(ent));
    }
    sceIoDclose(dfd);
}

static int cmp_shader_job(const void *a, const void *b) {
    const ShaderJob *ja = (const ShaderJob *)a;
    const ShaderJob *jb = (const ShaderJob *)b;
    return strcmp(ja->rel_path, jb->rel_path);
}

static VbakeShaderStage parse_stage_token(const char *tok) {
    if (!tok || tok[0] == '\0') return VBAKE_STAGE_UNKNOWN;
    if (strcmp(tok, "vert") == 0 || strcmp(tok, "vertex") == 0 ||
        strcmp(tok, "v") == 0 || strcmp(tok, "vp") == 0) {
        return VBAKE_STAGE_VERTEX;
    }
    if (strcmp(tok, "frag") == 0 || strcmp(tok, "fragment") == 0 ||
        strcmp(tok, "f") == 0 || strcmp(tok, "fp") == 0) {
        return VBAKE_STAGE_FRAGMENT;
    }
    return VBAKE_STAGE_UNKNOWN;
}

static bool load_manifest(JobList *list, const char *manifest_path) {
    FILE *fp = fopen(manifest_path, "rb");
    if (!fp) return false;

    char line[512];
    while (fgets(line, (int)sizeof(line), fp) != NULL) {
        char *p = line;
        while (*p && isspace((unsigned char)*p)) p++;
        if (*p == '\0' || *p == '#' || *p == ';') continue;

        /* Strip trailing whitespace / CR / LF */
        size_t len = strlen(p);
        while (len > 0u && isspace((unsigned char)p[len - 1u])) {
            p[--len] = '\0';
        }
        if (len == 0u) continue;

        char tok_path[256] = {0};
        char tok_stage[64] = {0};
        char tok_name[256] = {0};
        int n = sscanf(p, "%255s %63s %255s", tok_path, tok_stage, tok_name);
        if (n >= 1) {
            VbakeShaderStage stg = (n >= 2) ? parse_stage_token(tok_stage) : VBAKE_STAGE_UNKNOWN;
            const char *cname = (n >= 3) ? tok_name : NULL;
            joblist_push(list, tok_path, cname, stg);
        }
    }
    fclose(fp);
    return true;
}

static char *read_text_file(const char *path, size_t *out_len) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return NULL; }
    long sz = ftell(fp);
    if (sz <= 0 || fseek(fp, 0, SEEK_SET) != 0) { fclose(fp); return NULL; }

    char *buf = (char *)malloc((size_t)sz + 1u);
    if (!buf) { fclose(fp); return NULL; }
    size_t got = fread(buf, 1, (size_t)sz, fp);
    fclose(fp);
    if (got != (size_t)sz) {
        free(buf);
        return NULL;
    }
    buf[got] = '\0';
    if (out_len) *out_len = got;
    return buf;
}

static bool write_binary_file(const char *path, const void *data, size_t size) {
    /* Ensure parent directory exists for nested shader stems */
    const char *slash = strrchr(path, '/');
    if (slash && slash > path) {
        char parent[512];
        size_t plen = (size_t)(slash - path);
        if (plen < sizeof(parent)) {
            memcpy(parent, path, plen);
            parent[plen] = '\0';
            mkdir_p(parent);
        }
    }
    FILE *fp = fopen(path, "wb");
    if (!fp) return false;
    size_t w = fwrite(data, 1, size, fp);
    int rc = fclose(fp);
    return (w == size && rc == 0);
}

/* =========================================================================
 * Shader Compilation Pipeline
 * ========================================================================= */

static bool init_vitashark(void) {
    shark_install_log_cb(shark_log_callback);
    shark_set_warnings_level(SHARK_WARN_LOW);

    static const char *const kPaths[] = {
        "ur0:data/libshacccg.suprx",
        NULL,
        "ux0:data/libshacccg.suprx"
    };

    for (size_t i = 0; i < sizeof(kPaths) / sizeof(kPaths[0]); ++i) {
        const char *label = kPaths[i] ? kPaths[i] : "<default ur0:/data/libshacccg.suprx>";
        int rc = shark_init(kPaths[i]);
        if (rc >= 0) {
            log_line(COL_GREEN, "vitaShaRK initialized (%s)", label);
            return true;
        }
        log_line(COL_DIM, "  shark_init(%s) -> 0x%08X", label, (unsigned int)rc);
    }

    for (size_t i = 0; i < sizeof(kPaths) / sizeof(kPaths[0]); ++i) {
        const char *label = kPaths[i] ? kPaths[i] : "<default ur0:/data/libshacccg.suprx>";
        int rc = shark_init_simple(kPaths[i]);
        if (rc >= 0) {
            log_line(COL_YELLOW, "vitaShaRK initialized in simple mode (%s)", label);
            return true;
        }
    }

    log_line(COL_RED, "ERROR: Failed to initialize vitaShaRK / libshacccg.suprx!");
    log_line(COL_YELLOW, "Install libshacccg.suprx to ur0:data/libshacccg.suprx (or ux0:data/) and retry.");
    return false;
}

static bool compile_and_store_one(VgxbWriter *writer,
                                  const char *name,
                                  const char *src,
                                  size_t src_len,
                                  VbakeShaderStage stage,
                                  bool is_opaque_variant) {
    shark_type stype = (stage == VBAKE_STAGE_FRAGMENT) ? SHARK_FRAGMENT_SHADER : SHARK_VERTEX_SHADER;
    const char *stg_tag = (stage == VBAKE_STAGE_FRAGMENT) ? "frag" : "vert";
    uint32_t sz = (uint32_t)src_len;

    g_shark_err_count = 0u;
    SceUInt64 t0 = sceKernelGetProcessTimeWide();
    SceGxmProgram *prog = shark_compile_shader_extended(
        src,
        &sz,
        stype,
        SHARK_OPT_FAST,
        SHARK_ENABLE,  /* use_fastmath */
        SHARK_DISABLE, /* use_fastprecision (preserve FP32 where declared) */
        SHARK_ENABLE   /* use_fastint */
    );
    SceUInt64 t1 = sceKernelGetProcessTimeWide();
    uint32_t ms = (uint32_t)((t1 - t0) / 1000ULL);

    if (!prog || sz == 0u) {
        shark_clear_output();
        log_line(COL_RED, "[FAIL] %-34s  (%s)  %4u ms", name, stg_tag, (unsigned int)ms);
        return false;
    }

    bool gxp_magic_ok = (sz >= 4u && memcmp(prog, "GXP\0", 4) == 0);
    char gxp_path[512];
    snprintf(gxp_path, sizeof(gxp_path), "%s/%s.gxp", DIR_OUT_GXP, name);
    bool wrote_gxp = write_binary_file(gxp_path, prog, (size_t)sz);

    VbakeResult add_rc = vgxb_writer_add(writer, name, prog, (size_t)sz, stage, 0u);
    shark_clear_output();

    if (add_rc != VBAKE_OK) {
        log_line(COL_RED, "[FAIL] %-34s  (%s)  vgxb_writer_add err=%d", name, stg_tag, (int)add_rc);
        return false;
    }

    uint32_t row_col = is_opaque_variant ? COL_YELLOW : COL_GREEN;
    const char *tag  = is_opaque_variant ? "[OPAQ]" : "[OK]  ";
    log_line(row_col, "%s %-34s  (%s)  %6u B  %4u ms%s%s",
             tag, name, stg_tag, (unsigned int)sz, (unsigned int)ms,
             gxp_magic_ok ? "" : " [WARN:!GXP]",
             wrote_gxp ? "" : " [WARN:no-gxp-file]");
    return true;
}

static void wait_for_exit(void) {
    if (file_exists(PATH_AUTOEX)) {
        log_line(COL_DIM, "auto_exit marker detected; exiting...");
        sceKernelDelayThread(300 * 1000);
        return;
    }

    log_line(COL_CYAN, "Press CROSS (X) or START to exit.");

    SceCtrlData pad;
    memset(&pad, 0, sizeof(pad));
    sceCtrlPeekBufferPositive(0, &pad, 1);
    uint32_t prev_buttons = pad.buttons;

    for (;;) {
        sceDisplayWaitVblankStart();
        sceCtrlPeekBufferPositive(0, &pad, 1);
        uint32_t pressed = pad.buttons & ~prev_buttons;
        prev_buttons = pad.buttons;
        if ((pressed & (SCE_CTRL_CROSS | SCE_CTRL_START)) != 0u) {
            break;
        }
    }
}

int main(void) {
    console_init();

    mkdir_p(DIR_ROOT);
    mkdir_p(DIR_IN);
    mkdir_p(DIR_OUT);
    mkdir_p(DIR_OUT_GXP);

    g_log_fp = fopen(PATH_LOG, "w");
    log_line(COL_CYAN, "Input dir : %s", DIR_IN);
    log_line(COL_CYAN, "Output    : %s  (+ %s/)", PATH_BANK, DIR_OUT_GXP);

    JobList jobs = { NULL, 0u, 0u };
    if (file_exists(PATH_MANIF)) {
        log_line(COL_DIM, "Loading shader manifest: %s", PATH_MANIF);
        load_manifest(&jobs, PATH_MANIF);
    } else {
        log_line(COL_DIM, "Scanning %s for .cg/.vcg/.fcg shaders...", DIR_IN);
        scan_dir_recursive(&jobs, DIR_IN, "", 0);
        if (jobs.count > 1u) {
            qsort(jobs.items, jobs.count, sizeof(ShaderJob), cmp_shader_job);
        }
    }

    if (jobs.count == 0u) {
        log_line(COL_YELLOW, "No .cg shaders found in %s.", DIR_IN);
        log_line(COL_WHITE, "Place *_v.cg / *_f.cg files in %s and relaunch.", DIR_IN);
        free(jobs.items);
        wait_for_exit();
        console_shutdown();
        sceKernelExitProcess(0);
        return 0;
    }

    log_line(COL_WHITE, "Discovered %u shader input(s).", (unsigned int)jobs.count);

    bool shark_ok = init_vitashark();
    if (!shark_ok) {
        free(jobs.items);
        wait_for_exit();
        console_shutdown();
        sceKernelExitProcess(1);
        return 1;
    }

    VgxbWriter *writer = vgxb_writer_create(0u);
    if (!writer) {
        log_line(COL_RED, "ERROR: Out of memory creating VGXB writer.");
        shark_end();
        free(jobs.items);
        wait_for_exit();
        console_shutdown();
        sceKernelExitProcess(1);
        return 1;
    }

    SceUInt64 total_t0 = sceKernelGetProcessTimeWide();
    uint32_t ok_count = 0u;
    uint32_t opaque_count = 0u;
    uint32_t fail_count = 0u;

    for (size_t i = 0; i < jobs.count; ++i) {
        const ShaderJob *job = &jobs.items[i];
        char in_path[512];
        snprintf(in_path, sizeof(in_path), "%s/%s", DIR_IN, job->rel_path);

        size_t src_len = 0u;
        char *src = read_text_file(in_path, &src_len);
        if (!src) {
            log_line(COL_RED, "[FAIL] %-34s  (read error: %s)", job->name, job->rel_path);
            fail_count++;
            continue;
        }

        VbakeShaderStage stage = job->stage;
        if (stage == VBAKE_STAGE_UNKNOWN) {
            stage = vgxb_detect_shader_stage(job->rel_path, src);
        }

        if (compile_and_store_one(writer, job->name, src, src_len, stage, false)) {
            ok_count++;
        } else {
            fail_count++;
        }

        if (stage == VBAKE_STAGE_FRAGMENT) {
            char *opaque_src = vgxb_generate_opaque_variant(src);
            if (opaque_src) {
                char opaque_name[280];
                snprintf(opaque_name, sizeof(opaque_name), "%s_opaque", job->name);
                if (compile_and_store_one(writer, opaque_name, opaque_src,
                                          strlen(opaque_src), stage, true)) {
                    opaque_count++;
                } else {
                    fail_count++;
                }
                free(opaque_src);
            }
        }

        free(src);
    }

    SceUInt64 total_t1 = sceKernelGetProcessTimeWide();
    uint32_t total_ms = (uint32_t)((total_t1 - total_t0) / 1000ULL);

    log_line(COL_DIM, "----------------------------------------------------------------");

    if (vgxb_writer_count(writer) > 0u) {
        VbakeResult wr = vgxb_writer_write_file(writer, PATH_BANK);
        if (wr == VBAKE_OK) {
            SceIoStat st;
            uint32_t bank_bytes = (sceIoGetstat(PATH_BANK, &st) >= 0) ? (uint32_t)st.st_size : 0u;
            log_line(COL_GREEN, "Wrote %s (%u entries, %u bytes)",
                     PATH_BANK, (unsigned int)vgxb_writer_count(writer), (unsigned int)bank_bytes);

            /* On-device self-verification via VitaBakeRT */
            VbakeShaderBank *verify = vbake_sbank_open_file(PATH_BANK);
            if (verify && vbake_sbank_count(verify) == vgxb_writer_count(writer)) {
                log_line(COL_GREEN, "Self-check PASSED: VitaBakeRT opened %u entries cleanly.",
                         (unsigned int)vbake_sbank_count(verify));
            } else {
                log_line(COL_RED, "Self-check FAILED: VitaBakeRT could not validate %s!", PATH_BANK);
                fail_count++;
            }
            if (verify) vbake_sbank_close(verify);
        } else {
            log_line(COL_RED, "ERROR: Failed writing %s (err=%d)", PATH_BANK, (int)wr);
            fail_count++;
        }
    } else {
        log_line(COL_RED, "No shaders compiled; skipped writing %s.", PATH_BANK);
    }

    log_line((fail_count == 0u) ? COL_GREEN : COL_YELLOW,
             "DONE: inputs=%u  compiled=%u  opaque=%u  failed=%u  elapsed=%u ms",
             (unsigned int)jobs.count,
             (unsigned int)ok_count,
             (unsigned int)opaque_count,
             (unsigned int)fail_count,
             (unsigned int)total_ms);

    vgxb_writer_destroy(writer);
    shark_end();
    free(jobs.items);

    wait_for_exit();
    console_shutdown();
    sceKernelExitProcess(0);
    return 0;
}
