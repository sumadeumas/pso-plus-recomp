/* POSIX platform layer: PS4 (OpenOrbis, FreeBSD-based) and other Unix hosts. */
#ifndef _WIN32
#include "runtime.h"

#include <pthread.h>
#include <signal.h>
#include <unistd.h>
#include <ucontext.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>

static void on_fault(int sig, siginfo_t *info, void *ctx) {
    u8 *p = (u8 *)info->si_addr;
#ifdef __PS4__
    {
        extern int game_main(const char *);
        /* FreeBSD amd64 ucontext: 16-byte signal mask, then mcontext with rip in slot 20, rsp in slot 23
         * (the toolchain's headers describe a different layout) */
        const u64 *mc = (const u64 *)((const u8 *)ctx + 16);
        fprintf(stderr, "\n[ps4] signal %d, address %p, rip %p (game_main %p), rsp %p\n", sig, (void *)p, (void *)mc[20],
                (void *)game_main, (void *)mc[23]);
    }
#endif
    (void)sig;
    (void)ctx;
    if (p >= g_mem && p < g_mem + 0x100000000ull)
        rt_fatal(g_cur_cpu, "guest access to unmapped address %08X", (u32)(p - g_mem));
    rt_fatal(g_cur_cpu, "host fault at %p", (void *)p);
}

#ifdef __PS4__
#include <errno.h>
#include <orbis/libkernel.h>

/* The guest's 4 GiB address space only has three populated areas.  The console may refuse to reserve
 * 4 GiB of addresses, so several ways are tried; the last one reserves nothing and just maps the three
 * areas where they would be inside a 4 GiB window at a free spot. */
static const struct { u32 addr, size; } AREAS[] = {
    { 0x80000000u, RT_MEM1_SIZE }, /* MEM1, cached mirror */
    { 0x00000000u, RT_LOW_SIZE },  /* stray near-null pointers (see RT_LOW_SIZE) */
    { 0xCC000000u, 0x4000 },       /* CP/PE/VI/PI registers: inert (PS4 pages are 16 KiB) */
    { 0xE0000000u, 0x4000 },       /* locked cache */
};
#define PS4_MAP_VOID 0x100 /* reserve addresses only */

static int map_areas(u8 *base, int flags) {
    unsigned i;
    for (i = 0; i < sizeof AREAS / sizeof AREAS[0]; i++) {
        void *want = base + AREAS[i].addr;
        void *got = mmap(want, AREAS[i].size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | flags, -1, 0);
        if (got != want) {
            void *a = want;
            int rc;
            if (got != MAP_FAILED) munmap(got, AREAS[i].size);
            rc = (flags & MAP_FIXED) ? sceKernelMapNamedFlexibleMemory(&a, AREAS[i].size, 3, 0x10, "guest") : -1;
            if (rc != 0 || a != want) {
                printf("[ps4]   area %08X at %p: got %p, errno %d, rc %08X\n", AREAS[i].addr, want, got, errno, (u32)rc);
                while (i-- > 0) munmap(base + AREAS[i].addr, AREAS[i].size);
                return 0;
            }
        }
    }
    return 1;
}

static void platform_memory(void) {
    static const u64 SPOTS[] = { 0x1000000000ull, 0x2000000000ull, 0x3000000000ull, 0x4000000000ull, 0x6000000000ull };
    void *p;
    unsigned i;
    int rc;

    p = mmap(NULL, 0x100000000ull, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    printf("[ps4] reserve 4 GiB, mmap: %p (errno %d)\n", p, p == MAP_FAILED ? errno : 0);
    if (p == MAP_FAILED) {
        p = mmap(NULL, 0x100000000ull, PROT_NONE, MAP_SHARED | MAP_ANON | PS4_MAP_VOID, -1, 0);
        printf("[ps4] reserve 4 GiB, mmap MAP_VOID: %p (errno %d)\n", p, p == MAP_FAILED ? errno : 0);
    }
    if (p == MAP_FAILED) {
        p = NULL;
        rc = sceKernelReserveVirtualRange(&p, 0x100000000ull, 0, 0);
        printf("[ps4] reserve 4 GiB, sceKernelReserveVirtualRange: %08X, %p\n", (u32)rc, p);
        if (rc != 0) p = MAP_FAILED;
    }
    if (p != MAP_FAILED) {
        if (map_areas((u8 *)p, MAP_FIXED)) {
            g_mem = (u8 *)p;
            printf("[ps4] guest memory at %p (reserved)\n", p);
            return;
        }
        printf("[ps4] could not populate the reservation\n");
    }
    for (i = 0; i < sizeof SPOTS / sizeof SPOTS[0]; i++) {
        printf("[ps4] trying unreserved window at %p\n", (void *)SPOTS[i]);
        if (map_areas((u8 *)SPOTS[i], 0)) {
            g_mem = (u8 *)SPOTS[i];
            printf("[ps4] guest memory at %p (not reserved)\n", (void *)g_mem);
            return;
        }
    }
    rt_fatal(NULL, "cannot set up guest memory");
}
#else
static void commit(u32 addr, u32 size) {
    if (mprotect(g_mem + addr, size, PROT_READ | PROT_WRITE) != 0) rt_fatal(NULL, "commit %08X failed", addr);
}
static void platform_memory(void) {
    void *p = mmap(NULL, 0x100000000ull, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) rt_fatal(NULL, "cannot reserve guest address space");
    g_mem = (u8 *)p;
    commit(0x80000000u, RT_MEM1_SIZE); /* MEM1, cached mirror */
    commit(0x00000000u, RT_LOW_SIZE);  /* stray near-null pointers */
    commit(0xE0000000u, 0x4000);       /* locked cache */
    commit(0xCC000000u, 0x4000);       /* CP/PE/VI/PI registers: inert */
}
#endif

#ifdef __PS4__
int sceKernelInstallExceptionHandler(int signum, void (*handler)(int, void *));

/* Crash report: the raw saved context (the instruction pointer is one of the values inside this
 * module's address range) and then the usual guest state. */
static void ps4_exception(int sig, void *ctx) {
    extern int game_main(const char *);
    static int busy;
    const u64 *q = (const u64 *)ctx;
    int i;
    if (busy++) _exit(1);
    printf("\n[ps4] exception %d; game_main at %p, guest memory at %p\n", sig, (void *)game_main, (void *)g_mem);
    for (i = 0; q && i < 48; i += 4)
        printf("[ps4]   ctx+%03X: %016llX %016llX %016llX %016llX\n", i * 8, (unsigned long long)q[i], (unsigned long long)q[i + 1],
               (unsigned long long)q[i + 2], (unsigned long long)q[i + 3]);
    if (q) {
        /* The context is a FreeBSD mcontext 0x40 bytes in: rip at +0xE0, rsp at +0xF8 (worked out from the
         * crate crash, whose rip was the push at the start of a function).  Add the byte count to
         * game_main's address in `llvm-nm build/ps4/psorecomp.elf` to find the host function. */
        extern void rt_coro_stack(u8 **lo, u8 **hi);
        u8 *rip = (u8 *)(uintptr_t)q[0xE0 / 8], *rsp = (u8 *)(uintptr_t)q[0xF8 / 8], *lo = NULL, *hi = NULL;
        rt_coro_stack(&lo, &hi);
        printf("[ps4] host rip %p (game_main %+lld bytes), rsp %p, stack %p..%p\n", (void *)rip,
               (long long)(rip - (u8 *)game_main), (void *)rsp, (void *)lo, (void *)hi);
        if (lo && rsp >= lo - 0x10000 && rsp < lo + 0x10000)
            printf("[ps4] *** the host stack ran out ***\n");
    }
    rt_fatal(g_cur_cpu, "host exception %d", sig);
}
#endif

void rt_platform_init(void) {
    struct sigaction sa;
#ifdef __PS4__
    rt_host_nanos(); /* sets the clock origin before any other thread exists */
    printf("[ps4] clock: time-stamp counter at %llu Hz\n", (unsigned long long)sceKernelGetTscFrequency());
#endif
    platform_memory();

    memset(&sa, 0, sizeof sa);
#ifdef __PS4__
    sa.__sa_handler.__sa_sigaction = on_fault; /* OpenOrbis' sa_sigaction macro names the wrong member */
#else
    sa.sa_sigaction = on_fault;
#endif
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    {   /* handle faults on a stack of their own, so that running out of stack is reported too */
        static u8 alt[65536];
        stack_t ss;
        memset(&ss, 0, sizeof ss);
        ss.ss_sp = alt;
        ss.ss_size = sizeof alt;
        sigaltstack(&ss, NULL);
    }
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
#ifdef __PS4__
    {   /* ordinary signal handlers are not called for crashes on the console; the kernel has its own hook */
        static const int SIGS[] = { 4, 8, 10, 11 };
        unsigned i;
        for (i = 0; i < sizeof SIGS / sizeof SIGS[0]; i++) {
            int rc = sceKernelInstallExceptionHandler(SIGS[i], ps4_exception);
            if (rc != 0) printf("[ps4] sceKernelInstallExceptionHandler(%d): %08X\n", SIGS[i], (u32)rc);
        }
    }
#endif
}

#ifdef __PS4__
/* The kernel's own clock: the C library's is not trusted on the console.  sceKernelGetProcessTime
 * costs about 640 ns a call (26 ns for the PC's clock), and the runtime reads the clock at every
 * interrupt check and time-base read, so it is read once to set the origin and after that the time
 * comes from the time-stamp counter (constant rate, the same on all cores; the profiler uses it). */
u64 rt_host_nanos(void) {
    static u64 base_ns, base_tsc, freq;
    u64 tsc = __builtin_ia32_rdtsc();
    if (!freq) {
        u64 f = sceKernelGetTscFrequency();
        if (!f) return sceKernelGetProcessTime() * 1000ull;
        base_ns = sceKernelGetProcessTime() * 1000ull;
        base_tsc = __builtin_ia32_rdtsc();
        freq = f;
        return base_ns;
    }
    if (tsc < base_tsc) return base_ns; /* another thread set the origin a moment after this read */
    return base_ns + (u64)((unsigned __int128)(tsc - base_tsc) * 1000000000u / freq);
}
#else
u64 rt_host_nanos(void) {
    static struct timespec start;
    struct timespec now;
    if (!start.tv_sec) clock_gettime(CLOCK_MONOTONIC, &start);
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (u64)(now.tv_sec - start.tv_sec) * 1000000000ull + (u64)now.tv_nsec - (u64)start.tv_nsec;
}
#endif
#ifndef __PS4__ /* the PS4 has its own coroutines, display, pad and audio: platform_ps4.c */
/* ---- coroutines: one host thread each, exactly one runs at a time ------ */
struct RtCoro {
    pthread_t thread;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int go, dead;
    void (*fn)(void *);
    void *arg;
};
static RtCoro g_main_coro, *g_coro;

static void coro_wait(RtCoro *c) {
    pthread_mutex_lock(&c->mu);
    while (!c->go) pthread_cond_wait(&c->cv, &c->mu);
    c->go = 0;
    pthread_mutex_unlock(&c->mu);
    if (c->dead) pthread_exit(NULL);
}
static void coro_wake(RtCoro *c) {
    pthread_mutex_lock(&c->mu);
    c->go = 1;
    pthread_cond_signal(&c->cv);
    pthread_mutex_unlock(&c->mu);
}
static void *coro_main(void *p) {
    RtCoro *c = (RtCoro *)p;
    coro_wait(c);
    c->fn(c->arg);
    return NULL;
}
RtCoro *rt_coro_current(void) {
    if (!g_coro) {
        pthread_mutex_init(&g_main_coro.mu, NULL);
        pthread_cond_init(&g_main_coro.cv, NULL);
        g_coro = &g_main_coro;
    }
    return g_coro;
}
RtCoro *rt_coro_create(void (*fn)(void *), void *arg) {
    RtCoro *c = (RtCoro *)calloc(1, sizeof *c);
    pthread_attr_t attr;
    c->fn = fn;
    c->arg = arg;
    pthread_mutex_init(&c->mu, NULL);
    pthread_cond_init(&c->cv, NULL);
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 0x1000000);
    if (pthread_create(&c->thread, &attr, coro_main, c) != 0) rt_fatal(g_cur_cpu, "pthread_create failed");
    pthread_attr_destroy(&attr);
    return c;
}
void rt_coro_switch(RtCoro *to) {
    RtCoro *self = rt_coro_current();
    g_coro = to;
    coro_wake(to);
    coro_wait(self);
}
void rt_coro_destroy(RtCoro *c) {
    /* The parked thread exits when woken; its record is intentionally leaked. */
    c->dead = 1;
    coro_wake(c);
    pthread_detach(c->thread);
}
#endif /* !__PS4__ */
void rt_host_sleep_nanos(u64 ns) {
    struct timespec ts;
#ifdef __PS4__
    sceKernelUsleep(ns < 1000 ? 1 : (u32)(ns / 1000));
    return;
#endif
    ts.tv_sec = (time_t)(ns / 1000000000ull);
    ts.tv_nsec = (long)(ns % 1000000000ull);
    nanosleep(&ts, NULL);
}
void rt_watchdog_kick(void) {}
#ifndef __PS4__
void rt_thread_role(int role) { (void)role; }
void rt_thread_note(int role) { (void)role; }
#endif
void rt_make_dir(const char *path) { mkdir(path, 0777); }
#ifndef __PS4__
void rt_pad_read(RtPad *pad) { memset(pad, 0, sizeof *pad); }
void rt_pad_rumble(int on) { (void)on; }
int rt_gl_init(int width, int height) { (void)width; (void)height; return 0; }
void rt_gl_swap(void) {}
int rt_gl_release(void) { return 0; }
int rt_gl_acquire(void) { return 0; }
void rt_gl_size(int *width, int *height) { *width = 1280; *height = 720; }
void rt_gl_surface_size(int *width, int *height) { rt_gl_size(width, height); }
void rt_audio_out(const s16 *stereo, int frames) { (void)stereo; (void)frames; }
#endif

static void *irq_timer_main(void *arg) {
    struct timespec ts = { 0, 1000000 };
    (void)arg;
    rt_thread_role(RT_THREAD_IRQ);
    for (;;) {
#ifdef __PS4__
        sceKernelUsleep(1000);
#else
        nanosleep(&ts, NULL);
#endif
        g_irq_pending = 1;
    }
    return NULL;
}
void rt_start_irq_timer(void) {
    pthread_t t;
    pthread_create(&t, NULL, irq_timer_main, NULL);
    pthread_detach(t);
}
#endif
