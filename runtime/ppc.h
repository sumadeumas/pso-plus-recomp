/* PowerPC guest state and helpers shared by generated code and the runtime. */
#pragma once
#include <math.h>
#include <stdint.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t s8;
typedef int16_t s16;
typedef int32_t s32;
typedef int64_t s64;

#ifdef _MSC_VER
#include <intrin.h>
#include <stdlib.h>
#define BSWAP16(x) _byteswap_ushort((u16)(x))
#define BSWAP32(x) _byteswap_ulong((u32)(x))
#define BSWAP64(x) _byteswap_uint64((u64)(x))
#define PPC_INLINE static __forceinline
#define ROTL32(x, n) _rotl((x), (n))
#pragma warning(disable : 4102 4146 4244 4702 4189)
#else
#define BSWAP16(x) __builtin_bswap16((u16)(x))
#define BSWAP32(x) __builtin_bswap32((u32)(x))
#define BSWAP64(x) __builtin_bswap64((u64)(x))
#define PPC_INLINE static inline __attribute__((always_inline))
#define ROTL32(x, n) ((u32)(((u32)(x) << ((n) & 31)) | ((u32)(x) >> ((32 - (n)) & 31))))
#endif

typedef union PPCReg {
    double d;
    u64 u;
} PPCReg;

typedef struct PPCState {
    u32 r[32];
    u32 lr, ctr;
    u32 pc; /* entry address of the function currently executing (diagnostics) */
    u8 cr[8]; /* per field: LT=8 GT=4 EQ=2 SO=1 */
    u8 xer_ca, xer_so, xer_ov, xer_bc;
    u32 fpscr, msr;
    PPCReg f[32];   /* ps0 / double */
    double ps1[32]; /* paired-single slot 1 */
    u32 spr[1024];
    u32 sr[16];
} PPCState;

typedef void (*PPCFunc)(PPCState *s);
typedef struct PPCFuncEntry {
    u32 addr;
    PPCFunc fn;
    const char *name;
} PPCFuncEntry;

extern const PPCFuncEntry ppc_func_list[];

/* A recompiled relocatable module (.rel).  Its functions are keyed by file
 * offset; the load address is only known once the game links the module. */
typedef struct PPCRelInfo {
    u32 module_id;
    u32 text_offset, text_size; /* code section, as file offsets */
    u32 bss_section;
    const PPCFuncEntry *funcs;  /* addr = file offset */
    u32 *base, *bss;
} PPCRelInfo;

/* Guest memory: a 4 GiB reservation, guest address == offset. */
extern u8 *g_mem;

#ifndef PPC_ENTER
#define PPC_ENTER(a) (s->pc = (a))
#endif

/* ---- memory ---------------------------------------------------------- */
PPC_INLINE u8 RD8(u32 a) { return g_mem[a]; }
PPC_INLINE u16 RD16(u32 a) { u16 v; memcpy(&v, g_mem + a, 2); return BSWAP16(v); }
PPC_INLINE u32 RD32(u32 a) { u32 v; memcpy(&v, g_mem + a, 4); return BSWAP32(v); }
PPC_INLINE u64 RD64(u32 a) { u64 v; memcpy(&v, g_mem + a, 8); return BSWAP64(v); }
/* Build with PPC_WATCH (build.py --watch) and run with PSO_WATCH=ADDR:LEN to
 * log every guest store that touches the range. */
#ifdef PPC_WATCH
extern u32 g_watch_lo, g_watch_len;
void ppc_watch_hit(u32 a, u64 v, int size);
#define PPC_WATCH_CHECK(a, v, n) do { if ((u32)((a) + (n) - 1 - g_watch_lo) < g_watch_len + (n) - 1) ppc_watch_hit((a), (v), (n)); } while (0)
#else
#define PPC_WATCH_CHECK(a, v, n) ((void)0)
#endif
/* Stores to the GX write-gather pipe are vertex/command data for the
 * renderer, not memory.  Game code writes there inline, so every store checks. */
#define PPC_WGPIPE 0xCC008000u
void rt_gx_fifo_write(u64 v, int size);
#ifdef _MSC_VER
#define PPC_UNLIKELY(x) (x)
#else
#define PPC_UNLIKELY(x) __builtin_expect(!!(x), 0)
#endif
PPC_INLINE void WR8(u32 a, u32 v) {
    PPC_WATCH_CHECK(a, v, 1);
    if (PPC_UNLIKELY(a == PPC_WGPIPE)) { rt_gx_fifo_write(v, 1); return; }
    g_mem[a] = (u8)v;
}
PPC_INLINE void WR16(u32 a, u32 v) {
    u16 t = BSWAP16(v);
    PPC_WATCH_CHECK(a, v, 2);
    if (PPC_UNLIKELY(a == PPC_WGPIPE)) { rt_gx_fifo_write(v, 2); return; }
    memcpy(g_mem + a, &t, 2);
}
PPC_INLINE void WR32(u32 a, u32 v) {
    u32 t = BSWAP32(v);
    PPC_WATCH_CHECK(a, v, 4);
    if (PPC_UNLIKELY(a == PPC_WGPIPE)) { rt_gx_fifo_write(v, 4); return; }
    memcpy(g_mem + a, &t, 4);
}
PPC_INLINE void WR64(u32 a, u64 v) {
    u64 t = BSWAP64(v);
    PPC_WATCH_CHECK(a, v, 8);
    if (PPC_UNLIKELY(a == PPC_WGPIPE)) { rt_gx_fifo_write(v, 8); return; }
    memcpy(g_mem + a, &t, 8);
}
PPC_INLINE float RDF32(u32 a) { u32 v = RD32(a); float f; memcpy(&f, &v, 4); return f; }
PPC_INLINE void WRF32(u32 a, float f) { u32 v; memcpy(&v, &f, 4); WR32(a, v); }
PPC_INLINE void ppc_dcbz(u32 a) { memset(g_mem + (a & ~31u), 0, 32); }

/* ---- fused multiply-add -----------------------------------------------
 * Done as a double multiply then add.  For the single-precision forms the
 * product of two floats is exact in a double, so the result matches a true
 * fused operation except in rare double-rounding cases; the double forms can
 * differ in the last bit.  A real fma() is far slower wherever the CPU has
 * no FMA instructions (the PS4's does not). */
#define PPC_FMADD(a, c, b) ((a) * (c) + (b))
#define PPC_FMSUB(a, c, b) ((a) * (c) - (b))

/* ---- condition register --------------------------------------------- */
#define SET_CR_S(s, f, a, b) ((s)->cr[f] = (u8)(((a) < (b) ? 8 : (a) > (b) ? 4 : 2) | (s)->xer_so))
#define SET_CR_U(s, f, a, b) ((s)->cr[f] = (u8)(((u32)(a) < (u32)(b) ? 8 : (u32)(a) > (u32)(b) ? 4 : 2) | (s)->xer_so))
#define SET_CR0(s, v) SET_CR_S(s, 0, (s32)(v), 0)
#define SET_CR_F(s, f, a, b) ((s)->cr[f] = (u8)((a) < (b) ? 8 : (a) > (b) ? 4 : (a) == (b) ? 2 : 1))
#define CRB_GET(s, n) ((u32)(((s)->cr[(n) >> 2] >> (3 - ((n) & 3))) & 1))
#define CRB_SET(s, n, v) ((s)->cr[(n) >> 2] = (u8)(((s)->cr[(n) >> 2] & ~(8 >> ((n) & 3))) | (((v) & 1) ? (8 >> ((n) & 3)) : 0)))

PPC_INLINE u32 ppc_get_cr(PPCState *s) {
    u32 v = 0;
    int i;
    for (i = 0; i < 8; i++) v = (v << 4) | (s->cr[i] & 15);
    return v;
}
PPC_INLINE void ppc_set_cr(PPCState *s, u32 v, u32 crm) {
    int i;
    for (i = 0; i < 8; i++)
        if (crm & (0x80u >> i)) s->cr[i] = (u8)((v >> (28 - 4 * i)) & 15);
}
PPC_INLINE u32 ppc_get_xer(PPCState *s) {
    return ((u32)s->xer_so << 31) | ((u32)s->xer_ov << 30) | ((u32)s->xer_ca << 29) | s->xer_bc;
}
PPC_INLINE void ppc_set_xer(PPCState *s, u32 v) {
    s->xer_so = (v >> 31) & 1;
    s->xer_ov = (v >> 30) & 1;
    s->xer_ca = (v >> 29) & 1;
    s->xer_bc = v & 0x7F;
}

/* ---- integer helpers ------------------------------------------------- */
PPC_INLINE u32 ppc_cntlzw(u32 v) {
    u32 n = 0;
    if (!v) return 32;
    while (!(v & 0x80000000u)) { v <<= 1; n++; }
    return n;
}
PPC_INLINE u32 ppc_divw(u32 a, u32 b) {
    if (b == 0 || (a == 0x80000000u && b == 0xFFFFFFFFu)) return (s32)a < 0 ? 0xFFFFFFFFu : 0;
    return (u32)((s32)a / (s32)b);
}
PPC_INLINE u32 ppc_divwu(u32 a, u32 b) { return b ? a / b : 0; }
PPC_INLINE u32 ppc_sraw(PPCState *s, u32 v, u32 sh) {
    s32 a = (s32)v;
    sh &= 63;
    if (sh > 31) { s->xer_ca = a < 0; return a < 0 ? 0xFFFFFFFFu : 0; }
    s->xer_ca = (a < 0) && (sh != 0) && (v & ((1u << sh) - 1));
    return (u32)(a >> sh);
}
PPC_INLINE s32 ppc_fctiwz(double v) {
    if (v != v) return (s32)0x80000000;
    if (v >= 2147483647.0) return 0x7FFFFFFF;
    if (v <= -2147483648.0) return (s32)0x80000000;
    return (s32)v;
}
PPC_INLINE s32 ppc_fctiw(double v) { return ppc_fctiwz(nearbyint(v)); }

/* ---- interrupts ------------------------------------------------------
 * g_irq_pending is raised by a host timer and by queued callbacks.  Loop
 * back-edges check it, so even a bare `while (flag) {}` gets interrupted. */
extern volatile int g_irq_pending;
void rt_poll(PPCState *s);
#define PPC_POLL(s) do { if (PPC_UNLIKELY(g_irq_pending) && ((s)->msr & 0x8000u)) rt_poll(s); } while (0)

/* ---- runtime services ------------------------------------------------ */
void ppc_call_slow(PPCState *s, u32 addr);
void ppc_bad_branch(PPCState *s, u32 addr);
void ppc_unimpl(PPCState *s, u32 addr, u32 insn);
u32 ppc_timebase(int upper);
void rt_stub(PPCState *s, const char *name); /* hardware-library function with no native replacement yet */

/* ---- paired-single quantised load/store --------------------------------
 * The GQR register selects the element type and a power-of-two scale.
 * Plain floats (type 0) are the common case and stay inline; integer types
 * go through scale tables (2^-n for loads, 2^n for stores). */
extern float ppc_dequant[64], ppc_quant[64];
/* Inline: the movie decoder (movie.rel) runs its pixel loops on these, one call per load/store. */
PPC_INLINE void ppc_psq_load_int(PPCState *s, int fr, u32 ea, int w, u32 g) {
    u32 type = (g >> 16) & 7;
    float k = ppc_dequant[(g >> 24) & 0x3F], a, b = 1.0f;
    switch (type) {
    case 4: a = (float)RD8(ea) * k; if (!w) b = (float)RD8(ea + 1) * k; break;
    case 5: a = (float)RD16(ea) * k; if (!w) b = (float)RD16(ea + 2) * k; break;
    case 6: a = (float)(s8)RD8(ea) * k; if (!w) b = (float)(s8)RD8(ea + 1) * k; break;
    case 7: a = (float)(s16)RD16(ea) * k; if (!w) b = (float)(s16)RD16(ea + 2) * k; break;
    default: a = RDF32(ea); if (!w) b = RDF32(ea + 4); break;
    }
    s->f[fr].d = (double)a;
    s->ps1[fr] = (double)b;
}

PPC_INLINE void ppc_psq_store1(u32 ea, u32 type, float k, double v) {
    float q = (float)v * k;
    if (q != q) q = 0;
    switch (type) {
    case 4: WR8(ea, q < 0 ? 0u : q > 255 ? 255u : (u32)q); break;
    case 5: WR16(ea, q < 0 ? 0u : q > 65535 ? 65535u : (u32)q); break;
    case 6: WR8(ea, (u32)(s32)(q < -128 ? -128 : q > 127 ? 127 : q)); break;
    case 7: WR16(ea, (u32)(s32)(q < -32768 ? -32768 : q > 32767 ? 32767 : q)); break;
    default: WRF32(ea, (float)v); break;
    }
}

PPC_INLINE void ppc_psq_store_int(PPCState *s, int fr, u32 ea, int w, u32 g) {
    u32 type = g & 7, size = type == 4 || type == 6 ? 1 : type == 5 || type == 7 ? 2 : 4;
    float k = ppc_quant[(g >> 8) & 0x3F];
    ppc_psq_store1(ea, type, k, s->f[fr].d);
    if (!w) ppc_psq_store1(ea == PPC_WGPIPE ? ea : ea + size, type, k, s->ps1[fr]);
}

PPC_INLINE void ppc_psq_load(PPCState *s, int fr, u32 ea, int w, int gqr) {
    u32 g = s->spr[912 + gqr];
    if ((g & 0x00070000u) == 0) {
        s->f[fr].d = (double)RDF32(ea);
        s->ps1[fr] = w ? 1.0 : (double)RDF32(ea + 4);
    } else {
        ppc_psq_load_int(s, fr, ea, w, g);
    }
}
PPC_INLINE void ppc_psq_store(PPCState *s, int fr, u32 ea, int w, int gqr) {
    u32 g = s->spr[912 + gqr];
    if ((g & 7u) == 0) {
        WRF32(ea, (float)s->f[fr].d);
        if (!w) WRF32(ea == PPC_WGPIPE ? ea : ea + 4, (float)s->ps1[fr]);
    } else {
        ppc_psq_store_int(s, fr, ea, w, g);
    }
}
/* The same on float registers held in locals by the generated code (recomp.py cache_fprs):
 * *d is f[n], *p is ps1[n].  Everything inlines, so the locals stay in registers. */
PPC_INLINE u64 F2U(double v) { u64 u; memcpy(&u, &v, 8); return u; }
PPC_INLINE double U2F(u64 u) { double v; memcpy(&v, &u, 8); return v; }
PPC_INLINE void ppc_psq_load_p(PPCState *s, double *d, double *p, u32 ea, int w, int gqr) {
    u32 g = s->spr[912 + gqr];
    if ((g & 0x00070000u) == 0) {
        *d = (double)RDF32(ea);
        *p = w ? 1.0 : (double)RDF32(ea + 4);
    } else {
        u32 type = (g >> 16) & 7;
        float k = ppc_dequant[(g >> 24) & 0x3F], a, b = 1.0f;
        switch (type) {
        case 4: a = (float)RD8(ea) * k; if (!w) b = (float)RD8(ea + 1) * k; break;
        case 5: a = (float)RD16(ea) * k; if (!w) b = (float)RD16(ea + 2) * k; break;
        case 6: a = (float)(s8)RD8(ea) * k; if (!w) b = (float)(s8)RD8(ea + 1) * k; break;
        case 7: a = (float)(s16)RD16(ea) * k; if (!w) b = (float)(s16)RD16(ea + 2) * k; break;
        default: a = RDF32(ea); if (!w) b = RDF32(ea + 4); break;
        }
        *d = (double)a;
        *p = (double)b;
    }
}
PPC_INLINE void ppc_psq_store_p(PPCState *s, double d, double p, u32 ea, int w, int gqr) {
    u32 g = s->spr[912 + gqr];
    if ((g & 7u) == 0) {
        WRF32(ea, (float)d);
        if (!w) WRF32(ea == PPC_WGPIPE ? ea : ea + 4, (float)p);
    } else {
        u32 type = g & 7, size = type == 4 || type == 6 ? 1 : type == 5 || type == 7 ? 2 : 4;
        float k = ppc_quant[(g >> 8) & 0x3F];
        ppc_psq_store1(ea, type, k, d);
        if (!w) ppc_psq_store1(ea == PPC_WGPIPE ? ea : ea + size, type, k, p);
    }
}
void ppc_lswi(PPCState *s, int rd, u32 ea, int n);
void ppc_stswi(PPCState *s, int rs, u32 ea, int n);

extern PPCFunc *g_func_table; /* indexed by (addr - g_func_lo) >> 2 */
extern u32 g_func_lo, g_func_span;

PPC_INLINE void ppc_call(PPCState *s, u32 addr) {
    u32 off = addr - g_func_lo;
    PPCFunc f;
    if (off < g_func_span && !(off & 3) && (f = g_func_table[off >> 2]) != 0)
        f(s);
    else
        ppc_call_slow(s, addr);
}

/* Native replacement for a guest function: HLE_FUNC(OSReport) { ... }.
 * recomp.py scans the runtime sources for these and skips the original. */
#define HLE_FUNC(name) void SYM_##name(PPCState *s)
/* HLE_WRAP(name) replaces a guest function but keeps the original, which the
 * wrapper reaches with CALL_ORIG(name). */
#define HLE_WRAP(name) void SYM_##name(PPCState *s)
#define CALL_ORIG(name) ORIG_##name(s)
