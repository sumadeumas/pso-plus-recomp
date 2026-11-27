/* PS4 platform layer (OpenOrbis): coroutines, display (EGL on Piglet), pad, audio.
 * Memory, time and the interrupt timer are shared with platform_posix.c.
 *
 * Display needs a GLSL compiler at run time.  The Piglet that ships on retail
 * consoles has none, so -- like RetroArch and other GL homebrew -- this loads
 * the two modules from the 4.74 devkit firmware if the user has put them at
 *     /data/psorecomp/modules/libScePigletv2VSH.sprx   (744,208 bytes)
 *     /data/psorecomp/modules/libSceShaccVSH.sprx      (10,394,272 bytes)
 * and patches Piglet to use the compiler (patch offsets by flatz). */
#ifdef __PS4__
#include <stdbool.h>
#include <stdint.h>

#include <orbis/Pigletv2VSH.h>

#include "runtime.h"

#include <EGL/egl.h>
#define GL_API_NO_REMAP
#include "gl_api.h"
#include <orbis/AudioOut.h>
#include <orbis/Pad.h>
#include <orbis/Sysmodule.h>
#include <orbis/SystemService.h>
#include <orbis/UserService.h>
#include <orbis/libkernel.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>

#define LOG(...) (printf("[ps4] " __VA_ARGS__), printf("\n"), fflush(stdout))

/* ---- thread placement ----------------------------------------------------
 * Our host threads were left wherever the kernel put them.  The idle movie decodes 15-25x slower
 * than the same code on a PC, so each thread now says what it is when it starts: its allowed cores
 * and priority go into the log, and (unless psorecomp.cfg has pin=0) it is pinned to a core of its
 * own from the allowed set: game, render, audio each alone, the small 1 ms threads together on a
 * fourth.  rt_thread_note records the core a thread is on; the heartbeat prints them. */
static const char *const THREAD_NAMES[RT_THREAD_N] = { "game", "render", "audio", "heartbeat", "irq timer", "disc read-ahead", "vertex worker", "movie decoder" };
static volatile int g_thread_cpu[RT_THREAD_N] = { -1, -1, -1, -1, -1, -1, -1, -1 };
static u64 g_allowed_mask;

void rt_thread_note(int role) {
    if (role >= 0 && role < RT_THREAD_N) g_thread_cpu[role] = sceKernelGetCurrentCpu();
}

void rt_thread_role(int role) {
    OrbisPthread self = scePthreadSelf();
    uint64_t mask = 0;
    int32_t prio = 0;
    int cpu_before = sceKernelGetCurrentCpu(), pin = 1, slot, bit, n = 0, rc = 0;
    const char *v = rt_config("pin");
    if (role < 0 || role >= RT_THREAD_N) return;
    if (v) pin = atoi(v) != 0;
    scePthreadGetaffinity(self, &mask);
    scePthreadGetprio(self, &prio);
    if (!g_allowed_mask) g_allowed_mask = mask;
    mask = g_allowed_mask ? g_allowed_mask : mask;
    /* the vertex worker: a fifth core; the movie decoder: a sixth */
    slot = role < 3 ? role : role == RT_THREAD_VERTEX ? 4 : role == RT_THREAD_MOVIE ? 5 : 3;
    if (pin && mask) {
        int count = 0;
        for (bit = 0; bit < 64; bit++) count += (int)(mask >> bit & 1);
        slot %= count;
        for (bit = 0; bit < 64; bit++)
            if ((mask >> bit & 1) && n++ == slot) break;
        rc = ((int (*)(OrbisPthread, uint64_t))scePthreadSetaffinity)(self, 1ull << bit);
        sceKernelUsleep(0); /* let the scheduler move us */
    }
    scePthreadRename(self, THREAD_NAMES[role]);
    rt_thread_note(role);
    LOG("thread %s: allowed cores %llX, priority %d, was on core %d, %s core %d%s", THREAD_NAMES[role],
        (unsigned long long)mask, (int)prio, cpu_before, pin ? "pinned to" : "not pinned (pin=0), now on", g_thread_cpu[role],
        rc ? " (pinning failed)" : "");
}
static void thread_cores(char *out, size_t cap) {
    size_t used = 0;
    int i;
    out[0] = 0;
    for (i = 0; i < RT_THREAD_N && used < cap - 32; i++)
        used += (size_t)snprintf(out + used, cap - used, "%s%s %d", i ? ", " : "", THREAD_NAMES[i], g_thread_cpu[i]);
}

/* ---- coroutines ----------------------------------------------------------
 * Real stack switching on one host thread, so the GL context (which belongs
 * to a thread) is valid whichever guest thread is drawing. */
void rt_ctx_switch(void **save_sp, void **load_sp);
__asm__(".text\n"
        ".globl rt_ctx_switch\n"
        ".type rt_ctx_switch,@function\n"
        "rt_ctx_switch:\n"
        "    pushq %rbp\n"
        "    pushq %rbx\n"
        "    pushq %r12\n"
        "    pushq %r13\n"
        "    pushq %r14\n"
        "    pushq %r15\n"
        "    subq $8, %rsp\n"
        "    stmxcsr (%rsp)\n"
        "    fnstcw 4(%rsp)\n"
        "    movq %rsp, (%rdi)\n"
        "    movq (%rsi), %rsp\n"
        "    ldmxcsr (%rsp)\n"
        "    fldcw 4(%rsp)\n"
        "    addq $8, %rsp\n"
        "    popq %r15\n"
        "    popq %r14\n"
        "    popq %r13\n"
        "    popq %r12\n"
        "    popq %rbx\n"
        "    popq %rbp\n"
        "    ret\n");

#define CORO_STACK (16u << 20)
struct RtCoro {
    void *sp;
    void *stack;
    void (*fn)(void *);
    void *arg;
};
static RtCoro g_main_coro, *g_coro;

static void coro_entry(void) {
    RtCoro *c = g_coro;
    c->fn(c->arg);
    rt_fatal(g_cur_cpu, "a guest thread's host function returned");
}

RtCoro *rt_coro_current(void) {
    if (!g_coro) g_coro = &g_main_coro;
    return g_coro;
}

RtCoro *rt_coro_create(void (*fn)(void *), void *arg) {
    RtCoro *c = (RtCoro *)calloc(1, sizeof *c);
    u64 *sp;
    c->stack = mmap(NULL, CORO_STACK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (c->stack == MAP_FAILED) rt_fatal(g_cur_cpu, "cannot allocate a thread stack");
    c->fn = fn;
    c->arg = arg;
    sp = (u64 *)((u8 *)c->stack + CORO_STACK); /* 16-byte aligned */
    *--sp = 0;                                 /* return address slot of coro_entry */
    *--sp = (u64)(uintptr_t)coro_entry;        /* popped by ret */
    sp -= 6;                                   /* rbp rbx r12 r13 r14 r15 */
    memset(sp, 0, 6 * sizeof *sp);
    *--sp = 0x037F00001F80ull;                 /* mxcsr 0x1F80, x87 control word 0x037F */
    c->sp = sp;
    return c;
}

void rt_coro_switch(RtCoro *to) {
    RtCoro *self = rt_coro_current();
    if (to == self) return;
    g_coro = to;
    rt_ctx_switch(&self->sp, &to->sp);
}

/* the current coroutine's stack, for crash reports */
void rt_coro_stack(u8 **lo, u8 **hi) {
    extern u8 *g_main_stack_lo, *g_main_stack_hi;
    RtCoro *c = rt_coro_current();
    if (c == &g_main_coro) {
        *lo = g_main_stack_lo;
        *hi = g_main_stack_hi;
    } else {
        *lo = (u8 *)c->stack;
        *hi = (u8 *)c->stack + CORO_STACK;
    }
}

void rt_coro_destroy(RtCoro *c) {
    if (c == g_coro || c == &g_main_coro) return; /* cannot free the stack we are standing on */
    munmap(c->stack, CORO_STACK);
    free(c);
}

/* ---- system services ------------------------------------------------------ */
static int g_user = -1;

static void services_init(void) {
    static int done;
    int rc;
    if (done) return;
    done = 1;
    sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_SYSTEM_SERVICE);
    sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_USER_SERVICE);
    sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_PAD);
    sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_AUDIOOUT);
    sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_NET);
    rc = sceUserServiceInitialize(NULL);
    if (rc != 0) LOG("sceUserServiceInitialize: %08X", (u32)rc);
    rc = sceUserServiceGetInitialUser(&g_user);
    if (rc != 0) LOG("sceUserServiceGetInitialUser: %08X", (u32)rc);
    LOG("user id %d", g_user);
}

/* ---- display --------------------------------------------------------------- */
#define SCREEN_W 1920
#define SCREEN_H 1080

static EGLDisplay g_dpy = EGL_NO_DISPLAY;
static EGLSurface g_surf = EGL_NO_SURFACE;
static EGLContext g_ctx = EGL_NO_CONTEXT;

/* Returns the module handle, or -1. */
static int load_module(const char *dir, const char *name, char *used, size_t used_len) {
    char path[300];
    int h;
    snprintf(path, sizeof path, "%s/%s", dir, name);
    h = (int)sceKernelLoadStartModule(path, 0, NULL, 0, NULL, NULL);
    LOG("load %s: %s %08X", path, h > 0 ? "handle" : "failed", (u32)h);
    if (h <= 0) return -1;
    if (used) snprintf(used, used_len, "%s", path);
    return h;
}

static void poke(u8 *at, const void *data, size_t n) {
    u8 *page = (u8 *)((uintptr_t)at & ~(uintptr_t)0x3FFF);
    size_t span = (size_t)((at + n) - page);
    int rc = sceKernelMprotect(page, (span + 0x3FFF) & ~(size_t)0x3FFF, 7);
    if (rc != 0) LOG("mprotect %p: %08X", (void *)page, (u32)rc);
    memcpy(at, data, n);
}

/* Piglet from the 4.74 devkit firmware: make it use the shader compiler module. */
static int patch_piglet(int piglet, int shacc) {
    static const u8 enable[5] = { 0x31, 0xC0, 0xFF, 0xC0, 0x90 }; /* xor eax,eax; inc eax; nop */
    OrbisKernelModuleInfo info;
    u8 *base, b0 = 0, b1 = 1;
    s32 handle = shacc;
    int rc;
    memset(&info, 0, sizeof info);
    info.size = sizeof info;
    rc = sceKernelGetModuleInfo(piglet, &info);
    if (rc != 0) { LOG("sceKernelGetModuleInfo: %08X", (u32)rc); return 0; }
    base = (u8 *)info.segmentInfo[0].address;
    LOG("piglet '%s' at %p, %u segments", info.name, (void *)base, info.segmentCount);
    LOG("bytes at the patch site: %02X %02X %02X %02X %02X", base[0x5451F], base[0x54520], base[0x54521], base[0x54522],
        base[0x54523]);
    poke(base + 0x5451F, enable, sizeof enable);
    poke(base + 0xB2DEC, &b0, 1);
    poke(base + 0xB2DED, &b0, 1);
    poke(base + 0xB2DEE, &b1, 1);
    poke(base + 0xB2E21, &b1, 1);
    poke(base + 0xB2E24, &handle, sizeof handle);
    return 1;
}

/* ---- entry points of the Piglet module we loaded ------------------------------ */
#define PS4_GL_DEF(name) __typeof__(&name) ps4_##name;
PS4_GL_FUNCS(PS4_GL_DEF)
#undef PS4_GL_DEF
static __typeof__(&eglGetDisplay) p_eglGetDisplay;
static __typeof__(&eglInitialize) p_eglInitialize;
static __typeof__(&eglBindAPI) p_eglBindAPI;
static __typeof__(&eglSwapInterval) p_eglSwapInterval;
static __typeof__(&eglChooseConfig) p_eglChooseConfig;
static __typeof__(&eglGetConfigAttrib) p_eglGetConfigAttrib;
static __typeof__(&eglCreateWindowSurface) p_eglCreateWindowSurface;
static __typeof__(&eglCreateContext) p_eglCreateContext;
static __typeof__(&eglMakeCurrent) p_eglMakeCurrent;
static __typeof__(&eglSwapBuffers) p_eglSwapBuffers;
static __typeof__(&eglGetError) p_eglGetError;
static __typeof__(&scePigletSetConfigurationVSH) p_scePigletSetConfigurationVSH;

static int g_piglet = -1;

static void list_modules(void) {
    OrbisKernelModule handles[256];
    size_t n = 0, i;
    if (sceKernelGetModuleList(handles, 256, &n) != 0) return;
    for (i = 0; i < n; i++) {
        OrbisKernelModuleInfo info;
        memset(&info, 0, sizeof info);
        info.size = sizeof info;
        if (sceKernelGetModuleInfo(handles[i], &info) != 0) continue;
        if (strstr(info.name, "iglet") || strstr(info.name, "Shacc") || strstr(info.name, "psorecomp") || strstr(info.name, "eboot"))
            LOG("  module %02X %s at %p (+%X)", (u32)handles[i], info.name, info.segmentInfo[0].address, info.segmentInfo[0].size);
    }
    LOG("  %u modules loaded", (u32)n);
}

static int bind_piglet(void) {
    int missing = 0;
#define PS4_GL_BIND(name) \
    if (sceKernelDlsym(g_piglet, #name, (void **)&ps4_##name) != 0 || !ps4_##name) { LOG("missing %s", #name); missing++; }
    PS4_GL_FUNCS(PS4_GL_BIND)
#undef PS4_GL_BIND
#define EGL_BIND(name) \
    if (sceKernelDlsym(g_piglet, #name, (void **)&p_##name) != 0 || !p_##name) { LOG("missing %s", #name); missing++; }
    EGL_BIND(eglGetDisplay)
    EGL_BIND(eglInitialize)
    EGL_BIND(eglBindAPI)
    EGL_BIND(eglSwapInterval)
    EGL_BIND(eglChooseConfig)
    EGL_BIND(eglGetConfigAttrib)
    EGL_BIND(eglCreateWindowSurface)
    EGL_BIND(eglCreateContext)
    EGL_BIND(eglMakeCurrent)
    EGL_BIND(eglSwapBuffers)
    EGL_BIND(eglGetError)
    EGL_BIND(scePigletSetConfigurationVSH)
#undef EGL_BIND
    LOG("piglet entry points bound from module %02X: eglGetDisplay at %p, %d missing", (u32)g_piglet, (void *)p_eglGetDisplay,
        missing);
    return missing == 0;
}

static int load_graphics_modules(void) {
    static const char *const DIRS[] = { "/data/psorecomp/modules", "/app0/sce_module", "/data/self/system/common/lib" };
    char used[300] = "", sys[300];
    int piglet = -1, shacc = -1, i;
    for (i = 0; i < 3 && piglet < 0; i++) {
        piglet = load_module(DIRS[i], "libScePigletv2VSH.sprx", used, sizeof used);
        if (piglet >= 0) shacc = load_module(DIRS[i], "libSceShaccVSH.sprx", NULL, 0);
    }
    if (piglet >= 0 && shacc >= 0) {
        /* The file cannot be measured here (reading a signed module back gives only a stub), so the build
         * script checks that ps4_modules/ holds the 4.74 devkit files the patch offsets belong to. */
        if (patch_piglet(piglet, shacc)) LOG("shader compiler enabled (%s)", used);
        g_piglet = piglet;
        list_modules();
        return bind_piglet();
    }
    if (piglet < 0) {
        /* The console's own Piglet: gives a picture-less run (no GLSL compiler), but a useful log. */
        snprintf(sys, sizeof sys, "/%s/common/lib", sceKernelGetFsSandboxRandomWord());
        piglet = load_module(sys, "libScePigletv2VSH.sprx", NULL, 0);
    }
    LOG("WARNING: no shader compiler.  Copy libScePigletv2VSH.sprx and libSceShaccVSH.sprx (4.74 devkit, as used by");
    LOG("         RetroArch for PS4) to /data/psorecomp/modules/ -- without them nothing can be drawn.");
    g_piglet = piglet;
    return piglet >= 0 && bind_piglet();
}

static u64 cfg_mib(const char *key, u64 fallback) {
    const char *v = rt_config(key);
    return v && atoi(v) > 0 ? (u64)atoi(v) << 20 : fallback;
}

/* Watch our module's read-only segment (code and constants) for changes.  Two crashes so far had
 * arguments the code cannot produce: the caller builds them from a constant in .rodata, and the
 * values only fit that constant having changed in memory.  The heartbeat compares 64 KiB a
 * millisecond against a copy taken at start-up (the whole segment about twice a second) and logs
 * every 16-byte line that changed, with its offset in the module (llvm-nm on psorecomp.elf names
 * it).  The copy is then updated, so each change is reported once. */
static const u8 *g_ro;
static u8 *g_ro_copy;
static size_t g_ro_size, g_ro_pos;
static int g_ro_lines;

static void ro_watch_init(void) {
    OrbisKernelModule handles[256];
    size_t n = 0, i;
    if (sceKernelGetModuleList(handles, 256, &n) != 0) return;
    for (i = 0; i < n; i++) {
        OrbisKernelModuleInfo info;
        u32 k;
        memset(&info, 0, sizeof info);
        info.size = sizeof info;
        if (sceKernelGetModuleInfo(handles[i], &info) != 0 || !strstr(info.name, "psorecomp")) continue;
        for (k = 0; k < info.segmentCount && k < 4; k++)
            LOG("psorecomp segment %u at %p (+%X), protection %X", k, info.segmentInfo[k].address, info.segmentInfo[k].size,
                (u32)info.segmentInfo[k].prot);
        g_ro_size = info.segmentInfo[0].size & ~(size_t)63;
        g_ro_copy = (u8 *)malloc(g_ro_size);
        if (!g_ro_copy) return;
        g_ro = (const u8 *)info.segmentInfo[0].address;
        memcpy(g_ro_copy, g_ro, g_ro_size);
        return;
    }
}

static void ro_watch_step(void) {
    size_t end, p;
    if (!g_ro_copy) return;
    end = g_ro_pos + 65536 < g_ro_size ? g_ro_pos + 65536 : g_ro_size;
    for (p = g_ro_pos; p < end; p += 16) {
        const u64 *a = (const u64 *)(g_ro + p), *b = (const u64 *)(g_ro_copy + p);
        if (a[0] == b[0] && a[1] == b[1]) continue;
        if (g_ro_lines < 64) {
            const u32 *na = (const u32 *)(g_ro + p), *ob = (const u32 *)(g_ro_copy + p);
            g_ro_lines++;
            LOG("READ-ONLY MEMORY CHANGED at module offset %zX: was %08X %08X %08X %08X, now %08X %08X %08X %08X", p, ob[0], ob[1],
                ob[2], ob[3], na[0], na[1], na[2], na[3]);
        }
        memcpy(g_ro_copy + p, g_ro + p, 16);
    }
    g_ro_pos = end >= g_ro_size ? 0 : end;
}

/* Progress report in the log every 5 s: frames, where the renderer's time went, and which guest
 * functions the game thread was in (sampled every millisecond). */
static void *heartbeat_main(void *arg) {
    extern int gxgl_frames(void);
    extern void gxgl_profile(char *out, size_t cap);
    extern void rt_hitch_sample(u32 pc); /* hitch.c */
    enum { SLOTS = 1024 };
    static u32 addr[SLOTS], hits[SLOTS];
    u64 next = rt_host_nanos() + 5000000000ull;
    int samples = 0, last_frames = 0;
    (void)arg;
    rt_thread_role(RT_THREAD_HEARTBEAT);
    ro_watch_init();
    for (;;) {
        ro_watch_step();
        PPCState *c = g_cur_cpu;
        u32 pc = c ? c->pc : 0, h = (pc >> 2) * 2654435761u >> 22, i;        for (i = 0; i < SLOTS; i++, h = (h + 1) & (SLOTS - 1)) {
            if (addr[h] == pc || !hits[h]) { addr[h] = pc; hits[h]++; break; }
        }
        samples++;
        rt_hitch_sample(pc);
        sceKernelUsleep(1000);
        if (rt_host_nanos() >= next) {
            char prof[640], top[512];
            size_t used = 0;
            int k, frames = gxgl_frames();
            gxgl_profile(prof, sizeof prof);
            top[0] = 0;
            for (k = 0; k < 8; k++) {
                u32 best = 0;
                for (i = 1; i < SLOTS; i++)
                    if (hits[i] > hits[best]) best = i;
                if (!hits[best] || used > sizeof top - 80) break;
                used += (size_t)snprintf(top + used, sizeof top - used, "%s %u%%, ", rt_func_name(addr[best]),
                                         hits[best] * 100 / (u32)samples);
                hits[best] = 0;
            }
            LOG("alive: %llu ms, %d frames (+%d) | count/time: %s", (unsigned long long)(rt_host_nanos() / 1000000), frames,
                frames - last_frames, prof);
            LOG("  guest time: %s", top);
            rt_thread_note(RT_THREAD_HEARTBEAT);
            thread_cores(top, sizeof top);
            LOG("  cores: %s", top);
            memset(hits, 0, sizeof hits);
            memset(addr, 0, sizeof addr);
            samples = 0;
            last_frames = frames;
            next += 5000000000ull;
        }
    }
    return NULL;
}

int rt_gl_init(int width, int height) {
    static const EGLint CTX_ATTR[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    static const EGLint SURF_ATTR[] = { EGL_RENDER_BUFFER, EGL_BACK_BUFFER, EGL_NONE };
    static const int DEPTHS[] = { 24, 16, 0 };
    OrbisPglConfig cfg;
    OrbisPglWindow win;
    EGLConfig config = 0;
    EGLint major = 0, minor = 0, n = 0;
    int i;
    (void)width;
    (void)height;

    services_init();
    if (!load_graphics_modules()) { LOG("cannot load Piglet"); return 0; }

    memset(&cfg, 0, sizeof cfg);
    cfg.size = sizeof cfg;
    cfg.flags = 0x8 /* composite ext */ | 0x80 /* flexible memory */ | 0x60;
    cfg.processOrder = 1;
    /* Pool sizes from the OpenOrbis piglet sample.  They matter a great deal: once Piglet's pools are
     * used up, every draw call becomes slow (1-20 ms each was measured with 16 MiB / 48 MiB).  psorecomp.cfg can override all of them, in MiB: pgl_system=, pgl_video=,
     * pgl_flex=, pgl_draw=, pgl_lcue=. */
    cfg.systemSharedMemorySize = cfg_mib("pgl_system", 250ull << 20);
    cfg.videoSharedMemorySize = cfg_mib("pgl_video", 512ull << 20);
    cfg.maxMappedFlexibleMemory = cfg_mib("pgl_flex", 170ull << 20);
    cfg.minFlexibleMemoryChunkSize = cfg_mib("pgl_chunk", 0);
    cfg.drawCommandBufferSize = (u32)cfg_mib("pgl_draw", 0x100000);
    cfg.lcueResourceBufferSize = (u32)cfg_mib("pgl_lcue", 0x1000000);
    {
        const char *fl = rt_config("pgl_flags"); /* hex; default: composite ext, flexible memory, 0x60 */
        if (fl) cfg.flags = (u32)strtoul(fl, NULL, 16);
        LOG("piglet flags %X, flexible chunk %llu KiB", cfg.flags, (unsigned long long)cfg.minFlexibleMemoryChunkSize >> 10);
    }
    LOG("piglet memory: system %llu KiB, video %llu KiB, flexible %llu KiB, draw %u KiB, lcue %u KiB",
        (unsigned long long)cfg.systemSharedMemorySize >> 10, (unsigned long long)cfg.videoSharedMemorySize >> 10,
        (unsigned long long)cfg.maxMappedFlexibleMemory >> 10, cfg.drawCommandBufferSize >> 10, cfg.lcueResourceBufferSize >> 10);
    cfg.dbgPosCmd_0x40 = SCREEN_W;
    cfg.dbgPosCmd_0x44 = SCREEN_H;
    cfg.dbgPosCmd_0x48 = 0;
    cfg.dbgPosCmd_0x4C = 0;
    cfg.unk_0x5C = 2;
    if (!p_scePigletSetConfigurationVSH(&cfg)) { LOG("scePigletSetConfigurationVSH failed"); return 0; }

    g_dpy = p_eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (g_dpy == EGL_NO_DISPLAY) { LOG("eglGetDisplay failed: %04X", p_eglGetError()); return 0; }
    if (!p_eglInitialize(g_dpy, &major, &minor)) { LOG("eglInitialize failed: %04X", p_eglGetError()); return 0; }
    LOG("EGL %d.%d", major, minor);
    if (!p_eglBindAPI(EGL_OPENGL_ES_API)) { LOG("eglBindAPI failed: %04X", p_eglGetError()); return 0; }
    p_eglSwapInterval(g_dpy, 0);

    for (i = 0; i < 3; i++) {
        EGLint attr[] = { EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
                          EGL_DEPTH_SIZE, 0, EGL_STENCIL_SIZE, 0, EGL_SAMPLE_BUFFERS, 0, EGL_SAMPLES, 0,
                          EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_NONE };
        attr[9] = DEPTHS[i];
        n = 0;
        if (p_eglChooseConfig(g_dpy, attr, &config, 1, &n) && n > 0) break;
    }
    if (n <= 0) { LOG("eglChooseConfig found nothing: %04X", p_eglGetError()); return 0; }
    {
        EGLint depth = 0;
        p_eglGetConfigAttrib(g_dpy, config, EGL_DEPTH_SIZE, &depth);
        LOG("EGL config with %d-bit depth", depth);
        if (!depth) LOG("WARNING: no depth buffer -- 3D will be drawn in submission order");
    }

    memset(&win, 0, sizeof win);
    win.uID = 0;
    win.uWidth = SCREEN_W;
    win.uHeight = SCREEN_H;
    g_surf = p_eglCreateWindowSurface(g_dpy, config, &win, SURF_ATTR);
    if (g_surf == EGL_NO_SURFACE) { LOG("eglCreateWindowSurface failed: %04X", p_eglGetError()); return 0; }
    g_ctx = p_eglCreateContext(g_dpy, config, EGL_NO_CONTEXT, CTX_ATTR);
    if (g_ctx == EGL_NO_CONTEXT) { LOG("eglCreateContext failed: %04X", p_eglGetError()); return 0; }
    if (!p_eglMakeCurrent(g_dpy, g_surf, g_surf, g_ctx)) { LOG("eglMakeCurrent failed: %04X", p_eglGetError()); return 0; }

    LOG("GL vendor   %s", (const char *)ps4_glGetString(GL_VENDOR));
    LOG("GL renderer %s", (const char *)ps4_glGetString(GL_RENDERER));
    LOG("GL version  %s", (const char *)ps4_glGetString(GL_VERSION));
    LOG("GLSL        %s", (const char *)ps4_glGetString(GL_SHADING_LANGUAGE_VERSION));

    ps4_glViewport(0, 0, SCREEN_W, SCREEN_H);
    ps4_glClearColor(0, 0, 0, 1);
    ps4_glClear(GL_COLOR_BUFFER_BIT);
    LOG("first swap...");
    p_eglSwapBuffers(g_dpy, g_surf);
    LOG("first swap done; hiding the splash screen");
    sceSystemServiceHideSplashScreen();
    LOG("display ready, clock at %llu ms", (unsigned long long)(rt_host_nanos() / 1000000));
    {
        pthread_t t;
        if (pthread_create(&t, NULL, heartbeat_main, NULL) == 0) pthread_detach(t);
    }
    return 1;
}

void rt_gl_swap(void) {
    if (g_surf != EGL_NO_SURFACE) p_eglSwapBuffers(g_dpy, g_surf);
    rt_thread_note(RT_THREAD_RENDER);
}
int rt_gl_release(void) {
    if (p_eglMakeCurrent(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT)) return 1;
    LOG("eglMakeCurrent(none) failed: %04X", p_eglGetError());
    return 0;
}
int rt_gl_acquire(void) {
    if (p_eglMakeCurrent(g_dpy, g_surf, g_surf, g_ctx)) return 1;
    LOG("eglMakeCurrent on the render thread failed: %04X", p_eglGetError());
    return 0;
}

/* The screen is 1920x1080.  psorecomp.cfg res=720 (or 900) renders the game smaller and scales it up,
 * which costs sharpness and saves GPU time. */
void rt_gl_size(int *width, int *height) {
    static int h;
    if (!h) {
        const char *v = rt_config("res");
        h = v ? atoi(v) : SCREEN_H;
        if (h < 360 || h > SCREEN_H) h = SCREEN_H;
        h &= ~1;
    }
    *width = (h * 16 / 9) & ~1;
    *height = h;
}

void rt_gl_surface_size(int *width, int *height) {
    *width = SCREEN_W;
    *height = SCREEN_H;
}

/* ---- pad --------------------------------------------------------------------
 * By position, as on the GameCube pad: Cross = A, Circle = B, Square = X,
 * Triangle = Y, Options = Start, L1 = Z, L2 / R2 = L / R, right stick = C.  R1 held is the
 * over-the-shoulder aim (camera.c), or Z with the aim turned off in the settings menu. */
static int g_pad = -1;

static void pad_init(void) {
    static int done;
    int rc;
    if (done) return;
    done = 1;
    services_init();
    rc = scePadInit();
    if (rc != 0) LOG("scePadInit: %08X", (u32)rc);
    g_pad = scePadOpen(g_user, 0, 0, NULL);
    LOG("scePadOpen: %08X", (u32)g_pad);
}

static s8 stick_axis(int v) {
    int a = v - 128, m = a < 0 ? -a : a;
    if (m < 20) return 0;
    m = (m - 20) * 100 / (127 - 20);
    if (m > 100) m = 100;
    return (s8)(a < 0 ? -m : m);
}

void rt_pad_read(RtPad *pad) {
    static const struct { u32 ps, gc; } MAP[] = {
        { 0x80, 0x1 }, { 0x20, 0x2 }, { 0x40, 0x4 }, { 0x10, 0x8 },             /* d-pad left right down up */
        { 0x800, RT_PAD_AIM }, { 0x400, 0x10 },                                  /* R1 -> aim, L1 -> Z */
        { 0x4000, 0x100 }, { 0x2000, 0x200 }, { 0x8000, 0x400 }, { 0x1000, 0x800 }, /* cross circle square triangle */
        { 0x8, 0x1000 } };                                                       /* Options -> Start */
    OrbisPadData d;
    unsigned i;
    memset(pad, 0, sizeof *pad);
    pad_init();
    if (g_pad < 0) return;
    memset(&d, 0, sizeof d);
    if (scePadReadState(g_pad, &d) != 0 || !d.connected) return;
    for (i = 0; i < sizeof MAP / sizeof MAP[0]; i++)
        if (d.buttons & MAP[i].ps) pad->buttons |= MAP[i].gc;
    if ((d.buttons & 0x6) == 0x6) pad->buttons |= RT_PAD_MENU; /* L3 + R3: settings menu */
    pad->stick_x = stick_axis(d.leftStick.x);
    pad->stick_y = (s8)-stick_axis(d.leftStick.y);
    pad->cam_x = stick_axis(d.rightStick.x);
    pad->cam_y = (s8)-stick_axis(d.rightStick.y);
    /* the d-pad is the C-stick (and never a d-pad press) */
    if (pad->buttons & 0xF) {
        u32 dp = pad->buttons & 0xF;
        pad->buttons &= ~0xFu;
        pad->sub_x = (dp & 2) ? 100 : (dp & 1) ? -100 : 0;
        pad->sub_y = (dp & 8) ? 100 : (dp & 4) ? -100 : 0;
    }
    pad->trig_l = d.analogButtons.l2;
    pad->trig_r = d.analogButtons.r2;
    if (d.analogButtons.l2 > 150 || (d.buttons & 0x100)) pad->buttons |= 0x40;
    if (d.analogButtons.r2 > 150 || (d.buttons & 0x200)) pad->buttons |= 0x20;
    if ((d.buttons & 0x100) && pad->trig_l < 200) pad->trig_l = 200;
    if ((d.buttons & 0x200) && pad->trig_r < 200) pad->trig_r = 200;
}

void rt_pad_rumble(int on) {
    OrbisPadVibeParam v;
    if (g_pad < 0) return;
    if (!g_rt_rumble) on = 0;
    v.lgMotor = (u8)(on ? 160 : 0);
    v.smMotor = 0;
    scePadSetVibration(g_pad, &v);
}

/* ---- audio ------------------------------------------------------------------
 * The game mixes at 32 kHz; the console wants 48 kHz in fixed grains.  The
 * game thread fills a ring, a feeder thread resamples (2:3, linear) and
 * hands 256-frame grains to the blocking sceAudioOutOutput. */
#define RING 16384 /* frames at 32 kHz, power of two */
#define GRAIN 256
static s16 g_ring[RING][2];
static unsigned g_ring_r, g_ring_w; /* free-running frame counters */
static pthread_mutex_t g_ring_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_audio = -1;

static void *audio_main(void *arg) {
    static s16 out[GRAIN][2];
    s16 in[GRAIN][2]; /* 256 output frames need at most 172 input frames */
    int phase = 0;    /* thirds of an input frame */
    int primed = 0, dry = 0, report;
    int prime = 3200; /* frames at 32 kHz in hand before (re)starting: 100 ms, more after each dry spell */
    rt_thread_role(RT_THREAD_AUDIO);
    (void)arg;
    for (;;) {
        int need = (phase + 2 * GRAIN) / 3 + 2, have, i, pos = 0;
        report = 0;
        pthread_mutex_lock(&g_ring_mu);
        have = (int)(g_ring_w - g_ring_r);
        if (!primed && have >= prime) primed = 1;
        if (primed && have < need) { /* ran dry (the game thread was held up): refill before resuming */
            primed = 0;
            dry++;
            if (prime < 8000) prime += 1600; /* 50 ms more, up to 250 ms */
            report = 1;
        }
        if (primed) {
            for (i = 0; i < need; i++) {
                in[i][0] = g_ring[(g_ring_r + (unsigned)i) & (RING - 1)][0];
                in[i][1] = g_ring[(g_ring_r + (unsigned)i) & (RING - 1)][1];
            }
        }
        pthread_mutex_unlock(&g_ring_mu);
        if (report) LOG("audio ran dry (%d times); now buffering %d ms", dry, prime / 32);
        if (primed) {
            for (i = 0; i < GRAIN; i++) {
                out[i][0] = (s16)(in[pos][0] + (in[pos + 1][0] - in[pos][0]) * phase / 3);
                out[i][1] = (s16)(in[pos][1] + (in[pos + 1][1] - in[pos][1]) * phase / 3);
                phase += 2;
                if (phase >= 3) { phase -= 3; pos++; }
            }
            pthread_mutex_lock(&g_ring_mu);
            g_ring_r += (unsigned)pos;
            pthread_mutex_unlock(&g_ring_mu);
        } else {
            memset(out, 0, sizeof out);
        }
        sceAudioOutOutput(g_audio, out);
    }
    return NULL;
}

void rt_audio_out(const s16 *stereo, int frames) {
    static int state; /* 0 = not tried, 1 = running, -1 = unavailable */
    int i;
    if (!state) {
        pthread_t t;
        int rc;
        services_init();
        rc = sceAudioOutInit();
        if (rc != 0) LOG("sceAudioOutInit: %08X", (u32)rc);
        g_audio = sceAudioOutOpen(0xFF /* system user */, ORBIS_AUDIO_OUT_PORT_TYPE_MAIN, 0, GRAIN, 48000,
                                  ORBIS_AUDIO_OUT_PARAM_FORMAT_S16_STEREO);
        LOG("sceAudioOutOpen: %08X", (u32)g_audio);
        state = g_audio > 0 && pthread_create(&t, NULL, audio_main, NULL) == 0 ? 1 : -1;
        if (state == 1) pthread_detach(t);
    }
    if (state != 1) return;
    pthread_mutex_lock(&g_ring_mu);
    if ((int)(g_ring_w - g_ring_r) + frames > RING - 8) g_ring_r = g_ring_w + (unsigned)frames - RING / 2; /* fell behind */
    for (i = 0; i < frames; i++) {
        g_ring[(g_ring_w + (unsigned)i) & (RING - 1)][0] = stereo[i * 2];
        g_ring[(g_ring_w + (unsigned)i) & (RING - 1)][1] = stereo[i * 2 + 1];
    }
    g_ring_w += (unsigned)frames;
    pthread_mutex_unlock(&g_ring_mu);
}

/* ---- log file ----------------------------------------------------------------
 * Written with plain write() on a descriptor of our own, a line at a time, so nothing is lost when the
 * program dies. */
#undef printf
#undef fprintf
#undef vfprintf
#undef fputs
#include <fcntl.h>
#include <unistd.h>

static int g_log_fd = -1;

void rt_log_open(int truncate) {
    if (g_log_fd >= 0) return;
    if (truncate) { /* keep the last run's log: a crash report is otherwise lost when the game is restarted */
        unlink("/data/psorecomp/log.prev.txt");
        rename("/data/psorecomp/log.txt", "/data/psorecomp/log.prev.txt");
    }
    g_log_fd = open("/data/psorecomp/log.txt", O_WRONLY | O_CREAT | O_APPEND | (truncate ? O_TRUNC : 0), 0666);
}

void rt_log_write(const char *text, size_t len) {
    rt_log_open(0);
    if (g_log_fd >= 0) write(g_log_fd, text, len);
    sceKernelDebugOutText(0, "%s", text);
}

static int is_console(FILE *f) { return f == stdout || f == stderr; }

int rt_log_vfprintf(FILE *f, const char *fmt, va_list ap) {
    char buf[4096];
    int n;
    if (!is_console(f)) return vfprintf(f, fmt, ap);
    n = vsnprintf(buf, sizeof buf, fmt, ap);
    if (n < 0) return n;
    if (n >= (int)sizeof buf) n = (int)sizeof buf - 1;
    rt_log_write(buf, (size_t)n);
    return n;
}

int rt_log_printf(const char *fmt, ...) {
    va_list ap;
    int n;
    va_start(ap, fmt);
    n = rt_log_vfprintf(stdout, fmt, ap);
    va_end(ap);
    return n;
}

int rt_log_fprintf(FILE *f, const char *fmt, ...) {
    va_list ap;
    int n;
    va_start(ap, fmt);
    n = rt_log_vfprintf(f, fmt, ap);
    va_end(ap);
    return n;
}

int rt_log_fputs(const char *text, FILE *f) {
    if (!is_console(f)) return fputs(text, f);
    rt_log_write(text, strlen(text));
    return 0;
}
#endif
