/* Timed sections: where the game thread's time goes.
 *
 *     PF_BEGIN();  ...work...  PF_END(PF_VERTS);
 *
 * Sections nest (the report gives each one's own total, including what is
 * nested inside it):
 *
 *     PF_PRIM     one GX primitive, start to finish (hle_gx.c draw_primitive)
 *       PF_VERTS    decoding and transforming its vertices
 *         PF_DECODE   just the decoding (the rest of PF_VERTS is transform and lighting)
 *       PF_DRAW     gxgl_draw
 *         PF_PROG     shader lookup
 *         PF_BIND     texture lookup (PF_UPLOAD: decoding and uploading one)
 *         PF_DEFER    widescreen HUD check
 *         PF_BATCH    adding to / flushing the batch
 *           PF_SUBMIT   the GL draw call itself
 *     PF_HUD      flushing deferred HUD draws
 *     PF_SWAP     presenting the frame
 *     PF_COPY     a GX framebuffer copy
 *     PF_IDLE     every guest thread is waiting (for the retrace, usually): time to spare
 *     PF_AUDIO    mixing one audio frame
 *     PF_WAIT     the game thread waiting for the render thread (gx_thread.c: ring full, or a frame behind)
 *     PF_RIDLE    the render thread waiting for work
 *
 * With the render thread (gx_thread.c), PF_DRAW and everything under it, PF_HUD, PF_SWAP and PF_COPY
 * are timed on that thread; PF_PRIM then only covers decoding, transforming and queueing.
 *
 * Whatever is not inside PF_PRIM, PF_HUD, PF_SWAP, PF_COPY, PF_IDLE or PF_AUDIO is the game's
 * own code (and the rest of the runtime).  gxgl_profile (gx_gl.c) formats
 * the totals; on the PS4 the heartbeat thread logs them. */
#pragma once
#include "runtime.h"

enum { PF_PRIM, PF_VERTS, PF_DECODE, PF_DRAW, PF_PROG, PF_BIND, PF_UPLOAD, PF_DEFER, PF_BATCH, PF_SUBMIT, PF_HUD, PF_SWAP, PF_COPY, PF_IDLE, PF_AUDIO, PF_WAIT, PF_RIDLE, PF_VWAIT, PF_N };
/* With the vertex worker (gx_thread.c), PF_VERTS is timed on the worker (its busy time), and
 * PF_VWAIT is the render thread waiting for it to finish a draw's vertices. */
/* Each section's totals sit on a cache line of their own: the game thread and the render thread
 * update different sections all the time, and sharing lines made the CPU pass them back and forth
 * on nearly every draw. */
#ifdef _MSC_VER
#define RT_ALIGN64 __declspec(align(64))
#else
#define RT_ALIGN64 __attribute__((aligned(64)))
#endif
typedef struct RT_ALIGN64 PfSlot { u64 ticks; u32 n; } PfSlot;
extern PfSlot g_pf[PF_N];
#define g_pf_ticks(i) (g_pf[i].ticks)
#define g_pf_n(i) (g_pf[i].n)
extern PfSlot g_pf_light; /* .n: light terms evaluated (hle_gx.c light_channel), reported as "lights" */
#define g_pf_lterms (g_pf_light.n)

#if defined(__x86_64__) && !defined(_WIN32)
/* the time-stamp counter: cheap enough to use around every primitive */
static inline u64 pf_now(void) { return __builtin_ia32_rdtsc(); }
#else
static inline u64 pf_now(void) { return rt_host_nanos(); }
#endif

#define PF_BEGIN() u64 pf_t0 = pf_now()
#define PF_END(what) (g_pf[what].ticks += pf_now() - pf_t0, g_pf[what].n++)

/* hitch.c: a game-thread frame far longer than usual gets a log line saying where its time went.
 * rt_hitch_frame runs at every present on the game thread; rt_hitch_sample takes the guest pc the
 * PS4 heartbeat samples every millisecond; disc reads add their time and size. */
void rt_hitch_frame(void);
void rt_hitch_sample(u32 pc);
extern u64 g_hitch_read_ns;
extern u32 g_hitch_read_bytes;
extern u32 g_hitch_verts;
