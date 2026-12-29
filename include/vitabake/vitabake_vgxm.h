/* SPDX-License-Identifier: MIT */
/*
 * Optional header-only bridge between VitaBake (.vgxb / .vgxt) and VitaGXM.
 * Include <vitagxm/vitagxm.h> before this header.
 */
#ifndef VITABAKE_VGXM_H
#define VITABAKE_VGXM_H

#include "vitabake_gxm.h"

#if defined(__vita__) && defined(VITAGXM_H)

#ifdef __cplusplus
extern "C" {
#endif

/** Load a shader from a VitaBake .vgxb bank directly into a VitaGXM VgxmShader*. */
static inline VgxmShader *vbake_vgxm_get_shader(const VbakeShaderBank *bank,
                                                const char *name,
                                                VgxmShaderStage stage) {
    VbakeShaderView view;
    if (vbake_sbank_find_name(bank, name, &view) != VBAKE_OK) return NULL;
    return vgxm_shader_from_gxp(view.gxp_data, view.gxp_size, stage);
}

/** Load a shader by 64-bit hash (e.g. harvested runtime shader) into a VitaGXM VgxmShader*. */
static inline VgxmShader *vbake_vgxm_get_shader_hash(const VbakeShaderBank *bank,
                                                     uint64_t hash,
                                                     VgxmShaderStage stage) {
    VbakeShaderView view;
    if (vbake_sbank_find_hash(bank, hash, &view) != VBAKE_OK) return NULL;
    return vgxm_shader_from_gxp(view.gxp_data, view.gxp_size, stage);
}

/** Map VbakeTexFormat to VgxmTextureFormat (returns false for PVRTII2/4 unsupported by enum). */
static inline bool vbake_to_vgxm_tex_format(VbakeTexFormat fmt, VgxmTextureFormat *out_fmt) {
    if (!out_fmt) return false;
    switch (fmt) {
    case VBAKE_TEX_RGBA8:    *out_fmt = VGXM_TEX_RGBA8;    return true;
    case VBAKE_TEX_RGB565:   *out_fmt = VGXM_TEX_RGB565;   return true;
    case VBAKE_TEX_RGBA4444: *out_fmt = VGXM_TEX_RGBA4444; return true;
    case VBAKE_TEX_RGBA5551: *out_fmt = VGXM_TEX_RGBA5551; return true;
    case VBAKE_TEX_U8:       *out_fmt = VGXM_TEX_U8;       return true;
    case VBAKE_TEX_L8A8:     *out_fmt = VGXM_TEX_L8A8;     return true;
    case VBAKE_TEX_DXT1:     *out_fmt = VGXM_TEX_DXT1;     return true;
    case VBAKE_TEX_DXT3:     *out_fmt = VGXM_TEX_DXT3;     return true;
    case VBAKE_TEX_DXT5:     *out_fmt = VGXM_TEX_DXT5;     return true;
    case VBAKE_TEX_PVRT2:    *out_fmt = VGXM_TEX_PVRT2;    return true;
    case VBAKE_TEX_PVRT4:    *out_fmt = VGXM_TEX_PVRT4;    return true;
    case VBAKE_TEX_P4_RGBA:  *out_fmt = VGXM_TEX_P4_RGBA;  return true;
    case VBAKE_TEX_P8_RGBA:  *out_fmt = VGXM_TEX_P8_RGBA;  return true;
    default: return false;
    }
}

#ifdef __cplusplus
}
#endif

#endif /* __vita__ && VITAGXM_H */
#endif /* VITABAKE_VGXM_H */
