/* Movies.
 *
 * Frame hand-off: the game notes each decoded frame as "pending" and converts
 * it into the display framebuffer at the next video retrace.  On the console
 * the decoder needs longer than that to produce another picture, so the frame
 * is still intact.  Here the decoder is many times faster and can reuse the
 * buffer first, which showed up as two frames mixed in horizontal streaks.
 * So the frame is converted and shown the moment it is handed over.
 *
 * Native player: every movie on the disc is MPEG-1 video, 640x480 at 29.97
 * frames a second, with no sound of its own (the music is an ADX file played
 * alongside).  The title-screen ones (psogc_j.sfd, psogc_j2.sfd) are a bare
 * video stream and go straight into the display framebuffer; the ending ones
 * (ending_normal.sfd, or ult01-04.sfd played back to back) are an MPEG program
 * stream and go into a texture the game draws over the screen.  The game's own
 * decoder (CRI Sofdec, in movie.rel) runs as recompiled PowerPC code and on the
 * PS4 cannot keep up: the title movie stuttered at about half speed.  So the
 * movies are decoded here with pl_mpeg on a thread of their own, a few frames
 * ahead, already in the layout they are shown in; the game thread only copies
 * in the frame that is due, paced by the clock so the picture stays in step
 * with the music.  (Decoding on the game thread held it up for 40-60 ms now and
 * then, on disc reads and big frames, and the game's sound, which it also
 * produces, ran dry.) */
#include "runtime.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
typedef CRITICAL_SECTION nm_mutex;
typedef CONDITION_VARIABLE nm_cond;
#define NM_LOCK() EnterCriticalSection(&g_nm.m)
#define NM_UNLOCK() LeaveCriticalSection(&g_nm.m)
#define NM_WAIT() SleepConditionVariableCS(&g_nm.c, &g_nm.m, INFINITE)
#define NM_WAKE() WakeAllConditionVariable(&g_nm.c)
#else
#include <pthread.h>
#include <sys/mman.h>
typedef pthread_mutex_t nm_mutex;
typedef pthread_cond_t nm_cond;
#define NM_LOCK() pthread_mutex_lock(&g_nm.m)
#define NM_UNLOCK() pthread_mutex_unlock(&g_nm.m)
#define NM_WAIT() pthread_cond_wait(&g_nm.c, &g_nm.m)
#define NM_WAKE() pthread_cond_broadcast(&g_nm.c)
#endif

#include <stdio.h> /* pl_mpeg.h uses FILE without including it (MSVC) */
#define PL_MPEG_IMPLEMENTATION
#include "../third_party/pl_mpeg/pl_mpeg.h"

/* void TMovie__sub_80143C94(int frame_addr, int width, int height) */
HLE_FUNC(TMovie__sub_80143C94) {
    WR32(ADDR_movie_pending_frame_addr, ARG(0));
    WR32(ADDR_movie_pending_frame_width, ARG(1));
    WR32(ADDR_movie_pending_frame_height, ARG(2));
    SYM_flip_frame_buffer__6TMovieFv(s);
}

/* Offsets in the game's movie player object (MovieState in the decomp). */
#define MV_IFACE 0x04  /* the Sofdec handle */
#define MV_STATUS 0x58 /* last player status: 2 playing, 3 finished */
#define MV_NAME 0xA4   /* file name */
#define MV_XFB 0xCC    /* nonzero: frames go to the display framebuffer, else to the capture texture */

#define NM_W 640
#define NM_H 480
#define NM_XFB_BYTES (NM_W * NM_H * 2) /* YUYV */
#define NM_TEX_BYTES (NM_W * NM_H * 4) /* GX RGBA8 */
#define NM_SLOTS 4                     /* frames decoded ahead */
#define NM_FILES 8                     /* longest playlist */

enum { CMD_NONE, CMD_OPEN, CMD_CLOSE };

/* Shared between the game thread and the decoder thread; under m unless noted.  Frames are
 * numbered from 0 across the whole playlist; frame k sits in slot k % NM_SLOTS while
 * taken <= k < ready.  The decoder fills slot ready % NM_SLOTS outside the lock, which is only
 * free once ready - taken < NM_SLOTS. */
static struct {
    nm_mutex m;
    nm_cond c;
    int thread_on;
    int cmd;
    char path[NM_FILES][768];
    int nfiles;
    int tex;         /* frames in texture layout, not framebuffer */
    int opened;      /* answer to CMD_OPEN: 1 playing, 0 failed, -1 not yet */
    double fps;
    unsigned gen;    /* bumped by every open and close; a frame decoded for an older one is dropped */
    int ready, taken, eos;
    u8 *slot[NM_SLOTS];
    /* game thread only */
    u32 player;      /* guest address of the player object using the native decoder, 0 if none */
    u64 start;       /* host time the first frame was shown */
    int shown;
} g_nm;

/* ---- decoding (decoder thread) ------------------------------------------------------------- */

/* A movie file: a bare video stream (starts with a sequence header) or a program stream. */
typedef struct {
    plm_t *ps;
    plm_video_t *es;
} NmSrc;

static void src_close(NmSrc *m) {
    if (m->ps) plm_destroy(m->ps);
    if (m->es) plm_video_destroy(m->es);
    m->ps = NULL;
    m->es = NULL;
}

static int src_open(NmSrc *m, const char *path) {
    u8 head[4] = { 0 };
    FILE *f = fopen(path, "rb");
    int w = 0, h = 0, ok;
    if (!f) return 0;
    ok = fread(head, 1, 4, f) == 4;
    fclose(f);
    if (!ok) return 0;
    if (head[0] == 0 && head[1] == 0 && head[2] == 1 && head[3] == 0xBA) {
        m->ps = plm_create_with_filename(path);
        if (m->ps) {
            plm_set_audio_enabled(m->ps, 0);
            if (plm_has_headers(m->ps)) {
                w = plm_get_width(m->ps);
                h = plm_get_height(m->ps);
            }
        }
    } else {
        plm_buffer_t *b = plm_buffer_create_with_filename(path);
        if (b) m->es = plm_video_create_with_buffer(b, 1);
        if (m->es && plm_video_has_header(m->es)) {
            w = plm_video_get_width(m->es);
            h = plm_video_get_height(m->es);
        }
    }
    if (w != NM_W || h != NM_H) {
        src_close(m);
        return 0;
    }
    return 1;
}

static double src_fps(NmSrc *m) { return m->ps ? plm_get_framerate(m->ps) : plm_video_get_framerate(m->es); }
static plm_frame_t *src_decode(NmSrc *m) { return m->ps ? plm_decode_video(m->ps) : plm_video_decode(m->es); }

/* The planar 4:2:0 picture as the YUYV the video interface shows: Y0 U Y1 V per pixel pair. */
static void pack_xfb(const plm_frame_t *f, u8 *d) {
    int x, y;
    for (y = 0; y < NM_H; y++) {
        const u8 *ly = f->y.data + (size_t)y * f->y.width;
        const u8 *lu = f->cb.data + (size_t)(y >> 1) * f->cb.width;
        const u8 *lv = f->cr.data + (size_t)(y >> 1) * f->cr.width;
        for (x = 0; x < NM_W; x += 2, d += 4) {
            d[0] = ly[x];
            d[1] = lu[x >> 1];
            d[2] = ly[x + 1];
            d[3] = lv[x >> 1];
        }
    }
}

static u8 clamp8(int v) { return (u8)(v < 0 ? 0 : v > 255 ? 255 : v); }

/* The picture as a GX RGBA8 texture: 4x4 tiles, each 16 alpha-red pairs then 16 green-blue
 * pairs.  BT.601 video range, as MPEG-1 is. */
static void pack_tex(const plm_frame_t *f, u8 *d) {
    int tx, ty, px, py;
    for (ty = 0; ty < NM_H; ty += 4)
        for (tx = 0; tx < NM_W; tx += 4, d += 64)
            for (py = 0; py < 4; py++) {
                int y = ty + py;
                const u8 *ly = f->y.data + (size_t)y * f->y.width;
                const u8 *lu = f->cb.data + (size_t)(y >> 1) * f->cb.width;
                const u8 *lv = f->cr.data + (size_t)(y >> 1) * f->cr.width;
                for (px = 0; px < 4; px++) {
                    int x = tx + px, i = (py * 4 + px) * 2;
                    int c = (ly[x] - 16) * 298, u = lu[x >> 1] - 128, v = lv[x >> 1] - 128;
                    d[i] = 0xFF;
                    d[i + 1] = clamp8((c + 409 * v + 128) >> 8);
                    d[32 + i] = clamp8((c - 100 * u - 208 * v + 128) >> 8);
                    d[32 + i + 1] = clamp8((c + 516 * u + 128) >> 8);
                }
            }
}

static void nm_loop(void) {
    NmSrc src = { 0 };
    int file = 0;
    NM_LOCK();
    for (;;) {
        while (g_nm.cmd == CMD_NONE && (!(src.ps || src.es) || g_nm.eos || g_nm.ready - g_nm.taken >= NM_SLOTS))
            NM_WAIT();
        if (g_nm.cmd != CMD_NONE) {
            int cmd = g_nm.cmd, ok;
            char path[sizeof g_nm.path[0]];
            g_nm.cmd = CMD_NONE;
            memcpy(path, g_nm.path[0], sizeof path);
            NM_UNLOCK();
            src_close(&src);
            file = 0;
            ok = cmd == CMD_OPEN && src_open(&src, path);
            NM_LOCK();
            if (cmd == CMD_OPEN) {
                g_nm.fps = ok ? src_fps(&src) : 0;
                g_nm.opened = ok;
                NM_WAKE();
            }
            continue;
        }
        {
            unsigned gen = g_nm.gen;
            int k = g_nm.ready, tex = g_nm.tex, more = 0;
            char next[sizeof g_nm.path[0]];
            plm_frame_t *f;
            if (file + 1 < g_nm.nfiles) {
                more = 1;
                memcpy(next, g_nm.path[file + 1], sizeof next);
            }
            NM_UNLOCK();
            f = src_decode(&src);
            while (!f && more) { /* on to the next file of the playlist */
                src_close(&src);
                file++;
                if (!src_open(&src, next)) break;
                f = src_decode(&src);
                if (!f) break;
            }
            if (f) (tex ? pack_tex : pack_xfb)(f, g_nm.slot[k % NM_SLOTS]);
            NM_LOCK();
            if (gen == g_nm.gen) {
                if (f) g_nm.ready++;
                else g_nm.eos = 1;
            }
        }
    }
}

#ifdef _WIN32
static DWORD WINAPI nm_main(LPVOID arg) { (void)arg; rt_thread_role(RT_THREAD_MOVIE); nm_loop(); return 0; }
static int nm_start(void) {
    InitializeCriticalSection(&g_nm.m);
    InitializeConditionVariable(&g_nm.c);
    return CreateThread(NULL, 1u << 20, nm_main, NULL, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL) != NULL;
}
#else
static void *nm_main(void *arg) { (void)arg; rt_thread_role(RT_THREAD_MOVIE); nm_loop(); return NULL; }
static int nm_start(void) {
    /* a stack of our own: the console does not reliably honour a size request (see main.c) */
    size_t size = 1u << 20;
    void *stack = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    pthread_attr_t attr;
    pthread_t t;
    pthread_mutex_init(&g_nm.m, NULL);
    pthread_cond_init(&g_nm.c, NULL);
    pthread_attr_init(&attr);
    if (stack == MAP_FAILED || pthread_attr_setstack(&attr, stack, size) != 0) pthread_attr_setstacksize(&attr, size);
    return pthread_create(&t, &attr, nm_main, NULL) == 0;
}
#endif

/* ---- the game's side ----------------------------------------------------------------------- */

/* Starts decoding a playlist; 1 if its first file is a stream the native decoder plays. */
static int nm_open(const char *const *names, int n, int tex) {
    int i, ok;
    if (!g_nm.thread_on) {
        for (i = 0; i < NM_SLOTS; i++)
            if (!(g_nm.slot[i] = (u8 *)malloc(NM_TEX_BYTES))) return 0;
        if (!nm_start()) return 0;
        g_nm.thread_on = 1;
    }
    NM_LOCK();
    g_nm.gen++;
    g_nm.cmd = CMD_OPEN;
    for (i = 0; i < n && i < NM_FILES; i++)
        snprintf(g_nm.path[i], sizeof g_nm.path[i], "%s/%s", rt_dvd_root(), names[i][0] == '/' ? names[i] + 1 : names[i]);
    g_nm.nfiles = i;
    g_nm.tex = tex;
    g_nm.opened = -1;
    g_nm.ready = g_nm.taken = g_nm.eos = 0;
    NM_WAKE();
    while (g_nm.opened < 0) NM_WAIT();
    ok = g_nm.opened;
    if (g_nm.fps < 1) g_nm.fps = 29.97;
    NM_UNLOCK();
    g_nm.start = 0;
    g_nm.shown = 0;
    return ok;
}

static void nm_close(void) {
    if (!g_nm.thread_on) return;
    NM_LOCK();
    g_nm.gen++;
    g_nm.cmd = CMD_CLOSE;
    g_nm.ready = g_nm.taken = 0;
    g_nm.eos = 1;
    NM_WAKE();
    NM_UNLOCK();
    g_nm.player = 0;
}

/* Framebuffer movies: what flip_frame_buffer does with a pending frame.  Pick the buffer the
 * flip count says is hidden, unblank the screen on the first frame, fill it, show it. */
static void show_xfb(PPCState *s, const u8 *frame) {
    u32 buf = RD32(RD32(ADDR_movie_flip_counter) & 1 ? ADDR_movie_frame_buffer_b : ADDR_movie_frame_buffer_a);
    if (!buf) return;
    WR32(ADDR_movie_current_frame_buffer, buf);
    if (RD32(ADDR_movie_first_frame_unblank) == 1) {
        s->r[3] = 0;
        SYM_VISetBlack(s);
        WR32(ADDR_movie_first_frame_unblank, 0);
    }
    memcpy(GUEST_PTR(buf), frame, NM_XFB_BYTES);
    s->r[3] = buf;
    SYM_VISetNextFrameBuffer(s);
}

/* Texture movies: what flush_framebuffer does, the frame into the capture texture, which
 * update_stop then draws over the screen. */
static void show_tex(PPCState *s, const u8 *frame) {
    u32 pixels;
    SYM_get_capture_texture_pixels__Fv(s);
    pixels = s->r[3];
    if (pixels) memcpy(GUEST_PTR(pixels), frame, NM_TEX_BYTES);
}

/* TMovie::TMovie(TObject *parent, s8 *name, s32 on_finish, s32 title, s32 normal): title
 * nonzero for the title-screen movies, else the ending (normal picks which).  For testing,
 * movietest=ending or movietest=ult in psorecomp.cfg turns the title-screen movie into that
 * ending, played the way the ending plays it. */
HLE_WRAP(__ct__6TMovieFP7TObjectPSclll) {
    const char *t = rt_config("movietest");
    if (t && ARG(4) != 0) {
        if (!strcmp(t, "ending")) ARG(4) = 0, ARG(5) = 1;
        else if (!strcmp(t, "ult")) ARG(4) = 0, ARG(5) = 0;
        if (ARG(4) == 0) printf("[movie] movietest=%s: the title movie plays as the ending\n", t);
    }
    CALL_ORIG(__ct__6TMovieFP7TObjectPSclll);
}

/* void TMovie::init_sfd_player(s32 arg1, s32 arg2): arg1 is zero for the title-screen
 * movies, named in the player, and nonzero for the ending: ending_normal.sfd if arg2 is
 * nonzero, else ult01-04 back to back (ult03 three times over, as the game lists them). */
HLE_WRAP(init_sfd_player__6TMovieFll) {
    static const char *const ULT[] = { "ult01.sfd", "ult02.sfd", "ult03.sfd", "ult03.sfd", "ult03.sfd", "ult04.sfd" };
    static const char *const NORMAL[] = { "ending_normal.sfd" };
    u32 self = ARG(0);
    const char *name = (const char *)GUEST_PTR(self + MV_NAME);
    const char *const *list = &name;
    int n = 1, tex = RD32(self + MV_XFB) == 0;
    if (ARG(1) != 0) {
        list = ARG(2) != 0 ? NORMAL : ULT;
        n = ARG(2) != 0 ? 1 : 6;
    }
    if (!nm_open(list, n, tex)) {
        printf("[movie] %s: not a 640x480 MPEG-1 stream, using the game's player\n", list[0]);
        nm_close();
        CALL_ORIG(init_sfd_player__6TMovieFll);
        return;
    }
    g_nm.player = self;
    WR32(self + MV_IFACE, 0);
    WR32(self + MV_STATUS, 1);
    printf("[movie] %s%s: native decoder, %.2f frames a second, into the %s\n", list[0], n > 1 ? " and on" : "",
           g_nm.fps, tex ? "capture texture" : "framebuffer");
}

/* s32 TMovie::decode_frame(): show the frame due now; 0 once the movie is over. */
HLE_WRAP(decode_frame__6TMovieFv) {
    u32 self = ARG(0);
    int due, ready, eos, k, xfb;
    if (!g_nm.player || self != g_nm.player) {
        CALL_ORIG(decode_frame__6TMovieFv);
        return;
    }
    xfb = RD32(self + MV_XFB) != 0;
    if (xfb) SYM_flush_and_reset__6TMovieFv(s); /* waits for the next retrace, as the game does */
    NM_LOCK();
    ready = g_nm.ready;
    eos = g_nm.eos;
    NM_UNLOCK();
    if (eos && g_nm.shown >= ready) {
        RET(0);
        return;
    }
    if (!g_nm.shown && ready > 0) g_nm.start = rt_host_nanos();
    due = 1 + (int)((double)(rt_host_nanos() - g_nm.start) * 1e-9 * g_nm.fps);
    k = (due < ready ? due : ready) - 1; /* the latest frame that is due and decoded */
    if (k >= g_nm.shown) {
        /* safe outside the lock: the slot is not handed back yet */
        (xfb ? show_xfb : show_tex)(s, g_nm.slot[k % NM_SLOTS]);
        g_nm.shown = k + 1;
        NM_LOCK();
        g_nm.taken = k + 1;
        NM_WAKE();
        NM_UNLOCK();
    }
    if (g_nm.shown) WR32(self + MV_STATUS, 2);
    RET(1);
}

/* s32 TMovie::is_playback_finished() */
HLE_WRAP(is_playback_finished__6TMovieFv) {
    int done;
    if (!g_nm.player || ARG(0) != g_nm.player) {
        CALL_ORIG(is_playback_finished__6TMovieFv);
        return;
    }
    NM_LOCK();
    done = g_nm.eos && g_nm.shown >= g_nm.ready;
    NM_UNLOCK();
    RET(done);
}

/* void TMovie::release() */
HLE_WRAP(release__6TMovieFv) {
    u32 self = ARG(0);
    if (!g_nm.player || self != g_nm.player) {
        CALL_ORIG(release__6TMovieFv);
        return;
    }
    nm_close();
    WR32(self + MV_IFACE, 0);
}
