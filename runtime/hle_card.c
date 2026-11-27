/* Memory card: slot A is a 251-block card kept in one host file
 * (<save dir>/card_a.psomc); slot B is empty. */
#include "runtime.h"

#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define CARD_READY 0
#define CARD_NOCARD (-3)
#define CARD_NOFILE (-4)
#define CARD_EXIST (-7)
#define CARD_NOENT (-8)
#define CARD_INSSPACE (-9)
#define CARD_LIMIT (-11)
#define CARD_FATAL (-128)

#define SECTOR 8192u
#define USER_BLOCKS 251u
#define MAX_FILES 127

typedef struct CardFile {
    char name[32];
    u8 code[6]; /* game code + maker of the creating title */
    u8 used, banner_fmt, attr, pad;
    u16 icon_fmt, icon_speed;
    u32 length, time, icon_addr, comment_addr;
    u8 *data;
} CardFile;

static CardFile g_files[MAX_FILES];
static int g_loaded;
static s32 g_result[2];
static u32 g_disk_id[2];
const char *g_save_dir = "save";

static void card_path(char *out, size_t cap) { snprintf(out, cap, "%s/card_a.psomc", g_save_dir); }

static void card_load(void) {
    char path[1024];
    FILE *f;
    int i;
    if (g_loaded) return;
    g_loaded = 1;
    card_path(path, sizeof path);
    f = fopen(path, "rb");
    if (!f) return;
    {
        char magic[8];
        if (fread(magic, 1, 8, f) != 8 || memcmp(magic, "PSOMC001", 8)) { fclose(f); return; }
    }
    for (i = 0; i < MAX_FILES; i++) {
        CardFile *c = &g_files[i];
        if (fread(c, offsetof(CardFile, data), 1, f) != 1) break;
        c->data = NULL;
        if (c->used) {
            c->data = (u8 *)calloc(1, c->length ? c->length : 1);
            if (fread(c->data, 1, c->length, f) != c->length) { c->used = 0; break; }
        }
    }
    fclose(f);
}

static void card_write_file(void) {
    char path[1024];
    FILE *f;
    int i;
    rt_make_dir(g_save_dir);
    card_path(path, sizeof path);
    f = fopen(path, "wb");
    if (!f) { fprintf(stderr, "[card] cannot write %s\n", path); return; }
    fwrite("PSOMC001", 1, 8, f);
    for (i = 0; i < MAX_FILES; i++) {
        CardFile *c = &g_files[i];
        fwrite(c, offsetof(CardFile, data), 1, f);
        if (c->used) fwrite(c->data, 1, c->length, f);
    }
    fclose(f);
}

/* The game writes a save in many small blocks; the host file is written
 * once, shortly after the last change (and at exit). */
static int g_card_dirty;
static u64 g_card_dirty_at;

static void card_flush(void) {
    if (g_card_dirty) card_write_file();
    g_card_dirty = 0;
}

static void card_save(void) {
    static int registered;
    if (!registered) { atexit(card_flush); registered = 1; }
    g_card_dirty = 1;
    g_card_dirty_at = rt_host_nanos();
}

/* Called once per displayed frame. */
void rt_card_tick(void) {
    if (g_card_dirty && rt_host_nanos() - g_card_dirty_at > 500000000ull) card_flush();
}

static const u8 *current_code(s32 chan) {
    u32 id = g_disk_id[chan & 1] ? g_disk_id[chan & 1] : 0x80000000u;
    return (const u8 *)GUEST_PTR(id);
}

static int find_file(s32 chan, const char *name) {
    int i;
    for (i = 0; i < MAX_FILES; i++)
        if (g_files[i].used && !strncmp(g_files[i].name, name, 32) && !memcmp(g_files[i].code, current_code(chan), 6)) return i;
    return -1;
}

static u32 now_seconds(void) { return (u32)(time(NULL) - 946684800); } /* since 2000-01-01 */

/* Finish an operation: record the result and deliver the callback. */
static s32 finish(s32 chan, s32 result, u32 cb) {
    g_result[chan & 1] = result;
    if (cb && result >= 0) rt_defer_call(cb, (u32)chan, (u32)result);
    return result;
}

static s32 check_chan(s32 chan) {
    if (chan != 0) return CARD_NOCARD;
    card_load();
    return CARD_READY;
}

HLE_FUNC(CARDInit) { (void)s; }
HLE_FUNC(CARDProbe) { RET(ARG(0) == 0); }
HLE_FUNC(CARDProbeEx) {
    if (ARG(0) != 0) { RET(CARD_NOCARD); return; }
    if (ARG(1)) WR32(ARG(1), 16); /* megabits */
    if (ARG(2)) WR32(ARG(2), SECTOR);
    RET(CARD_READY);
}
HLE_FUNC(CARDGetResultCode) { RET(ARG(0) < 2 ? g_result[ARG(0)] : CARD_FATAL); }
HLE_FUNC(CARDSetDiskID) {
    if (ARG(0) < 2) g_disk_id[ARG(0)] = ARG(1);
    RET(CARD_READY);
}
/* const DVDDiskID *CARDGetDiskID(s32 chan) */
HLE_FUNC(CARDGetDiskID) { RET(ARG(0) < 2 && g_disk_id[ARG(0)] ? g_disk_id[ARG(0)] : 0x80000000u); }
HLE_FUNC(CARDGetSectorSize) {
    s32 r = check_chan((s32)ARG(0));
    if (r >= 0) WR32(ARG(1), SECTOR);
    RET(r);
}
HLE_FUNC(CARDGetSerialNo) {
    s32 r = check_chan((s32)ARG(0));
    if (r >= 0) WR64(ARG(1), 0x50534F5245434D50ull);
    RET(r);
}
HLE_FUNC(CARDGetUniqueCode) {
    s32 r = check_chan((s32)ARG(0));
    if (r >= 0) WR64(ARG(1), 0x50534F5245434D50ull);
    RET(r);
}
HLE_FUNC(CARDFreeBlocks) {
    s32 r = check_chan((s32)ARG(0));
    if (r >= 0) {
        u32 blocks = 0, files = 0;
        int i;
        for (i = 0; i < MAX_FILES; i++)
            if (g_files[i].used) { files++; blocks += (g_files[i].length + SECTOR - 1) / SECTOR; }
        if (ARG(1)) WR32(ARG(1), (USER_BLOCKS - blocks) * SECTOR);
        if (ARG(2)) WR32(ARG(2), MAX_FILES - files);
    }
    RET(r);
}
/* s32 CARDMountAsync(chan, workArea, detachCallback, attachCallback) */
HLE_FUNC(CARDMountAsync) { RET(finish((s32)ARG(0), check_chan((s32)ARG(0)), ARG(3))); }
HLE_FUNC(CARDUnmount) { RET(ARG(0) == 0 ? CARD_READY : CARD_NOCARD); }
HLE_FUNC(CARDCheckAsync) { RET(finish((s32)ARG(0), check_chan((s32)ARG(0)), ARG(1))); }
HLE_FUNC(CARDCheck) { RET(finish((s32)ARG(0), check_chan((s32)ARG(0)), 0)); }
HLE_FUNC(CARDFormatAsync) {
    s32 r = check_chan((s32)ARG(0));
    if (r >= 0) {
        int i;
        for (i = 0; i < MAX_FILES; i++) { free(g_files[i].data); memset(&g_files[i], 0, sizeof g_files[i]); }
        card_save();
    }
    RET(finish((s32)ARG(0), r, ARG(1)));
}

/* s32 CARDOpen(chan, fileName, CARDFileInfo*) */
HLE_FUNC(CARDOpen) {
    s32 chan = (s32)ARG(0), r = check_chan(chan);
    u32 fi = ARG(2);
    if (r >= 0) {
        int n = find_file(chan, (const char *)GUEST_PTR(ARG(1)));
        if (n < 0) r = CARD_NOFILE;
        else {
            WR32(fi, (u32)chan);
            WR32(fi + 4, (u32)n);
            WR32(fi + 8, 0);
            WR32(fi + 12, g_files[n].length);
            WR16(fi + 16, 5);
        }
    }
    if (r < 0 && fi) WR32(fi, (u32)-1);
    RET(r);
}
HLE_FUNC(CARDClose) {
    WR32(ARG(0), (u32)-1);
    RET(CARD_READY);
}

static s32 do_create(s32 chan, const char *name, u32 size, u32 fi) {
    s32 r = check_chan(chan);
    u32 blocks = 0;
    int i, slot = -1;
    if (r < 0) return r;
    if (find_file(chan, name) >= 0) return CARD_EXIST;
    for (i = 0; i < MAX_FILES; i++) {
        if (g_files[i].used) blocks += (g_files[i].length + SECTOR - 1) / SECTOR;
        else if (slot < 0) slot = i;
    }
    if (slot < 0) return CARD_NOENT;
    if (!size || size % SECTOR) return CARD_FATAL;
    if (blocks + size / SECTOR > USER_BLOCKS) return CARD_INSSPACE;
    memset(&g_files[slot], 0, sizeof g_files[slot]);
    strncpy(g_files[slot].name, name, 32);
    memcpy(g_files[slot].code, current_code(chan), 6);
    g_files[slot].used = 1;
    g_files[slot].length = size;
    g_files[slot].time = now_seconds();
    g_files[slot].icon_addr = 0xFFFFFFFFu;
    g_files[slot].comment_addr = 0xFFFFFFFFu;
    g_files[slot].attr = 4; /* public */
    g_files[slot].data = (u8 *)calloc(1, size);
    card_save();
    if (fi) {
        WR32(fi, (u32)chan);
        WR32(fi + 4, (u32)slot);
        WR32(fi + 8, 0);
        WR32(fi + 12, size);
        WR16(fi + 16, 5);
    }
    return CARD_READY;
}
/* s32 CARDCreateAsync(chan, fileName, size, CARDFileInfo*, callback) */
HLE_FUNC(CARDCreateAsync) {
    RET(finish((s32)ARG(0), do_create((s32)ARG(0), (const char *)GUEST_PTR(ARG(1)), ARG(2), ARG(3)), ARG(4)));
}
HLE_FUNC(CARDCreate) {
    RET(finish((s32)ARG(0), do_create((s32)ARG(0), (const char *)GUEST_PTR(ARG(1)), ARG(2), ARG(3)), 0));
}

static CardFile *file_of(u32 fi, s32 *chan) {
    u32 n = RD32(fi + 4);
    *chan = (s32)RD32(fi);
    if (*chan != 0 || n >= MAX_FILES || !g_files[n].used) return NULL;
    return &g_files[n];
}
/* s32 CARDReadAsync(CARDFileInfo*, buf, length, offset, callback) */
HLE_FUNC(CARDReadAsync) {
    s32 chan;
    CardFile *c = file_of(ARG(0), &chan);
    u32 len = ARG(2), off = ARG(3);
    if (!c) { RET(CARD_NOFILE); return; }
    if (off > c->length || len > c->length - off) { RET(finish(chan, CARD_LIMIT, 0)); return; }
    memcpy(GUEST_PTR(ARG(1)), c->data + off, len);
    RET(finish(chan, CARD_READY, ARG(4)));
}
/* s32 CARDWriteAsync(CARDFileInfo*, buf, length, offset, callback) */
HLE_FUNC(CARDWriteAsync) {
    s32 chan;
    CardFile *c = file_of(ARG(0), &chan);
    u32 len = ARG(2), off = ARG(3);
    if (!c) { RET(CARD_NOFILE); return; }
    if (off > c->length || len > c->length - off) { RET(finish(chan, CARD_LIMIT, 0)); return; }
    memcpy(c->data + off, GUEST_PTR(ARG(1)), len);
    c->time = now_seconds();
    card_save();
    RET(finish(chan, CARD_READY, ARG(4)));
}

static s32 do_delete(s32 chan, const char *name) {
    s32 r = check_chan(chan);
    int n;
    if (r < 0) return r;
    n = find_file(chan, name);
    if (n < 0) return CARD_NOFILE;
    free(g_files[n].data);
    memset(&g_files[n], 0, sizeof g_files[n]);
    card_save();
    return CARD_READY;
}
HLE_FUNC(CARDDeleteAsync) { RET(finish((s32)ARG(0), do_delete((s32)ARG(0), (const char *)GUEST_PTR(ARG(1))), ARG(2))); }
HLE_FUNC(CARDDelete) { RET(finish((s32)ARG(0), do_delete((s32)ARG(0), (const char *)GUEST_PTR(ARG(1))), 0)); }
/* s32 CARDRenameAsync(chan, old, new, callback) */
HLE_FUNC(CARDRenameAsync) {
    s32 chan = (s32)ARG(0), r = check_chan(chan);
    if (r >= 0) {
        int n = find_file(chan, (const char *)GUEST_PTR(ARG(1)));
        if (n < 0) r = CARD_NOFILE;
        else if (find_file(chan, (const char *)GUEST_PTR(ARG(2))) >= 0) r = CARD_EXIST;
        else {
            memset(g_files[n].name, 0, 32);
            strncpy(g_files[n].name, (const char *)GUEST_PTR(ARG(2)), 32);
            card_save();
        }
    }
    RET(finish(chan, r, ARG(3)));
}

/* CARDStat: name 0x00, length 0x20, time 0x24, gameName 0x28, company 0x2C, bannerFormat 0x2E,
 * iconAddr 0x30, iconFormat 0x34, iconSpeed 0x36, commentAddr 0x38, offsetBanner 0x3C,
 * offsetBannerTlut 0x40, offsetIcon[8] 0x44, offsetIconTlut 0x64, offsetData 0x68 */
HLE_FUNC(CARDGetStatus) {
    s32 chan = (s32)ARG(0), r = check_chan(chan);
    u32 n = ARG(1), st = ARG(2), off, i;
    CardFile *c;
    int icon_tlut = 0;
    u32 banner_fmt, icon_fmt, icon_speed;
    if (r < 0) { RET(r); return; }
    if (n >= MAX_FILES || !g_files[n].used) { RET(CARD_NOFILE); return; }
    c = &g_files[n];
    memset(GUEST_PTR(st), 0, 0x6C);
    memcpy(GUEST_PTR(st), c->name, 32);
    WR32(st + 0x20, c->length);
    WR32(st + 0x24, c->time);
    memcpy(GUEST_PTR(st + 0x28), c->code, 6);
    banner_fmt = c->banner_fmt; icon_fmt = c->icon_fmt; icon_speed = c->icon_speed;
    off = c->icon_addr;
    if (off == 0xFFFFFFFFu) { banner_fmt = 0; icon_fmt = 0; icon_speed = 0; off = 0; }
    WR8(st + 0x2E, banner_fmt);
    WR32(st + 0x30, c->icon_addr);
    WR16(st + 0x34, icon_fmt);
    WR16(st + 0x36, icon_speed);
    WR32(st + 0x38, c->comment_addr);
    switch (banner_fmt & 3) {
    case 1: WR32(st + 0x3C, off); off += 96 * 32; WR32(st + 0x40, off); off += 512; break;
    case 2: WR32(st + 0x3C, off); off += 2 * 96 * 32; WR32(st + 0x40, 0xFFFFFFFFu); break;
    default: WR32(st + 0x3C, 0xFFFFFFFFu); WR32(st + 0x40, 0xFFFFFFFFu); break;
    }
    for (i = 0; i < 8; i++) {
        switch ((icon_fmt >> (2 * i)) & 3) {
        case 1: WR32(st + 0x44 + i * 4, off); off += 32 * 32; icon_tlut = 1; break;
        case 2: WR32(st + 0x44 + i * 4, off); off += 2 * 32 * 32; break;
        default: WR32(st + 0x44 + i * 4, 0xFFFFFFFFu); break;
        }
    }
    if (icon_tlut) { WR32(st + 0x64, off); off += 512; }
    else WR32(st + 0x64, 0xFFFFFFFFu);
    WR32(st + 0x68, off);
    RET(CARD_READY);
}
static s32 do_set_status(s32 chan, u32 n, u32 st) {
    s32 r = check_chan(chan);
    CardFile *c;
    if (r < 0) return r;
    if (n >= MAX_FILES || !g_files[n].used) return CARD_NOFILE;
    c = &g_files[n];
    c->banner_fmt = RD8(st + 0x2E);
    c->icon_addr = RD32(st + 0x30);
    c->icon_fmt = (u16)RD16(st + 0x34);
    c->icon_speed = (u16)RD16(st + 0x36);
    c->comment_addr = RD32(st + 0x38);
    c->time = now_seconds();
    card_save();
    return CARD_READY;
}
HLE_FUNC(CARDSetStatusAsync) { RET(finish((s32)ARG(0), do_set_status((s32)ARG(0), ARG(1), ARG(2)), ARG(3))); }
HLE_FUNC(CARDSetStatus) { RET(finish((s32)ARG(0), do_set_status((s32)ARG(0), ARG(1), ARG(2)), 0)); }
static s32 do_set_attr(s32 chan, u32 n, u32 attr) {
    s32 r = check_chan(chan);
    if (r < 0) return r;
    if (n >= MAX_FILES || !g_files[n].used) return CARD_NOFILE;
    g_files[n].attr = (u8)attr;
    card_save();
    return CARD_READY;
}
HLE_FUNC(CARDSetAttributesAsync) { RET(finish((s32)ARG(0), do_set_attr((s32)ARG(0), ARG(1), ARG(2)), ARG(3))); }
HLE_FUNC(CARDSetAttributes) { RET(finish((s32)ARG(0), do_set_attr((s32)ARG(0), ARG(1), ARG(2)), 0)); }
