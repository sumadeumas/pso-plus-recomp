/* AI / ARAM / DSP.
 *
 * The AI DMA interrupt ticks at the real rate; each tick MusyX sends the DSP
 * a command list, which is mixed natively (see "MusyX mixer") and sent to
 * the host audio device.
 */
#include "runtime.h"
#include "prof.h"

#include <stdlib.h>

/* ---- AI --------------------------------------------------------------- */
static u32 g_ai_cb, g_ai_addr, g_ai_len;
static int g_ai_running;
static u64 g_ai_next;

#define AI_BYTES_PER_SEC (32000u * 4u)

static u64 ai_period(void) {
    u32 len = g_ai_len ? g_ai_len : 0x280;
    return (u64)RT_TIMER_CLOCK * len / AI_BYTES_PER_SEC;
}

int rt_audio_due(u64 now) { return g_ai_running && g_ai_cb && now >= g_ai_next; }
u64 rt_audio_next(void) { return g_ai_running && g_ai_cb ? g_ai_next : ~0ull; }

void rt_audio_poll(PPCState *s, u64 now) {
    if (!rt_audio_due(now)) return;
    g_ai_next += ai_period();
    /* Catch up after a stall rather than dropping audio, unless hopelessly behind. */
    if (now > g_ai_next && now - g_ai_next > (u64)RT_TIMER_CLOCK / 5) g_ai_next = now + ai_period();
    ppc_call(s, g_ai_cb);
}

HLE_FUNC(AIInit) { (void)s; }
HLE_FUNC(AIRegisterDMACallback) {
    u32 old = g_ai_cb;
    g_ai_cb = ARG(0);
    RET(old);
}
HLE_FUNC(AIInitDMA) {
    g_ai_addr = ARG(0) | 0x80000000u;
    g_ai_len = ARG(1);
}
HLE_FUNC(AIStartDMA) {
    (void)s;
    g_ai_running = 1;
    g_ai_next = rt_ticks() + ai_period();
}
HLE_FUNC(AIGetDSPSampleRate) { RET(0); } /* AI_SAMPLERATE_32KHZ */
HLE_FUNC(AISetDSPSampleRate) { (void)s; }
HLE_FUNC(AISetStreamPlayState) { (void)s; }
HLE_FUNC(AIGetStreamPlayState) { RET(0); }
HLE_FUNC(AISetStreamVolLeft) { (void)s; }
HLE_FUNC(AISetStreamVolRight) { (void)s; }
HLE_FUNC(AIGetStreamVolLeft) { RET(0); }
HLE_FUNC(AIGetStreamVolRight) { RET(0); }
HLE_FUNC(AIGetStreamSampleRate) { RET(1); }

/* ---- ARAM: 16 MiB of host memory ------------------------------------- */
#define ARAM_SIZE 0x01000000u
#define ARAM_BASE 0x4000u
static u8 *g_aram;
static u32 g_aram_top = ARAM_BASE, g_ar_cb;

static void aram_copy(u32 type, u32 mram, u32 aram, u32 len) {
    if (!g_aram) g_aram = (u8 *)calloc(1, ARAM_SIZE);
    if (aram >= ARAM_SIZE || len > ARAM_SIZE - aram) rt_fatal(g_cur_cpu, "ARAM transfer out of range: %08X+%X", aram, len);
    mram |= 0x80000000u;
    if (type == 0) memcpy(g_aram + aram, GUEST_PTR(mram), len); /* MRAM -> ARAM */
    else memcpy(GUEST_PTR(mram), g_aram + aram, len);           /* ARAM -> MRAM */
}

HLE_FUNC(ARInit) { RET(ARAM_BASE); }
HLE_FUNC(ARQInit) { (void)s; }
HLE_FUNC(ARGetBaseAddress) { RET(ARAM_BASE); }
HLE_FUNC(ARGetSize) { RET(ARAM_SIZE); }
HLE_FUNC(ARAlloc) {
    u32 a = g_aram_top;
    g_aram_top += ARG(0);
    RET(a);
}
HLE_FUNC(ARRegisterDMACallback) {
    u32 old = g_ar_cb;
    g_ar_cb = ARG(0);
    RET(old);
}
/* void ARStartDMA(u32 type, u32 mainmem_addr, u32 aram_addr, u32 length) */
HLE_FUNC(ARStartDMA) {
    aram_copy(ARG(0), ARG(1), ARG(2), ARG(3));
    if (g_ar_cb) rt_defer_call(g_ar_cb, 0, 0);
}
/* void ARQPostRequest(ARQRequest*, u32 owner, u32 type, u32 priority, u32 source, u32 dest, u32 length, ARQCallback) */
HLE_FUNC(ARQPostRequest) {
    u32 req = ARG(0), type = ARG(2), src = ARG(4), dst = ARG(5), len = ARG(6), cb = ARG(7);
    WR32(req + 0x00, 0);
    WR32(req + 0x04, ARG(1));
    WR32(req + 0x08, type);
    WR32(req + 0x0C, ARG(3));
    WR32(req + 0x10, src);
    WR32(req + 0x14, dst);
    WR32(req + 0x18, len);
    WR32(req + 0x1C, cb);
    if (type == 0) aram_copy(0, src, dst, len);
    else aram_copy(1, dst, src, len);
    if (cb) rt_defer_call(cb, req, 0);
}

/* ---- DSP: MusyX mixer ---------------------------------------------------
 * MusyX's DSP program is driven like Nintendo's AX: every 5 ms the CPU sends
 * a command list that points at a chain of voice parameter blocks (PBs).
 * This executes the voices natively: decode from ARAM, resample, apply the
 * volume envelope and channel volumes, and write the state the CPU side
 * reads back (position, ADPCM history, stop flag).  Aux sends (reverb,
 * chorus), surround and the ITD delay are not mixed. */
u64 g_audio_max_gap_ns;
#define FRAME_SAMPLES 160 /* 5 ms at 32 kHz, in five 1 ms update slots */

/* PB field offsets (bytes) */
enum { PB_NEXT = 0x00, PB_STATE = 0x0E, PB_LOOPTYPE = 0x10, PB_MIXCTRL = 0x0C, PB_VL = 0x12, PB_DL = 0x14, PB_VR = 0x16, PB_DR = 0x18,
       PB_UPDNUM = 0x44, PB_UPDDATA = 0x4E, PB_VE = 0x64, PB_VEDELTA = 0x66, PB_LOOPFLAG = 0x6E, PB_FORMAT = 0x70,
       PB_LOOPADDR = 0x72, PB_ENDADDR = 0x76, PB_CURADDR = 0x7A, PB_COEF = 0x7E, PB_PS = 0xA0, PB_YN1 = 0xA2,
       PB_YN2 = 0xA4, PB_RATIO = 0xA6, PB_FRAC = 0xAA, PB_LAST = 0xAC, PB_LOOP_PS = 0xB4, PB_LOOP_YN1 = 0xB6,
       PB_LOOP_YN2 = 0xB8, PB_STREAMLOOPS = 0xBA };

static u32 rd32h(u32 a) { return ((u32)RD16(a) << 16) | RD16(a + 2); }
static void wr32h(u32 a, u32 v) { WR16(a, v >> 16); WR16(a + 2, v & 0xFFFF); }
static u8 aram_byte(u32 a) { return g_aram && a < ARAM_SIZE ? g_aram[a] : 0; }

typedef struct Voice {
    u32 pb, cur, end, loop;
    s32 yn1, yn2;
    u32 ps;
    int format, loop_flag, running;
} Voice;

/* Fetch the next decoded sample of a voice. */
static s32 voice_next(Voice *v) {
    s32 smp;
    if (!v->running) return 0;
    if (v->format == 0) { /* ADPCM: addresses count nibbles, 2 header nibbles per 16 */
        u32 byte, idx;
        s32 nib, c1, c2;
        if ((v->cur & 15) == 0) { v->ps = aram_byte(v->cur >> 1); v->cur += 2; }
        byte = aram_byte(v->cur >> 1);
        nib = (v->cur & 1) ? (s32)(byte & 15) : (s32)(byte >> 4);
        if (nib >= 8) nib -= 16;
        idx = (v->ps >> 4) & 7;
        c1 = (s16)RD16(v->pb + PB_COEF + idx * 4);
        c2 = (s16)RD16(v->pb + PB_COEF + idx * 4 + 2);
        smp = (((nib << (v->ps & 15)) << 11) + 0x400 + c1 * v->yn1 + c2 * v->yn2) >> 11;
        if (smp > 32767) smp = 32767;
        if (smp < -32768) smp = -32768;
        v->yn2 = v->yn1;
        v->yn1 = smp;
    } else if (v->format == 0x0A) { /* PCM16, addresses count samples */
        smp = (s16)((aram_byte(v->cur * 2) << 8) | aram_byte(v->cur * 2 + 1));
    } else { /* PCM8 */
        smp = (s32)(s8)aram_byte(v->cur) << 8;
    }
    if (v->cur == v->end) {
        v->cur = v->loop;
        if (v->loop_flag) {
            if (v->format == 0) {
                v->ps = RD16(v->pb + PB_LOOP_PS);
                if (RD16(v->pb + PB_LOOPTYPE) == 0) {
                    v->yn1 = (s16)RD16(v->pb + PB_LOOP_YN1);
                    v->yn2 = (s16)RD16(v->pb + PB_LOOP_YN2);
                }
            }
            WR16(v->pb + PB_STREAMLOOPS, RD16(v->pb + PB_STREAMLOOPS) + 1);
        } else {
            v->running = 0;
        }
    } else {
        v->cur++;
    }
    return smp;
}

static void mix_voice(u32 pb, s32 *out) {
    Voice v;
    u32 upd = rd32h(pb + PB_UPDDATA) | 0x80000000u, frac;
    s32 s0, s1, ve, vl, vr;
    int slot, i;

    v.pb = pb;
    frac = RD16(pb + PB_FRAC);
    s0 = (s16)RD16(pb + PB_LAST + 4);
    s1 = (s16)RD16(pb + PB_LAST + 6);
    v.running = RD16(pb + PB_STATE) == 1;
    v.cur = rd32h(pb + PB_CURADDR);
    v.yn1 = (s16)RD16(pb + PB_YN1);
    v.yn2 = (s16)RD16(pb + PB_YN2);
    v.ps = RD16(pb + PB_PS);

    for (slot = 0; slot < 5; slot++) {
        u32 n = RD16(pb + PB_UPDNUM + (u32)slot * 2), ratio;
        s32 vedelta, dl, dr;
        int ramp;
        /* Parameter updates scheduled for this millisecond: (word offset, value) pairs. */
        if (n) {
            WR16(pb + PB_STATE, v.running ? 1 : 0);
            wr32h(pb + PB_CURADDR, v.cur);
            for (; n; n--, upd += 4) {
                u32 off = RD16(upd);
                if (off < 0x60) WR16(pb + off * 2, RD16(upd + 2));
            }
            v.running = RD16(pb + PB_STATE) == 1;
            v.cur = rd32h(pb + PB_CURADDR);
        }
        v.end = rd32h(pb + PB_ENDADDR);
        v.loop = rd32h(pb + PB_LOOPADDR);
        v.format = RD16(pb + PB_FORMAT);
        v.loop_flag = RD16(pb + PB_LOOPFLAG) != 0;
        ratio = rd32h(pb + PB_RATIO);
        ve = RD16(pb + PB_VE);
        vedelta = (s16)RD16(pb + PB_VEDELTA);
        vl = RD16(pb + PB_VL);
        vr = RD16(pb + PB_VR);
        ramp = (RD16(pb + PB_MIXCTRL) & 8) != 0;
        dl = (s16)RD16(pb + PB_DL);
        dr = (s16)RD16(pb + PB_DR);
        if (!v.running) continue;
        for (i = 0; i < 32; i++) {
            s32 smp;
            frac += ratio;
            while (frac >= 0x10000) {
                frac -= 0x10000;
                s0 = s1;
                s1 = voice_next(&v);
            }
            smp = s0 + (((s1 - s0) * (s32)(frac >> 1)) >> 15);
            smp = (smp * ve) >> 15;
            ve += vedelta;
            if (ve < 0) ve = 0;
            if (ve > 0x7FFF) ve = 0x7FFF;
            out[(slot * 32 + i) * 2] += (smp * vl) >> 15;
            out[(slot * 32 + i) * 2 + 1] += (smp * vr) >> 15;
            if (ramp) { vl = (vl + dl) & 0xFFFF; vr = (vr + dr) & 0xFFFF; }
        }
        WR16(pb + PB_VE, (u32)ve);
        WR16(pb + PB_VL, (u32)vl);
        WR16(pb + PB_VR, (u32)vr);
    }
    WR16(pb + PB_STATE, v.running ? 1 : 0);
    wr32h(pb + PB_CURADDR, v.cur);
    WR16(pb + PB_YN1, (u32)v.yn1 & 0xFFFF);
    WR16(pb + PB_YN2, (u32)v.yn2 & 0xFFFF);
    WR16(pb + PB_PS, v.ps);
    WR16(pb + PB_FRAC, frac);
    WR16(pb + PB_LAST + 4, (u32)s0 & 0xFFFF);
    WR16(pb + PB_LAST + 6, (u32)s1 & 0xFFFF);
}

static void run_command_list_impl(u32 p);
static void run_command_list(u32 p) {
    PF_BEGIN();
    run_command_list_impl(p);
    PF_END(PF_AUDIO);
}
static void run_command_list_impl(u32 p) {
    static s32 mix[FRAME_SAMPLES * 2];
    static s16 pcm[FRAME_SAMPLES * 2];
    int guard, i;
    {   /* longest gap between audio frames, for PSO_STATS */
        static u64 last;
        u64 now = rt_host_nanos();
        if (last && now - last > g_audio_max_gap_ns) g_audio_max_gap_ns = now - last;
        last = now;
    }
    memset(mix, 0, sizeof mix);
    for (guard = 0; guard < 4096; guard++) {
        u32 cmd = RD16(p);
        switch (cmd) {
        case 0: case 6: case 9: case 17: p += 6; break;
        case 1: p += 12; break;
        case 2: {
            u32 pb = rd32h(p + 2);
            int n;
            for (n = 0; pb && n < 256; n++) {
                pb |= 0x80000000u;
                mix_voice(pb, mix);
                pb = rd32h(pb + PB_NEXT);
            }
            p += 6;
            break;
        }
        case 3: p += 2; break;
        case 4: case 5: case 14: case 16: p += 10; break;
        case 13: p = rd32h(p + 2) | 0x80000000u; break; /* list continues elsewhere */
        default: guard = 4096; break;                   /* 15 = end */
        }
    }
    for (i = 0; i < FRAME_SAMPLES * 2; i++) {
        int v = g_rt_volume >= 100 ? mix[i] : (int)((long long)mix[i] * g_rt_volume / 100);
        pcm[i] = (s16)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
    }
    rt_audio_out(pcm, FRAME_SAMPLES);
}

static u32 g_dsp_task;
static int g_dsp_mails;

HLE_FUNC(DSPInit) { (void)s; }
HLE_FUNC(DSPCheckMailToDSP) { RET(0); }
HLE_FUNC(DSPCheckMailFromDSP) { RET(0); }
HLE_FUNC(DSPReadMailFromDSP) { RET(0); }
/* DSPTaskInfo: init_cb at 0x28, res_cb at 0x2C */
HLE_FUNC(DSPAddTask) {
    g_dsp_task = ARG(0);
    g_dsp_mails = 0;
    if (RD32(g_dsp_task + 0x28)) rt_defer_call(RD32(g_dsp_task + 0x28), g_dsp_task, 0);
    RET(g_dsp_task);
}
/* MusyX sends two mails per frame: size|0xBABE0000, then the list address. */
HLE_FUNC(DSPSendMailToDSP) {
    if (++g_dsp_mails == 2) {
        g_dsp_mails = 0;
        run_command_list(ARG(0) | 0x80000000u);
        if (g_dsp_task && RD32(g_dsp_task + 0x2C)) rt_defer_call(RD32(g_dsp_task + 0x2C), g_dsp_task, 0);
    }
}
