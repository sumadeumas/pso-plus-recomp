/* Native DVD: the FST stays in guest memory (as the apploader leaves it) and
 * file contents are read from the extracted disc tree <disc>/files/... */
#include "runtime.h"
#include "prof.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>

/* DVDCommandBlock / DVDFileInfo offsets */
#define CB_STATE 0x0C
#define CB_TRANSFERRED 0x20
#define FI_START 0x30
#define FI_LENGTH 0x34
#define FI_CALLBACK 0x38

static char g_root[512];
static u32 g_fst, g_count, g_strtab;
static u32 *g_parent; /* entry -> containing directory entry */
static u32 g_curdir;

#define NCACHE 16
static struct { u32 entry; FILE *f; } g_cache[NCACHE];
static int g_cache_next;

static int e_isdir(u32 e) { return RD8(g_fst + e * 12) != 0; }
static const char *e_name(u32 e) { return (const char *)GUEST_PTR(g_strtab + (RD32(g_fst + e * 12) & 0xFFFFFF)); }
static u32 e_a(u32 e) { return RD32(g_fst + e * 12 + 4); } /* file offset / parent dir */
static u32 e_b(u32 e) { return RD32(g_fst + e * 12 + 8); } /* file length / next entry */

void rt_dvd_init(const char *disc_dir) {
    u32 i, sp = 0;
    u32 stack_end[64], stack_dir[64];
    snprintf(g_root, sizeof g_root, "%s/files", disc_dir);
    g_fst = RD32(0x80000038);
    g_count = e_b(0);
    g_strtab = g_fst + g_count * 12;
    g_parent = (u32 *)calloc(g_count, sizeof(u32));
    stack_end[0] = g_count;
    stack_dir[0] = 0;
    for (i = 1; i < g_count; i++) {
        while (i >= stack_end[sp]) sp--;
        g_parent[i] = stack_dir[sp];
        if (e_isdir(i) && sp < 63) {
            sp++;
            stack_end[sp] = e_b(i);
            stack_dir[sp] = i;
        }
    }
}

static int name_eq(const char *a, const char *b, size_t n) {
    size_t i;
    for (i = 0; i < n; i++)
        if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) return 0;
    return a[n] == 0;
}

static s32 path_to_entry(const char *path) {
    u32 dir = g_curdir;
    if (*path == '/') { dir = 0; path++; }
    for (;;) {
        const char *end = path;
        size_t n;
        u32 i, lim;
        int found = 0;
        while (*path == '/') path++;
        if (!*path) return (s32)dir;
        end = path;
        while (*end && *end != '/') end++;
        n = (size_t)(end - path);
        if (n == 1 && path[0] == '.') { path = end; continue; }
        if (n == 2 && path[0] == '.' && path[1] == '.') { dir = g_parent[dir]; path = end; continue; }
        lim = dir ? e_b(dir) : g_count;
        for (i = dir + 1; i < lim; i = e_isdir(i) ? e_b(i) : i + 1) {
            if (name_eq(e_name(i), path, n)) {
                if (!*end) return (s32)i;
                if (!e_isdir(i)) return -1;
                dir = i;
                found = 1;
                break;
            }
        }
        if (!found) return -1;
        path = end;
    }
}

const char *rt_dvd_root(void) { return g_root; }

static void entry_host_path(u32 e, char *out, size_t cap) {
    u32 chain[64];
    int n = 0;
    size_t len;
    for (; e && n < 64; e = g_parent[e]) chain[n++] = e;
    len = (size_t)snprintf(out, cap, "%s", g_root);
    while (n-- > 0) len += (size_t)snprintf(out + len, cap - len, "/%s", e_name(chain[n]));
}

static FILE *entry_file(u32 e) {
    char path[1024];
    int i;
    for (i = 0; i < NCACHE; i++)
        if (g_cache[i].f && g_cache[i].entry == e) return g_cache[i].f;
    i = g_cache_next;
    g_cache_next = (g_cache_next + 1) % NCACHE;
    if (g_cache[i].f) fclose(g_cache[i].f);
    entry_host_path(e, path, sizeof path);
    g_cache[i].f = fopen(path, "rb");
    g_cache[i].entry = e;
    if (!g_cache[i].f) rt_fatal(g_cur_cpu, "cannot open %s", path);
    return g_cache[i].f;
}

/* ---- block cache --------------------------------------------------------------
 * On the PS4 the disc is in the installed package (/app0), and every read there has a high fixed
 * cost: reads of 2-4 KiB took 30-190 ms each, on the game thread, while the opening movie and the
 * music (streamed ADX) read a few KiB at a time.  Small reads are served from 256 KiB blocks kept
 * in memory (least recently used one replaced); reads of a block or more go straight to the file. */
#define BLK (256u * 1024u)
#define NBLK 48
static struct { u32 entry, idx, len; u64 used; u8 *data; } g_blk[NBLK];
static u64 g_blk_clock;

/* Read-ahead: when a small read reaches the second half of a block, a helper thread reads the
 * next block of that file (the movie and music streams are read front to back), so the game
 * thread rarely waits for the package filesystem.  The block table is shared under g_blk_mu. */
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
static SRWLOCK g_blk_mu = SRWLOCK_INIT;
static CONDITION_VARIABLE g_ra_cv = CONDITION_VARIABLE_INIT;
static void blk_lock(void) { AcquireSRWLockExclusive(&g_blk_mu); }
static void blk_unlock(void) { ReleaseSRWLockExclusive(&g_blk_mu); }
static void ra_wait(void) { SleepConditionVariableSRW(&g_ra_cv, &g_blk_mu, INFINITE, 0); }
static void ra_signal(void) { WakeConditionVariable(&g_ra_cv); }
static CONDITION_VARIABLE g_pre_cv = CONDITION_VARIABLE_INIT;
static void pre_wait(void) { SleepConditionVariableSRW(&g_pre_cv, &g_blk_mu, INFINITE, 0); }
static void pre_signal(void) { WakeConditionVariable(&g_pre_cv); }
#else
#include <pthread.h>
static pthread_mutex_t g_blk_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_ra_cv = PTHREAD_COND_INITIALIZER;
static void blk_lock(void) { pthread_mutex_lock(&g_blk_mu); }
static void blk_unlock(void) { pthread_mutex_unlock(&g_blk_mu); }
static void ra_wait(void) { pthread_cond_wait(&g_ra_cv, &g_blk_mu); }
static void ra_signal(void) { pthread_cond_signal(&g_ra_cv); }
static pthread_cond_t g_pre_cv = PTHREAD_COND_INITIALIZER;
static void pre_wait(void) { pthread_cond_wait(&g_pre_cv, &g_blk_mu); }
static void pre_signal(void) { pthread_cond_signal(&g_pre_cv); }
#endif
static u32 g_ra_entry, g_ra_idx; /* requested block; entry 0 = none */
static int g_ra_started;
static u32 g_ra_done; /* blocks read ahead, for the log */

static void read_file(u32 e, u32 off, u8 *dst, u32 len) {
    FILE *f = entry_file(e);
    u32 got;
    u64 t0 = rt_host_nanos(), dt;
    static int slow_lines;
    fseek(f, (long)off, SEEK_SET);
    got = (u32)fread(dst, 1, len, f);
    if (got < len) memset(dst + got, 0, len - got); /* sector padding past EOF */
    dt = rt_host_nanos() - t0;
    g_hitch_read_ns += dt; /* hitch.c */
    g_hitch_read_bytes += len;
    if (dt > 50000000u && slow_lines < 40) {
        slow_lines++;
        printf("[dvd] slow read: %s at %u, %u KiB, %d ms\n", e_name(e), off, len / 1024, (int)(dt / 1000000));
    }
}

/* Fill buf with block idx of file e (zeros past the end of the file). */
static void fill_block(u32 e, u32 idx, u8 *buf, FILE *f) {
    u32 off = idx * BLK, size = e_b(e);
    u32 n = off < size ? (size - off < BLK ? size - off : BLK) : 0;
    if (f) { /* the read-ahead thread: its own handle, and no hitch accounting */
        u32 got;
        fseek(f, (long)off, SEEK_SET);
        got = (u32)fread(buf, 1, n, f);
        if (got < n) n = got;
    } else {
        read_file(e, off, buf, n);
    }
    memset(buf + n, 0, BLK - n);
}

/* Under g_blk_mu: the slot holding (e, idx), or -1. */
static int find_block(u32 e, u32 idx) {
    int i;
    for (i = 0; i < NBLK; i++)
        if (g_blk[i].data && g_blk[i].entry == e && g_blk[i].idx == idx) return i;
    return -1;
}

/* Under g_blk_mu: put buf in the least recently used slot; returns the buffer it replaced (free it). */
static u8 *install_block(u32 e, u32 idx, u8 *buf) {
    int i, victim = 0;
    u8 *old;
    for (i = 1; i < NBLK; i++)
        if (g_blk[i].used < g_blk[victim].used) victim = i;
    old = g_blk[victim].data;
    g_blk[victim].data = buf;
    g_blk[victim].entry = e;
    g_blk[victim].idx = idx;
    g_blk[victim].used = ++g_blk_clock;
    return old;
}

static void *ra_main(void *arg) {
    FILE *f = NULL;
    u32 open_entry = 0;
    (void)arg;
    rt_thread_role(RT_THREAD_READAHEAD);
    blk_lock();
    for (;;) {
        u32 e, idx;
        u8 *buf;
        while (!g_ra_entry) ra_wait();
        e = g_ra_entry;
        idx = g_ra_idx;
        g_ra_entry = 0;
        if (find_block(e, idx) >= 0) continue;
        blk_unlock();
        if (e != open_entry) {
            char path[1024];
            if (f) fclose(f);
            entry_host_path(e, path, sizeof path);
            f = fopen(path, "rb");
            open_entry = f ? e : 0;
        }
        buf = f ? (u8 *)malloc(BLK) : NULL;
        if (buf) fill_block(e, idx, buf, f);
        blk_lock();
        if (buf) {
            if (find_block(e, idx) < 0) { free(install_block(e, idx, buf)); g_ra_done++; }
            else free(buf);
        }
    }
    return NULL;
}
#ifdef _WIN32
static DWORD WINAPI ra_main_win(void *arg) { ra_main(arg); return 0; }
#endif

static void request_read_ahead(u32 e, u32 idx) {
    if (!g_ra_started) {
        g_ra_started = 1;
#ifdef _WIN32
        CloseHandle(CreateThread(NULL, 0, ra_main_win, NULL, 0, NULL));
#else
        {
            pthread_t t;
            if (pthread_create(&t, NULL, ra_main, NULL) == 0) pthread_detach(t);
        }
#endif
    }
    if ((u64)idx * BLK >= e_b(e)) return; /* past the end of the file */
    g_ra_entry = e;
    g_ra_idx = idx;
    ra_signal();
}

/* ---- whole-file preload of the area music ------------------------------------------
 * The music (slbgm_<area>.afs, 5-16 MiB) is streamed, but it jumps around the file when a track
 * loops or changes, so read-ahead misses, and a missed 256 KiB block took 70-155 ms on the PS4:
 * the game thread waited and the sound ran dry.  The first read of a music file asks a helper
 * thread to load all of it, front to back; reads that land in the part already loaded are copied
 * from memory.  One music file is kept (the area's); the next one replaces it. */
#define PRE_CHUNK (1024u * 1024u)
static u32 g_pre_entry;  /* file loaded / being loaded, 0 = none */
static u8 *g_pre_data;
static u32 g_pre_have;   /* bytes loaded so far, from the start */
static u32 g_pre_want;   /* requested file, 0 = none pending */
static int g_pre_started;

static int is_music(u32 e) {
    static const char PRE[] = "slbgm_";
    const char *n = e_name(e);
    int i;
    for (i = 0; PRE[i]; i++)
        if (tolower((unsigned char)n[i]) != PRE[i]) return 0;
    return 1;
}

static void *pre_main(void *arg) {
    (void)arg;
    rt_thread_role(RT_THREAD_READAHEAD);
    blk_lock();
    for (;;) {
        u32 e, size, off = 0;
        u8 *buf;
        char path[1024];
        FILE *f;
        u64 t0;
        while (!g_pre_want) pre_wait();
        e = g_pre_want;
        g_pre_want = 0;
        if (e == g_pre_entry) continue;
        free(g_pre_data); /* the previous area's music: readers copy under the lock */
        size = e_b(e);
        g_pre_data = buf = (u8 *)malloc(size ? size : 1);
        g_pre_entry = buf ? e : 0;
        g_pre_have = 0;
        blk_unlock();
        entry_host_path(e, path, sizeof path);
        f = buf ? fopen(path, "rb") : NULL;
        t0 = rt_host_nanos();
        while (f && off < size) {
            u32 n = size - off < PRE_CHUNK ? size - off : PRE_CHUNK, got = (u32)fread(buf + off, 1, n, f);
            blk_lock();
            if (g_pre_entry != e || g_pre_want) { blk_unlock(); break; } /* replaced: stop */
            off += got;
            g_pre_have = off;
            blk_unlock();
            if (got < n) break;
        }
        if (f) fclose(f);
        printf("[dvd] music %s preloaded: %u KiB in %d ms\n", e_name(e), off / 1024, (int)((rt_host_nanos() - t0) / 1000000));
        blk_lock();
    }
    return NULL;
}
#ifdef _WIN32
static DWORD WINAPI pre_main_win(void *arg) { pre_main(arg); return 0; }
#endif

/* Copy a read of file e from the preloaded music if it is there (the game thread). */
static int read_preloaded(u32 e, u32 off, u8 *dst, u32 len) {
    int hit = 0;
    if (!is_music(e)) return 0;
    blk_lock();
    if (g_pre_entry == e && off + len <= g_pre_have) {
        memcpy(dst, g_pre_data + off, len);
        hit = 1;
    } else if (g_pre_entry != e && g_pre_want != e) {
        if (!g_pre_started) {
            g_pre_started = 1;
#ifdef _WIN32
            CloseHandle(CreateThread(NULL, 0, pre_main_win, NULL, 0, NULL));
#else
            {
                pthread_t t;
                if (pthread_create(&t, NULL, pre_main, NULL) == 0) pthread_detach(t);
            }
#endif
        }
        g_pre_want = e;
        pre_signal();
    }
    blk_unlock();
    return hit;
}

/* Copy n bytes at offset `in` of block idx of file e to dst (the game thread). */
static void copy_from_block(u32 e, u32 idx, u32 in, u8 *dst, u32 n) {
    int i;
    blk_lock();
    i = find_block(e, idx);
    if (i < 0) {
        u8 *buf;
        blk_unlock();
        buf = (u8 *)malloc(BLK);
        fill_block(e, idx, buf, NULL);
        blk_lock();
        i = find_block(e, idx);
        if (i < 0) {
            free(install_block(e, idx, buf));
            i = find_block(e, idx);
        } else {
            free(buf);
        }
    }
    g_blk[i].used = ++g_blk_clock;
    memcpy(dst, g_blk[i].data + in, n);
    if (in + n > BLK / 2 && find_block(e, idx + 1) < 0) request_read_ahead(e, idx + 1);
    blk_unlock();
}

/* Read `len` bytes at absolute disc offset `disc_off` into guest memory. */
static s32 read_abs(u32 addr, u32 len, u32 disc_off) {
    static u32 last;
    u32 i, e = 0, off, size, done = 0;
    if (last && !e_isdir(last) && disc_off >= e_a(last) && disc_off - e_a(last) < e_b(last)) e = last;
    for (i = 1; !e && i < g_count; i++)
        if (!e_isdir(i) && disc_off >= e_a(i) && disc_off - e_a(i) < e_b(i)) e = i;
    if (!e) rt_fatal(g_cur_cpu, "DVD read at offset %08X is outside every file", disc_off);
    last = e;
    off = disc_off - e_a(e);
    size = e_b(e);
    if (off + len <= size && read_preloaded(e, off, (u8 *)GUEST_PTR(addr), len)) return (s32)len;
    if (len >= BLK) {
        read_file(e, off, (u8 *)GUEST_PTR(addr), len);
        return (s32)len;
    }
    while (done < len) {
        u32 pos = off + done, in = pos % BLK, n = BLK - in;
        if (n > len - done) n = len - done;
        if (pos >= size) {
            memset(GUEST_PTR(addr + done), 0, len - done); /* sector padding past EOF */
            break;
        }
        copy_from_block(e, pos / BLK, in, (u8 *)GUEST_PTR(addr + done), n);
        done += n;
    }
    return (s32)len;
}

HLE_FUNC(DVDInit) { (void)s; }
HLE_FUNC(DVDInquiryAsync) { RET(1); }
HLE_FUNC(DVDSetAutoInvalidation) { RET(1); }
HLE_FUNC(DVDGetDriveStatus) { RET(0); } /* DVD_STATE_END */
HLE_FUNC(DVDCheckDisk) { RET(1); }
HLE_FUNC(DVDGetCurrentDiskID) { RET(0x80000000u); }
HLE_FUNC(DVDGetCommandBlockStatus) { RET(RD32(ARG(0) + CB_STATE)); }
HLE_FUNC(DVDGetTransferredSize) { RET(RD32(ARG(0) + CB_TRANSFERRED)); }
HLE_FUNC(DVDCancel) { RET(0); }
HLE_FUNC(DVDClose) { RET(1); }

HLE_FUNC(DVDConvertPathToEntrynum) { RET(path_to_entry((const char *)GUEST_PTR(ARG(0)))); }

HLE_FUNC(DVDChangeDir) {
    s32 e = path_to_entry((const char *)GUEST_PTR(ARG(0)));
    if (e < 0 || !e_isdir((u32)e)) { RET(0); return; }
    g_curdir = (u32)e;
    RET(1);
}

HLE_FUNC(DVDOpen) {
    u32 fi = ARG(1);
    s32 e = path_to_entry((const char *)GUEST_PTR(ARG(0)));
    if (e < 0 || e_isdir((u32)e)) { RET(0); return; }
    WR32(fi + FI_START, e_a((u32)e));
    WR32(fi + FI_LENGTH, e_b((u32)e));
    WR32(fi + FI_CALLBACK, 0);
    WR32(fi + CB_STATE, 0);
    RET(1);
}

/* BOOL DVDReadAsyncPrio(DVDFileInfo*, void *addr, s32 length, s32 offset, DVDCallback, s32 prio) */
HLE_FUNC(DVDReadAsyncPrio) {
    u32 fi = ARG(0), cb = ARG(4);
    s32 n = read_abs(ARG(1), ARG(2), RD32(fi + FI_START) + ARG(3));
    WR32(fi + CB_TRANSFERRED, (u32)n);
    WR32(fi + CB_STATE, 0);
    WR32(fi + FI_CALLBACK, cb);
    if (cb) rt_defer_call(cb, (u32)n, fi);
    RET(1);
}

/* s32 DVDReadPrio(DVDFileInfo*, void *addr, s32 length, s32 offset, s32 prio) */
HLE_FUNC(DVDReadPrio) {
    u32 fi = ARG(0);
    s32 n = read_abs(ARG(1), ARG(2), RD32(fi + FI_START) + ARG(3));
    WR32(fi + CB_TRANSFERRED, (u32)n);
    WR32(fi + CB_STATE, 0);
    RET(n);
}

/* BOOL DVDReadAbsAsyncPrio(DVDCommandBlock*, void *addr, s32 length, s32 offset, DVDCBCallback, s32 prio) */
HLE_FUNC(DVDReadAbsAsyncPrio) {
    u32 blk = ARG(0), cb = ARG(4);
    s32 n = read_abs(ARG(1), ARG(2), ARG(3));
    WR32(blk + CB_TRANSFERRED, (u32)n);
    WR32(blk + CB_STATE, 0);
    if (cb) rt_defer_call(cb, (u32)n, blk);
    RET(1);
}
