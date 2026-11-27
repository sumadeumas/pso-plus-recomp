/* Hitch log.  The 5-second heartbeat averages hide short stalls (an enemy spawning, a door
 * opening, a sound starting), so every game-thread frame over HITCH_MS (60 ms) gets one line:
 *
 *   [hitch] 112 ms (frame 5012): game 71, queue 9, wait 0, idle 22, audio 1 | render: prog 2/40 upload 3/6 swap 1 |
 *           disc 18 ms 640 KiB | guest: some_function 40%, other 20%
 *
 * game = the guest's own code (and the runtime outside the timed sections), queue = decoding and
 * queueing primitives (PF_PRIM), wait = waiting for the render thread, idle = every guest thread
 * asleep, audio = mixing.  The render figures are count/ms on the render thread over the same
 * wall-clock stretch (it runs a frame behind).  Guest functions come from the PS4 heartbeat's
 * 1 ms samples (none on Windows). */
#include "runtime.h"
#include "prof.h"

#include <stdio.h>
#include <stdlib.h>

/* 60 ms: a steady 20 fps (50 ms frames) shows in the heartbeat and would use up the lines */
enum { HITCH_MS = 60, MAX_LINES = 1000, RING = 1024 };

u64 g_hitch_read_ns;
u32 g_hitch_read_bytes;
u32 g_hitch_verts; /* vertices decoded this frame (hle_gx.c) */

static volatile u32 g_pcs[RING];
static volatile u32 g_pc_w;

void rt_hitch_sample(u32 pc) {
    g_pcs[g_pc_w & (RING - 1)] = pc;
    g_pc_w++;
}

static void top_functions(char *out, size_t cap, u32 from, u32 to) {
    static u32 addr[RING], hits[RING];
    u32 n = 0, i, j, total = to - from;
    size_t used = 0;
    int k;
    out[0] = 0;
    if (!total) return;
    if (total > RING) { from = to - RING; total = RING; }
    for (i = from; i != to; i++) {
        u32 pc = g_pcs[i & (RING - 1)];
        for (j = 0; j < n && addr[j] != pc; j++) {}
        if (j == n) { addr[n] = pc; hits[n] = 0; n++; }
        hits[j]++;
    }
    for (k = 0; k < 3; k++) {
        u32 best = 0;
        for (j = 1; j < n; j++)
            if (hits[j] > hits[best]) best = j;
        if (!n || !hits[best] || used > cap - 80) break;
        used += (size_t)snprintf(out + used, cap - used, "%s%s %u%%", k ? ", " : "", rt_func_name(addr[best]),
                                 hits[best] * 100 / total);
        hits[best] = 0;
    }
}

void rt_hitch_frame(void) {
    static u64 last_ns, last_tick, prev[PF_N], last_read_ns;
    static u32 prev_n[PF_N], last_pc, last_read_bytes, frame;
    static int lines;
    u64 ns = rt_host_nanos(), tick = pf_now(), d[PF_N];
    u32 dn[PF_N], pc_w = g_pc_w, i;
    for (i = 0; i < PF_N; i++) {
        u64 t = g_pf_ticks(i);
        u32 n = g_pf_n(i);
        d[i] = t - prev[i];
        dn[i] = n - prev_n[i];
        prev[i] = t;
        prev_n[i] = n;
    }
    frame++;
    if (!(frame & 63)) rt_thread_note(RT_THREAD_GAME);
    {   /* PSO_STATS=1: once a second, the game thread's own work per frame (not waiting for the
         * retrace, the render thread or nothing): the figure to compare before and after a speed-up,
         * on Windows too.  Guest time goes into the top sampled function on the PS4 only. */
        static int on = -1, n;
        static u64 sec_ns, busy_ticks, all_ticks;
        if (on < 0) on = getenv("PSO_STATS") != NULL;
        if (on && last_ns) {
            n++;
            all_ticks += tick - last_tick;
            busy_ticks += (tick - last_tick) - d[PF_IDLE] - d[PF_WAIT];
            if (!sec_ns) sec_ns = ns;
            if (ns - sec_ns >= 1000000000ull) {
                double per_ms = (double)all_ticks / ((double)(ns - sec_ns) / 1e6);
                printf("[busy] %d frames, game thread %.1f ms/frame of work\n", n, (double)busy_ticks / per_ms / n);
                fflush(stdout);
                n = 0;
                busy_ticks = all_ticks = 0;
                sec_ns = ns;
            }
        }
    }
    if (last_ns && ns - last_ns > (u64)HITCH_MS * 1000000u && lines < MAX_LINES) {
        double ms = (double)(ns - last_ns) / 1e6, per_ms = (double)(tick - last_tick) / ms;
        double queue = (double)d[PF_PRIM] / per_ms, wait = (double)d[PF_WAIT] / per_ms, idle = (double)d[PF_IDLE] / per_ms,
               audio = (double)d[PF_AUDIO] / per_ms;
        double game = ms - queue - wait - idle - audio;
        char guest[256];
        top_functions(guest, sizeof guest, last_pc, pc_w);
        lines++;
        printf("[hitch] %d ms (frame %u): game %d, queue %d (vertices %u: decode %d, all %d), wait %d, idle %d, audio %d | "
               "render: prog %u/%d upload %u/%d batch %u/%d swap %d | disc %d ms %u KiB | guest: %s%s\n",
               (int)ms, frame, (int)game, (int)queue, g_hitch_verts, (int)(d[PF_DECODE] / per_ms), (int)(d[PF_VERTS] / per_ms),
               (int)wait, (int)idle, (int)audio, dn[PF_PROG], (int)(d[PF_PROG] / per_ms),
               dn[PF_UPLOAD], (int)(d[PF_UPLOAD] / per_ms), dn[PF_BATCH], (int)(d[PF_BATCH] / per_ms), (int)(d[PF_SWAP] / per_ms),
               (int)((g_hitch_read_ns - last_read_ns) / 1000000u), (g_hitch_read_bytes - last_read_bytes) / 1024u,
               guest[0] ? guest : "(no samples)", lines == MAX_LINES ? " (no more hitch lines this run)" : "");
        fflush(stdout);
    }
    g_hitch_verts = 0;
    last_ns = ns;
    last_tick = tick;
    last_pc = pc_w;
    last_read_ns = g_hitch_read_ns;
    last_read_bytes = g_hitch_read_bytes;
}
