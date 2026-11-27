/* GX: native replacements for the graphics API.
 *
 * State calls update a native GxState.  Vertex data arrives through the
 * write-gather pipe (rt_gx_fifo_write) after GXBegin, or inside display
 * lists.  Transform, lighting and texture-coordinate generation run on the
 * CPU; the backend (gx_gl.c) rasterises with a shader generated from the
 * TEV configuration.
 */
#include "gx.h"
#include "gl_api.h"
#include "prof.h"

#include <stdio.h>
#include <stdlib.h>

#define FARG(n) ((float)s->f[1 + (n)].d)
#define HLE_NOP(name) HLE_FUNC(name) { (void)s; }

static GxState g;

/* ---- vertex description ------------------------------------------------ */
static u8 g_vcd[GXA_MAX];
static struct { u8 cnt, type, frac; } g_vat[8][GXA_MAX];
static u32 g_arr_base[GXA_MAX];
static u8 g_arr_stride[GXA_MAX];

/* State generations: each setter bumps the one its state belongs to, so per-draw work (the vertex
 * size and decoding plan, the lighting snapshot) is redone only when something it reads changed. */
static u32 g_vtx_gen = 1;  /* vertex description, formats, arrays */
static u32 g_lit_gen = 1;  /* channels, material/ambient colours, lights */
static u32 g_tg_gen = 1;   /* texture coordinate generation */
static u32 g_mtx_gen = 1;  /* matrix memory */

/* ---- transform state --------------------------------------------------- */
static float g_xf[256 + 16]; /* position/texture matrix memory, rows of 4 */
static float g_nrm[96 + 9];  /* normal matrices, 3x3 at id*3 */
static float g_proj[16];
static u32 g_proj_type;
static u32 g_cur_mtx;

typedef struct { u8 func, src, normalize; u32 mtx; } TexGen;
static TexGen g_texgen[8];
static u8 g_num_texgens, g_num_chans;

typedef struct { u8 enable, amb_src, mat_src, mask, diff, attn; } Chan;
static Chan g_chan[4]; /* color0, color1, alpha0, alpha1 */
static float g_amb[2][4], g_mat[2][4];
/* cattn: the spot/distance attenuation when it does not depend on the vertex (a1 = a2 = k1 = k2 = 0),
 * worked out when the light is loaded; has_cattn says whether it applies */
typedef struct { float color[4], a[3], k[3], pos[3], dir[3], cattn; u8 has_cattn; } Light;
static Light g_light[8];

static float g_clear_color[4];
static int g_copy_src[4], g_copy_dst[2];
static u8 g_copy_mip;
static u32 g_fifo_obj;
static int g_ready;

/* Palettes are copied when loaded, as the hardware copies them into texture memory. */
static struct { u8 *data; u8 fmt; u16 n; } g_tlut[256];

/* ---- helpers ----------------------------------------------------------- */
static void color_from_guest(float out[4], u32 addr) {
    int i;
    for (i = 0; i < 4; i++) out[i] = RD8(addr + (u32)i) / 255.0f;
}

static void ensure_ready(void) {
    if (g_ready) return;
    g_ready = 1;
    if (!rt_gl_init(640, 480)) rt_fatal(g_cur_cpu, "cannot create the GL window");
    gxgl_init();
}

static void reset_state(void) {
    int i;
    memset(&g, 0, sizeof g);
    g.num_tev = 1;
    for (i = 0; i < 16; i++) {
        GxTevStage *t = &g.tev[i];
        t->ca = t->cb = t->cc = 15; t->cd = 10; /* pass rasterised colour */
        t->aa = t->ab = t->ac = 7; t->ad = 5;
        t->cclamp = t->aclamp = 1;
        t->coord = t->map = 0xFF;
        t->chan = 4;
    }
    for (i = 0; i < 4; i++) { g.swap[i][0] = 0; g.swap[i][1] = 1; g.swap[i][2] = 2; g.swap[i][3] = 3; }
    g.acomp0 = g.acomp1 = 7;
    g.z_enable = 1; g.z_func = 3; g.z_update = 1;
    g.color_update = g.alpha_update = 1;
    g.cull = 2;
    g.efb_w = 640; g.efb_h = 480;
    g.vp[2] = 640; g.vp[3] = 480; g.vp[5] = 1;
    g.scissor[2] = 640; g.scissor[3] = 480;
    memset(g_xf, 0, sizeof g_xf);
    for (i = 0; i <= 60; i += 3) { g_xf[i * 4 + 0] = 1; g_xf[i * 4 + 5] = 1; g_xf[i * 4 + 10] = 1; }
    for (i = 0; i < 32; i++) { g_nrm[i * 3 + 0] = 1; g_nrm[i * 3 + 4] = 1; g_nrm[i * 3 + 8] = 1; }
    for (i = 0; i < 8; i++) { g_texgen[i].func = 1; g_texgen[i].src = (u8)(4 + i); g_texgen[i].mtx = 60; }
    for (i = 0; i < 2; i++) { g_mat[i][0] = g_mat[i][1] = g_mat[i][2] = g_mat[i][3] = 1; }
    for (i = 0; i < 4; i++) { g_chan[i].mat_src = 1; }
    g_num_chans = 1;
    g_proj[0] = g_proj[5] = g_proj[10] = g_proj[15] = 1;
    g_vtx_gen++; g_lit_gen++; g_tg_gen++; g_mtx_gen++;
}

/* ---- vertex decoding --------------------------------------------------- */
typedef struct VtxIn {
    float pos[3], nrm[3], col[2][4], tc[8][2];
    u8 pnidx, has_nrm, has_col[2];
} VtxIn;

static int comp_size(int type) { return type == 4 ? 4 : (type >= 2 ? 2 : 1); }
static int color_size(int type) {
    static const u8 sz[6] = { 2, 3, 4, 2, 3, 4 };
    return type < 6 ? sz[type] : 4;
}
static int attr_ncomp(int attr, int cnt) {
    if (attr == GXA_POS) return cnt ? 3 : 2;
    if (attr == GXA_NRM) return cnt ? 9 : 3;
    return cnt ? 2 : 1; /* texcoords */
}

static int vertex_size_calc(int fmt);
static int vertex_size(int fmt) {
    static u32 gen[8];
    static int size[8];
    fmt &= 7;
    if (gen[fmt] != g_vtx_gen) {
        size[fmt] = vertex_size_calc(fmt);
        gen[fmt] = g_vtx_gen;
    }
    return size[fmt];
}
static int vertex_size_calc(int fmt) {
    int a, n = 0;
    for (a = 0; a < GXA_MAX; a++) {
        int t = g_vcd[a];
        if (!t) continue;
        if (a < GXA_POS) n += 1;
        else if (t == 2) n += 1;
        else if (t == 3) n += 2;
        else if (a == GXA_CLR0 || a == GXA_CLR1) n += color_size(g_vat[fmt][a].type);
        else n += attr_ncomp(a, g_vat[fmt][a].cnt) * comp_size(g_vat[fmt][a].type);
    }
    return n;
}

static float read_comp(const u8 *p, int type, int frac) {
    switch (type) {
    case 0: return (float)p[0] / (float)(1 << frac);
    case 1: return (float)(s8)p[0] / (float)(1 << frac);
    case 2: return (float)(u16)((p[0] << 8) | p[1]) / (float)(1 << frac);
    case 3: return (float)(s16)((p[0] << 8) | p[1]) / (float)(1 << frac);
    default: {
        u32 v = ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
        float f;
        memcpy(&f, &v, 4);
        return f;
    }
    }
}

static void read_color(const u8 *p, int type, float out[4]) {
    u32 r, gg, b, a = 255, v;
    switch (type) {
    case 0: v = (u32)(p[0] << 8) | p[1]; r = ((v >> 11) & 31) * 255 / 31; gg = ((v >> 5) & 63) * 255 / 63; b = (v & 31) * 255 / 31; break;
    case 1: case 2: r = p[0]; gg = p[1]; b = p[2]; break;
    case 3: r = (p[0] >> 4) * 17; gg = (p[0] & 15) * 17; b = (p[1] >> 4) * 17; a = (p[1] & 15) * 17; break;
    case 4: v = ((u32)p[0] << 16) | ((u32)p[1] << 8) | p[2];
        r = ((v >> 18) & 63) * 255 / 63; gg = ((v >> 12) & 63) * 255 / 63; b = ((v >> 6) & 63) * 255 / 63; a = (v & 63) * 255 / 63; break;
    default: r = p[0]; gg = p[1]; b = p[2]; a = p[3]; break;
    }
    {   /* the same values as x / 255.0f, without four divisions per colour */
        static float unit[256];
        if (unit[255] == 0) {
            int i;
            for (i = 0; i < 256; i++) unit[i] = (float)i / 255.0f;
        }
        out[0] = unit[r & 255]; out[1] = unit[gg & 255]; out[2] = unit[b & 255]; out[3] = unit[a & 255];
    }
}

/* Decode one vertex at p; returns bytes consumed. */
static int decode_vertex(const u8 *p, int fmt, VtxIn *v) {
    const u8 *start = p;
    int a, i;
    memset(v, 0, sizeof *v);
    v->pnidx = (u8)g_cur_mtx;
    v->col[0][0] = v->col[0][1] = v->col[0][2] = v->col[0][3] = 1;
    v->col[1][0] = v->col[1][1] = v->col[1][2] = v->col[1][3] = 1;
    for (a = 0; a < GXA_MAX; a++) {
        int t = g_vcd[a], type = g_vat[fmt][a].type, cnt = g_vat[fmt][a].cnt, frac = g_vat[fmt][a].frac;
        const u8 *src;
        if (!t) continue;
        if (a < GXA_POS) {
            if (a == GXA_PNMTXIDX) v->pnidx = *p;
            p++;
            continue;
        }
        if (t == 1) {
            src = p;
            if (a == GXA_CLR0 || a == GXA_CLR1) p += color_size(type);
            else p += attr_ncomp(a, cnt) * comp_size(type);
        } else {
            u32 idx = t == 2 ? p[0] : (u32)((p[0] << 8) | p[1]);
            p += t == 2 ? 1 : 2;
            src = (const u8 *)GUEST_PTR(g_arr_base[a] + idx * g_arr_stride[a]);
        }
        if (a == GXA_POS) {
            int n = cnt ? 3 : 2;
            for (i = 0; i < n; i++) v->pos[i] = read_comp(src + i * comp_size(type), type, type == 4 ? 0 : frac);
        } else if (a == GXA_NRM) {
            int nf = type == 1 ? 6 : type == 3 ? 14 : 0;
            for (i = 0; i < 3; i++) v->nrm[i] = read_comp(src + i * comp_size(type), type, nf);
            v->has_nrm = 1;
        } else if (a == GXA_CLR0 || a == GXA_CLR1) {
            read_color(src, type, v->col[a - GXA_CLR0]);
            if (!cnt && type != 3 && type != 4 && type != 5) v->col[a - GXA_CLR0][3] = 1;
            v->has_col[a - GXA_CLR0] = 1;
        } else if (a >= GXA_TEX0 && a < GXA_TEX0 + 8) {
            int n = cnt ? 2 : 1;
            for (i = 0; i < n; i++) v->tc[a - GXA_TEX0][i] = read_comp(src + i * comp_size(type), type, type == 4 ? 0 : frac);
        }
    }
    return (int)(p - start);
}

/* ---- per-primitive decoding plan ------------------------------------------
 * decode_vertex walks every possible attribute and re-derives sizes and scales for each vertex.  For
 * a whole primitive those are constant, so they are worked out once here and the per-vertex loop only
 * touches the attributes that are present (same results as decode_vertex). */
typedef struct {
    u8 attr, t, type, cnt, size, skip;
    float scale;
    u32 base, stride;
} PlanItem;
static PlanItem g_plan[GXA_MAX];
static int g_plan_n, g_need_nrm, g_plan_vsize, g_plan_pnidx;


/* ---- what one draw's vertex work needs ---------------------------------------------------------
 * With the vertex worker (gx_thread.c) a draw's vertices are decoded, transformed and lit on another
 * thread, after the game has moved on and changed the state.  So each draw takes a snapshot: XfCtx
 * goes into the draw's queue slot, with the current matrix, projection and texgen matrices copied;
 * the lighting (larger, and rarely changed) and, only when vertices carry their own matrix index,
 * the whole matrix memory are shared snapshots from small pools, reused once the worker is past
 * every job that used them. */
typedef struct LightCtx {
    Chan chan[4];
    float amb[2][4], mat[2][4];
    Light light[8];
    u8 num_chans;
} LightCtx;
typedef struct MtxCtx { float xf[256 + 16], nrm[96 + 9]; } MtxCtx;
typedef struct XfCtx {
    const LightCtx *lt;
    const MtxCtx *mx;  /* NULL unless vertices carry a matrix index */
    float pm[12], nm[9], proj[16];
    float tm[GX_OUT_TEXCOORDS][12];
    TexGen tg[GX_OUT_TEXCOORDS];
    u8 cur_mtx, num_texgens, need_nrm, pad;
    int plan_n, vsize;
    PlanItem plan[GXA_MAX]; /* only plan_n of them are copied */
} XfCtx;

#define LT_SLOTS 64
#define MX_SLOTS 8
static LightCtx g_lt_pool[LT_SLOTS];
static MtxCtx g_mx_pool[MX_SLOTS];
static u64 g_lt_seq[LT_SLOTS], g_mx_seq[MX_SLOTS]; /* the last job that used each */
static int g_lt_cur = -1, g_mx_cur = -1;
static u32 g_lt_gen, g_mx_gen;

static const LightCtx *light_snapshot(u64 seq) {
    if (g_lt_cur < 0 || g_lt_gen != g_lit_gen) {
        int k = (g_lt_cur + 1) % LT_SLOTS;
        LightCtx *l = &g_lt_pool[k];
        gxgl_vjob_wait(g_lt_seq[k]);
        memcpy(l->chan, g_chan, sizeof l->chan);
        memcpy(l->amb, g_amb, sizeof l->amb);
        memcpy(l->mat, g_mat, sizeof l->mat);
        memcpy(l->light, g_light, sizeof l->light);
        l->num_chans = g_num_chans;
        g_lt_cur = k;
        g_lt_gen = g_lit_gen;
    }
    g_lt_seq[g_lt_cur] = seq;
    return &g_lt_pool[g_lt_cur];
}
static const MtxCtx *matrix_snapshot(u64 seq) {
    if (g_mx_cur < 0 || g_mx_gen != g_mtx_gen) {
        int k = (g_mx_cur + 1) % MX_SLOTS;
        gxgl_vjob_wait(g_mx_seq[k]);
        memcpy(g_mx_pool[k].xf, g_xf, sizeof g_xf);
        memcpy(g_mx_pool[k].nrm, g_nrm, sizeof g_nrm);
        g_mx_cur = k;
        g_mx_gen = g_mtx_gen;
    }
    g_mx_seq[g_mx_cur] = seq;
    return &g_mx_pool[g_mx_cur];
}

static void build_plan(int fmt) {
    int a, i;
    u32 need_tc = 0;
    g_plan_vsize = vertex_size(fmt);
    g_plan_pnidx = g_vcd[GXA_PNMTXIDX] != 0;
    /* normals are only needed by lighting and by texture coordinates generated from them */
    g_need_nrm = g_chan[0].enable || g_chan[2].enable || (g_num_chans > 1 && (g_chan[1].enable || g_chan[3].enable));
    for (i = 0; i < g_num_texgens && i < GX_OUT_TEXCOORDS; i++) {
        if (g_texgen[i].src == 1) g_need_nrm = 1;
        if (g_texgen[i].func != 10 && g_texgen[i].src >= 4 && g_texgen[i].src <= 11) need_tc |= 1u << (g_texgen[i].src - 4);
    }
    g_plan_n = 0;

    for (a = 0; a < GXA_MAX; a++) {
        PlanItem *it;
        int t = g_vcd[a], type = g_vat[fmt][a].type, cnt = g_vat[fmt][a].cnt, frac = g_vat[fmt][a].frac;
        if (!t) continue;
        it = &g_plan[g_plan_n++];
        it->attr = (u8)a; it->t = (u8)t; it->type = (u8)type; it->cnt = (u8)cnt;
        it->base = g_arr_base[a];
        it->stride = g_arr_stride[a];
        it->scale = 1.0f;
        if (a < GXA_POS) it->size = 1;
        else if (t == 2) it->size = 1;
        else if (t == 3) it->size = 2;
        else if (a == GXA_CLR0 || a == GXA_CLR1) it->size = (u8)color_size(type);
        else it->size = (u8)(attr_ncomp(a, cnt) * comp_size(type));
        if (a == GXA_NRM) frac = type == 1 ? 6 : type == 3 ? 14 : 0;
        if (type != 4 && a >= GXA_POS && a != GXA_CLR0 && a != GXA_CLR1) it->scale = 1.0f / (float)(1 << frac);
        /* Attributes nothing reads are stepped over without fetching them (an indexed fetch is
         * often a cache miss): transform_vertex reads normals only when g_need_nrm, the second
         * colour only with two channels, and only the texture coordinates a texgen takes as input. */
        it->skip = (a == GXA_NRM && !g_need_nrm) || (a == GXA_CLR1 && g_num_chans < 2) ||
                   (a >= GXA_TEX0 && a < GXA_TEX0 + 8 && !(need_tc >> (a - GXA_TEX0) & 1));

    }
}

static inline float read_scaled(const u8 *p, int type, float scale) {
    switch (type) {
    case 0: return (float)p[0] * scale;
    case 1: return (float)(s8)p[0] * scale;
    case 2: return (float)(u16)((p[0] << 8) | p[1]) * scale;
    case 3: return (float)(s16)((p[0] << 8) | p[1]) * scale;
    default: {
        u32 v = ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
        float f;
        memcpy(&f, &v, 4);
        return f;
    }
    }
}

/* The plan for this format, rebuilt only when the state it depends on has changed (it used to be
 * rebuilt for every primitive, ~3% of the game thread in a busy scene). */
static void plan_update(int fmt) {
    static int last_fmt = -1;
    static u32 last_vtx, last_lit, last_tg;
    if (fmt == last_fmt && last_vtx == g_vtx_gen && last_lit == g_lit_gen && last_tg == g_tg_gen) return;
    build_plan(fmt);
    last_fmt = fmt;
    last_vtx = g_vtx_gen;
    last_lit = g_lit_gen;
    last_tg = g_tg_gen;
}

static void decode_planned(const XfCtx *c, const u8 *p, VtxIn *v) {
    int k, i;
    memset(v, 0, sizeof *v);
    v->pnidx = c->cur_mtx;
    v->col[0][0] = v->col[0][1] = v->col[0][2] = v->col[0][3] = 1;
    v->col[1][0] = v->col[1][1] = v->col[1][2] = v->col[1][3] = 1;
    for (k = 0; k < c->plan_n; k++) {
        const PlanItem *it = &c->plan[k];
        const u8 *src = p;
        int a = it->attr, type = it->type, step = type == 4 ? 4 : (type >= 2 ? 2 : 1);
        if (a < GXA_POS) {
            if (a == GXA_PNMTXIDX) v->pnidx = *p;
            p++;
            continue;
        }
        if (it->skip) {
            p += it->size;
            continue;
        }
        if (it->t != 1) {
            u32 idx = it->t == 2 ? p[0] : (u32)((p[0] << 8) | p[1]);
            src = (const u8 *)GUEST_PTR(it->base + idx * it->stride);
        }
        p += it->size;
        if (a == GXA_POS) {
            v->pos[0] = read_scaled(src, type, it->scale);
            v->pos[1] = read_scaled(src + step, type, it->scale);
            if (it->cnt) v->pos[2] = read_scaled(src + 2 * step, type, it->scale);
        } else if (a == GXA_NRM) {
            for (i = 0; i < 3; i++) v->nrm[i] = read_scaled(src + i * step, type, it->scale);
            v->has_nrm = 1;
        } else if (a == GXA_CLR0 || a == GXA_CLR1) {
            read_color(src, type, v->col[a - GXA_CLR0]);
            if (!it->cnt && type != 3 && type != 4 && type != 5) v->col[a - GXA_CLR0][3] = 1;
            v->has_col[a - GXA_CLR0] = 1;
        } else if (a >= GXA_TEX0 && a < GXA_TEX0 + 8) {
            v->tc[a - GXA_TEX0][0] = read_scaled(src, type, it->scale);
            if (it->cnt) v->tc[a - GXA_TEX0][1] = read_scaled(src + step, type, it->scale);
        }
    }
}

/* ---- transform and lighting ------------------------------------------- */
static void mul34(const float *m, const float *v, float w, float *out) {
    out[0] = m[0] * v[0] + m[1] * v[1] + m[2] * v[2] + m[3] * w;
    out[1] = m[4] * v[0] + m[5] * v[1] + m[6] * v[2] + m[7] * w;
    out[2] = m[8] * v[0] + m[9] * v[1] + m[10] * v[2] + m[11] * w;
}

static float light_term(const Chan *c, const Light *l, const float *pos, const float *n) {
    float d[3], dist2, dist, diff = 1, attn = 1;
    d[0] = l->pos[0] - pos[0]; d[1] = l->pos[1] - pos[1]; d[2] = l->pos[2] - pos[2];
    dist2 = d[0] * d[0] + d[1] * d[1] + d[2] * d[2];
    dist = sqrtf(dist2);
    if (dist > 0) { float inv = 1.0f / dist; d[0] *= inv; d[1] *= inv; d[2] *= inv; }
    if (c->diff) {
        diff = n[0] * d[0] + n[1] * d[1] + n[2] * d[2];
        if (c->diff == 2 && diff < 0) diff = 0;
    }
    if (c->attn == 1 && l->has_cattn) {
        attn = l->cattn; /* same value as below: the terms that vary are all multiplied by zero */
    } else if (c->attn != 2) {
        float cosv, num, den;
        if (c->attn == 1) {
            cosv = d[0] * l->dir[0] + d[1] * l->dir[1] + d[2] * l->dir[2];
            if (cosv < 0) cosv = 0;
            den = l->k[0] + l->k[1] * dist + l->k[2] * dist2;
        } else { /* specular: light "position" is the half-angle direction */
            float nl = n[0] * d[0] + n[1] * d[1] + n[2] * d[2];
            cosv = nl > 0 ? n[0] * l->dir[0] + n[1] * l->dir[1] + n[2] * l->dir[2] : 0;
            if (cosv < 0) cosv = 0;
            den = l->k[0] + l->k[1] * cosv + l->k[2] * cosv * cosv;
        }
        num = l->a[0] + l->a[1] * cosv + l->a[2] * cosv * cosv;
        attn = den != 0 ? num / den : 0;
        if (attn < 0) attn = 0;
    }
    return diff * attn;
}

static void light_channel(const LightCtx *lt, int ci, const VtxIn *v, const float *pos, const float *n, float out[4]) {
    /* A light's term depends only on the channel's diffuse and attenuation modes, so the alpha part
     * reuses what the colour part worked out for the same light (usually all of them). */
    float term[8];
    u32 have = 0;
    const Chan *done = NULL;
    int part, k, li;
    for (part = 0; part < 2; part++) { /* 0: rgb, 1: alpha */
        const Chan *c = &lt->chan[part * 2 + ci];
        const float *mat = (c->mat_src && v->has_col[ci]) ? v->col[ci] : lt->mat[ci];
        const float *amb = (c->amb_src && v->has_col[ci]) ? v->col[ci] : lt->amb[ci];
        int lo = part ? 3 : 0, hi = part ? 4 : 3;
        if (c->mat_src && !v->has_col[ci]) mat = v->col[ci]; /* missing vertex colour reads as white */
        if (!c->enable) {
            for (k = lo; k < hi; k++) out[k] = mat[k];
            continue;
        }
        {
            float acc[4];
            for (k = lo; k < hi; k++) acc[k] = amb[k];
            for (li = 0; li < 8; li++) {
                float t;
                if (!(c->mask & (1 << li))) continue;
                if ((have >> li & 1) && done->diff == c->diff && done->attn == c->attn) {
                    t = term[li];
                } else {
                    t = term[li] = light_term(c, &lt->light[li], pos, n);
                    if (!part) have |= 1u << li;
                    g_pf_lterms++;
                }
                for (k = lo; k < hi; k++) acc[k] += t * lt->light[li].color[k];
            }
            if (!part) done = c;
            for (k = lo; k < hi; k++) {
                float a = acc[k] < 0 ? 0 : acc[k] > 1 ? 1 : acc[k];
                out[k] = mat[k] * a;
            }
        }
    }
}

static void transform_vertex(const XfCtx *c, const VtxIn *v, GxOutVtx *o) {
    float eye[3], n[3] = { 0, 0, 1 }, clip[4];
    const float *pm = c->mx ? &c->mx->xf[(v->pnidx & 63) * 4] : c->pm;
    const float *p = c->proj;
    int i;
    mul34(pm, v->pos, 1.0f, eye);
    if (v->has_nrm && c->need_nrm) {
        const float *nm = c->mx ? &c->mx->nrm[(v->pnidx & 31) * 3] : c->nm;
        float len;
        n[0] = nm[0] * v->nrm[0] + nm[1] * v->nrm[1] + nm[2] * v->nrm[2];
        n[1] = nm[3] * v->nrm[0] + nm[4] * v->nrm[1] + nm[5] * v->nrm[2];
        n[2] = nm[6] * v->nrm[0] + nm[7] * v->nrm[1] + nm[8] * v->nrm[2];
        len = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
        if (len > 0) { float inv = 1.0f / len; n[0] *= inv; n[1] *= inv; n[2] *= inv; }
    }
    /* GXSetProjection (and reset_state) leave every other entry zero: same sums without the zero terms */
    clip[0] = p[0] * eye[0] + p[2] * eye[2] + p[3];
    clip[1] = p[5] * eye[1] + p[6] * eye[2] + p[7];
    clip[2] = p[10] * eye[2] + p[11];
    clip[3] = p[14] * eye[2] + p[15];
    o->pos[0] = clip[0];
    o->pos[1] = clip[1];
    o->pos[2] = 2.0f * clip[2] + clip[3]; /* GX depth [-w, 0] -> GL [-w, w] */
    o->pos[3] = clip[3];
    o->fog_z = -eye[2];

    light_channel(c->lt, 0, v, eye, n, o->c0);
    if (c->lt->num_chans > 1) light_channel(c->lt, 1, v, eye, n, o->c1);
    else { o->c1[0] = o->c1[1] = o->c1[2] = 0; o->c1[3] = 1; }

    for (i = 0; i < GX_OUT_TEXCOORDS; i++) {
        const TexGen *tg = &c->tg[i];
        float in[3], w = 1.0f, out[3];
        const float *m;
        if (i >= c->num_texgens) { o->tc[i][0] = o->tc[i][1] = 0; continue; }
        if (tg->src == 0) { in[0] = v->pos[0]; in[1] = v->pos[1]; in[2] = v->pos[2]; }
        else if (tg->src == 1) { in[0] = v->nrm[0]; in[1] = v->nrm[1]; in[2] = v->nrm[2]; }
        else if (tg->src >= 4 && tg->src <= 11) { in[0] = v->tc[tg->src - 4][0]; in[1] = v->tc[tg->src - 4][1]; in[2] = 1.0f; }
        else { in[0] = in[1] = 0; in[2] = 1.0f; }
        if (tg->func == 10) { /* SRTG: red/green of a colour channel */
            o->tc[i][0] = o->c0[0];
            o->tc[i][1] = o->c0[1];
            continue;
        }
        m = c->tm[i];
        mul34(m, in, w, out);
        if (tg->func == 0 && out[2] != 0) { out[0] /= out[2]; out[1] /= out[2]; }
        o->tc[i][0] = out[0];
        o->tc[i][1] = out[1];
    }
}

/* ---- primitive assembly ------------------------------------------------ */
static GxOutVtx *g_out;
static u16 *g_idx;
static int g_out_cap;

static void draw_primitive_impl(int prim, int fmt, int count, const u8 *data);
static void draw_primitive(int prim, int fmt, int count, const u8 *data) {
    PF_BEGIN();
    draw_primitive_impl(prim, fmt, count, data);
    PF_END(PF_PRIM);
}
/* Decode, transform and light one draw's vertices (on the vertex worker, or inline). */
void gxv_run(const GxVJob *j) {
    const XfCtx *c = (const XfCtx *)j->ctx;
    const u8 *p = j->raw;
    GxOutVtx *out = j->out;
    int i, n = j->count, vsize = c->vsize;
    PF_BEGIN();
    for (i = 0; i < n; i++, p += vsize) {
        VtxIn v;
        decode_planned(c, p, &v);
        transform_vertex(c, &v, &out[i]);
    }
    PF_END(PF_VERTS);
}

/* The snapshot for one draw (see XfCtx); returns its size. */
static size_t ctx_bytes(void) { return (offsetof(XfCtx, plan) + sizeof(PlanItem) * (size_t)g_plan_n + 15u) & ~(size_t)15; }
static void ctx_fill(XfCtx *c, u64 seq) {
    u32 m = g_cur_mtx & 63;
    int i, ntg = g_num_texgens < GX_OUT_TEXCOORDS ? g_num_texgens : GX_OUT_TEXCOORDS;
    c->lt = light_snapshot(seq);
    c->mx = g_plan_pnidx ? matrix_snapshot(seq) : NULL;
    memcpy(c->pm, &g_xf[m * 4], sizeof c->pm);
    memcpy(c->nm, &g_nrm[(g_cur_mtx & 31) * 3], sizeof c->nm);
    memcpy(c->proj, g_proj, sizeof c->proj);
    c->cur_mtx = (u8)g_cur_mtx;
    c->num_texgens = (u8)ntg;
    c->need_nrm = (u8)g_need_nrm;
    for (i = 0; i < ntg; i++) {
        c->tg[i] = g_texgen[i];
        memcpy(c->tm[i], &g_xf[(g_texgen[i].mtx & 63) * 4], sizeof c->tm[i]);
    }
    c->plan_n = g_plan_n;
    c->vsize = g_plan_vsize;
    memcpy(c->plan, g_plan, sizeof(PlanItem) * (size_t)g_plan_n);
}

static void draw_primitive_impl(int prim, int fmt, int count, const u8 *data) {
    int i, vsize, mode, nidx = 0, queued, worker;
    GxOutVtx *out;
    u16 *idx;
    void *extra = NULL;
    size_t cbytes = 0, rbytes = 0;
    u64 seq = 0;
    if (count <= 0) return;
    plan_update(fmt);
    vsize = g_plan_vsize;
    if (vsize <= 0) return;
    ensure_ready();
    for (i = 0; i < 8; i++) { /* palettes may be loaded after the texture was bound */
        GxTexBind *t = &g.tex[i];
        if (t->is_ci && t->tlut_name != 0xFF) {
            t->tlut = g_tlut[t->tlut_name].data;
            t->tlut_fmt = g_tlut[t->tlut_name].fmt;
            t->tlut_n = g_tlut[t->tlut_name].n;
        }
    }
    /* With the render thread the vertices are written straight into its queue (gx_thread.c); with the
     * vertex worker too, the slot also holds the snapshot and a copy of the vertex data, and the
     * worker fills in the vertices. */
    worker = gxgl_vjob_on();
    if (worker) {
        seq = gxgl_vjob_next_seq();
        cbytes = ctx_bytes();
        rbytes = (size_t)count * (size_t)vsize;
    }
    queued = gxgl_draw_begin(&g, count, prim == 0x80 ? count / 4 * 6 : 0, &out, &idx, cbytes + rbytes, &extra);
    if (!queued) worker = 0;
    g_hitch_verts += (u32)count;
    if (worker) {
        GxVJob j;
        XfCtx *c = (XfCtx *)extra;
        ctx_fill(c, seq);
        memcpy((u8 *)extra + cbytes, data, rbytes);
        j.out = out;
        j.ctx = c;
        j.raw = (const u8 *)extra + cbytes;
        j.count = count;
        gxgl_vjob_submit(&j);
    }
    if (!queued) {
        if (count > g_out_cap) {
            g_out_cap = count + 1024;
            g_out = (GxOutVtx *)realloc(g_out, sizeof(GxOutVtx) * (size_t)g_out_cap);
            g_idx = (u16 *)realloc(g_idx, sizeof(u16) * (size_t)g_out_cap * 2);
        }
        out = g_out;
        idx = g_idx;
    }
    if (!worker) { /* no worker: the same work here, on the game thread */
        static XfCtx *c;
        GxVJob j;
        if (!c) c = (XfCtx *)malloc(sizeof *c);
        ctx_fill(c, 0);
        j.out = out;
        j.ctx = c;
        j.raw = data;
        j.count = count;
        gxv_run(&j);
    }
    switch (prim) {
    case 0x80: /* quads */
        for (i = 0; i + 3 < count; i += 4) {
            idx[nidx++] = (u16)i; idx[nidx++] = (u16)(i + 1); idx[nidx++] = (u16)(i + 2);
            idx[nidx++] = (u16)i; idx[nidx++] = (u16)(i + 2); idx[nidx++] = (u16)(i + 3);
        }
        mode = GL_TRIANGLES;
        break;
    case 0x90: mode = GL_TRIANGLES; break;
    case 0x98: mode = GL_TRIANGLE_STRIP; break;
    case 0xA0: mode = GL_TRIANGLE_FAN; break;
    case 0xA8: mode = GL_LINES; break;
    case 0xB0: mode = GL_LINE_STRIP; break;
    default: mode = GL_POINTS; break;
    }
    if (queued) gxgl_draw_end(mode, nidx, worker ? seq : 0);
    else gxgl_draw(&g, mode, out, count, nidx ? idx : NULL, nidx);
}

/* ---- FIFO -------------------------------------------------------------- */
static u8 *g_fifo;
static u32 g_fifo_len, g_fifo_cap, g_fifo_need;
static int g_fifo_prim, g_fifo_fmt, g_fifo_count;
static u32 g_stray_bytes;

void rt_gx_fifo_write(u64 v, int size) {
    int i;
    if (!g_fifo_need) {
        if (!g_stray_bytes) fprintf(stderr, "[gx] FIFO data outside GXBegin (ignored), from %s\n", rt_func_name(g_cur_cpu->pc));
        g_stray_bytes += (u32)size;
        return;
    }
    if (g_fifo_len + 8 > g_fifo_cap) {
        g_fifo_cap = g_fifo_cap ? g_fifo_cap * 2 : 0x10000;
        g_fifo = (u8 *)realloc(g_fifo, g_fifo_cap);
    }
    for (i = size - 1; i >= 0; i--) g_fifo[g_fifo_len++] = (u8)(v >> (8 * i));
    if (g_fifo_len >= g_fifo_need) {
        g_fifo_need = 0;
        draw_primitive(g_fifo_prim, g_fifo_fmt, g_fifo_count, g_fifo);
        g_fifo_len = 0;
    }
}

/* void GXBegin(GXPrimitive type, GXVtxFmt vtxfmt, u16 nverts) */
HLE_FUNC(GXBegin) {
    if (g_fifo_need) fprintf(stderr, "[gx] GXBegin with %u vertex bytes still missing\n", g_fifo_need - g_fifo_len);
    g_fifo_prim = (int)(ARG(0) & 0xF8);
    g_fifo_fmt = (int)(ARG(1) & 7);
    g_fifo_count = (int)(ARG(2) & 0xFFFF);
    g_fifo_len = 0;
    g_fifo_need = (u32)(g_fifo_count * vertex_size(g_fifo_fmt));
}

/* void draw_chunk_textured_strips(s16 *list, ChunkCachedVertex *verts, u32 info, s32 large)
 * (pso-decomp ChunkModelDraw.cpp) draws the skinned character and enemy models.  The guest writes
 * every position, normal and texcoord into the FIFO one value at a time; with a few enemies on
 * screen that loop was a fifth of the game thread on the PS4.  The vertex cache entries (32 bytes:
 * position, normal, colour, pad) already hold big-endian floats in GX's direct layout, so each
 * strip is copied into one buffer and drawn. */
HLE_FUNC(draw_chunk_textured_strips) {
    static u8 *buf;
    static u32 buf_cap;
    const u32 RENDER_FLAGS = s->r[13] - 11784u; /* chunk_render_flags */
    u32 list = ARG(0), verts = ARG(1), info = ARG(2), large = ARG(3);
    u32 flags = RD32(RENDER_FLAGS), count = info & 0x3FFF, skip = (info >> 14) & 3;
    int draw = 1;
    if (flags & 1) { if (flags & 0x200) draw = 0; }
    else if (flags & 2) { if (flags & 0x400) draw = 0; }
    WR32(RENDER_FLAGS, flags & ~0x600u); /* clear_chunk_strip_blend_flags */
    g_vat[0][GXA_TEX0].cnt = 1;  /* GXSetVtxAttrFmt(GX_VTXFMT0, GX_VA_TEX0, GX_TEX_ST, GX_S16, 12 or 8) */
    g_vat[0][GXA_TEX0].type = 3;
    g_vat[0][GXA_TEX0].frac = (u8)(large ? 12 : 8);
    memset(g_vcd, 0, sizeof g_vcd);
    g_vcd[GXA_POS] = g_vcd[GXA_NRM] = g_vcd[GXA_TEX0] = 1;
    g_vtx_gen++;
    if (!draw || !count) return;
    do {
        s32 n = (s16)RD16(list);
        u8 *p;
        list += 2;
        if (n < 0) n = -n;
        if ((u32)n * 28u > buf_cap) {
            buf_cap = (u32)n * 28u + 4096;
            buf = (u8 *)realloc(buf, buf_cap);
        }
        p = buf;
        for (s32 i = 0; i < n; i++) {
            const u8 *v = (const u8 *)GUEST_PTR(verts + (u32)(s16)RD16(list) * 32u);
            memcpy(p, v, 24);                              /* position, normal */
            memcpy(p + 24, GUEST_PTR(list + 2), 4);        /* s, t */
            p += 28;
            list += 6 + skip * 2;
        }
        if (n) draw_primitive(0x98, 0, n, buf);
    } while (--count != 0);
}

/* Display lists: a stored FIFO command stream. */
HLE_FUNC(GXCallDisplayList) {
    const u8 *p = (const u8 *)GUEST_PTR(ARG(0)), *end = p + ARG(1);
    static int warned;
    while (p < end) {
        u8 cmd = *p++;
        if (cmd >= 0x80 && cmd < 0xC0) {
            int fmt = cmd & 7, count, vsize = vertex_size(fmt);
            if (p + 2 > end) break;
            count = (p[0] << 8) | p[1];
            p += 2;
            if (p + count * vsize > end) break;
            draw_primitive(cmd & 0xF8, fmt, count, p);
            p += count * vsize;
        } else if (cmd == 0x00) {
            continue;
        } else if (cmd == 0x08) {
            p += 5;
        } else if (cmd == 0x10) {
            p += 4 + 4 * (((p[0] << 8) | p[1]) + 1);
        } else if (cmd == 0x61) {
            p += 4;
        } else if (cmd == 0x20 || cmd == 0x28 || cmd == 0x30 || cmd == 0x38) {
            p += 4;
        } else {
            if (!warned++) fprintf(stderr, "[gx] display list: unknown command %02X\n", cmd);
            break;
        }
        if (cmd != 0 && cmd < 0x80 && !warned++) fprintf(stderr, "[gx] display list: register load %02X ignored\n", cmd);
    }
}

/* ---- init / frame ------------------------------------------------------ */
HLE_FUNC(GXInit) {
    static u8 once;
    if (!once) {
        extern u32 rt_guest_alloc(u32 size);
        g_fifo_obj = rt_guest_alloc(0x80);
        once = 1;
    }
    reset_state();
    ensure_ready();
    RET(g_fifo_obj);
}

HLE_FUNC(GXSetCopyClear) {
    color_from_guest(g_clear_color, ARG(0));
}
u32 g_gx_copy_dest; /* framebuffer GX last copied the EFB to (cleared by VISetNextFrameBuffer) */

/* Called when the game hands VI a framebuffer GX did not just fill: it wrote
 * the pixels itself (movies do), so show that memory. */
void rt_gx_show_xfb(u32 addr, int w, int h) {
    const u32 *p = (const u32 *)GUEST_PTR(addr);
    int i, any = 0;
    for (i = 0; i < 4096 && !any; i += 16) any = p[i] != 0;
    if (!any) return; /* untouched buffer (boot) */
    ensure_ready();
    gxgl_present_xfb(addr, w, h);
}

HLE_FUNC(GXCopyDisp) {
    u32 i;
    g_gx_copy_dest = ARG(0);
    /* The picture never reaches guest memory, so this framebuffer still holds whatever was there
     * before (the last frame of the intro movie, which is black).  When the game shows it again
     * without a new copy (it does when a frame runs late), rt_gx_show_xfb would display that.
     * Zero the words it samples: it then skips the buffer unless the game writes pixels itself. */
    if (ARG(0) >= 0x80000000u && ARG(0) < 0x81800000u - 16384u)
        for (i = 0; i < 4096; i += 16) WR32(ARG(0) + i * 4, 0);
    ensure_ready();
    gxgl_present(&g, (int)(ARG(1) & 0xFF), g_clear_color);
}
HLE_FUNC(GXSetDispCopySrc) {
    g.efb_w = (u16)ARG(2);
    g.efb_h = (u16)ARG(3);
}
HLE_FUNC(GXSetTexCopySrc) {
    int i;
    for (i = 0; i < 4; i++) g_copy_src[i] = (int)(ARG(i) & 0xFFFF);
}
HLE_FUNC(GXSetTexCopyDst) {
    g_copy_dst[0] = (int)(ARG(0) & 0xFFFF);
    g_copy_dst[1] = (int)(ARG(1) & 0xFFFF);
    g_copy_mip = (u8)ARG(3);
}
HLE_FUNC(GXCopyTex) {
    int dw = g_copy_src[2], dh = g_copy_src[3];
    ensure_ready();
    if (g_copy_mip) { dw /= 2; dh /= 2; }
    gxgl_copy_tex(&g, ARG(0), g_copy_src, dw, dh, (int)(ARG(1) & 0xFF), g_clear_color);
}
HLE_FUNC(GXGetYScaleFactor) {
    u32 efb = ARG(0) & 0xFFFF, xfb = ARG(1) & 0xFFFF;
    s->f[1].d = efb ? (double)xfb / (double)efb : 1.0;
}
HLE_FUNC(GXSetDispCopyYScale) { RET((u32)(g.efb_h * FARG(0))); }
HLE_FUNC(GXAdjustForOverscan) {
    if (ARG(0) != ARG(1)) memcpy(GUEST_PTR(ARG(1)), GUEST_PTR(ARG(0)), 0x3C);
}
HLE_FUNC(GXGetTexBufferSize) { RET(gx_texture_bytes((int)(ARG(0) & 0xFFFF), (int)(ARG(1) & 0xFFFF), (int)ARG(2))); }

/* ---- vertex description ------------------------------------------------ */
HLE_FUNC(GXSetVtxDesc) { if (ARG(0) < GXA_MAX) g_vcd[ARG(0)] = (u8)ARG(1); g_vtx_gen++; }
HLE_FUNC(GXClearVtxDesc) { (void)s; memset(g_vcd, 0, sizeof g_vcd); g_vtx_gen++; }
HLE_FUNC(GXSetVtxAttrFmt) {
    u32 fmt = ARG(0) & 7, attr = ARG(1);
    if (attr >= GXA_MAX) return;
    g_vtx_gen++;
    g_vat[fmt][attr].cnt = (u8)ARG(2);
    g_vat[fmt][attr].type = (u8)ARG(3);
    g_vat[fmt][attr].frac = (u8)ARG(4);
}
HLE_FUNC(GXSetArray) {
    if (ARG(0) >= GXA_MAX) return;
    g_arr_base[ARG(0)] = ARG(1);
    g_arr_stride[ARG(0)] = (u8)ARG(2);
    g_vtx_gen++;
}
HLE_NOP(GXInvalidateVtxCache)

/* ---- transform --------------------------------------------------------- */
HLE_FUNC(GXSetProjection) {
    float m[16];
    int i;
    for (i = 0; i < 16; i++) m[i] = RDF32(ARG(0) + (u32)i * 4);
    g_proj_type = ARG(1);
    g.ortho = g_proj_type != 0;
    memset(g_proj, 0, sizeof g_proj);
    g_proj[0] = m[0];
    g_proj[5] = m[5];
    g_proj[10] = m[10];
    g_proj[11] = m[11];
    if (g_proj_type == 0) { /* perspective */
        g_proj[2] = m[2];
        g_proj[6] = m[6];
        g_proj[14] = -1;
    } else {
        g_proj[3] = m[3];
        g_proj[7] = m[7];
        g_proj[15] = 1;
    }
}
HLE_FUNC(GXGetProjectionv) {
    u32 p = ARG(0);
    int persp = g_proj_type == 0;
    WRF32(p, (float)g_proj_type);
    WRF32(p + 4, g_proj[0]);
    WRF32(p + 8, persp ? g_proj[2] : g_proj[3]);
    WRF32(p + 12, g_proj[5]);
    WRF32(p + 16, persp ? g_proj[6] : g_proj[7]);
    WRF32(p + 20, g_proj[10]);
    WRF32(p + 24, g_proj[11]);
}
HLE_FUNC(GXLoadPosMtxImm) {
    u32 id = ARG(1) & 63;
    int i;
    for (i = 0; i < 12; i++) g_xf[id * 4 + (u32)i] = RDF32(ARG(0) + (u32)i * 4);
    g_mtx_gen++;
}
HLE_FUNC(GXLoadNrmMtxImm) {
    u32 id = ARG(1) & 31, m = ARG(0);
    int r, c;
    for (r = 0; r < 3; r++)
        for (c = 0; c < 3; c++) g_nrm[id * 3 + (u32)(r * 3 + c)] = RDF32(m + (u32)(r * 4 + c) * 4);
    g_mtx_gen++;
}
HLE_FUNC(GXLoadTexMtxImm) {
    u32 id = ARG(1) & 63, rows = ARG(2) == 1 ? 2 : 3; /* GX_MTX2x4 = 1 */
    u32 i;
    for (i = 0; i < rows * 4; i++) g_xf[id * 4 + i] = RDF32(ARG(0) + i * 4);
    if (rows == 2) { g_xf[id * 4 + 8] = 0; g_xf[id * 4 + 9] = 0; g_xf[id * 4 + 10] = 1; g_xf[id * 4 + 11] = 0; }
    g_mtx_gen++;
}
HLE_FUNC(GXSetCurrentMtx) { g_cur_mtx = ARG(0); }
HLE_FUNC(GXSetViewport) {
    int i;
    for (i = 0; i < 6; i++) g.vp[i] = FARG(i);
}
HLE_FUNC(GXSetViewportJitter) {
    int i;
    for (i = 0; i < 6; i++) g.vp[i] = FARG(i);
}
HLE_FUNC(GXGetViewportv) {
    int i;
    for (i = 0; i < 6; i++) WRF32(ARG(0) + (u32)i * 4, g.vp[i]);
}
HLE_FUNC(GXSetScissor) {
    int i;
    for (i = 0; i < 4; i++) g.scissor[i] = ARG(i);
}
/* void GXProject(x, y, z, mtx[3][4], pm[7], vp[6], *sx, *sy, *sz) */
HLE_FUNC(GXProject) {
    float in[3], eye[3], m[12], pm[7], vp[6], xc, yc, zc, wc;
    int i;
    in[0] = FARG(0); in[1] = FARG(1); in[2] = FARG(2);
    for (i = 0; i < 12; i++) m[i] = RDF32(ARG(0) + (u32)i * 4);
    for (i = 0; i < 7; i++) pm[i] = RDF32(ARG(1) + (u32)i * 4);
    for (i = 0; i < 6; i++) vp[i] = RDF32(ARG(2) + (u32)i * 4);
    mul34(m, in, 1.0f, eye);
    if (pm[0] == 0.0f) {
        xc = eye[0] * pm[1] + eye[2] * pm[2];
        yc = eye[1] * pm[3] + eye[2] * pm[4];
        zc = pm[6] + eye[2] * pm[5];
        wc = 1.0f / -eye[2];
    } else {
        xc = pm[2] + eye[0] * pm[1];
        yc = pm[4] + eye[1] * pm[3];
        zc = pm[6] + eye[2] * pm[5];
        wc = 1.0f;
    }
    WRF32(ARG(3), vp[0] + vp[2] / 2 + xc * wc * vp[2] / 2);
    WRF32(ARG(4), vp[1] + vp[3] / 2 - yc * wc * vp[3] / 2);
    WRF32(ARG(5), vp[5] + zc * wc * (vp[5] - vp[4]));
}
/* The game moves the 3D view's centre with this (the whole image shifts by -offset). */
HLE_FUNC(GXSetScissorBoxOffset) {
    g.scissor_off[0] = (s32)ARG(0) & ~1;
    g.scissor_off[1] = (s32)ARG(1) & ~1;
}
HLE_NOP(GXSetClipMode)

/* ---- texture coordinate generation ------------------------------------- */
HLE_FUNC(GXSetTexCoordGen2) {
    u32 i = ARG(0);
    if (i >= 8) return;
    g_texgen[i].func = (u8)ARG(1);
    g_texgen[i].src = (u8)ARG(2);
    g_texgen[i].mtx = ARG(3);
    g_texgen[i].normalize = (u8)ARG(4);
    g_tg_gen++;
}
HLE_FUNC(GXSetNumTexGens) { g_num_texgens = (u8)ARG(0); g_tg_gen++; }

/* ---- lighting ---------------------------------------------------------- */
/* GXLightObj: colour at 0x0C, a[3] at 0x10, k[3] at 0x1C, pos at 0x28, dir at 0x34 */
HLE_FUNC(GXInitLightAttnK) {
    WRF32(ARG(0) + 0x1C, FARG(0)); WRF32(ARG(0) + 0x20, FARG(1)); WRF32(ARG(0) + 0x24, FARG(2));
}
HLE_FUNC(GXInitLightSpot) {
    float cutoff = FARG(0), a0 = 1, a1 = 0, a2 = 0, r, d, cr;
    u32 fn = ARG(1);
    if (cutoff <= 0.0f || cutoff > 90.0f) fn = 0;
    r = cutoff * 3.14159265f / 180.0f;
    cr = cosf(r);
    switch (fn) {
    case 1: a0 = -1000.0f * cr; a1 = 1000.0f; a2 = 0; break;
    case 2: a0 = -cr / (1.0f - cr); a1 = 1.0f / (1.0f - cr); a2 = 0; break;
    case 3: a0 = 0; a1 = -cr / (1.0f - cr); a2 = 1.0f / (1.0f - cr); break;
    case 4: d = (1.0f - cr) * (1.0f - cr); a0 = cr * (cr - 2.0f) / d; a1 = 2.0f / d; a2 = -1.0f / d; break;
    case 5: d = (1.0f - cr) * (1.0f - cr); a0 = -4.0f * cr / d; a1 = 4.0f * (1.0f + cr) / d; a2 = -4.0f / d; break;
    case 6: d = (1.0f - cr) * (1.0f - cr); a0 = 1.0f - 2.0f * cr * cr / d; a1 = 4.0f * cr / d; a2 = -2.0f / d; break;
    default: break;
    }
    WRF32(ARG(0) + 0x10, a0); WRF32(ARG(0) + 0x14, a1); WRF32(ARG(0) + 0x18, a2);
}
HLE_FUNC(GXInitLightDistAttn) {
    float dist = FARG(0), br = FARG(1), k0 = 1, k1 = 0, k2 = 0;
    u32 fn = ARG(1);
    if (dist < 0.0f || br <= 0.0f || br >= 1.0f) fn = 0;
    switch (fn) {
    case 1: k1 = (1.0f - br) / (br * dist); break;
    case 2: k1 = 0.5f * (1.0f - br) / (br * dist); k2 = 0.5f * (1.0f - br) / (br * dist * dist); break;
    case 3: k2 = (1.0f - br) / (br * dist * dist); break;
    default: break;
    }
    WRF32(ARG(0) + 0x1C, k0); WRF32(ARG(0) + 0x20, k1); WRF32(ARG(0) + 0x24, k2);
}
HLE_FUNC(GXInitLightPos) {
    WRF32(ARG(0) + 0x28, FARG(0)); WRF32(ARG(0) + 0x2C, FARG(1)); WRF32(ARG(0) + 0x30, FARG(2));
}
HLE_FUNC(GXInitLightDir) {
    WRF32(ARG(0) + 0x34, -FARG(0)); WRF32(ARG(0) + 0x38, -FARG(1)); WRF32(ARG(0) + 0x3C, -FARG(2));
}
HLE_FUNC(GXInitLightColor) { WR32(ARG(0) + 0x0C, RD32(ARG(1))); }
HLE_FUNC(GXLoadLightObjImm) {
    u32 o = ARG(0), mask = ARG(1), i;
    int idx = 0;
    while (idx < 7 && !(mask & (1u << idx))) idx++;
    color_from_guest(g_light[idx].color, o + 0x0C);
    for (i = 0; i < 3; i++) {
        g_light[idx].a[i] = RDF32(o + 0x10 + i * 4);
        g_light[idx].k[i] = RDF32(o + 0x1C + i * 4);
        g_light[idx].pos[i] = RDF32(o + 0x28 + i * 4);
        g_light[idx].dir[i] = RDF32(o + 0x34 + i * 4);
    }
    {
        Light *l = &g_light[idx];
        l->has_cattn = l->a[1] == 0 && l->a[2] == 0 && l->k[1] == 0 && l->k[2] == 0;
        l->cattn = l->k[0] != 0 ? l->a[0] / l->k[0] : 0; /* as light_term computes it */
        if (l->cattn < 0) l->cattn = 0;
    }
    g_lit_gen++;
}
static void set_chan_color(float tbl[2][4], u32 chan, u32 addr) {
    float c[4];
    color_from_guest(c, addr);
    switch (chan) {
    case 0: case 1: memcpy(tbl[chan], c, 3 * sizeof(float)); break;
    case 2: case 3: tbl[chan - 2][3] = c[3]; break;
    case 4: case 5: memcpy(tbl[chan - 4], c, 4 * sizeof(float)); break;
    default: break;
    }
    g_lit_gen++;
}
HLE_FUNC(GXSetChanAmbColor) { set_chan_color(g_amb, ARG(0), ARG(1)); }
HLE_FUNC(GXSetChanMatColor) { set_chan_color(g_mat, ARG(0), ARG(1)); }
HLE_FUNC(GXSetNumChans) { g_num_chans = (u8)ARG(0); g_lit_gen++; }
/* void GXSetChanCtrl(chan, enable, amb_src, mat_src, light_mask, diff_fn, attn_fn) */
HLE_FUNC(GXSetChanCtrl) {
    Chan c;
    u32 chan = ARG(0);
    c.enable = (u8)ARG(1); c.amb_src = (u8)ARG(2); c.mat_src = (u8)ARG(3);
    c.mask = (u8)ARG(4); c.diff = (u8)ARG(5); c.attn = (u8)ARG(6);
    switch (chan) {
    case 0: case 1: g_chan[chan] = c; break;
    case 2: case 3: g_chan[chan] = c; break;
    case 4: g_chan[0] = c; g_chan[2] = c; break;
    case 5: g_chan[1] = c; g_chan[3] = c; break;
    default: break;
    }
    g_lit_gen++;
}

/* ---- textures ----------------------------------------------------------
 * GXTexObj (32 bytes) is opaque to the game; layout used here:
 *   +0 image  +4 w  +6 h  +8 wrap_s  +9 wrap_t  +A min  +B mag  +C mipmap
 *   +10 user data  +14 format  +18 tlut name  +1C 1 = colour-indexed */
HLE_FUNC(GXInitTexObj) {
    u32 o = ARG(0);
    memset(GUEST_PTR(o), 0, 32);
    WR32(o, ARG(1));
    WR16(o + 4, ARG(2));
    WR16(o + 6, ARG(3));
    WR32(o + 0x14, ARG(4));
    WR8(o + 8, ARG(5));
    WR8(o + 9, ARG(6));
    WR8(o + 0xC, ARG(7));
    WR8(o + 0xA, ARG(7) & 0xFF ? 5 : 1);
    WR8(o + 0xB, 1);
}
HLE_FUNC(GXInitTexObjCI) {
    u32 tlut = RD32(s->r[1] + 8); /* ninth argument lives on the stack */
    SYM_GXInitTexObj(s);
    WR32(ARG(0) + 0x18, tlut);
    WR8(ARG(0) + 0x1C, 1);
}
HLE_FUNC(GXInitTexObjLOD) {
    WR8(ARG(0) + 0xA, ARG(1));
    WR8(ARG(0) + 0xB, ARG(2));
}
HLE_FUNC(GXGetTexObjFmt) { RET(RD32(ARG(0) + 0x14)); }
HLE_FUNC(GXLoadTexObj) {
    u32 o = ARG(0), id = ARG(1) & 7;
    GxTexBind *t = &g.tex[id];
    memset(t, 0, sizeof *t);
    t->image = RD32(o);
    t->w = (u16)RD16(o + 4);
    t->h = (u16)RD16(o + 6);
    t->fmt = (u8)RD32(o + 0x14);
    t->wrap_s = RD8(o + 8);
    t->wrap_t = RD8(o + 9);
    t->min_filt = RD8(o + 0xA);
    t->mag_filt = RD8(o + 0xB);
    if (RD8(o + 0x1C)) {
        t->is_ci = 1;
        t->tlut_name = RD32(o + 0x18) < 255 ? (u8)RD32(o + 0x18) : 0xFF;
    }
}
HLE_FUNC(GXLoadTexObjPreLoaded) {
    s->r[4] = s->r[5];
    SYM_GXLoadTexObj(s);
}
/* GXTlutObj: +0 lut  +4 format  +8 entries */
HLE_FUNC(GXInitTlutObj) {
    WR32(ARG(0), ARG(1));
    WR32(ARG(0) + 4, ARG(2));
    WR16(ARG(0) + 8, ARG(3));
}
HLE_FUNC(GXLoadTlut) {
    u32 name = ARG(1), n = RD16(ARG(0) + 8);
    if (name >= 255) return;
    gxgl_free_later(g_tlut[name].data); /* draws still queued for the render thread may use it */
    g_tlut[name].data = (u8 *)malloc(n * 2 + 2);
    memcpy(g_tlut[name].data, GUEST_PTR(RD32(ARG(0))), n * 2);
    g_tlut[name].fmt = (u8)RD32(ARG(0) + 4);
    g_tlut[name].n = (u16)n;
    gxgl_invalidate_textures();
}
HLE_FUNC(GXInvalidateTexAll) { (void)s; if (g_ready) gxgl_invalidate_textures(); }
HLE_NOP(GXInitTexCacheRegion)
HLE_NOP(GXInitTlutRegion)
HLE_FUNC(GXSetTexRegionCallback) { RET(0); }
HLE_FUNC(GXSetTlutRegionCallback) { RET(0); }

/* ---- TEV --------------------------------------------------------------- */
HLE_FUNC(GXSetNumTevStages) { g.num_tev = (u8)ARG(0); }
HLE_FUNC(GXSetTevColorIn) {
    GxTevStage *t = &g.tev[ARG(0) & 15];
    t->ca = (u8)ARG(1); t->cb = (u8)ARG(2); t->cc = (u8)ARG(3); t->cd = (u8)ARG(4);
}
HLE_FUNC(GXSetTevAlphaIn) {
    GxTevStage *t = &g.tev[ARG(0) & 15];
    t->aa = (u8)ARG(1); t->ab = (u8)ARG(2); t->ac = (u8)ARG(3); t->ad = (u8)ARG(4);
}
HLE_FUNC(GXSetTevColorOp) {
    GxTevStage *t = &g.tev[ARG(0) & 15];
    t->cop = (u8)ARG(1); t->cbias = (u8)ARG(2); t->cscale = (u8)ARG(3); t->cclamp = (u8)ARG(4); t->cout = (u8)ARG(5);
}
HLE_FUNC(GXSetTevAlphaOp) {
    GxTevStage *t = &g.tev[ARG(0) & 15];
    t->aop = (u8)ARG(1); t->abias = (u8)ARG(2); t->ascale = (u8)ARG(3); t->aclamp = (u8)ARG(4); t->aout = (u8)ARG(5);
}
HLE_FUNC(GXSetTevOp) {
    u32 stage = ARG(0) & 15;
    GxTevStage *t = &g.tev[stage];
    u8 carg = stage ? 0 : 10, aarg = stage ? 0 : 5; /* CPREV/APREV, or RASC/RASA on stage 0 */
    switch (ARG(1)) {
    case 0: t->ca = 15; t->cb = 8; t->cc = carg; t->cd = 15; t->aa = 7; t->ab = 4; t->ac = aarg; t->ad = 7; break;
    case 1: t->ca = carg; t->cb = 8; t->cc = 9; t->cd = 15; t->aa = 7; t->ab = 7; t->ac = 7; t->ad = aarg; break;
    case 2: t->ca = carg; t->cb = 12; t->cc = 8; t->cd = 15; t->aa = 7; t->ab = 4; t->ac = aarg; t->ad = 7; break;
    case 3: t->ca = 15; t->cb = 15; t->cc = 15; t->cd = 8; t->aa = 7; t->ab = 7; t->ac = 7; t->ad = 4; break;
    default: t->ca = 15; t->cb = 15; t->cc = 15; t->cd = carg; t->aa = 7; t->ab = 7; t->ac = 7; t->ad = aarg; break;
    }
    t->cop = t->aop = 0; t->cbias = t->abias = 0; t->cscale = t->ascale = 0;
    t->cclamp = t->aclamp = 1; t->cout = t->aout = 0;
}
HLE_FUNC(GXSetTevOrder) {
    GxTevStage *t = &g.tev[ARG(0) & 15];
    t->coord = ARG(1) >= 8 ? 0xFF : (u8)ARG(1);
    t->map = (ARG(2) & 0x100) || (ARG(2) & 0xFF) >= 8 ? 0xFF : (u8)ARG(2);
    t->chan = (u8)ARG(3);
}
HLE_FUNC(GXSetTevSwapMode) {
    GxTevStage *t = &g.tev[ARG(0) & 15];
    t->ras_swap = (u8)(ARG(1) & 3);
    t->tex_swap = (u8)(ARG(2) & 3);
}
HLE_FUNC(GXSetTevSwapModeTable) {
    u8 *t = g.swap[ARG(0) & 3];
    t[0] = (u8)(ARG(1) & 3); t[1] = (u8)(ARG(2) & 3); t[2] = (u8)(ARG(3) & 3); t[3] = (u8)(ARG(4) & 3);
}
HLE_FUNC(GXSetAlphaCompare) {
    g.acomp0 = (u8)ARG(0); g.aref0 = (u8)ARG(1); g.aop = (u8)ARG(2); g.acomp1 = (u8)ARG(3); g.aref1 = (u8)ARG(4);
}
HLE_NOP(GXSetTevKColorSel)
HLE_NOP(GXSetTevKAlphaSel)
HLE_NOP(GXSetZTexture)
HLE_NOP(GXSetTevIndirect)
HLE_NOP(GXSetIndTexMtx)
HLE_NOP(GXSetIndTexCoordScale)
HLE_NOP(GXSetIndTexOrder)
HLE_NOP(GXSetNumIndStages)
HLE_NOP(GXSetTevDirect)
HLE_NOP(GXSetTevIndWarp)

/* ---- pixel ------------------------------------------------------------- */
HLE_FUNC(GXSetBlendMode) { g.blend_type = (u8)ARG(0); g.blend_src = (u8)ARG(1); g.blend_dst = (u8)ARG(2); }
HLE_FUNC(GXSetZMode) { g.z_enable = (u8)ARG(0); g.z_func = (u8)ARG(1); g.z_update = (u8)ARG(2); }
HLE_FUNC(GXSetColorUpdate) { g.color_update = (u8)ARG(0); }
HLE_FUNC(GXSetAlphaUpdate) { g.alpha_update = (u8)ARG(0); }
HLE_FUNC(GXSetCullMode) { g.cull = (u8)ARG(0); }
/* void GXSetFog(type, startz, endz, nearz, farz, GXColor) */
HLE_FUNC(GXSetFog) {
    g.fog_type = (u8)ARG(0);
    g.fog_start = FARG(0); g.fog_end = FARG(1); g.fog_near = FARG(2); g.fog_far = FARG(3);
    color_from_guest(g.fog_color, ARG(1));
}
HLE_NOP(GXSetZCompLoc)
HLE_NOP(GXSetPixelFmt)
HLE_NOP(GXSetDither)
HLE_NOP(GXSetDstAlpha)
HLE_NOP(GXSetFieldMask)
HLE_NOP(GXSetFieldMode)
HLE_NOP(GXInitFogAdjTable)
HLE_NOP(GXSetFogRangeAdj)
HLE_NOP(GXSetDispCopyDst)
HLE_NOP(GXSetDispCopyFrame2Field)
HLE_NOP(GXSetCopyClamp)
HLE_NOP(GXSetCopyFilter)
HLE_NOP(GXSetDispCopyGamma)
HLE_NOP(GXClearBoundingBox)
HLE_NOP(GXSetLineWidth)
HLE_NOP(GXSetPointSize)
HLE_NOP(GXEnableTexOffsets)
HLE_NOP(GXSetCoPlanar)
HLE_NOP(GXSetMisc)
HLE_NOP(GXFlush)
/* The game waits for the GPU here before reusing memory it drew from: wait for the vertex worker. */
HLE_FUNC(GXDrawDone) { (void)s; gxgl_vjob_wait_all(); }
HLE_FUNC(GXPixModeSync) { (void)s; gxgl_vjob_wait_all(); }
HLE_NOP(GXPokeAlphaMode)
HLE_NOP(GXPokeAlphaRead)
HLE_NOP(GXPokeAlphaUpdate)
HLE_NOP(GXPokeBlendMode)
HLE_NOP(GXPokeColorUpdate)
HLE_NOP(GXPokeDstAlpha)
HLE_NOP(GXPokeDither)
HLE_NOP(GXPokeZMode)
HLE_NOP(GXSetGPMetric)
HLE_NOP(GXClearGPMetric)

/* ---- widescreen ------------------------------------------------------------
 * The game builds every 3D projection here from a horizontal field of view
 * and an aspect ratio, and derives its own culling from the same values.
 * In widescreen mode both are widened before the original runs, so the
 * picture gains view at the sides and nothing is culled at the old 4:3 edge.
 * 2D drawing is handled by the backend (see gxgl_draw). */
HLE_WRAP(set_perspective_projection_from_fov__Flfff) {
    float k = gxgl_widen();
    if (k > 1.001f) {
        const double TURN = 6.283185307179586 / 65536.0; /* the game's angles: 65536 per turn */
        s32 fov = (s32)ARG(0);
        double half = (double)((s32)((float)fov * 0.85f) / 2) * TURN;
        double wide = atan(tan(half) * k);
        s->r[3] = (u32)(s32)(wide / TURN * 2.0 / 0.85 + 0.5);
        s->f[1].d = (double)(float)(s->f[1].d * k);
    }
    CALL_ORIG(set_perspective_projection_from_fov__Flfff);
}
