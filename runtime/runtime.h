/* Runtime-internal interfaces. */
#pragma once
#include <stdarg.h>
#include <stddef.h>

#include "ppc.h"

#ifdef __PS4__
/* On the console standard output goes nowhere useful and cannot be redirected, so everything the
 * program prints is sent to its own log file instead (platform_ps4.c). */
#include <stdio.h>
void rt_log_open(int truncate);
void rt_log_write(const char *text, size_t len);
int rt_log_printf(const char *fmt, ...);
int rt_log_fprintf(FILE *f, const char *fmt, ...);
int rt_log_vfprintf(FILE *f, const char *fmt, va_list ap);
int rt_log_fputs(const char *text, FILE *f);
#define printf rt_log_printf
#define fprintf rt_log_fprintf
#define vfprintf rt_log_vfprintf
#define fputs rt_log_fputs
#endif
#include "ppc_funcs.h"
#include "ppc_symbols.h"

#define RT_MEM1_SIZE 0x01800000u
/* Guest addresses 0..24 MiB: nothing lives there, but the game occasionally reads through a near-null
 * pointer (a pad pointer of 0x5E80 in a menu window crashed the PS4).  Dolphin lets such reads through;
 * here they find zeros instead of killing the game. */
#define RT_LOW_SIZE 0x01800000u
#define RT_BUS_CLOCK 162000000u
#define RT_CPU_CLOCK 486000000u
#define RT_TIMER_CLOCK (RT_BUS_CLOCK / 4)

extern PPCState g_cpu;

/* core.c */
void rt_init_functions(void);
const char *rt_func_name(u32 addr);
void rt_fatal(PPCState *s, const char *fmt, ...);
u32 rt_load_dol(const char *path);
void rt_setup_lowmem(const char *sysdir);
const char *rt_config(const char *key);
void rt_config_set(const char *key, const char *value); /* rewrites psorecomp.cfg */
/* settings menu (menu.c) */
#define RT_PAD_MENU 0x10000u /* in RtPad.buttons: the open/close combination (L3+R3, F1) */
#define RT_PAD_AIM 0x20000u  /* in RtPad.buttons: the over-the-shoulder aim button (R1; camera.c) */
extern int g_rt_volume;      /* percent */
extern int g_rt_rumble; /* value of "key=value" in psorecomp.cfg, or NULL */
#define RT_GUEST_AREA_SIZE 0x20000u /* runtime-owned guest memory just below the FST */
u64 rt_ticks(void);
/* host thread placement (platform_ps4.c; no-ops elsewhere): rt_thread_role at a thread's start,
 * rt_thread_note now and then to record which core it is on */
enum { RT_THREAD_GAME, RT_THREAD_RENDER, RT_THREAD_AUDIO, RT_THREAD_HEARTBEAT, RT_THREAD_IRQ, RT_THREAD_READAHEAD, RT_THREAD_VERTEX, RT_THREAD_MOVIE, RT_THREAD_N };
void rt_thread_role(int role);
void rt_thread_note(int role);

/* hle_thread.c */
extern PPCState *g_cur_cpu; /* state of the guest thread currently executing */
void rt_sched_init(u32 guest_area, u32 guest_area_size);
void rt_idle_sleep(void);
void rt_defer_call(u32 fn, u32 a0, u32 a1);

/* hle_dvd.c */
void rt_dvd_init(const char *disc_dir);
const char *rt_dvd_root(void); /* host folder holding the disc's files */

/* coroutines (platform) */
typedef struct RtCoro RtCoro;
RtCoro *rt_coro_current(void);
RtCoro *rt_coro_create(void (*fn)(void *), void *arg);
void rt_coro_switch(RtCoro *to);
void rt_coro_destroy(RtCoro *c);
void rt_host_sleep_nanos(u64 ns);
void rt_start_irq_timer(void); /* raise g_irq_pending about once a millisecond */
void rt_watchdog_kick(void); /* called once per presented frame */
void rt_audio_out(const s16 *stereo, int frames); /* 32 kHz interleaved L,R */
/* Controller 1 as the game sees it (GameCube PADStatus values). */
typedef struct RtPad {
    u32 buttons;       /* PAD_BUTTON_* bits */
    int stick_x, stick_y, sub_x, sub_y; /* -100..100 */
    int trig_l, trig_r;                 /* 0..255 */
    int cam_x, cam_y; /* the right stick, -100..100: the C-stick, or the free camera (camera.c) */
} RtPad;
void rt_pad_read(RtPad *pad);
void rt_pad_rumble(int on);
void rt_make_dir(const char *path);
extern const char *g_save_dir; /* PAD_BUTTON_* bits for controller 1 */

/* platform_*.c */
void rt_platform_init(void); /* reserve guest address space, install fault handler */
u64 rt_host_nanos(void);

/* guest_printf.c */
typedef struct GuestVa {
    PPCState *s;
    int gpr;   /* next general register (3..10) */
    int fpr;   /* next float register (1..8) */
    u32 stack; /* next stack argument */
} GuestVa;
void guest_va_start(GuestVa *va, PPCState *s, int first_gpr);
int guest_vsnprintf(char *out, size_t cap, u32 fmt_addr, GuestVa *va);

/* Convenience for HLE code */
#define GUEST_PTR(addr) ((void *)(g_mem + (u32)(addr)))
#define ARG(n) (s->r[3 + (n)])
#define RET(v) (s->r[3] = (u32)(v))
