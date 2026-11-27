/* The render thread: runs the GL backend (gx_gl.c) beside the game.
 *
 * The game thread (hle_gx.c) decodes and transforms vertices as before, then calls the gxgl_*
 * functions below.  They copy what the backend needs into a ring buffer, and a thread of its own,
 * which owns the GL context, takes the commands in order and calls the gxr_* functions: batching,
 * texture lookup and upload, GL draws, framebuffer copies and presenting all happen there.
 *
 * Ordering rules:
 *  - Commands run in the order they were queued, so framebuffer copies (which stay on the GPU) and
 *    the draws that sample them keep their order.
 *  - The GX state is copied into the queue whenever it changed since the last command that used it.
 *  - Texture images are still read from guest memory, when the render thread draws.  The game may
 *    be at most `gxlag` frames ahead (default 1), which bounds how stale that can be.
 *  - Palettes live in host memory (hle_gx.c GXLoadTlut); an old palette is freed by the render
 *    thread only after the draws queued before it was replaced (gxgl_free_later).
 *  - External framebuffers (movies) are copied into the queue, as the game reuses them.
 *
 * psorecomp.cfg: renderthread=0 calls the backend directly on the game thread (the old way);
 * gxlag=N lets the game run N frames ahead (0: wait until each frame is presented). */
#include "gx.h"
#include "gl_api.h"
#include "prof.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <emmintrin.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <intrin.h>
#define COMPILER_BARRIER() _ReadWriteBarrier()
static SRWLOCK g_mu = SRWLOCK_INIT;
static CONDITION_VARIABLE g_cv_work = CONDITION_VARIABLE_INIT, g_cv_room = CONDITION_VARIABLE_INIT;
static void mu_lock(void) { AcquireSRWLockExclusive(&g_mu); }
static void mu_unlock(void) { ReleaseSRWLockExclusive(&g_mu); }
static void cv_wait(CONDITION_VARIABLE *cv) { SleepConditionVariableSRW(cv, &g_mu, INFINITE, 0); }
static void cv_signal(CONDITION_VARIABLE *cv) { WakeConditionVariable(cv); }
#define CV_WORK (&g_cv_work)
#define CV_ROOM (&g_cv_room)
#else
#include <pthread.h>
#include <sys/mman.h>
#define COMPILER_BARRIER() __asm__ volatile("" ::: "memory")
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv_work = PTHREAD_COND_INITIALIZER, g_cv_room = PTHREAD_COND_INITIALIZER;
static void mu_lock(void) { pthread_mutex_lock(&g_mu); }
static void mu_unlock(void) { pthread_mutex_unlock(&g_mu); }
static void cv_wait(pthread_cond_t *cv) { pthread_cond_wait(cv, &g_mu); }
static void cv_signal(pthread_cond_t *cv) { pthread_cond_signal(cv); }
#define CV_WORK (&g_cv_work)
#define CV_ROOM (&g_cv_room)
#endif

/* ---- the ring ---------------------------------------------------------------------------------
 * One writer (the game thread), one reader (the render thread).  g_head and g_tail count bytes
 * from the start and only grow; a command never wraps around the end (a CMD_WRAP fills the rest).
 * Aligned 64-bit loads and stores are atomic on x86-64 and its stores are not reordered with each
 * other, so a compiler barrier orders the data before the counter; the sleep/wake handshakes use a
 * full fence (store the flag, fence, read the counter) so that no wake-up is lost. */
/* Small enough to stay in the CPU cache: with a 48 MiB ring every draw wrote to memory that was not
 * cached (each line fetched from RAM first), which cost the game thread ~2.4 us per primitive.
 * ringkb=N in psorecomp.cfg; commands bigger than a quarter of it go in a buffer of their own. */
static u32 g_ring_size = 2048u << 10;
#define RING_SIZE g_ring_size
enum { CMD_WRAP = 1, CMD_STATE, CMD_DRAW, CMD_PRESENT, CMD_XFB, CMD_COPY, CMD_INVAL, CMD_FREE, CMD_HEAP };
typedef struct { u32 type, size; } CmdHdr;
typedef struct { CmdHdr h; int mode, nv, nidx, pad; u64 seq; /* vertex job to wait for, 0: none */ } CmdDraw;
typedef struct { CmdHdr h; int clear, pad; float cc[4]; } CmdPresent;
typedef struct { CmdHdr h; int w, h2; } CmdXfb;
typedef struct { CmdHdr h; u32 dest; int src[4], dw, dh, clear; float cc[4]; } CmdCopy;
typedef struct { CmdHdr h; void *p; } CmdFree; /* also CMD_HEAP: run the command at p, then free it */

static u8 *g_ring;
/* What each side writes is kept on cache lines of its own (see prof.h). */
typedef struct RT_ALIGN64 {
    volatile u64 head;        /* published end of the queued commands */
    volatile int writer_waiting;
    volatile u32 frames_sent;
} WriterShared;
typedef struct RT_ALIGN64 {
    volatile u64 tail;        /* end of the commands done */
    volatile int reader_sleeping;
    volatile u32 frames_done;
} ReaderShared;
static WriterShared g_w;
static ReaderShared g_r;
#define g_head g_w.head
#define g_tail g_r.tail
#define g_writer_waiting g_w.writer_waiting
#define g_reader_sleeping g_r.reader_sleeping
#define g_frames_sent g_w.frames_sent
#define g_frames_done g_r.frames_done
/* game thread only: where the next command goes (ahead of g_head until published), and the last
 * tail seen (re-read only when the ring looks full) */
static u64 g_wpos, g_tail_seen;
#define PUBLISH_BYTES (64u << 10) /* publish in chunks: each publish moves a cache line to the reader */
static int g_threaded = -1, g_lag = 1;

/* game thread only */
static GxState g_sent;
static int g_sent_valid;

int gxgl_threaded(void) { return g_threaded > 0; }

#define ALIGN16(n) (((n) + 15u) & ~15u)

static void publish(void);

/* Wait (game thread) until cond() holds; the render thread signals CV_ROOM as it makes progress. */
static void writer_wait(int (*cond)(void *), void *arg) {
    PF_BEGIN();
    publish(); /* the render thread must see everything queued, or it may never catch up */
    {   /* the render thread usually frees room within microseconds: look before sleeping */
        u64 t0 = rt_host_nanos();
        int k = 0;
        while (!cond(arg)) {
            _mm_pause();
            if (++k == 64) {
                k = 0;
                if (rt_host_nanos() - t0 > 2000000u) break;
            }
        }
    }
    mu_lock();
    g_writer_waiting = 1;
    _mm_mfence();
    while (!cond(arg)) cv_wait(CV_ROOM);
    g_writer_waiting = 0;
    mu_unlock();
    PF_END(PF_WAIT);
}

static int has_room(void *arg) { return g_wpos + *(const u64 *)arg - g_tail <= RING_SIZE; }

/* Make everything queued so far visible to the render thread (and wake it if it sleeps). */
static void publish(void) {
    if (g_head == g_wpos) return;
    COMPILER_BARRIER();
    g_head = g_wpos;
    _mm_mfence();
    if (g_reader_sleeping) {
        mu_lock();
        cv_signal(CV_WORK);
        mu_unlock();
    }
}

static void need_room(u64 bytes) {
    if (g_wpos + bytes - g_tail_seen <= RING_SIZE) return;
    g_tail_seen = g_tail;
    if (g_wpos + bytes - g_tail_seen <= RING_SIZE) return;
    writer_wait(has_room, &bytes);
    g_tail_seen = g_tail;
}

/* Room for a command of `size` bytes (header included), contiguous in the ring. */
static void *g_big; /* the command being built in a buffer of its own */
static void *cmd_begin(u32 type, u32 size) {
    u32 at;
    CmdHdr *h;
    size = ALIGN16(size);
    if (size > RING_SIZE / 4) {
        h = (CmdHdr *)malloc(size);
        if (!h) rt_fatal(g_cur_cpu, "no memory for a render command of %u bytes", size);
        h->type = type;
        h->size = size;
        g_big = h;
        return h;
    }
    at = (u32)(g_wpos % RING_SIZE);
    if (at + size > RING_SIZE) { /* fill the rest of the ring and start again at the front */
        u64 need = RING_SIZE - at;
        need_room(need);
        h = (CmdHdr *)(g_ring + at);
        h->type = CMD_WRAP;
        h->size = (u32)need;
        g_wpos += need;
    }
    need_room(size);
    h = (CmdHdr *)(g_ring + g_wpos % RING_SIZE);
    h->type = type;
    h->size = size;
    return h;
}
static void cmd_end(void *cmd) {
    if (cmd == g_big) {
        CmdFree *f;
        g_big = NULL;
        f = (CmdFree *)cmd_begin(CMD_HEAP, sizeof *f);
        f->p = cmd;
        cmd = f;
    }
    g_wpos += ((CmdHdr *)cmd)->size;
    if (g_wpos - g_head >= PUBLISH_BYTES) publish();
}

/* Whether two states differ.  The PS4's memcmp goes a byte at a time: 1.7 us for the whole state,
 * paid on every primitive (about 5 ms a frame in a busy scene).  Eight bytes at a time is ~20x faster. */
static int state_differs(const GxState *a, const GxState *b) {
    const u8 *p = (const u8 *)a, *q = (const u8 *)b;
    size_t i, n = sizeof *a & ~(size_t)7;
    u64 d = 0;
    for (i = 0; i < n; i += 8) {
        u64 x, y;
        memcpy(&x, p + i, 8);
        memcpy(&y, q + i, 8);
        d |= x ^ y;
    }
    for (; i < sizeof *a; i++) d |= (u64)(p[i] ^ q[i]);
    return d != 0;
}

static void sync_state(const GxState *st) {
    if (!g_sent_valid || state_differs(st, &g_sent)) {
        CmdHdr *c = (CmdHdr *)cmd_begin(CMD_STATE, sizeof(CmdHdr) + 16 + sizeof(GxState));
        memcpy((u8 *)c + 16, st, sizeof *st);
        cmd_end(c);
        g_sent = *st;
        g_sent_valid = 1;
    }
}

/* ---- the vertex worker ------------------------------------------------------------------------
 * One writer (the game thread) and one reader (the worker), like the ring: job i (counting from 0)
 * is number i + 1, and once the worker has done it the tail is i + 1, so "job n is done" is
 * tail >= n.  The jobs' inputs and outputs live in the draws' queue slots, which the render thread
 * frees only after drawing, and it draws only finished jobs. */
#define VJ_N 8192
static GxVJob g_vj[VJ_N];
typedef struct RT_ALIGN64 { volatile u64 head; } VjWriter;
typedef struct RT_ALIGN64 { volatile u64 tail; volatile int sleeping; } VjReader;
static VjWriter g_vjw;
static VjReader g_vjr;
static int g_vj_on;
static u64 g_vj_frame_seq; /* the last job of the frame before this one */

/* At each frame's end the worker must have finished the frame before it: the game rewrites vertex
 * arrays that the worker reads from guest memory, as it expects of the real GPU, which is never
 * more than a frame behind. */
static void vjob_frame_end(void) {
    if (!g_vj_on) return;
    if ((s64)(g_vjr.tail - g_vj_frame_seq) < 0) {
        PF_BEGIN();
        gxgl_vjob_wait(g_vj_frame_seq);
        PF_END(PF_WAIT);
    }
    g_vj_frame_seq = g_vjw.head;
}

#ifdef _WIN32
static SRWLOCK g_vmu = SRWLOCK_INIT;
static CONDITION_VARIABLE g_vcv = CONDITION_VARIABLE_INIT;
static void vmu_lock(void) { AcquireSRWLockExclusive(&g_vmu); }
static void vmu_unlock(void) { ReleaseSRWLockExclusive(&g_vmu); }
static void vcv_wait(void) { SleepConditionVariableSRW(&g_vcv, &g_vmu, INFINITE, 0); }
static void vcv_signal(void) { WakeConditionVariable(&g_vcv); }
#else
static pthread_mutex_t g_vmu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_vcv = PTHREAD_COND_INITIALIZER;
static void vmu_lock(void) { pthread_mutex_lock(&g_vmu); }
static void vmu_unlock(void) { pthread_mutex_unlock(&g_vmu); }
static void vcv_wait(void) { pthread_cond_wait(&g_vcv, &g_vmu); }
static void vcv_signal(void) { pthread_cond_signal(&g_vcv); }
#endif

int gxgl_vjob_on(void) { return g_vj_on; }
u64 gxgl_vjob_next_seq(void) { return g_vjw.head + 1; }

/* Spin: the worker finishes a job in microseconds, and the waits are short and rare. */
void gxgl_vjob_wait(u64 seq) {
    if (!seq || (s64)(g_vjr.tail - seq) >= 0) return;
    while ((s64)(g_vjr.tail - seq) < 0) _mm_pause();
}
void gxgl_vjob_wait_all(void) { if (g_vj_on) gxgl_vjob_wait(g_vjw.head); }

void gxgl_vjob_submit(const GxVJob *j) {
    if (g_vjw.head - g_vjr.tail >= VJ_N) {
        PF_BEGIN();
        gxgl_vjob_wait(g_vjw.head - VJ_N + 1);
        PF_END(PF_WAIT);
    }
    g_vj[g_vjw.head % VJ_N] = *j;
    COMPILER_BARRIER();
    g_vjw.head++;
    _mm_mfence(); /* the job count before the sleeping flag: no lost wake-up */
    if (g_vjr.sleeping) {
        vmu_lock();
        vcv_signal();
        vmu_unlock();
    }
}

static void vworker_loop(void) {
    printf("[gx] vertex worker running\n");
    for (;;) {
        u64 t = g_vjr.tail;
        if (t == g_vjw.head) { /* look for a while (rtspin, as the render thread), then sleep */
            u64 t0 = rt_host_nanos();
            int k = 0;
            while (t == g_vjw.head) {
                _mm_pause();
                if (++k == 64) {
                    k = 0;
                    if (rt_host_nanos() - t0 > 1000000u) break;
                }
            }
            if (t == g_vjw.head) {
                vmu_lock();
                g_vjr.sleeping = 1;
                _mm_mfence();
                while (t == g_vjw.head) vcv_wait();
                g_vjr.sleeping = 0;
                vmu_unlock();
            }
        }
        COMPILER_BARRIER();
        gxv_run(&g_vj[t % VJ_N]);
        COMPILER_BARRIER();
        g_vjr.tail = t + 1;
    }
}

/* ---- the render thread ------------------------------------------------------------------------ */
static GxState g_rstate;

static void run_command(CmdHdr *h);
static void run_command(CmdHdr *h) {
    switch (h->type) {
    case CMD_STATE: memcpy(&g_rstate, (u8 *)h + 16, sizeof g_rstate); break;
    case CMD_DRAW: {
        CmdDraw *d = (CmdDraw *)h;
        GxOutVtx *v = (GxOutVtx *)(d + 1);
        u16 *idx = (u16 *)(v + d->nv);
        if (d->seq && (s64)(g_vjr.tail - d->seq) < 0) {
            PF_BEGIN();
            gxgl_vjob_wait(d->seq);
            PF_END(PF_VWAIT);
        }
        COMPILER_BARRIER();
        gxr_draw(&g_rstate, d->mode, v, d->nv, d->nidx ? idx : NULL, d->nidx);
        break;
    }
    case CMD_PRESENT: {
        CmdPresent *p = (CmdPresent *)h;
        gxr_present(&g_rstate, p->clear, p->cc);
        g_frames_done++;
        break;
    }
    case CMD_XFB: {
        CmdXfb *x = (CmdXfb *)h;
        gxr_present_xfb((const u8 *)(x + 1), x->w, x->h2);
        g_frames_done++;
        break;
    }
    case CMD_COPY: {
        CmdCopy *c = (CmdCopy *)h;
        gxr_copy_tex(&g_rstate, c->dest, c->src, c->dw, c->dh, c->clear, c->cc);
        break;
    }
    case CMD_INVAL: gxr_invalidate_textures(); break;
    case CMD_FREE: free(((CmdFree *)h)->p); break;
    case CMD_HEAP:
        run_command((CmdHdr *)((CmdFree *)h)->p);
        free(((CmdFree *)h)->p);
        break;
    default: break; /* CMD_WRAP */
    }
}

static void render_loop(void) {
    if (!rt_gl_acquire()) rt_fatal(g_cur_cpu, "the render thread cannot take the GL context");
    printf("[gx] render thread running\n");
    for (;;) {
        CmdHdr *h;
        if (g_tail == g_head) {
            /* Keep looking for a while before sleeping: the game queues a draw every few
             * microseconds, and waking a sleeping thread for each one cost the game thread
             * ~12 ms per Pioneer 2 frame (100,000 wake-ups per 5 s).  rtspin=<us>, default 1000. */
            static u64 spin_ns = (u64)-1;
            PF_BEGIN();
            if (spin_ns == (u64)-1) {
                const char *v = rt_config("rtspin");
                spin_ns = (v ? (u64)atoi(v) : 1000u) * 1000u;
            }
            if (spin_ns) {
                u64 t0 = rt_host_nanos();
                int k = 0;
                while (g_tail == g_head) {
                    _mm_pause();
                    if (++k == 64) {
                        k = 0;
                        if (rt_host_nanos() - t0 > spin_ns) break;
                    }
                }
            }
            if (g_tail != g_head) {
                PF_END(PF_RIDLE);
                goto have_work;
            }
            mu_lock();
            g_reader_sleeping = 1;
            _mm_mfence();
            while (g_tail == g_head) cv_wait(CV_WORK);
            g_reader_sleeping = 0;
            mu_unlock();
            PF_END(PF_RIDLE);
        }
    have_work:
        COMPILER_BARRIER();
        h = (CmdHdr *)(g_ring + g_tail % RING_SIZE);
        run_command(h);
        COMPILER_BARRIER();
        g_tail += h->size;
        _mm_mfence();
        if (g_writer_waiting) {
            mu_lock();
            cv_signal(CV_ROOM);
            mu_unlock();
        }
    }
}

#ifdef _WIN32
static DWORD WINAPI render_main(LPVOID arg) { (void)arg; render_loop(); return 0; }
static DWORD WINAPI vworker_main(LPVOID arg) { (void)arg; rt_thread_role(RT_THREAD_VERTEX); vworker_loop(); return 0; }
static int spawn(DWORD (WINAPI *fn)(LPVOID)) {
    return CreateThread(NULL, 16u << 20, fn, NULL, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL) != NULL;
}
static int start_thread(void) { return spawn(render_main); }
static int start_vworker(void) { return spawn(vworker_main); }
#else
static void *render_main(void *arg) { (void)arg; rt_thread_role(RT_THREAD_RENDER); render_loop(); return NULL; }
static void *vworker_main(void *arg) { (void)arg; rt_thread_role(RT_THREAD_VERTEX); vworker_loop(); return NULL; }
static int spawn(void *(*fn)(void *)) {
    /* a stack of our own: the console does not reliably honour a size request (see main.c) */
    size_t size = 16u << 20;
    void *stack = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    pthread_attr_t attr;
    pthread_t t;
    pthread_attr_init(&attr);
    if (stack == MAP_FAILED || pthread_attr_setstack(&attr, stack, size) != 0) pthread_attr_setstacksize(&attr, size);
    return pthread_create(&t, &attr, fn, NULL) == 0;
}
static int start_thread(void) { return spawn(render_main); }
static int start_vworker(void) { return spawn(vworker_main); }
#endif

/* ---- what hle_gx.c calls ---------------------------------------------------------------------- */
void gxgl_init(void) {
    const char *c = rt_config("renderthread"), *l = rt_config("gxlag");
    gxr_init(); /* on this thread, which created the context: builds the shaders */
    if (l) g_lag = atoi(l) < 0 ? 0 : atoi(l);
    {
        const char *r = rt_config("ringkb");
        if (r && atoi(r) >= 256) g_ring_size = (u32)atoi(r) << 10;
    }
    g_threaded = !(c && *c == '0');
    if (g_threaded) {
        g_ring = (u8 *)malloc(RING_SIZE);
        if (!g_ring || !rt_gl_release() || !start_thread()) {
            printf("[gx] no render thread; drawing on the game thread\n");
            free(g_ring);
            g_ring = NULL;
            g_threaded = 0;
            rt_gl_acquire();
        }
    }
    printf("[gx] render thread %s, game may run %d frame(s) ahead\n", g_threaded ? "on" : "off", g_lag);
    if (g_threaded) { /* the vertex worker needs the render thread: its output goes into the queue */
        const char *w = rt_config("vtxworker");
        if (!(w && *w == '0')) g_vj_on = start_vworker();
        printf("[gx] vertex worker %s\n", g_vj_on ? "on" : "off");
    }
    {   /* What the per-primitive bookkeeping costs on this machine: the game thread spends ~2.4 us per
         * primitive outside vertex work, and the profiler's own timer reads are a suspect. */
        enum { N = 200000 };
        static GxState a, b;
        volatile u64 sink = 0;
        u64 t0, t1, t2, t3, t4;
        int i;
        t0 = rt_host_nanos();
        for (i = 0; i < N; i++) sink += pf_now();
        t1 = rt_host_nanos();
        for (i = 0; i < N; i++) { b.tex[7].tlut_name = (u8)i; sink += (u64)state_differs(&a, &b); } /* differs at the end */
        t2 = rt_host_nanos();
        for (i = 0; i < N / 100; i++) sink += rt_host_nanos();
        t3 = rt_host_nanos();
        for (i = 0; i < N; i++) { b.num_tev = (u8)i; memcpy(&a, &b, sizeof a); sink += a.tex[7].tlut_name; }
        t4 = rt_host_nanos();
        printf("[gx] costs: profiler timer read %.1f ns, GX state compare %.1f ns (%u bytes), host clock read %.1f ns, "
               "copying the state %.1f ns\n",
               (double)(t1 - t0) / N, (double)(t2 - t1) / N, (u32)sizeof a, (double)(t3 - t2) / (N / 100),
               (double)(t4 - t3) / N);
        (void)sink;
    }
}

void gxgl_draw(const GxState *st, int gl_mode, const GxOutVtx *v, int nv, const u16 *idx, int nidx) {
    CmdDraw *d;
    size_t vbytes = sizeof(GxOutVtx) * (size_t)nv, ibytes = idx ? sizeof(u16) * (size_t)nidx : 0;
    if (!gxgl_threaded()) {
        gxr_draw(st, gl_mode, v, nv, idx, nidx);
        return;
    }
    sync_state(st);
    d = (CmdDraw *)cmd_begin(CMD_DRAW, (u32)(sizeof *d + vbytes + ibytes));
    d->mode = gl_mode;
    d->nv = nv;
    d->nidx = idx ? nidx : 0;
    memcpy(d + 1, v, vbytes);
    if (ibytes) memcpy((u8 *)(d + 1) + vbytes, idx, ibytes);
    cmd_end(d);
}

/* The same as gxgl_draw, but the caller writes the vertices (and indices) straight into the queue:
 * gxgl_draw_begin returns 0 when there is no render thread (then use gxgl_draw), otherwise room for
 * nv vertices and nidx indices; gxgl_draw_end queues it.  Nothing else may be queued in between. */
static CmdDraw *g_open_draw;
int gxgl_draw_begin(const GxState *st, int nv, int nidx, GxOutVtx **v, u16 **idx, size_t extra, void **extra_p) {
    CmdDraw *d;
    size_t vbytes = sizeof(GxOutVtx) * (size_t)nv, at;
    if (!gxgl_threaded()) return 0;
    sync_state(st);
    at = ALIGN16(sizeof *d + vbytes + sizeof(u16) * (size_t)nidx); /* where the extra bytes go */
    d = (CmdDraw *)cmd_begin(CMD_DRAW, (u32)(at + extra));
    d->nv = nv;
    d->nidx = nidx;
    d->seq = 0;
    *v = (GxOutVtx *)(d + 1);
    *idx = (u16 *)((u8 *)(d + 1) + vbytes);
    if (extra_p) *extra_p = extra ? (u8 *)d + at : NULL;
    g_open_draw = d;
    return 1;
}
void gxgl_draw_end(int gl_mode, int nidx, u64 seq) {
    CmdDraw *d = g_open_draw;
    g_open_draw = NULL;
    d->mode = gl_mode;
    d->nidx = nidx; /* may be fewer than reserved (0: no index list) */
    d->seq = seq;
    cmd_end(d);
}

static int caught_up(void *arg) { (void)arg; return (u32)(g_frames_sent - g_frames_done) <= (u32)g_lag; }

static void frame_queued(void) {
    vjob_frame_end();
    publish();
    g_frames_sent++;
    if ((u32)(g_frames_sent - g_frames_done) > (u32)g_lag) writer_wait(caught_up, NULL);
}

void gxgl_present(const GxState *st, int clear, const float clear_color[4]) {
    extern void rt_card_tick(void);
    rt_hitch_frame();
    rt_card_tick(); /* memory card writes belong to the game thread */
    if (!gxgl_threaded()) {
        gxr_present(st, clear, clear_color);
        return;
    }
    sync_state(st);
    {
        CmdPresent *p = (CmdPresent *)cmd_begin(CMD_PRESENT, sizeof(CmdPresent));
        p->clear = clear;
        memcpy(p->cc, clear_color, sizeof p->cc);
        cmd_end(p);
    }
    frame_queued();
}

void gxgl_present_xfb(u32 addr, int w, int h) {
    size_t bytes = (size_t)w * (size_t)h * 2;
    extern void rt_card_tick(void);
    rt_hitch_frame();
    rt_card_tick();
    if (!gxgl_threaded()) {
        gxr_present_xfb((const u8 *)GUEST_PTR(addr), w, h);
        return;
    }
    {
        CmdXfb *x = (CmdXfb *)cmd_begin(CMD_XFB, (u32)(sizeof *x + bytes));
        x->w = w;
        x->h2 = h;
        memcpy(x + 1, GUEST_PTR(addr), bytes);
        cmd_end(x);
    }
    frame_queued();
}

void gxgl_copy_tex(const GxState *st, u32 dest, int src[4], int dw, int dh, int clear, const float clear_color[4]) {
    CmdCopy *c;
    if (!gxgl_threaded()) {
        gxr_copy_tex(st, dest, src, dw, dh, clear, clear_color);
        return;
    }
    sync_state(st);
    c = (CmdCopy *)cmd_begin(CMD_COPY, sizeof *c);
    c->dest = dest;
    memcpy(c->src, src, sizeof c->src);
    c->dw = dw;
    c->dh = dh;
    c->clear = clear;
    memcpy(c->cc, clear_color, sizeof c->cc);
    cmd_end(c);
}

void gxgl_invalidate_textures(void) {
    if (!gxgl_threaded()) {
        gxr_invalidate_textures();
        return;
    }
    cmd_end(cmd_begin(CMD_INVAL, sizeof(CmdHdr)));
}

void gxgl_free_later(void *p) {
    CmdFree *f;
    if (!p) return;
    if (!gxgl_threaded()) {
        free(p);
        return;
    }
    f = (CmdFree *)cmd_begin(CMD_FREE, sizeof *f);
    f->p = p;
    cmd_end(f);
}
