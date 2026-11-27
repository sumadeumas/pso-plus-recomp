/* Thread scheduling and interrupt delivery.
 *
 * The SDK's scheduler (run queues, sleep/wakeup, mutexes) is recompiled and
 * keeps running on the guest's own data.  Only the context switch itself is
 * native: every guest OSThread runs on its own host coroutine with its own
 * PPCState, and SelectThread switches coroutines instead of loading a context.
 *
 * Interrupts (alarms, video retrace, disc completion) are delivered at safe
 * points: whenever a thread enables interrupts, and while the system idles.
 */
#include "runtime.h"
#include "prof.h"

#include <stdio.h>
#include <stdlib.h>

/* OSThread / OSContext field offsets */
#define CTX_GPR 0x000
#define CTX_LR 0x084
#define CTX_SRR0 0x198
#define CTX_SRR1 0x19C
#define THR_STATE 0x2C8
#define THR_PRIORITY 0x2D0
#define THR_QUEUE 0x2DC
#define THR_LINK_NEXT 0x2E0
#define THR_LINK_PREV 0x2E4

#define LOW_CURRENT_CONTEXT_PHYS 0x800000C0u
#define LOW_CURRENT_CONTEXT 0x800000D4u
#define LOW_CURRENT_THREAD 0x800000E4u
#define LOW_SYSTEM_TIME 0x800030D8u

#define MSR_EE 0x8000u
#define BOUND_MAGIC 0xC0DE0000u /* written to context.srr0 once a coroutine owns the thread */

typedef struct ThreadRec {
    u32 thread; /* guest OSThread* */
    u32 pc;
    RtCoro *coro;
    PPCState *state;
} ThreadRec;

#define MAX_THREADS 64
static ThreadRec g_threads[MAX_THREADS];
static ThreadRec *g_running;
PPCState *g_cur_cpu = &g_cpu;

static ThreadRec *find_rec(u32 thread) {
    int i;
    for (i = 0; i < MAX_THREADS; i++)
        if (g_threads[i].thread == thread) return &g_threads[i];
    return NULL;
}

static ThreadRec *new_rec(u32 thread) {
    ThreadRec *r = find_rec(0);
    if (!r) rt_fatal(g_cur_cpu, "too many guest threads");
    r->thread = thread;
    return r;
}

/* Diagnostics: where every guest thread currently is. */
void rt_dump_threads(void) {
    int i;
    for (i = 0; i < MAX_THREADS; i++) {
        ThreadRec *r = &g_threads[i];
        if (!r->thread || !r->state) continue;
        fprintf(stderr, "    thread %08X state %u prio %u%s: in %s, called from %s\n", r->thread, RD16(r->thread + THR_STATE),
                RD32(r->thread + THR_PRIORITY), r == g_running ? " (running)" : "", rt_func_name(r->state->pc),
                rt_func_name(r->state->lr));
        {
            u32 sp = r->state->r[1];
            int k;
            for (k = 0; k < 10 && sp >= 0x80000000u && sp < 0x81800000u; k++) {
                u32 next = RD32(sp), ra = RD32(sp + 4);
                if (k) fprintf(stderr, "        %08X %s\n", ra, rt_func_name(ra));
                sp = next;
            }
        }
    }
}

static void thread_entry(void *arg) {
    ThreadRec *r = (ThreadRec *)arg;
    PPCState *st = r->state;
    ppc_call(st, r->pc);
    SYM_OSExitThread(st); /* r3 = return value of the thread function */
    rt_fatal(st, "exited thread %08X was resumed", r->thread);
}

/* Bind the calling coroutine to the guest thread it is running as. */
static ThreadRec *bind_current(PPCState *s, u32 thread) {
    ThreadRec *r = find_rec(thread);
    if (!r) {
        r = new_rec(thread);
        r->coro = rt_coro_current();
        r->state = s;
        WR32(thread + CTX_SRR0, BOUND_MAGIC);
    }
    return r;
}

static ThreadRec *prepare_next(PPCState *s, u32 thread) {
    ThreadRec *r = find_rec(thread);
    u32 srr0 = RD32(thread + CTX_SRR0);
    PPCState *st;
    if (r && srr0 == BOUND_MAGIC) return r;
    /* Freshly created (or re-created) thread: start it from its context. */
    if (r) {
        if (r == g_running) rt_fatal(s, "running thread %08X was re-created", thread);
        rt_coro_destroy(r->coro);
        free(r->state);
    } else {
        r = new_rec(thread);
    }
    st = (PPCState *)calloc(1, sizeof *st);
    memcpy(st->spr, s->spr, sizeof st->spr);
    st->fpscr = s->fpscr;
    st->r[1] = RD32(thread + CTX_GPR + 4 * 1);
    st->r[2] = RD32(thread + CTX_GPR + 4 * 2);
    st->r[3] = RD32(thread + CTX_GPR + 4 * 3);
    st->r[13] = RD32(thread + CTX_GPR + 4 * 13);
    st->lr = RD32(thread + CTX_LR);
    st->msr = RD32(thread + CTX_SRR1);
    r->pc = srr0;
    r->state = st;
    r->coro = rt_coro_create(thread_entry, r);
    WR32(thread + CTX_SRR0, BOUND_MAGIC);
    return r;
}

static void set_current_context(u32 ctx) {
    WR32(LOW_CURRENT_CONTEXT, ctx);
    WR32(LOW_CURRENT_CONTEXT_PHYS, ctx & 0x3FFFFFFFu);
}

/* static OSThread *SelectThread(int yield) */
HLE_FUNC(SelectThread) {
    u32 yield = ARG(0);
    u32 cur, bits, prio, queue, next, n;
    ThreadRec *rec;

    if ((s32)RD32(ADDR_Reschedule) > 0) { RET(0); return; }
    cur = RD32(LOW_CURRENT_THREAD);
    if (RD32(LOW_CURRENT_CONTEXT) != cur) { RET(0); return; } /* inside an interrupt handler */

    if (cur) {
        bind_current(s, cur);
        if (RD16(cur + THR_STATE) == 2) { /* running */
            u32 tp = RD32(cur + THR_PRIORITY), q;
            if (!yield && tp <= ppc_cntlzw(RD32(ADDR_RunQueueBits))) { RET(0); return; }
            /* SetRun(cur) */
            WR16(cur + THR_STATE, 1);
            q = ADDR_RunQueue + tp * 8;
            n = RD32(q + 4);
            if (n) WR32(n + THR_LINK_NEXT, cur); else WR32(q, cur);
            WR32(cur + THR_LINK_PREV, n);
            WR32(cur + THR_LINK_NEXT, 0);
            WR32(q + 4, cur);
            WR32(cur + THR_QUEUE, q);
            WR32(ADDR_RunQueueBits, RD32(ADDR_RunQueueBits) | (1u << (31 - tp)));
            WR32(ADDR_RunQueueHint, 1);
        }
    }

    WR32(LOW_CURRENT_THREAD, 0);
    if (RD32(ADDR_RunQueueBits) == 0) {
        /* Nothing runnable: idle until an interrupt wakes a thread. */
        set_current_context(ADDR_IdleContext);
        for (;;) {
            s->msr |= MSR_EE;
            rt_poll(s);
            if (RD32(ADDR_RunQueueBits) != 0) break;
            rt_idle_sleep();
        }
        s->msr &= ~MSR_EE;
    }

    WR32(ADDR_RunQueueHint, 0);
    bits = RD32(ADDR_RunQueueBits);
    prio = ppc_cntlzw(bits);
    queue = ADDR_RunQueue + prio * 8;
    next = RD32(queue);
    n = RD32(next + THR_LINK_NEXT);
    if (n) WR32(n + THR_LINK_PREV, 0); else WR32(queue + 4, 0);
    WR32(queue, n);
    if (!n) WR32(ADDR_RunQueueBits, bits & ~(1u << (31 - prio)));
    WR32(next + THR_QUEUE, 0);
    WR16(next + THR_STATE, 2);

    WR32(LOW_CURRENT_THREAD, next);
    set_current_context(next);

    rec = prepare_next(s, next);
    if (rec->coro != rt_coro_current()) {
        g_running = rec;
        g_cur_cpu = rec->state;
        rt_coro_switch(rec->coro);
        /* ...resumed: some other thread selected us again. */
    } else {
        g_running = rec;
    }
    RET(next);
}

/* Contexts are never loaded: the callers that matter (exception epilogues)
 * simply return to the native dispatcher. */
HLE_FUNC(OSLoadContext) { (void)s; }

HLE_FUNC(OSEnableInterrupts) {
    u32 old = (s->msr >> 15) & 1;
    s->msr |= MSR_EE;
    rt_poll(s);
    RET(old);
}

HLE_FUNC(OSRestoreInterrupts) {
    u32 old = (s->msr >> 15) & 1;
    if (ARG(0)) {
        s->msr |= MSR_EE;
        rt_poll(s);
    } else {
        s->msr &= ~MSR_EE;
    }
    RET(old);
}

/* ---- interrupt sources ------------------------------------------------ */
#define VI_PERIOD_TICKS ((u64)(RT_TIMER_CLOCK * 1001ull / 60000ull)) /* 59.94 Hz */

static u64 g_next_vi;
u32 g_vi_retrace_count;
u32 g_vi_pre_cb, g_vi_post_cb;
u32 g_vi_queue;      /* guest OSThreadQueue for VIWaitForRetrace */
u32 g_irq_stack_top; /* guest stack used while no thread is current */

#define MAX_DEFERRED 64
static struct { u32 fn, a0, a1; } g_deferred[MAX_DEFERRED];
static int g_deferred_head, g_deferred_count;

/* Queue fn(a0, a1) to run in interrupt context at the next safe point. */
void rt_defer_call(u32 fn, u32 a0, u32 a1) {
    int i;
    if (g_deferred_count == MAX_DEFERRED) rt_fatal(g_cur_cpu, "deferred call queue overflow");
    i = (g_deferred_head + g_deferred_count++) % MAX_DEFERRED;
    g_irq_pending = 1;
    g_deferred[i].fn = fn;
    g_deferred[i].a0 = a0;
    g_deferred[i].a1 = a1;
}

int rt_audio_due(u64 now);
u64 rt_audio_next(void);
void rt_audio_poll(PPCState *s, u64 now);

static s64 system_time(void) { return (s64)(rt_ticks() + RD64(LOW_SYSTEM_TIME)); }

static int alarm_due(void) {
    u32 head = RD32(ADDR_AlarmQueue);
    return head && system_time() >= (s64)RD64(head + 8);
}

volatile int g_irq_pending;

void rt_poll(PPCState *s) {
    PPCState saved;
    u64 now;
    int guard;

    if (!g_vi_queue) return;
    {   /* PSO_STATS: report stretches where no interrupt could be delivered */
        static u64 last_ok;
        static int on = -1;
        u64 t = rt_host_nanos();
        if (on < 0) on = getenv("PSO_STATS") != NULL;
        static u32 blocked_pc, blocked_lr, blocked_n;
        if (!(s->msr & MSR_EE)) { blocked_pc = s->pc; blocked_lr = s->lr; blocked_n++; return; }
        if (on && last_ok && t - last_ok > 100000000ull)
            fprintf(stderr, "[irq] none deliverable for %d ms, until %s (called from %s)\n", (int)((t - last_ok) / 1000000),
                    rt_func_name(s->pc), rt_func_name(s->lr));
        if (on && last_ok && t - last_ok > 100000000ull)
            fprintf(stderr, "[irq]   %u attempts with interrupts off, last in %s (called from %s)\n", blocked_n,
                    rt_func_name(blocked_pc), rt_func_name(blocked_lr));
        blocked_n = 0;
        last_ok = t;
    }
    g_irq_pending = 0;
    now = rt_ticks();
    if (now < g_next_vi && !g_deferred_count && !rt_audio_due(now) && !alarm_due()) return;

    saved = *s;
    s->msr &= ~MSR_EE;
    s->r[1] = RD32(LOW_CURRENT_THREAD) ? s->r[1] - 0x100 : g_irq_stack_top;
    WR32(s->r[1], saved.r[1]);

    if (now >= g_next_vi) {
        g_next_vi += VI_PERIOD_TICKS;
        if (g_next_vi <= now) g_next_vi = now + VI_PERIOD_TICKS; /* fell behind: resync */
        g_vi_retrace_count++;
        if (g_vi_pre_cb) { s->r[3] = g_vi_retrace_count; ppc_call(s, g_vi_pre_cb); }
        if (g_vi_post_cb) { s->r[3] = g_vi_retrace_count; ppc_call(s, g_vi_post_cb); }
        s->r[3] = g_vi_queue;
        SYM_OSWakeupThread(s);
        { extern void rt_net_poll(void); rt_net_poll(); }
    }
    rt_audio_poll(s, now);
    while (g_deferred_count) {
        int i = g_deferred_head;
        g_deferred_head = (g_deferred_head + 1) % MAX_DEFERRED;
        g_deferred_count--;
        s->r[3] = g_deferred[i].a0;
        s->r[4] = g_deferred[i].a1;
        ppc_call(s, g_deferred[i].fn);
    }
    for (guard = 0; guard < 64 && alarm_due(); guard++) {
        s->r[3] = 8; /* __OS_EXCEPTION_DECREMENTER */
        s->r[4] = RD32(LOW_CURRENT_CONTEXT);
        SYM_DecrementerExceptionCallback(s);
    }
    *s = saved;
}

void rt_idle_sleep(void) {
    u64 now = rt_ticks(), until = g_next_vi;
    u32 head = RD32(ADDR_AlarmQueue);
    if (g_deferred_count) return;
    if (rt_audio_next() < until) until = rt_audio_next();
    if (head) {
        s64 fire = (s64)RD64(head + 8) - (s64)RD64(LOW_SYSTEM_TIME);
        if (fire < (s64)until) until = fire < 0 ? 0 : (u64)fire;
    }
    if (until > now) {
        PF_BEGIN();
        rt_host_sleep_nanos((u64)((double)(until - now) * (1e9 / RT_TIMER_CLOCK)));
        PF_END(PF_IDLE);
    }
}

static u32 g_guest_next, g_guest_end;

/* Small allocations of runtime-owned guest memory (never freed). */
u32 rt_guest_alloc(u32 size) {
    u32 a = g_guest_next;
    g_guest_next += (size + 31) & ~31u;
    if (g_guest_next > g_guest_end) rt_fatal(g_cur_cpu, "runtime guest area exhausted");
    memset(GUEST_PTR(a), 0, size);
    return a;
}

void rt_sched_init(u32 guest_area, u32 guest_area_size) {
    g_guest_next = guest_area + 0x20;
    g_guest_end = guest_area + guest_area_size - 0x10000; /* top 64 KiB: interrupt stack */
    g_vi_queue = guest_area; /* OSThreadQueue { head, tail } */
    WR32(g_vi_queue, 0);
    WR32(g_vi_queue + 4, 0);
    g_irq_stack_top = (guest_area + guest_area_size - 0x40) & ~15u;
    g_next_vi = rt_ticks() + VI_PERIOD_TICKS;
    rt_start_irq_timer();
}
