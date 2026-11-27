/* Guest memory, function dispatch, DOL loading and CPU helper routines. */
#include "runtime.h"

#include <stdio.h>
#include <stdlib.h>
#include <time.h>

u8 *g_mem;
PPCFunc *g_func_table;
u32 g_func_lo, g_func_span;
PPCState g_cpu;

static const char **g_func_names;

/* ---- function table -------------------------------------------------- */
static void init_quant_tables(void);

void rt_init_functions(void) {
    const PPCFuncEntry *e;
    init_quant_tables();
    g_func_lo = PPC_CODE_LO;
    g_func_span = PPC_CODE_HI - PPC_CODE_LO;
    g_func_table = (PPCFunc *)calloc(g_func_span >> 2, sizeof(PPCFunc));
    g_func_names = (const char **)calloc(g_func_span >> 2, sizeof(char *));
    for (e = ppc_func_list; e->fn; e++) {
        g_func_table[(e->addr - g_func_lo) >> 2] = e->fn;
        g_func_names[(e->addr - g_func_lo) >> 2] = e->name;
    }
}

const char *rt_func_name(u32 addr) {
    u32 off = addr - g_func_lo;
    if (g_func_names && off < g_func_span) {
        /* walk back to the containing function */
        u32 i = off >> 2;
        for (;; i--) {
            if (g_func_names[i]) return g_func_names[i];
            if (i == 0) break;
        }
    }
    {   /* inside a linked relocatable module? */
        extern const PPCRelInfo rel_movie_info;
        static char buf[4][48];
        static int which;
        u32 base = *rel_movie_info.base, rel = addr - base;
        if (base && rel >= rel_movie_info.text_offset && rel < rel_movie_info.text_offset + rel_movie_info.text_size) {
            const PPCFuncEntry *e, *best = NULL;
            char *b = buf[which = (which + 1) & 3];
            for (e = rel_movie_info.funcs; e->fn; e++)
                if (e->addr <= rel && (!best || e->addr > best->addr)) best = e;
            snprintf(b, 48, "movie.rel+%X (in function +%X)", rel, best ? best->addr : 0);
            return b;
        }
    }
    return "?";
}

void rt_fatal(PPCState *s, const char *fmt, ...) {
    va_list ap;
    fflush(stdout);
    fprintf(stderr, "\n*** FATAL: ");
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    if (s) {
        int i;
        fprintf(stderr, "\n    in guest function %08X %s, lr=%08X (%s)\n", s->pc, rt_func_name(s->pc), s->lr,
                rt_func_name(s->lr));
        for (i = 0; i < 32; i += 4)
            fprintf(stderr, "    r%-2d %08X  r%-2d %08X  r%-2d %08X  r%-2d %08X\n", i, s->r[i], i + 1, s->r[i + 1],
                    i + 2, s->r[i + 2], i + 3, s->r[i + 3]);
        /* guest stack back-chain */
        {
            u32 sp = s->r[1];
            fprintf(stderr, "    backtrace:");
            for (i = 0; i < 16 && sp >= 0x80000000u && sp < 0x81800000u; i++) {
                u32 next = RD32(sp), ra = RD32(sp + 4);
                if (i) fprintf(stderr, "\n      %08X %s", ra, rt_func_name(ra));
                sp = next;
            }
            fprintf(stderr, "\n");
        }
    }
    {
        extern void rt_dump_threads(void);
        if (s) rt_dump_threads();
        /* PSO_DUMP=ADDR:LEN (hex) hex-dumps guest memory on a fatal error. */
        const char *d = getenv("PSO_DUMP");
        unsigned a = 0, n = 0, i;
        if (d && sscanf(d, "%x:%x", &a, &n) == 2) {
            for (i = 0; i < n; i++) {
                if (i % 16 == 0) fprintf(stderr, "\n    %08X:", a + i);
                fprintf(stderr, " %02X", RD8(a + i));
            }
            fprintf(stderr, "\n");
        }
    }
    fflush(stderr);
    exit(1);
}

/* PSO_SOFTSTUB=1: log each unimplemented SDK function once, return 0 and
 * keep going.  Useful to survey what a code path needs. */
void rt_stub(PPCState *s, const char *name) {
    static int soft = -1;
    static u8 *seen;
    u32 idx = (s->pc - g_func_lo) >> 2;
    if (soft < 0) {
        const char *e = getenv("PSO_SOFTSTUB");
        soft = e && *e == '1';
        seen = (u8 *)calloc(g_func_span >> 2, 1);
    }
    if (!soft) rt_fatal(s, "unimplemented SDK function %s", name);
    if (!seen[idx]) {
        seen[idx] = 1;
        fprintf(stderr, "[stub] %s (from %s)\n", name, rt_func_name(s->lr));
    }
    s->r[3] = 0;
}
/* ---- relocatable modules ------------------------------------------------
 * Calls into a linked .rel arrive here (they are outside the DOL's table).
 * The module is found in the OS module queue, which also gives the address
 * it was loaded at. */
extern const PPCRelInfo rel_movie_info;
static const PPCRelInfo *const g_rels[] = { &rel_movie_info };
static PPCFunc *g_rel_tables[sizeof g_rels / sizeof g_rels[0]];

static int rel_call(PPCState *s, u32 addr) {
    u32 m;
    int guard;
    for (m = RD32(0x800030C8), guard = 0; m >= 0x80000000u && m < 0x81800000u && guard < 64; m = RD32(m + 4), guard++) {
        size_t k;
        for (k = 0; k < sizeof g_rels / sizeof g_rels[0]; k++) {
            const PPCRelInfo *r = g_rels[k];
            u32 off = addr - m - r->text_offset;
            PPCFunc f;
            if (RD32(m) != r->module_id || off >= r->text_size || (off & 3)) continue;
            if (!g_rel_tables[k]) {
                const PPCFuncEntry *e;
                g_rel_tables[k] = (PPCFunc *)calloc(r->text_size >> 2, sizeof(PPCFunc));
                for (e = r->funcs; e->fn; e++) g_rel_tables[k][(e->addr - r->text_offset) >> 2] = e->fn;
            }
            f = g_rel_tables[k][off >> 2];
            if (!f) rt_fatal(s, "call into %s at offset %X, which is not a known function entry", "movie.rel", addr - m);
            *r->base = m;
            *r->bss = RD32(RD32(m + 0x10) + r->bss_section * 8) & ~1u; /* section table is absolute once linked */
            f(s);
            return 1;
        }
    }
    return 0;
}

void ppc_call_slow(PPCState *s, u32 addr) {
    if (rel_call(s, addr)) return;
    rt_fatal(s, "indirect call to non-function address %08X", addr);
}
void ppc_bad_branch(PPCState *s, u32 addr) { rt_fatal(s, "branch to unknown code address %08X", addr); }
void ppc_unimpl(PPCState *s, u32 addr, u32 insn) {
    rt_fatal(s, "unimplemented instruction %08X at %08X", insn, addr);
}

/* ---- configuration file --------------------------------------------- */
#ifdef __PS4__
#define CFG_PATH "/data/psorecomp/psorecomp.cfg" /* the user's own settings */
#else
#define CFG_PATH "psorecomp.cfg"
#endif

/* Set one key, keeping every other line of the file. */
void rt_config_set(const char *key, const char *value) {
    static char text[16384];
    char line[320];
    size_t n = strlen(key), used = 0;
    int found = 0;
    FILE *f = fopen(CFG_PATH, "r");
#ifdef __PS4__
    if (!f) f = fopen("/app0/psorecomp.cfg", "r");
#endif
    while (f && fgets(line, sizeof line, f)) {
        if (!strncmp(line, key, n) && line[n] == '=') {
            if (found) continue;
            found = 1;
            snprintf(line, sizeof line, "%s=%s\n", key, value);
        }
        if (used + strlen(line) + 2 >= sizeof text) break;
        strcpy(text + used, line);
        used += strlen(line);
        if (used && text[used - 1] != '\n') text[used++] = '\n';
    }
    if (f) fclose(f);
    if (!found && used + n + strlen(value) + 3 < sizeof text) used += (size_t)sprintf(text + used, "%s=%s\n", key, value);
    f = fopen(CFG_PATH, "w");
    if (!f) return;
    fwrite(text, 1, used, f);
    fclose(f);
}

const char *rt_config(const char *key) {
    static char values[8][256];
    static int which;
    FILE *f = fopen(CFG_PATH, "r");
#ifdef __PS4__
    if (!f) f = fopen("/app0/psorecomp.cfg", "r"); /* defaults shipped in the package */
#endif
    char line[320], *out = NULL;
    size_t n = strlen(key);
    while (f && fgets(line, sizeof line, f)) {
        if (!strncmp(line, key, n) && line[n] == '=') {
            out = values[which = (which + 1) & 7];
            strncpy(out, line + n + 1, 255);
            out[255] = 0;
            out[strcspn(out, "\r\n")] = 0;
        }
    }
    if (f) fclose(f);
    return out;
}

/* ---- time ------------------------------------------------------------ */
u64 rt_ticks(void) {
    /* Gekko time base runs at bus clock / 4 */
    return (u64)((double)rt_host_nanos() * (RT_TIMER_CLOCK / 1e9));
}
u32 ppc_timebase(int upper) {
    u64 t;
    /* Code that busy-waits on the clock for an interrupt-driven flag never
     * reaches another safe point, so reading the time base is one too. */
    rt_poll(g_cur_cpu);
    t = rt_ticks();
    return upper ? (u32)(t >> 32) : (u32)t;
}

/* ---- string load/store ---------------------------------------------- */
void ppc_lswi(PPCState *s, int rd, u32 ea, int n) {
    int i = 0;
    while (n > 0) {
        u32 v = 0;
        int k;
        for (k = 0; k < 4 && n > 0; k++, n--) v |= (u32)RD8(ea++) << (24 - 8 * k);
        s->r[(rd + i++) & 31] = v;
    }
}
void ppc_stswi(PPCState *s, int rs, u32 ea, int n) {
    int i = 0;
    while (n > 0) {
        u32 v = s->r[(rs + i++) & 31];
        int k;
        for (k = 0; k < 4 && n > 0; k++, n--) WR8(ea++, v >> (24 - 8 * k));
    }
}

/* ---- paired-single quantised load/store (integer element types) -------- */
float ppc_dequant[64], ppc_quant[64];

static void init_quant_tables(void) {
    int i;
    for (i = 0; i < 64; i++) {
        int sc = i & 0x20 ? i - 64 : i; /* signed 6-bit scale */
        ppc_dequant[i] = (float)ldexp(1.0, -sc);
        ppc_quant[i] = (float)ldexp(1.0, sc);
    }
}


/* ---- boot ------------------------------------------------------------ */
static u32 be32(const u8 *p) { return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3]; }

static u8 *read_file(const char *path, size_t *size) {
    FILE *f = fopen(path, "rb");
    u8 *buf;
    long n;
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    buf = (u8 *)malloc((size_t)n);
    if (fread(buf, 1, (size_t)n, f) != (size_t)n) { fclose(f); free(buf); return NULL; }
    fclose(f);
    *size = (size_t)n;
    return buf;
}

u32 rt_load_dol(const char *path) {
    size_t size;
    u8 *d = read_file(path, &size);
    int i;
    if (!d) rt_fatal(NULL, "cannot read %s", path);
    /* The DOL's BSS range spans .bss..sbss2 and so covers .sdata/.sdata2:
     * clear it first, then load the sections over it. */
    memset(g_mem + be32(d + 0xD8), 0, be32(d + 0xDC));
    for (i = 0; i < 18; i++) {
        u32 off = be32(d + i * 4), addr = be32(d + 0x48 + i * 4), len = be32(d + 0x90 + i * 4);
        if (len) memcpy(g_mem + addr, d + off, len);
    }
    {
        u32 entry = be32(d + 0xE0);
        free(d);
        return entry;
    }
}

/* What the IPL and apploader leave behind in low memory. */
void rt_setup_lowmem(const char *sysdir) {
    char path[1024];
    size_t size;
    u8 *d;
    u32 fst_addr;

    snprintf(path, sizeof path, "%s/boot.bin", sysdir);
    d = read_file(path, &size);
    if (!d) rt_fatal(NULL, "cannot read %s", path);
    memcpy(g_mem + 0x80000000u, d, 0x20);
    free(d);

    snprintf(path, sizeof path, "%s/fst.bin", sysdir);
    d = read_file(path, &size);
    if (!d) rt_fatal(NULL, "cannot read %s", path);
    fst_addr = (0x81800000u - (u32)size) & ~31u;
    memcpy(g_mem + fst_addr, d, size);
    free(d);

    WR32(0x80000020, 0x0D15EA5E);   /* boot magic */
    WR32(0x80000024, 1);
    WR32(0x80000028, RT_MEM1_SIZE); /* physical memory size */
    WR32(0x8000002C, 0x00000003);   /* console type: retail */
    WR32(0x80000030, 0);            /* arena lo (0: use end of BSS/stack) */
    WR32(0x80000034, fst_addr - RT_GUEST_AREA_SIZE); /* arena hi */
    rt_sched_init(fst_addr - RT_GUEST_AREA_SIZE, RT_GUEST_AREA_SIZE);
    WR32(0x80000038, fst_addr);     /* FST location */
    WR32(0x8000003C, (u32)size);    /* FST max size */
    WR32(0x800000CC, 0);            /* TV mode: NTSC */
    WR32(0x800000F0, RT_MEM1_SIZE); /* simulated memory size */
    WR32(0x800000F4, 0);            /* no debugger bi2 */
    WR32(0x800000F8, RT_BUS_CLOCK);
    WR32(0x800000FC, RT_CPU_CLOCK);
}

#ifdef PPC_WATCH
u32 g_watch_lo, g_watch_len;
void ppc_watch_hit(u32 a, u64 v, int size) {
    fprintf(stderr, "[watch] %08X <- %0*llX in %s (lr %s)\n", a, size * 2, (unsigned long long)v,
            rt_func_name(g_cur_cpu->pc), rt_func_name(g_cur_cpu->lr));
}
#endif
