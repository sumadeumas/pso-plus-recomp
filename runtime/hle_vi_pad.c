/* Video interface timing and controller input.
 * Display output itself belongs to the renderer; this is retrace timing only. */
#include "runtime.h"

#include <stdio.h>
#include <stdlib.h>

extern u32 g_vi_retrace_count, g_vi_pre_cb, g_vi_post_cb, g_vi_queue;
extern int g_frame;

HLE_FUNC(VIInit) { (void)s; }
static int g_fb_w = 640, g_fb_h = 480;
/* GXRenderModeObj: fbWidth u16 at 4, xfbHeight u16 at 8 */
HLE_FUNC(VIConfigure) {
    if (RD16(ARG(0) + 4)) g_fb_w = (int)RD16(ARG(0) + 4);
    if (RD16(ARG(0) + 8)) g_fb_h = (int)RD16(ARG(0) + 8);
}
HLE_FUNC(VIFlush) { (void)s; }
HLE_FUNC(VISetNextFrameBuffer) {
    extern u32 g_gx_copy_dest;
    extern void rt_gx_show_xfb(u32 addr, int w, int h);
    if (ARG(0) != g_gx_copy_dest) rt_gx_show_xfb(ARG(0), g_fb_w, g_fb_h);
    g_gx_copy_dest = 0;
}
HLE_FUNC(VISetBlack) { (void)s; }
HLE_FUNC(VIGetTvFormat) { RET(0); } /* NTSC */
HLE_FUNC(VIGetDTVStatus) { RET(0); }
HLE_FUNC(VIGetNextField) { RET(g_vi_retrace_count & 1); }
HLE_FUNC(VIGetCurrentLine) { RET(0); }
HLE_FUNC(VIGetRetraceCount) { RET(g_vi_retrace_count); }

HLE_FUNC(VISetPreRetraceCallback) {
    u32 old = g_vi_pre_cb;
    g_vi_pre_cb = ARG(0);
    RET(old);
}
HLE_FUNC(VISetPostRetraceCallback) {
    u32 old = g_vi_post_cb;
    g_vi_post_cb = ARG(0);
    RET(old);
}

HLE_FUNC(VIWaitForRetrace) {
    u32 start = g_vi_retrace_count, enabled;
    SYM_OSDisableInterrupts(s);
    enabled = s->r[3];
    do {
        s->r[3] = g_vi_queue;
        SYM_OSSleepThread(s);
    } while (g_vi_retrace_count == start);
    s->r[3] = enabled;
    SYM_OSRestoreInterrupts(s);
}

/* ---- PAD: no controller backend yet, all ports report "no controller" -- */
HLE_FUNC(PADInit) { RET(1); }
HLE_FUNC(PADSetSpec) { (void)s; }
HLE_FUNC(PADReset) { RET(1); }
HLE_FUNC(PADRecalibrate) { RET(1); }
/* void PADControlMotor(s32 chan, u32 command): 1 = rumble, 0/2 = stop */
HLE_FUNC(PADControlMotor) { if (ARG(0) == 0) rt_pad_rumble(ARG(1) == 1 && g_rt_rumble); }
HLE_FUNC(PADSetSamplingCallback) { RET(0); }

HLE_FUNC(PADRead) {
    u32 st = ARG(0);
    RtPad pad;
    int i;
    rt_pad_read(&pad);
    { extern void rt_menu_pad(RtPad *pad); rt_menu_pad(&pad); } /* the settings menu takes the pad while open */
    { extern void rt_camera_pad(RtPad *pad); rt_camera_pad(&pad); } /* d-pad as C-stick, free camera (camera.c) */
    for (i = 0; i < 4; i++) {
        memset(GUEST_PTR(st + 12 * i), 0, 12);
        WR8(st + 12 * i + 10, (u32)-1); /* PAD_ERR_NO_CONTROLLER */
    }
    WR16(st, pad.buttons);
    WR8(st + 2, (u32)pad.stick_x);
    WR8(st + 3, (u32)pad.stick_y);
    WR8(st + 4, (u32)pad.sub_x);
    WR8(st + 5, (u32)pad.sub_y);
    WR8(st + 6, (u32)pad.trig_l);
    WR8(st + 7, (u32)pad.trig_r);
    WR8(st + 10, 0);
    { extern void rt_menu_guest(PPCState *s); rt_menu_guest(s); } /* menu actions that call the game (menu.c) */
    RET(0);
}
HLE_FUNC(SIRefreshSamplingRate) { (void)s; }
HLE_FUNC(SIRegisterPollingHandler) { RET(1); }

/* The game's button-repeat check.  On the PS4 it once got a pad pointer of 0x5E80 while a menu
 * window opened mid-fight (guest addresses below 24 MiB now read as zeros instead of crashing; see
 * RT_LOW_SIZE).  Log the first few such calls with their callers, to find where the pointer comes from. */
HLE_WRAP(input_press_or_repeat) {
    static int reported;
    u32 pad = ARG(0);
    if ((pad < 0x80000000u || pad >= 0x81800000u) && reported < 3) {
        u32 sp = s->r[1];
        int i;
        reported++;
        printf("[pad] input_press_or_repeat with pad %08X (mask %08X delay %d period %d), lr %08X, stack:", pad,
               ARG(1), (int)ARG(2), (int)ARG(3), s->lr);
        for (i = 0; i < 8 && sp >= 0x80000000u && sp < 0x81800000u; i++) {
            printf(" %08X", RD32(sp + 4));
            sp = RD32(sp);
        }
        printf("\n");
        fflush(stdout);
    }
    CALL_ORIG(input_press_or_repeat);
}
