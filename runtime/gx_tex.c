/* GameCube texture formats -> RGBA8. */
#include "gx.h"

#include <stdlib.h>

enum { TF_I4 = 0, TF_I8 = 1, TF_IA4 = 2, TF_IA8 = 3, TF_RGB565 = 4, TF_RGB5A3 = 5, TF_RGBA8 = 6,
       TF_C4 = 8, TF_C8 = 9, TF_C14X2 = 10, TF_CMPR = 14 };

static void block_dims(int fmt, int *bw, int *bh, int *bytes) {
    switch (fmt) {
    case TF_I4: case TF_C4: *bw = 8; *bh = 8; *bytes = 32; break;
    case TF_I8: case TF_IA4: case TF_C8: *bw = 8; *bh = 4; *bytes = 32; break;
    case TF_RGBA8: *bw = 4; *bh = 4; *bytes = 64; break;
    case TF_CMPR: *bw = 8; *bh = 8; *bytes = 32; break;
    default: *bw = 4; *bh = 4; *bytes = 32; break; /* IA8, RGB565, RGB5A3, C14X2 */
    }
}

u32 gx_texture_bytes(int w, int h, int fmt) {
    int bw, bh, bytes;
    block_dims(fmt, &bw, &bh, &bytes);
    return (u32)(((w + bw - 1) / bw) * ((h + bh - 1) / bh) * bytes);
}

static u32 rgba(u32 r, u32 g, u32 b, u32 a) { return r | (g << 8) | (b << 16) | (a << 24); }
static u32 px565(u32 v) {
    u32 r = (v >> 11) & 31, g = (v >> 5) & 63, b = v & 31;
    return rgba((r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2), 255);
}
static u32 px5a3(u32 v) {
    if (v & 0x8000) {
        u32 r = (v >> 10) & 31, g = (v >> 5) & 31, b = v & 31;
        return rgba((r << 3) | (r >> 2), (g << 3) | (g >> 2), (b << 3) | (b >> 2), 255);
    } else {
        u32 a = (v >> 12) & 7, r = (v >> 8) & 15, g = (v >> 4) & 15, b = v & 15;
        return rgba(r * 17, g * 17, b * 17, (a << 5) | (a << 2) | (a >> 1));
    }
}
static u32 pxia8(u32 v) {
    u32 a = v >> 8, i = v & 255;
    return rgba(i, i, i, a);
}
static u32 tlut_px(const GxTexBind *t, u32 idx) {
    u32 v;
    if (!t->tlut) return rgba(idx, idx, idx, 255);
    if (idx >= t->tlut_n) return 0;
    v = (u32)(t->tlut[idx * 2] << 8) | t->tlut[idx * 2 + 1];
    switch (t->tlut_fmt) {
    case 0: return pxia8(v);
    case 1: return px565(v);
    default: return px5a3(v);
    }
}

u8 *gx_decode_texture(const GxTexBind *t) {
    int w = t->w, h = t->h, bw, bh, bytes, bx, by, x, y;
    u32 *out, src = t->image;
    block_dims(t->fmt, &bw, &bh, &bytes);
    out = (u32 *)calloc((size_t)w * h, 4);
#define PUT(px, py, v) do { int X = (px), Y = (py); if (X < w && Y < h) out[Y * w + X] = (v); } while (0)
    for (by = 0; by < h; by += bh) {
        for (bx = 0; bx < w; bx += bw, src += (u32)bytes) {
            switch (t->fmt) {
            case TF_I4:
                for (y = 0; y < 8; y++) for (x = 0; x < 8; x++) {
                    u32 i = (RD8(src + y * 4 + x / 2) >> ((x & 1) ? 0 : 4)) & 15;
                    i *= 17;
                    PUT(bx + x, by + y, rgba(i, i, i, i));
                }
                break;
            case TF_C4:
                for (y = 0; y < 8; y++) for (x = 0; x < 8; x++)
                    PUT(bx + x, by + y, tlut_px(t, (RD8(src + y * 4 + x / 2) >> ((x & 1) ? 0 : 4)) & 15));
                break;
            case TF_I8:
                for (y = 0; y < 4; y++) for (x = 0; x < 8; x++) {
                    u32 i = RD8(src + y * 8 + x);
                    PUT(bx + x, by + y, rgba(i, i, i, i));
                }
                break;
            case TF_C8:
                for (y = 0; y < 4; y++) for (x = 0; x < 8; x++)
                    PUT(bx + x, by + y, tlut_px(t, RD8(src + y * 8 + x)));
                break;
            case TF_IA4:
                for (y = 0; y < 4; y++) for (x = 0; x < 8; x++) {
                    u32 v = RD8(src + y * 8 + x), i = (v & 15) * 17, a = (v >> 4) * 17;
                    PUT(bx + x, by + y, rgba(i, i, i, a));
                }
                break;
            case TF_IA8:
                for (y = 0; y < 4; y++) for (x = 0; x < 4; x++)
                    PUT(bx + x, by + y, pxia8(RD16(src + (y * 4 + x) * 2)));
                break;
            case TF_RGB565:
                for (y = 0; y < 4; y++) for (x = 0; x < 4; x++)
                    PUT(bx + x, by + y, px565(RD16(src + (y * 4 + x) * 2)));
                break;
            case TF_RGB5A3:
                for (y = 0; y < 4; y++) for (x = 0; x < 4; x++)
                    PUT(bx + x, by + y, px5a3(RD16(src + (y * 4 + x) * 2)));
                break;
            case TF_C14X2:
                for (y = 0; y < 4; y++) for (x = 0; x < 4; x++)
                    PUT(bx + x, by + y, tlut_px(t, RD16(src + (y * 4 + x) * 2) & 0x3FFF));
                break;
            case TF_RGBA8:
                for (y = 0; y < 4; y++) for (x = 0; x < 4; x++) {
                    u32 o = (u32)(y * 4 + x) * 2;
                    PUT(bx + x, by + y, rgba(RD8(src + o + 1), RD8(src + 32 + o), RD8(src + 32 + o + 1), RD8(src + o)));
                }
                break;
            case TF_CMPR: {
                int sb;
                for (sb = 0; sb < 4; sb++) {
                    u32 p = src + (u32)sb * 8, c0 = RD16(p), c1 = RD16(p + 2), col[4];
                    int ox = bx + (sb & 1) * 4, oy = by + (sb >> 1) * 4, k;
                    u32 r0 = (c0 >> 11) & 31, g0 = (c0 >> 5) & 63, b0 = c0 & 31;
                    u32 r1 = (c1 >> 11) & 31, g1 = (c1 >> 5) & 63, b1 = c1 & 31;
                    r0 = (r0 << 3) | (r0 >> 2); g0 = (g0 << 2) | (g0 >> 4); b0 = (b0 << 3) | (b0 >> 2);
                    r1 = (r1 << 3) | (r1 >> 2); g1 = (g1 << 2) | (g1 >> 4); b1 = (b1 << 3) | (b1 >> 2);
                    col[0] = rgba(r0, g0, b0, 255);
                    col[1] = rgba(r1, g1, b1, 255);
                    if (c0 > c1) {
                        col[2] = rgba((2 * r0 + r1) / 3, (2 * g0 + g1) / 3, (2 * b0 + b1) / 3, 255);
                        col[3] = rgba((r0 + 2 * r1) / 3, (g0 + 2 * g1) / 3, (b0 + 2 * b1) / 3, 255);
                    } else {
                        col[2] = rgba((r0 + r1) / 2, (g0 + g1) / 2, (b0 + b1) / 2, 255);
                        col[3] = rgba((r0 + r1) / 2, (g0 + g1) / 2, (b0 + b1) / 2, 0);
                    }
                    for (k = 0; k < 16; k++) {
                        u32 bits = RD8(p + 4 + (u32)(k >> 2));
                        PUT(ox + (k & 3), oy + (k >> 2), col[(bits >> (6 - 2 * (k & 3))) & 3]);
                    }
                }
                break;
            }
            default:
                free(out);
                return NULL;
            }
        }
    }
#undef PUT
    return (u8 *)out;
}
