/* Windows host platform layer (development target). */
#ifdef _WIN32
#include "runtime.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>

#include <stdio.h>
#include <stdlib.h>

static LONG WINAPI on_fault(EXCEPTION_POINTERS *ep) {
    EXCEPTION_RECORD *r = ep->ExceptionRecord;
    if (r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION) {
        u8 *p = (u8 *)r->ExceptionInformation[1];
        if (p >= g_mem && p < g_mem + 0x100000000ull)
            rt_fatal(g_cur_cpu, "guest %s of unmapped address %08X", r->ExceptionInformation[0] ? "write" : "read",
                     (u32)(p - g_mem));
        rt_fatal(g_cur_cpu, "host access violation at %p (rip %p)", p, r->ExceptionAddress);
    }
    if (r->ExceptionCode == EXCEPTION_STACK_OVERFLOW) {
        fprintf(stderr, "\n*** FATAL: host stack overflow in guest function %08X\n", g_cur_cpu->pc);
        ExitProcess(1);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static void commit(u32 addr, u32 size) {
    if (!VirtualAlloc(g_mem + addr, size, MEM_COMMIT, PAGE_READWRITE)) rt_fatal(NULL, "commit %08X failed", addr);
}

void rt_thread_role(int role);
void rt_platform_init(void) {
    rt_thread_role(RT_THREAD_GAME); /* on Windows the game runs on the main thread */
    g_mem = (u8 *)VirtualAlloc(NULL, 0x100000000ull, MEM_RESERVE, PAGE_NOACCESS);
    if (!g_mem) rt_fatal(NULL, "cannot reserve guest address space");
    commit(0x80000000u, RT_MEM1_SIZE); /* MEM1, cached mirror */
    commit(0x00000000u, RT_LOW_SIZE);  /* stray near-null pointers (runtime.h) */
    commit(0xE0000000u, 0x4000);       /* locked cache */
    commit(0xCC003000u, 0x1000);       /* PI registers: inert, read as written */
    AddVectoredExceptionHandler(1, on_fault);
}

u64 rt_host_nanos(void) {
    static LARGE_INTEGER freq, start;
    LARGE_INTEGER now;
    if (!freq.QuadPart) {
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&start);
    }
    QueryPerformanceCounter(&now);
    return (u64)((double)(now.QuadPart - start.QuadPart) * 1e9 / (double)freq.QuadPart);
}
/* ---- coroutines: fibers ------------------------------------------------ */
struct RtCoro {
    void *fiber;
    void (*fn)(void *);
    void *arg;
};
static RtCoro g_main_coro, *g_coro;

static void CALLBACK fiber_main(void *p) {
    RtCoro *c = (RtCoro *)p;
    c->fn(c->arg);
}
RtCoro *rt_coro_current(void) {
    if (!g_coro) {
        g_main_coro.fiber = ConvertThreadToFiber(NULL);
        g_coro = &g_main_coro;
    }
    return g_coro;
}
RtCoro *rt_coro_create(void (*fn)(void *), void *arg) {
    RtCoro *c = (RtCoro *)calloc(1, sizeof *c);
    c->fn = fn;
    c->arg = arg;
    c->fiber = CreateFiberEx(0x10000, 0x1000000, 0, fiber_main, c);
    if (!c->fiber) rt_fatal(g_cur_cpu, "CreateFiber failed");
    return c;
}
void rt_coro_switch(RtCoro *to) {
    rt_coro_current();
    g_coro = to;
    SwitchToFiber(to->fiber);
}
void rt_coro_destroy(RtCoro *c) {
    DeleteFiber(c->fiber);
    free(c);
}
void rt_host_sleep_nanos(u64 ns) {
    if (ns >= 2000000) Sleep((DWORD)(ns / 1000000 - 1));
    else SwitchToThread();
}

/* PSO_WATCHDOG=seconds: if the guest stops making progress (no call to
 * rt_watchdog_kick for that long), dump where it is and exit. */
static volatile LONG g_kicks;
static DWORD WINAPI watchdog_main(void *arg) {
    DWORD ms = (DWORD)(size_t)arg;
    LONG last = -1;
    for (;;) {
        Sleep(ms);
        if (g_kicks == last) {
            int i; /* sample where the guest is a few times before giving up */
            for (i = 0; i < 12; i++) {
                fprintf(stderr, "[watchdog] at %s, called from %s, r1 %08X\n", rt_func_name(g_cur_cpu->pc),
                        rt_func_name(g_cur_cpu->lr), g_cur_cpu->r[1]);
                Sleep(150);
            }
            rt_fatal(g_cur_cpu, "watchdog: no frame presented for %u ms", (unsigned)ms);
        }
        last = g_kicks;
    }
}

void rt_thread_role(int role) {
    (void)role;
}
void rt_thread_note(int role) { (void)role; }
void rt_watchdog_kick(void) {
    static int started;
    if (!started) {
        const char *e = getenv("PSO_WATCHDOG");
        started = 1;
        if (e && atoi(e) > 0) CreateThread(NULL, 0, watchdog_main, (void *)(size_t)(atoi(e) * 1000), 0, NULL);
    }
    InterlockedIncrement(&g_kicks);
}
void rt_make_dir(const char *path) { CreateDirectoryA(path, NULL); }

#pragma comment(lib, "winmm.lib")
static DWORD WINAPI irq_timer_main(void *arg) {
    (void)arg;
    int stuck = 0, stats = getenv("PSO_STATS") != NULL;
    int profile = getenv("PSO_PROFILE") != NULL;
    for (;;) {
        Sleep(1);
        /* PSO_STATS: if the flag has gone unserviced for a while, sample where the guest is. */
        stuck = g_irq_pending ? stuck + 1 : 0;
        if (stats && (stuck == 150 || stuck == 400 || stuck == 800))
            fprintf(stderr, "[irq] pending for %d ms: thread in %s (called from %s), msr %08X\n", stuck,
                    rt_func_name(g_cur_cpu->pc), rt_func_name(g_cur_cpu->lr), g_cur_cpu->msr);
        g_irq_pending = 1;
        if (profile) { /* PSO_PROFILE=1: every 2 s, print where guest time went (1 ms samples of the entered function) */
            static struct { u32 pc; int n; } hist[512];
            static int total;
            u32 pc = g_cur_cpu->pc;
            int i, k;
            for (i = 0; i < 512 && hist[i].pc && hist[i].pc != pc; i++) {}
            if (i < 512) { hist[i].pc = pc; hist[i].n++; }
            if (++total == 2000) {
                fprintf(stderr, "[profile]");
                for (k = 0; k < 6; k++) {
                    int best = -1;
                    for (i = 0; i < 512 && hist[i].pc; i++)
                        if (hist[i].n && (best < 0 || hist[i].n > hist[best].n)) best = i;
                    if (best < 0) break;
                    fprintf(stderr, " %d%% %s;", hist[best].n / 20, rt_func_name(hist[best].pc));
                    hist[best].n = 0;
                }
                fprintf(stderr, "\n");
                memset(hist, 0, sizeof hist);
                total = 0;
            }
        }
    }
}
void rt_start_irq_timer(void) {
    /* Windows 11 ignores timer-resolution requests from minimized or hidden
     * windows unless the process opts out; without this, 1 ms sleeps become
     * ~16 ms in the background and audio stutters. */
    struct { ULONG Version, ControlMask, StateMask; } throttle = { 1, 0x1 | 0x4, 0 }; /* execution speed | timer resolution */
    HANDLE t;
    SetProcessInformation(GetCurrentProcess(), (PROCESS_INFORMATION_CLASS)4 /* ProcessPowerThrottling */, &throttle, sizeof throttle);
    SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS);
    timeBeginPeriod(1);
    t = CreateThread(NULL, 0, irq_timer_main, NULL, 0, NULL);
    SetThreadPriority(t, THREAD_PRIORITY_TIME_CRITICAL);
}

/* ---- audio: waveOut, 32 kHz stereo ------------------------------------
 * The game produces 5 ms blocks on its own clock.  They go into a ring
 * buffer; a thread feeds the device in 10 ms chunks, starting once ~60 ms is
 * buffered and padding with silence if the game falls behind. */
#define AUDIO_CHUNK 320
#define AUDIO_BUFFERS 8
#define AUDIO_RING 16384 /* frames (~0.5 s) */
#define AUDIO_PREBUFFER 2560 /* 80 ms */
static HWAVEOUT g_wave;
static WAVEHDR g_hdr[AUDIO_BUFFERS];
static s16 g_pcm[AUDIO_BUFFERS][AUDIO_CHUNK * 2];
static s16 g_ring[AUDIO_RING * 2];
static unsigned g_ring_rd, g_ring_wr; /* frame counters, free-running */
static CRITICAL_SECTION g_audio_lock;
static int g_audio_state;
static FILE *g_wav; /* PSO_WAV=<file>: also append raw s16 stereo 32 kHz PCM */

static DWORD WINAPI audio_main(void *arg) {
    int started = 0, i;
    (void)arg;
    for (;;) {
        int queued = 0;
        for (i = 0; i < AUDIO_BUFFERS; i++) {
            WAVEHDR *h = &g_hdr[i];
            unsigned avail;
            if (h->dwFlags & WHDR_INQUEUE) { queued++; continue; }
            EnterCriticalSection(&g_audio_lock);
            avail = g_ring_wr - g_ring_rd;
            if (!started && avail >= AUDIO_PREBUFFER) started = 1;
            if (started && queued < 4) {
                unsigned n = avail < AUDIO_CHUNK ? avail : AUDIO_CHUNK, k;
                for (k = 0; k < n; k++) {
                    unsigned at = (g_ring_rd + k) % AUDIO_RING;
                    g_pcm[i][k * 2] = g_ring[at * 2];
                    g_pcm[i][k * 2 + 1] = g_ring[at * 2 + 1];
                }
                memset(&g_pcm[i][n * 2], 0, (AUDIO_CHUNK - n) * 4);
                g_ring_rd += n;
                if (n == 0) started = 0; /* ran dry: rebuild the cushion before resuming */
                LeaveCriticalSection(&g_audio_lock);
                if (h->dwFlags & WHDR_PREPARED) waveOutUnprepareHeader(g_wave, h, sizeof *h);
                memset(h, 0, sizeof *h);
                h->lpData = (LPSTR)g_pcm[i];
                h->dwBufferLength = AUDIO_CHUNK * 4;
                waveOutPrepareHeader(g_wave, h, sizeof *h);
                waveOutWrite(g_wave, h, sizeof *h);
                queued++;
            } else {
                LeaveCriticalSection(&g_audio_lock);
            }
        }
        Sleep(2);
    }
}

void rt_audio_out(const s16 *stereo, int frames) {
    int k;
    if (!g_audio_state) {
        WAVEFORMATEX fmt;
        const char *dump = getenv("PSO_WAV");
        memset(&fmt, 0, sizeof fmt);
        fmt.wFormatTag = WAVE_FORMAT_PCM;
        fmt.nChannels = 2;
        fmt.nSamplesPerSec = 32000;
        fmt.wBitsPerSample = 16;
        fmt.nBlockAlign = 4;
        fmt.nAvgBytesPerSec = 32000 * 4;
        InitializeCriticalSection(&g_audio_lock);
        g_audio_state = waveOutOpen(&g_wave, WAVE_MAPPER, &fmt, 0, 0, CALLBACK_NULL) == MMSYSERR_NOERROR ? 1 : -1;
        if (g_audio_state < 0) fprintf(stderr, "[audio] cannot open the output device\n");
        else SetThreadPriority(CreateThread(NULL, 0, audio_main, NULL, 0, NULL), THREAD_PRIORITY_TIME_CRITICAL);
        if (dump) g_wav = fopen(dump, "wb");
    }
    if (g_wav) fwrite(stereo, 4, (size_t)frames, g_wav);
    if (g_audio_state < 0) return;
    EnterCriticalSection(&g_audio_lock);
    if (g_ring_wr - g_ring_rd + (unsigned)frames > AUDIO_RING) /* far ahead of the device: drop the oldest */
        g_ring_rd = g_ring_wr + (unsigned)frames - AUDIO_RING / 2;
    for (k = 0; k < frames; k++) {
        unsigned at = (g_ring_wr + (unsigned)k) % AUDIO_RING;
        g_ring[at * 2] = stereo[k * 2];
        g_ring[at * 2 + 1] = stereo[k * 2 + 1];
    }
    g_ring_wr += (unsigned)frames;
    LeaveCriticalSection(&g_audio_lock);
}
#endif
