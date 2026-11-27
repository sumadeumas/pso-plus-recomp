/* printf-style formatting driven by PowerPC EABI varargs in guest state. */
#include "runtime.h"

#include <stdio.h>

void guest_va_start(GuestVa *va, PPCState *s, int first_gpr) {
    va->s = s;
    va->gpr = first_gpr;
    va->fpr = 1;
    va->stack = s->r[1] + 8;
}

static u32 va_u32(GuestVa *va) {
    u32 v;
    if (va->gpr <= 10) return va->s->r[va->gpr++];
    v = RD32(va->stack);
    va->stack += 4;
    return v;
}

static u64 va_u64(GuestVa *va) {
    u64 v;
    if (va->gpr <= 10 && !(va->gpr & 1)) va->gpr++; /* pairs start on odd registers */
    if (va->gpr <= 9) {
        v = ((u64)va->s->r[va->gpr] << 32) | va->s->r[va->gpr + 1];
        va->gpr += 2;
        return v;
    }
    va->gpr = 11;
    va->stack = (va->stack + 7) & ~7u;
    v = RD64(va->stack);
    va->stack += 8;
    return v;
}

static double va_f64(GuestVa *va) {
    PPCReg r;
    if (va->fpr <= 8) return va->s->f[va->fpr++].d;
    va->stack = (va->stack + 7) & ~7u;
    r.u = RD64(va->stack);
    va->stack += 8;
    return r.d;
}

int guest_vsnprintf(char *out, size_t cap, u32 fmt_addr, GuestVa *va) {
    const char *f = (const char *)(g_mem + fmt_addr);
    size_t n = 0;
    char spec[32], tmp[512];
#define PUT(c) do { if (n + 1 < cap) out[n] = (c); n++; } while (0)
    while (*f) {
        size_t k = 0;
        int is_ll = 0;
        const char *t;
        if (*f != '%') { PUT(*f++); continue; }
        spec[k++] = *f++;
        while (*f && strchr("-+ #0", *f) && k < 20) spec[k++] = *f++;
        if (*f == '*') { k += (size_t)snprintf(spec + k, 12, "%d", (int)va_u32(va)); f++; }
        else while (*f >= '0' && *f <= '9' && k < 20) spec[k++] = *f++;
        if (*f == '.') {
            spec[k++] = *f++;
            if (*f == '*') { k += (size_t)snprintf(spec + k, 12, "%d", (int)va_u32(va)); f++; }
            else while (*f >= '0' && *f <= '9' && k < 28) spec[k++] = *f++;
        }
        while (*f == 'h' || *f == 'l' || *f == 'L') {
            if (f[0] == 'l' && f[1] == 'l') is_ll = 1;
            if (*f == 'L') is_ll = 1;
            f++;
        }
        tmp[0] = 0;
        switch (*f) {
        case 'd': case 'i': case 'u': case 'x': case 'X': case 'o':
            if (is_ll) {
                spec[k++] = 'l'; spec[k++] = 'l'; spec[k++] = *f; spec[k] = 0;
                snprintf(tmp, sizeof tmp, spec, (unsigned long long)va_u64(va));
            } else {
                spec[k++] = *f; spec[k] = 0;
                snprintf(tmp, sizeof tmp, spec, va_u32(va));
            }
            break;
        case 'c':
            spec[k++] = 'c'; spec[k] = 0;
            snprintf(tmp, sizeof tmp, spec, (int)va_u32(va));
            break;
        case 'p':
            snprintf(tmp, sizeof tmp, "%08X", va_u32(va));
            break;
        case 'f': case 'F': case 'e': case 'E': case 'g': case 'G':
            spec[k++] = *f; spec[k] = 0;
            snprintf(tmp, sizeof tmp, spec, va_f64(va));
            break;
        case 's': {
            u32 a = va_u32(va);
            spec[k++] = 's'; spec[k] = 0;
            snprintf(tmp, sizeof tmp, spec, a ? (const char *)(g_mem + a) : "(null)");
            break;
        }
        case '%':
            tmp[0] = '%'; tmp[1] = 0;
            break;
        case 0:
            goto done;
        default:
            tmp[0] = '%'; tmp[1] = *f; tmp[2] = 0;
            break;
        }
        f++;
        for (t = tmp; *t; t++) PUT(*t);
    }
done:
    if (cap) out[n < cap ? n : cap - 1] = 0;
    return (int)n;
#undef PUT
}
