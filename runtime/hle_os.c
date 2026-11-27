/* Native replacements for Dolphin OS functions. */
#include "runtime.h"

#include <stdio.h>
#include <stdlib.h>

/* CPU/cache bring-up: nothing to do on the host. */
HLE_FUNC(__init_hardware) { (void)s; }
HLE_FUNC(__flush_cache) { (void)s; }

HLE_FUNC(OSReport) {
    char buf[2048];
    GuestVa va;
    guest_va_start(&va, s, 4);
    guest_vsnprintf(buf, sizeof buf, ARG(0), &va);
    fputs(buf, stdout);
    fflush(stdout);
}

HLE_FUNC(OSPanic) {
    char buf[2048];
    GuestVa va;
    guest_va_start(&va, s, 6);
    guest_vsnprintf(buf, sizeof buf, ARG(2), &va);
    rt_fatal(s, "OSPanic %s:%d: %s", (const char *)GUEST_PTR(ARG(0)), (int)ARG(1), buf);
}

/* ---- debugger interface: absent -------------------------------------- */
HLE_FUNC(DBInit) { (void)s; }
HLE_FUNC(__DBIsExceptionMarked) { RET(0); }
HLE_FUNC(DBPrintf) { (void)s; }

/* ---- hardware bring-up that has no host equivalent ------------------- */
HLE_FUNC(__OSInitAudioSystem) { (void)s; }
HLE_FUNC(__OSStopAudioSystem) { (void)s; }
HLE_FUNC(__OSInitMemoryProtection) { (void)s; }
/* Returns the mask with the handled group cleared; nothing to program. */
HLE_FUNC(SetInterruptMask) { RET(0); }

/* ---- SRAM (RTC chip on EXI): settings live in the guest Scb block ----- */
HLE_FUNC(__OSInitSram) {
    u8 *scb = (u8 *)GUEST_PTR(ADDR_Scb);
    memset(scb, 0, 0x54);
    /* OSSram: checksum(2) checksumInv(2) ead0 ead1 counterBias(4)
     * displayOffsetH(1) ntd(1) language(1) flags(1) */
    scb[0x12] = 0;    /* language: English */
    scb[0x13] = 0x2C; /* flags: stereo, boot-menu seen, progressive-capable */
    WR32(ADDR_Scb + 0x40, 0x40); /* offset: nothing pending */
    WR32(ADDR_Scb + 0x44, 0);    /* enabled */
    WR32(ADDR_Scb + 0x48, 0);    /* locked */
    WR32(ADDR_Scb + 0x4C, 1);    /* sync */
}
HLE_FUNC(WriteSram) { RET(1); }

/* ---- serial / expansion buses: no devices attached -------------------- */
HLE_FUNC(EXIInit) { (void)s; }
HLE_FUNC(SIInit) { (void)s; }

/* The game's CRI middleware error callback is an empty function; log it. */
HLE_FUNC(TLobby__sub_80227A90) {
    printf("[CRI error] %s\n", ARG(1) ? (const char *)GUEST_PTR(ARG(1)) : "(null)");
    fflush(stdout);
}

/* ---- peripherals that are not there ----------------------------------- */
/* BOOL EXIGetType(s32 chan, u32 dev, u32 *type): a broadband adapter sits in serial port 1
 * (channel 0, device 2); hle_net.c stands in for everything behind it. */
HLE_FUNC(EXIGetType) {
    if (ARG(0) == 0 && ARG(1) == 2) {
        WR32(ARG(2), 0x04020200u);
        RET(1);
        return;
    }
    RET(0);
}
HLE_FUNC(EXILock) { RET(0); }
HLE_FUNC(SIGetTypeAsync) { RET(8); }   /* SI_ERROR_NO_RESPONSE */
HLE_FUNC(GBAInit) { (void)s; }
HLE_FUNC(ARQRemoveRequest) { (void)s; }
