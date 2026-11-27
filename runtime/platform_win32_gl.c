/* Windows host: window, WGL context and GL entry-point loading. */
#ifdef _WIN32
#include "gl_api.h"
#include "runtime.h"

#include <stdio.h>
#include <stdlib.h>

#pragma comment(lib, "opengl32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "user32.lib")

#define GL_API_DEF(ret, name, args) ret (APIENTRY *name) args;
GL_API_FUNCS(GL_API_DEF)
#undef GL_API_DEF

static HWND g_wnd;
static HGLRC g_rc;
static HDC g_dc;
static int g_w, g_h;

#define POS_FILE "psorecomp.window" /* last window position: "x y" */

static void save_position(HWND w) {
    RECT r;
    FILE *f;
    if (IsIconic(w) || !GetWindowRect(w, &r)) return;
    f = fopen(POS_FILE, "w");
    if (f) { fprintf(f, "%ld %ld\n", r.left, r.top); fclose(f); }
}

/* F11 or Alt+Enter: borderless fullscreen on the monitor the window is on. */
static int g_fullscreen;
static RECT g_windowed_rect;

static void toggle_fullscreen(HWND w) {
    if (!g_fullscreen) {
        MONITORINFO mi;
        mi.cbSize = sizeof mi;
        GetWindowRect(w, &g_windowed_rect);
        GetMonitorInfoA(MonitorFromWindow(w, MONITOR_DEFAULTTONEAREST), &mi);
        SetWindowLongPtrA(w, GWL_STYLE, WS_POPUP | WS_VISIBLE);
        SetWindowPos(w, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_FRAMECHANGED);
    } else {
        SetWindowLongPtrA(w, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE);
        SetWindowPos(w, NULL, g_windowed_rect.left, g_windowed_rect.top, g_windowed_rect.right - g_windowed_rect.left,
                     g_windowed_rect.bottom - g_windowed_rect.top, SWP_FRAMECHANGED | SWP_NOZORDER);
    }
    g_fullscreen = !g_fullscreen;
}

static LRESULT CALLBACK wnd_proc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CLOSE:
        if (!g_fullscreen) save_position(w);
        exit(0);
    case WM_EXITSIZEMOVE:
        if (!g_fullscreen) save_position(w);
        return 0;
    case WM_KEYDOWN:
        if (wp == VK_F11) { toggle_fullscreen(w); return 0; }
        if (wp == VK_F9) { extern void gxgl_toggle_hud(void); gxgl_toggle_hud(); return 0; }
        if (wp == VK_F10) { extern void gxgl_cycle_aspect(void); gxgl_cycle_aspect(); return 0; }
        break;
    case WM_SYSKEYDOWN:
        if (wp == VK_RETURN) { toggle_fullscreen(w); return 0; } /* Alt+Enter */
        break;
    case WM_SIZE:
        g_w = LOWORD(lp);
        g_h = HIWORD(lp);
        return 0;
    }
    return DefWindowProcA(w, msg, wp, lp);
}

static int contains_nocase(const char *hay, const char *needle) {
    size_t n = strlen(needle);
    for (; *hay; hay++)
        if (!_strnicmp(hay, needle, n)) return 1;
    return 0;
}

/* Which monitor the window opens on: PSO_MONITOR, or a "monitor=" line in
 * psorecomp.cfg.  The value is a display number (1, 2, ...) or part of the
 * monitor's name / PnP id ("Cintiq" also matches Wacom's id, WAC). */
static int pick_monitor(int *x, int *y, int *w, int *h) {
    static char want[128];
    const char *e = getenv("PSO_MONITOR");
    DISPLAY_DEVICEA dd, mon;
    DWORD i;
    if (e) {
        strncpy(want, e, sizeof want - 1);
    } else {
        FILE *f = fopen("psorecomp.cfg", "r");
        char line[256];
        while (f && fgets(line, sizeof line, f))
            if (!strncmp(line, "monitor=", 8)) {
                strncpy(want, line + 8, sizeof want - 1);
                want[strcspn(want, "\r\n")] = 0;
            }
        if (f) fclose(f);
    }
    if (!want[0]) return 0;
    for (i = 0;; i++) {
        DEVMODEA dm;
        int match;
        memset(&dd, 0, sizeof dd);
        dd.cb = sizeof dd;
        if (!EnumDisplayDevicesA(NULL, i, &dd, 0)) break;
        if (!(dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP)) continue;
        memset(&mon, 0, sizeof mon);
        mon.cb = sizeof mon;
        EnumDisplayDevicesA(dd.DeviceName, 0, &mon, 0);
        match = (want[0] >= '0' && want[0] <= '9' && !want[1])
                    ? contains_nocase(dd.DeviceName, "DISPLAY") && dd.DeviceName[strlen(dd.DeviceName) - 1] == want[0]
                    : contains_nocase(mon.DeviceString, want) || contains_nocase(mon.DeviceID, want) ||
                      (contains_nocase(want, "cintiq") && contains_nocase(mon.DeviceID, "WAC"));
        if (!match) continue;
        memset(&dm, 0, sizeof dm);
        dm.dmSize = sizeof dm;
        if (!EnumDisplaySettingsA(dd.DeviceName, ENUM_CURRENT_SETTINGS, &dm)) continue;
        *x = dm.dmPosition.x; *y = dm.dmPosition.y;
        *w = (int)dm.dmPelsWidth; *h = (int)dm.dmPelsHeight;
        printf("[gl] window on %s (%s)\n", dd.DeviceName, mon.DeviceID);
        return 1;
    }
    fprintf(stderr, "[gl] monitor \"%s\" not found; using the default\n", want);
    return 0;
}

/* The window lives on its own thread: while a window is dragged or resized
 * Windows blocks the thread that owns it, which must not be the game. */
static HANDLE g_wnd_ready;
static int g_want_w, g_want_h;

static DWORD WINAPI window_main(void *arg) {
    WNDCLASSA wc;
    RECT r;
    MSG msg;
    int mx, my, mw, mh, wx = CW_USEDEFAULT, wy = CW_USEDEFAULT;
    FILE *f;
    (void)arg;

    memset(&wc, 0, sizeof wc);
    wc.style = CS_OWNDC;
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.lpszClassName = "psorecomp";
    RegisterClassA(&wc);

    r.left = r.top = 0;
    r.right = g_want_w;
    r.bottom = g_want_h;
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    if (pick_monitor(&mx, &my, &mw, &mh)) {
        wx = mx + (mw - (r.right - r.left)) / 2;
        wy = my + (mh - (r.bottom - r.top)) / 2;
    }
    /* Where the user last put it wins, if that spot is still on a screen. */
    if ((f = fopen(POS_FILE, "r")) != NULL) {
        long px, py;
        POINT pt;
        if (fscanf(f, "%ld %ld", &px, &py) == 2) {
            pt.x = px + 40;
            pt.y = py + 10;
            if (MonitorFromPoint(pt, MONITOR_DEFAULTTONULL)) { wx = (int)px; wy = (int)py; }
        }
        fclose(f);
    }
    g_wnd = CreateWindowA("psorecomp", "PSO Episode I & II Plus (recomp)", WS_OVERLAPPEDWINDOW | WS_VISIBLE, wx, wy,
                          r.right - r.left, r.bottom - r.top, NULL, NULL, wc.hInstance, NULL);
    g_w = g_want_w;
    g_h = g_want_h;
    {
        const char *fs = rt_config("fullscreen");
        if (g_wnd && fs && *fs == '1') toggle_fullscreen(g_wnd);
    }
    SetEvent(g_wnd_ready);
    if (!g_wnd) return 0;
    while (GetMessageA(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
    return 0;
}

int rt_gl_init(int width, int height) {
    PIXELFORMATDESCRIPTOR pfd;
    HGLRC rc;
    int ok = 1;

    {   /* psorecomp.cfg scale=N: initial window size, N x 640x480 (the window can be resized freely) */
        const char *sc = rt_config("scale");
        int n = sc ? atoi(sc) : 1;
        if (n < 1 || n > 8) n = 1;
        g_want_w = width * n;
        g_want_h = height * n;
    }
    {   /* size=WIDTHxHEIGHT: explicit initial client size (e.g. 1280x720 for a widescreen window) */
        const char *sz = rt_config("size");
        int w = 0, h = 0;
        if (sz && sscanf(sz, "%dx%d", &w, &h) == 2 && w >= 320 && h >= 240) { g_want_w = w; g_want_h = h; }
    }
    g_wnd_ready = CreateEventA(NULL, TRUE, FALSE, NULL);
    CreateThread(NULL, 0, window_main, NULL, 0, NULL);
    WaitForSingleObject(g_wnd_ready, INFINITE);
    if (!g_wnd) return 0;
    g_dc = GetDC(g_wnd);

    memset(&pfd, 0, sizeof pfd);
    pfd.nSize = sizeof pfd;
    pfd.nVersion = 1;
    pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
    pfd.iPixelType = PFD_TYPE_RGBA;
    pfd.cColorBits = 32;
    pfd.cAlphaBits = 8;
    pfd.cDepthBits = 24;
    if (!SetPixelFormat(g_dc, ChoosePixelFormat(g_dc, &pfd), &pfd)) return 0;
    rc = wglCreateContext(g_dc);
    if (!rc || !wglMakeCurrent(g_dc, rc)) return 0;
    g_rc = rc;

#define GL_API_LOAD(ret, name, args) \
    name = (ret (APIENTRY *) args)wglGetProcAddress(#name); \
    if (!name) { fprintf(stderr, "[gl] missing %s\n", #name); ok = 0; }
    GL_API_FUNCS(GL_API_LOAD)
#undef GL_API_LOAD
    {
        /* Frame pacing comes from the emulated retrace, not from vsync. */
        BOOL (APIENTRY *swap_interval)(int) = (BOOL (APIENTRY *)(int))wglGetProcAddress("wglSwapIntervalEXT");
        if (swap_interval) swap_interval(0);
    }
    printf("[gl] %s / %s\n", (const char *)glGetString(GL_RENDERER), (const char *)glGetString(GL_VERSION));
    return ok;
}

void rt_gl_swap(void) { SwapBuffers(g_dc); }
int rt_gl_release(void) { return wglMakeCurrent(NULL, NULL) != 0; }
int rt_gl_acquire(void) { return wglMakeCurrent(g_dc, g_rc) != 0; }

void rt_gl_size(int *width, int *height);
void rt_gl_surface_size(int *width, int *height) { rt_gl_size(width, height); }
void rt_gl_size(int *width, int *height) {
    *width = g_w > 0 ? g_w : 1;
    *height = g_h > 0 ? g_h : 1;
}

/* ---- controller 1: XInput gamepad if present, plus the keyboard ---------
 * Keyboard: arrows (stick + d-pad), I/J/K/L = C-stick, Z=A X=B C=X V=Y, Enter=Start, A/S = L/R, Q = Z,
 * E held = over-the-shoulder aim (camera.c).
 * Gamepad: A, B, X, Y as labelled (so the game's own prompts are right), Start, LB=Z, RB held = aim (Z with
 * the aim turned off in the settings menu), triggers = L/R, left stick, right stick = C-stick, d-pad. */
typedef struct { WORD buttons; BYTE lt, rt; SHORT lx, ly, rx, ry; } XPad;
typedef struct { DWORD packet; XPad pad; } XState;
typedef struct { WORD left, right; } XVibration;
static DWORD (WINAPI *x_get)(DWORD, XState *);
static DWORD (WINAPI *x_set)(DWORD, XVibration *);

static void xinput_load(void) {
    static int tried;
    static const char *const DLLS[] = { "xinput1_4.dll", "xinput1_3.dll", "xinput9_1_0.dll" };
    int i;
    if (tried) return;
    tried = 1;
    for (i = 0; i < 3 && !x_get; i++) {
        HMODULE m = LoadLibraryA(DLLS[i]);
        if (!m) continue;
        x_get = (DWORD (WINAPI *)(DWORD, XState *))GetProcAddress(m, "XInputGetState");
        x_set = (DWORD (WINAPI *)(DWORD, XVibration *))GetProcAddress(m, "XInputSetState");
    }
}

static int axis(int v) { /* -32768..32767 -> -100..100 with a small dead zone */
    int a = v < 0 ? -v : v;
    if (a < 6000) return 0;
    a = (a - 6000) * 100 / (32767 - 6000);
    if (a > 100) a = 100;
    return v < 0 ? -a : a;
}

void rt_pad_read(RtPad *pad) {
    static const struct { int vk; unsigned bit; } KEYS[] = {
        { VK_LEFT, 0x1 }, { VK_RIGHT, 0x2 }, { VK_DOWN, 0x4 }, { VK_UP, 0x8 }, { 'Q', 0x10 }, { 'S', 0x20 },
        { 'A', 0x40 }, { 'Z', 0x100 }, { 'X', 0x200 }, { 'C', 0x400 }, { 'V', 0x800 }, { VK_RETURN, 0x1000 }, { 'E', RT_PAD_AIM } };
    static const struct { WORD x; unsigned bit; } PADMAP[] = {
        { 0x0004, 0x1 }, { 0x0008, 0x2 }, { 0x0002, 0x4 }, { 0x0001, 0x8 }, /* d-pad left right down up */
        { 0x0100, 0x10 }, { 0x0200, RT_PAD_AIM },                            /* LB -> Z, RB -> aim */
        { 0x1000, 0x100 }, { 0x2000, 0x200 }, { 0x4000, 0x400 }, { 0x8000, 0x800 }, /* A, B, X, Y by label */
        { 0x0010, 0x1000 } };                                                /* Start */
    XState xs;
    int i;
    memset(pad, 0, sizeof *pad);
    if (!g_wnd || GetForegroundWindow() != g_wnd) return;
    for (i = 0; i < (int)(sizeof KEYS / sizeof KEYS[0]); i++)
        if (GetAsyncKeyState(KEYS[i].vk) & 0x8000) pad->buttons |= KEYS[i].bit;
    if (pad->buttons & 2) pad->stick_x = 80;
    if (pad->buttons & 1) pad->stick_x = -80;
    if (pad->buttons & 8) pad->stick_y = 80;
    if (pad->buttons & 4) pad->stick_y = -80;
    if (pad->buttons & 0x40) pad->trig_l = 200;
    if (pad->buttons & 0x20) pad->trig_r = 200;
    if (GetAsyncKeyState(VK_F1) & 0x8000) pad->buttons |= RT_PAD_MENU; /* settings menu */
    /* C-stick on I / K / J / L */
    if (GetAsyncKeyState('L') & 0x8000) pad->sub_x = 80;
    if (GetAsyncKeyState('J') & 0x8000) pad->sub_x = -80;
    if (GetAsyncKeyState('I') & 0x8000) pad->sub_y = 80;
    if (GetAsyncKeyState('K') & 0x8000) pad->sub_y = -80;

    xinput_load();
    memset(&xs, 0, sizeof xs);
    if (x_get && x_get(0, &xs) == 0) {
        for (i = 4; i < (int)(sizeof PADMAP / sizeof PADMAP[0]); i++)
            if (xs.pad.buttons & PADMAP[i].x) pad->buttons |= PADMAP[i].bit;
        /* the controller's d-pad is the C-stick (the keyboard's arrows stay the d-pad and the stick) */
        if (xs.pad.buttons & 0x0004) pad->sub_x = -100;
        if (xs.pad.buttons & 0x0008) pad->sub_x = 100;
        if (xs.pad.buttons & 0x0002) pad->sub_y = -100;
        if (xs.pad.buttons & 0x0001) pad->sub_y = 100;
        if ((xs.pad.buttons & 0x00C0) == 0x00C0) pad->buttons |= RT_PAD_MENU; /* both sticks pressed */
        if (axis(xs.pad.lx) || axis(xs.pad.ly)) { pad->stick_x = axis(xs.pad.lx); pad->stick_y = axis(xs.pad.ly); }
        pad->cam_x = axis(xs.pad.rx);
        pad->cam_y = axis(xs.pad.ry);
        if (xs.pad.lt > pad->trig_l) pad->trig_l = xs.pad.lt;
        if (xs.pad.rt > pad->trig_r) pad->trig_r = xs.pad.rt;
        if (xs.pad.lt > 150) pad->buttons |= 0x40;
        if (xs.pad.rt > 150) pad->buttons |= 0x20;
    }
}

void rt_pad_rumble(int on) {
    XVibration v;
    xinput_load();
    v.left = v.right = (WORD)(on ? 40000 : 0);
    if (x_set) x_set(0, &v);
}
#endif
