/* Shared GX state between the API layer (hle_gx.c), texture decoding
 * (gx_tex.c) and the GL backend (gx_gl.c). */
#pragma once
#include "runtime.h"

enum { GXA_PNMTXIDX = 0, GXA_TEX0MTXIDX = 1, GXA_POS = 9, GXA_NRM = 10, GXA_CLR0 = 11, GXA_CLR1 = 12,
       GXA_TEX0 = 13, GXA_NBT = 25, GXA_MAX = 26 };

typedef struct GxTevStage {
    u8 ca, cb, cc, cd, cop, cbias, cscale, cclamp, cout;
    u8 aa, ab, ac, ad, aop, abias, ascale, aclamp, aout;
    u8 coord, map, chan; /* 0xFF = none */
    u8 ras_swap, tex_swap;
} GxTevStage;

typedef struct GxTexBind {
    u32 image;      /* guest address of texel data */
    u16 w, h;
    u8 fmt, wrap_s, wrap_t, min_filt, mag_filt;
    const u8 *tlut; /* host copy of the palette (big-endian u16 entries), CI formats only */
    u8 tlut_fmt;
    u16 tlut_n;
    u8 is_ci, tlut_name; /* colour-indexed: palette is looked up by name at draw time */
} GxTexBind;

typedef struct GxState {
    /* TEV */
    u8 num_tev;
    GxTevStage tev[16];
    u8 swap[4][4];
    u8 acomp0, aref0, aop, acomp1, aref1;
    /* pixel */
    u8 blend_type, blend_src, blend_dst;
    u8 z_enable, z_func, z_update;
    u8 color_update, alpha_update;
    u8 cull;
    /* fog */
    u8 fog_type;
    float fog_start, fog_end, fog_near, fog_far, fog_color[4];
    /* raster */
    float vp[6];       /* left, top, width, height, near, far */
    u32 scissor[4];    /* left, top, width, height */
    s32 scissor_off[2]; /* GXSetScissorBoxOffset: screen position = EFB position + offset */
    u16 efb_w, efb_h;
    u8 ortho; /* current projection is orthographic (2D) */
    /* textures */
    GxTexBind tex[8];
} GxState;

/* What the backend draws: transformed, lit vertices. */
#define GX_OUT_TEXCOORDS 4
typedef struct GxOutVtx {
    float pos[4]; /* GL clip space */
    float c0[4], c1[4];
    float tc[GX_OUT_TEXCOORDS][2];
    float fog_z; /* eye-space depth, for fog */
} GxOutVtx;

/* gx_thread.c: what hle_gx.c calls.  With the render thread (the default; renderthread=0 in
 * psorecomp.cfg turns it off) these queue the work for that thread; otherwise they call the
 * gxr_* functions of gx_gl.c directly. */
void gxgl_init(void);
int gxgl_threaded(void);
void gxgl_free_later(void *p); /* free once the render thread has done every draw queued so far */
/* gxgl_draw without a copy: 0 when there is no render thread (use gxgl_draw); otherwise *v and *idx
 * point at room in the queue for nv vertices and up to nidx indices, queued by gxgl_draw_end. */
int gxgl_draw_begin(const struct GxState *st, int nv, int nidx, struct GxOutVtx **v, u16 **idx,
                    size_t extra, void **extra_p);
/* seq: the vertex job filling this draw's vertices (gxgl_vjob_submit), 0 if they are already there */
void gxgl_draw_end(int gl_mode, int nidx, u64 seq);

/* The vertex worker (gx_thread.c; vtxworker=0 in psorecomp.cfg turns it off): a thread of its own
 * that decodes, transforms and lights the vertices of queued draws, so the game thread only copies
 * them.  hle_gx.c builds a job whose inputs and output all live in the draw's queue slot; the render
 * thread waits for the job before drawing. */
typedef struct GxVJob {
    struct GxOutVtx *out;
    const void *ctx; /* hle_gx.c XfCtx */
    const u8 *raw;   /* the vertex data as GX reads it */
    int count;
} GxVJob;
void gxv_run(const GxVJob *j);           /* hle_gx.c: does the work, on whichever thread calls it */
int gxgl_vjob_on(void);
u64 gxgl_vjob_next_seq(void);            /* the number the next submitted job gets */
void gxgl_vjob_submit(const GxVJob *j);
void gxgl_vjob_wait(u64 seq);            /* until that job (and every one before it) is done; 0: none */
void gxgl_vjob_wait_all(void);
void gxgl_draw(const GxState *st, int gl_mode, const GxOutVtx *v, int nv, const u16 *idx, int nidx);
void gxgl_present(const GxState *st, int clear, const float clear_color[4]);
void gxgl_present_xfb(u32 addr, int w, int h);
void gxgl_copy_tex(const GxState *st, u32 dest, int src[4], int dw, int dh, int clear, const float clear_color[4]);
void gxgl_invalidate_textures(void);
float gxgl_widen(void); /* > 1 in widescreen mode: window aspect / (4:3) (gx_gl.c; safe on any thread) */

/* gx_gl.c: the GL backend itself.  Only ever called on the thread that owns the GL context. */
void gxr_init(void);
void gxr_draw(const GxState *st, int gl_mode, const GxOutVtx *v, int nv, const u16 *idx, int nidx); /* may modify v */
void gxr_present(const GxState *st, int clear, const float clear_color[4]);
void gxr_present_xfb(const u8 *yuv, int w, int h);
void gxr_copy_tex(const GxState *st, u32 dest, int src[4], int dw, int dh, int clear, const float clear_color[4]);
void gxr_invalidate_textures(void);

/* gx_tex.c: returns malloc'd RGBA8 (w*h*4), or NULL for unknown formats */
u8 *gx_decode_texture(const GxTexBind *t);
u32 gx_texture_bytes(int w, int h, int fmt);
