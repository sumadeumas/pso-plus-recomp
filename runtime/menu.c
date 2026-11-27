/* Settings menu drawn over the game.
 *
 * Opened and closed with L3 + R3 (both sticks pressed; F1 on the PC).  While
 * it is open the game gets no controller input.  Changes apply at once and
 * are written to psorecomp.cfg.
 *
 * The platform layer reports the open/close combination as RT_PAD_MENU in
 * RtPad.buttons; PADRead passes every pad sample through rt_menu_pad.  The
 * renderer asks rt_menu_build for coloured triangles at the end of a frame. */
#include "runtime.h"
#include "ppc.h"

#include <stdio.h>
#include <stdlib.h>

/* renderer settings (gx_gl.c) */
int gxgl_get_aspect(void);
void gxgl_set_aspect(int mode);
int gxgl_get_hud_fit(void);
void gxgl_set_hud_fit(int fit);

int g_rt_volume = 100; /* percent */
int g_rt_rumble = 1;
extern int g_rt_freecam; /* camera.c */
extern int g_rt_aim;     /* camera.c: R1 is the over-the-shoulder aim, else Z */

enum { IT_ASPECT, IT_HUD, IT_VOLUME, IT_RUMBLE, IT_CAMERA, IT_AIM,
       IT_CLOSE, IT_COUNT };

static int item_shown(int i) {
    (void)i;
    return 1;
}

static int step_cursor(int c, int dir) {
    do c = (c + IT_COUNT + dir) % IT_COUNT; while (!item_shown(c));
    return c;
}
static int g_open, g_cursor, g_loaded;
static u32 g_prev;


void rt_menu_guest(PPCState *s) {
    (void)s;
}

static void load_settings(void) {
    const char *v;
    if (g_loaded) return;
    g_loaded = 1;
    if ((v = rt_config("volume")) != NULL) g_rt_volume = atoi(v);
    if (g_rt_volume < 0) g_rt_volume = 0;
    if (g_rt_volume > 100) g_rt_volume = 100;
    if ((v = rt_config("rumble")) != NULL) g_rt_rumble = atoi(v) != 0;
}

static void change(int item, int dir) {
    static const char *const ASPECT[] = { "4:3", "wide", "stretch" };
    char num[16];
    switch (item) {
    case IT_ASPECT: {
        int m = (gxgl_get_aspect() + (dir < 0 ? 2 : 1)) % 3;
        gxgl_set_aspect(m);
        rt_config_set("aspect", ASPECT[m]);
        break;
    }
    case IT_HUD: {
        int fit = !gxgl_get_hud_fit();
        gxgl_set_hud_fit(fit);
        rt_config_set("hud", fit ? "fit" : "stretch");
        break;
    }
    case IT_VOLUME:
        g_rt_volume += dir < 0 ? -10 : 10;
        if (g_rt_volume < 0) g_rt_volume = 0;
        if (g_rt_volume > 100) g_rt_volume = 100;
        snprintf(num, sizeof num, "%d", g_rt_volume);
        rt_config_set("volume", num);
        break;
    case IT_RUMBLE:
        g_rt_rumble = !g_rt_rumble;
        if (!g_rt_rumble) rt_pad_rumble(0);
        rt_config_set("rumble", g_rt_rumble ? "1" : "0");
        break;
    case IT_CAMERA:
        g_rt_freecam = !g_rt_freecam;
        rt_config_set("freecam", g_rt_freecam ? "1" : "0");
        break;
    case IT_AIM:
        g_rt_aim = !g_rt_aim;
        rt_config_set("aim", g_rt_aim ? "1" : "0");
        break;
    default:
        break;
    }
}

/* Every pad sample goes through here.  Returns with *pad cleared while the menu is open. */
void rt_menu_pad(RtPad *pad) {
    u32 now = pad->buttons, hit;
    load_settings();
    /* sticks count as directions */
    if (pad->stick_x < -50) now |= 0x1;
    if (pad->stick_x > 50) now |= 0x2;
    if (pad->stick_y < -50) now |= 0x4;
    if (pad->stick_y > 50) now |= 0x8;
    if (pad->sub_x < -50) now |= 0x1; /* the d-pad arrives as the C-stick (camera.c) */
    if (pad->sub_x > 50) now |= 0x2;
    if (pad->sub_y < -50) now |= 0x4;
    if (pad->sub_y > 50) now |= 0x8;
    hit = now & ~g_prev;
    g_prev = now;

    if (hit & RT_PAD_MENU) {
        g_open = !g_open;
        if (g_open) rt_pad_rumble(0);
    } else if (g_open) {
        if (hit & 0x8) g_cursor = step_cursor(g_cursor, -1);
        if (hit & 0x4) g_cursor = step_cursor(g_cursor, 1);
        if (hit & 0x1) change(g_cursor, -1);
        if (hit & 0x2) change(g_cursor, 1);
        if (hit & 0x100) { /* A */
            if (g_cursor == IT_CLOSE) g_open = 0;
            else change(g_cursor, 1);
        }
        if (hit & 0x200) g_open = 0; /* B */
    }
    if (g_open) {
        memset(pad, 0, sizeof *pad);
    } else {
        pad->buttons &= 0xFFFF | RT_PAD_AIM; /* camera.c takes the aim button off before the game sees it */
        if (now & RT_PAD_MENU) memset(pad, 0, sizeof *pad); /* the combination itself never reaches the game */
    }
}

int rt_menu_is_open(void) { return g_open; }

/* ---- drawing ---------------------------------------------------------------
 * A 5x7 dot font; every lit dot becomes a small rectangle. */
static const struct { char c; const char *rows; } FONT[] = {
    { 'A', "01110100011000111111100011000110001" }, { 'B', "11110100011000111110100011000111110" },
    { 'C', "01110100011000010000100001000101110" }, { 'D', "11110100011000110001100011000111110" },
    { 'E', "11111100001000011110100001000011111" }, { 'F', "11111100001000011110100001000010000" },
    { 'G', "01110100011000010111100011000101111" }, { 'H', "10001100011000111111100011000110001" },
    { 'I', "01110001000010000100001000010001110" }, { 'J', "00111000100001000010000101001001100" },
    { 'K', "10001100101010011000101001001010001" }, { 'L', "10000100001000010000100001000011111" },
    { 'M', "10001110111010110101100011000110001" }, { 'N', "10001110011010110011100011000110001" },
    { 'O', "01110100011000110001100011000101110" }, { 'P', "11110100011000111110100001000010000" },
    { 'Q', "01110100011000110001101011001001101" }, { 'R', "11110100011000111110101001001010001" },
    { 'S', "01111100001000001110000010000111110" }, { 'T', "11111001000010000100001000010000100" },
    { 'U', "10001100011000110001100011000101110" }, { 'V', "10001100011000110001100010101000100" },
    { 'W', "10001100011000110101101011101110001" }, { 'X', "10001100010101000100010101000110001" },
    { 'Y', "10001100010101000100001000010000100" }, { 'Z', "11111000010001000100010001000011111" },
    { '0', "01110100011001110101110011000101110" }, { '1', "00100011000010000100001000010001110" },
    { '2', "01110100010000100010001000100011111" }, { '3', "11110000010000101110000010000111110" },
    { '4', "00010001100101010010111110001000010" }, { '5', "11111100001111000001000011000101110" },
    { '6', "00110010001000011110100011000101110" }, { '7', "11111000010001000100010000100001000" },
    { '8', "01110100011000101110100011000101110" }, { '9', "01110100011000101111000010001001100" },
    { ':', "00000001000000000000000000010000000" }, { '.', "00000000000000000000000000000000100" },
    { '-', "00000000000000011111000000000000000" }, { '/', "00001000010001000100010001000010000" },
    { '<', "00010001000100010000010000010000010" }, { '>', "01000001000001000001000100010001000" },
    { '+', "00000001000010011111001000010000000" }, { '%', "11001110100001000100010000101110011" },
};

#define MAX_VERTS 60000
static float g_verts[MAX_VERTS * 6];
static int g_nverts;
static float g_unit, g_ox, g_w, g_h; /* virtual 640x360 screen -> window pixels */

static void rect(float x, float y, float w, float h, const float c[4]) {
    /* virtual units, origin top-left; out: normalised device coordinates */
    float x0 = (g_ox + x * g_unit) / g_w * 2.0f - 1.0f, x1 = (g_ox + (x + w) * g_unit) / g_w * 2.0f - 1.0f;
    float y0 = 1.0f - (y * g_unit) / g_h * 2.0f, y1 = 1.0f - ((y + h) * g_unit) / g_h * 2.0f;
    const float p[6][2] = { { x0, y0 }, { x1, y0 }, { x1, y1 }, { x0, y0 }, { x1, y1 }, { x0, y1 } };
    int i;
    if (g_nverts + 6 > MAX_VERTS) return;
    for (i = 0; i < 6; i++) {
        float *v = g_verts + (size_t)g_nverts++ * 6;
        v[0] = p[i][0]; v[1] = p[i][1];
        v[2] = c[0]; v[3] = c[1]; v[4] = c[2]; v[5] = c[3];
    }
}

static float text_width(const char *t, float size) { return (float)strlen(t) * 6.0f * size - size; }

static void text(float x, float y, float size, const float c[4], const char *t) {
    for (; *t; t++, x += 6.0f * size) {
        char ch = *t >= 'a' && *t <= 'z' ? (char)(*t - 32) : *t;
        unsigned i;
        int r, col;
        for (i = 0; i < sizeof FONT / sizeof FONT[0]; i++)
            if (FONT[i].c == ch) break;
        if (i == sizeof FONT / sizeof FONT[0]) continue;
        for (r = 0; r < 7; r++)
            for (col = 0; col < 5; col++)
                if (FONT[i].rows[r * 5 + col] == '1') rect(x + (float)col * size, y + (float)r * size, size, size, c);
    }
}

/* Fills *verts with x, y, r, g, b, a per vertex (triangles) for a window of w x h pixels.
 * Returns the number of vertices: 0 when the menu is closed. */
int rt_menu_build(const float **verts, int w, int h) {
    static const float SHADE[4] = { 0, 0, 0, 0.45f }, PANEL[4] = { 0.04f, 0.07f, 0.16f, 0.92f };
    static const float EDGE[4] = { 0.35f, 0.65f, 1.0f, 1 }, WHITE[4] = { 1, 1, 1, 1 }, DIM[4] = { 0.62f, 0.68f, 0.78f, 1 };
    static const float SEL[4] = { 0.16f, 0.33f, 0.62f, 1 }, GOLD[4] = { 1.0f, 0.85f, 0.35f, 1 };
    static const char *const LABEL[IT_COUNT] = { "SCREEN", "HUD", "VOLUME", "RUMBLE", "RIGHT STICK", "R1",
                                                 "CLOSE" };
    static const char *const ASPECT[] = { "4:3", "WIDESCREEN", "STRETCHED" };
    float bx = 140, by = 14, bw = 360, bh = 340, y = 0;
    char value[32];
    int i, rows = 0;
    g_nverts = 0;
    g_w = (float)w;
    g_h = (float)h;
    g_unit = (float)h / 360.0f;
    g_ox = ((float)w - 640.0f * g_unit) * 0.5f;
    if (!g_open) { /* the over-the-shoulder aim's crosshair (camera.c): white, red when locked on */
        extern int rt_aim_crosshair(void);
        static const float SHADOW[4] = { 0, 0, 0, 0.55f }, FREE[4] = { 1, 1, 1, 0.9f }, LOCKED[4] = { 1, 0.25f, 0.2f, 1 };
        static const float FAR[4] = { 1, 0.65f, 0.15f, 1 }; /* locked on, out of the weapon's reach */
        int st = rt_aim_crosshair();
        const float *c = st == 2 ? LOCKED : st == 3 ? FAR : FREE;
        float gap = st >= 2 ? 3.0f : 5.0f, len = 6.0f, th = 1.2f, cx = 320, cy = 180;
        int pass;
        if (!st) return 0;
        for (pass = 0; pass < 2; pass++) { /* a dark outline, then the colour */
            float o = pass ? 0 : 0.6f;
            const float *k = pass ? c : SHADOW;
            rect(cx - gap - len - o, cy - th / 2 - o, len + 2 * o, th + 2 * o, k);
            rect(cx + gap - o, cy - th / 2 - o, len + 2 * o, th + 2 * o, k);
            rect(cx - th / 2 - o, cy - gap - len - o, th + 2 * o, len + 2 * o, k);
            rect(cx - th / 2 - o, cy + gap - o, th + 2 * o, len + 2 * o, k);
            rect(cx - th / 2 - o, cy - th / 2 - o, th + 2 * o, th + 2 * o, k);
        }
        *verts = g_verts;
        return g_nverts;
    }

    for (i = 0; i < IT_COUNT; i++) rows += item_shown(i);
    bh -= (float)(IT_COUNT - rows) * 28; /* shorter without the hidden rows, still centred */
    by = (360 - bh) * 0.5f;
    rect(-2000, 0, 4640, 360, SHADE);
    rect(bx - 2, by - 2, bw + 4, bh + 4, EDGE);
    rect(bx, by, bw, bh, PANEL);
    text(bx + (bw - text_width("SETTINGS", 3)) * 0.5f, by + 14, 3, GOLD, "SETTINGS");
    rect(bx + 16, by + 44, bw - 32, 1, EDGE);

    y = by + 58 - 28;
    for (i = 0; i < IT_COUNT; i++) {
        const float *col;
        if (!item_shown(i)) continue;
        y += 28;
        col = i == g_cursor ? WHITE : DIM;
        if (i == g_cursor) rect(bx + 10, y - 6, bw - 20, 26, SEL);
        text(bx + 24, y, 2, col, LABEL[i]);
        value[0] = 0;
        switch (i) {
        case IT_ASPECT: snprintf(value, sizeof value, "%s", ASPECT[gxgl_get_aspect() % 3]); break;
        case IT_HUD: snprintf(value, sizeof value, "%s", gxgl_get_hud_fit() ? "ORIGINAL SHAPE" : "STRETCHED"); break;
        case IT_VOLUME: snprintf(value, sizeof value, "%d%%", g_rt_volume); break;
        case IT_RUMBLE: snprintf(value, sizeof value, "%s", g_rt_rumble ? "ON" : "OFF"); break;
        case IT_CAMERA: snprintf(value, sizeof value, "%s", g_rt_freecam ? "CAMERA" : "C-STICK"); break;
        case IT_AIM: snprintf(value, sizeof value, "%s", g_rt_aim ? "AIM" : "Z"); break;
        default: break;
        }
        if (value[0]) {
            float vw = text_width(value, 2), vx = bx + bw - 44 - vw;
            text(vx, y, 2, col, value);
            if (i == g_cursor) {
                text(vx - 18, y, 2, GOLD, "<");
                text(vx + vw + 8, y, 2, GOLD, ">");
            }
        }
    }
    rect(bx + 16, by + bh - 34, bw - 32, 1, EDGE);
#ifdef _WIN32
    text(bx + (bw - text_width("L3+R3 OR F1: CLOSE", 1.5f)) * 0.5f, by + bh - 22, 1.5f, DIM, "L3+R3 OR F1: CLOSE");
#else
    text(bx + (bw - text_width("L3+R3: CLOSE", 1.5f)) * 0.5f, by + bh - 22, 1.5f, DIM, "L3+R3: CLOSE");
#endif
    *verts = g_verts;
    return g_nverts;
}
