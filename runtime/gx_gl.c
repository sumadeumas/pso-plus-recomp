/* GL backend: TEV configuration -> fragment shader, texture cache, draws. */
#include "gx.h"
#include "gl_api.h"
#include "prof.h"

#include <stdio.h>
#include <stdlib.h>

int g_frame; /* frames presented */
extern u64 g_audio_max_gap_ns;
/* statistics (PSO_STATS) */
static int g_stat_draws, g_stat_verts, g_stat_binds, g_stat_uploads;

/* ---- where the time goes: see prof.h ----------------------------------------- */
PfSlot g_pf[PF_N];
PfSlot g_pf_light;
static u32 g_pf_verts;

/* One line of totals since the last call (count/milliseconds per section, and the share of the
 * elapsed time left over for the game's own code); the counters start again. */
static void gxgl_flush_report(char *out, size_t cap);
void gxgl_profile(char *out, size_t cap) {
    static const char *const NAME[PF_N] = { "prim", "verts", "decode", "draw", "prog", "bind", "upload", "defer", "batch", "submit",
                                            "hud", "swap", "copy", "idle", "audio", "wait", "ridle", "vwait" };
    static u64 last_ticks, last_ns;
    static u64 prev_ticks[PF_N]; /* the counters only grow (hitch.c reads them per frame): report the difference */
    static u32 prev_n[PF_N];
    u64 ticks = pf_now(), ns = rt_host_nanos(), d[PF_N];
    u32 dn[PF_N];
    double per_ms = last_ns && ns > last_ns ? (double)(ticks - last_ticks) / ((double)(ns - last_ns) / 1e6) : 1e6;
    double elapsed_ms = last_ns ? (double)(ns - last_ns) / 1e6 : 0, top;
    size_t used;
    int i;
    last_ticks = ticks;
    last_ns = ns;
    for (i = 0; i < PF_N; i++) {
        u64 t = g_pf_ticks(i);
        u32 n = g_pf_n(i);
        d[i] = t - prev_ticks[i];
        dn[i] = n - prev_n[i];
        prev_ticks[i] = t;
        prev_n[i] = n;
    }
    /* With the render thread, hud/swap/copy run there, not on the game thread; the render thread's
     * own share is what it did not spend waiting for work (PF_RIDLE). */
    top = ((double)d[PF_PRIM] + (double)d[PF_IDLE] + (double)d[PF_AUDIO] + (double)d[PF_WAIT] +
           (gxgl_threaded() ? 0.0 : (double)d[PF_HUD] + (double)d[PF_SWAP] + (double)d[PF_COPY])) / per_ms;
    used = (size_t)snprintf(out, cap, "game code %d%%, render busy %d%%, vertex worker %d%%, verts %u, ",
                            elapsed_ms > 0 ? (int)(100.0 - top * 100.0 / elapsed_ms) : 0,
                            elapsed_ms > 0 && gxgl_threaded() ? (int)(100.0 - ((double)d[PF_RIDLE] + (double)d[PF_VWAIT]) / per_ms * 100.0 / elapsed_ms) : 0,
                            elapsed_ms > 0 && gxgl_vjob_on() ? (int)((double)d[PF_VERTS] / per_ms * 100.0 / elapsed_ms) : 0,
                            g_pf_verts);
    g_pf_verts = 0;
    for (i = 0; i < PF_N; i++)
        if (used < cap) used += (size_t)snprintf(out + used, cap - used, "%s %u/%u ", NAME[i], dn[i], (u32)((double)d[i] / per_ms));
    gxgl_flush_report(out + (used < cap ? used : cap - 1), used < cap ? cap - used : 1);
}
static u64 g_stat_hashed;

/* ---- shaders ----------------------------------------------------------- */
typedef struct ShaderKey {
    u8 num_tev;
    GxTevStage tev[16];
    u8 swap[4][4];
    u8 acomp0, aop, acomp1;
    u8 fog; /* GX fog type, 0 = none */
} ShaderKey;

typedef struct Program {
    ShaderKey key;
    GLuint prog;
    GLint u_aref, u_fog, u_fogcolor;
} Program;

#define MAX_PROGRAMS 256
static Program g_programs[MAX_PROGRAMS];
static int g_num_programs;

static const char *VS_SOURCE =
    "attribute vec4 a_pos; attribute vec4 a_c0; attribute vec4 a_c1;\n"
    "attribute vec2 a_tc0; attribute vec2 a_tc1; attribute vec2 a_tc2; attribute vec2 a_tc3; attribute float a_fog;\n"
    "varying vec4 v_c0; varying vec4 v_c1; varying float v_fog;\n"
    "varying vec2 v_tc0; varying vec2 v_tc1; varying vec2 v_tc2; varying vec2 v_tc3;\n"
    "void main() { gl_Position = a_pos; v_c0 = a_c0; v_c1 = a_c1; v_fog = a_fog;\n"
    "  v_tc0 = a_tc0; v_tc1 = a_tc1; v_tc2 = a_tc2; v_tc3 = a_tc3; }\n";

static GLuint compile(GLenum type, const char *src) {
    GLuint sh = glCreateShader(type);
    GLint ok = 0;
#ifdef __PS4__
    static int count;
    if (count < 6) printf("[ps4] compiling shader %d (%d bytes)...\n", count, (int)strlen(src));
#endif
    glShaderSource(sh, 1, &src, NULL);
    glCompileShader(sh);
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048];
        glGetShaderInfoLog(sh, sizeof log, NULL, log);
        rt_fatal(NULL, "shader compile failed:\n%s\n--- source ---\n%s", log, src);
    }
#ifdef __PS4__
    if (count++ < 6) printf("[ps4] shader compiled\n");
#endif
    return sh;
}

static const char *alpha_cmp(int comp, const char *ref) {
    static char buf[2][96];
    static int which;
    char *b = buf[which ^= 1];
    switch (comp) {
    case 0: return "false";
    case 1: snprintf(b, 96, "(prev.a < %s)", ref); break;
    case 2: snprintf(b, 96, "(abs(prev.a - %s) < 0.002)", ref); break;
    case 3: snprintf(b, 96, "(prev.a <= %s)", ref); break;
    case 4: snprintf(b, 96, "(prev.a > %s)", ref); break;
    case 5: snprintf(b, 96, "(abs(prev.a - %s) >= 0.002)", ref); break;
    case 6: snprintf(b, 96, "(prev.a >= %s)", ref); break;
    default: return "true";
    }
    return b;
}

static Program *build_program(const ShaderKey *k) {
    static const char *CARG[16] = { "prev.rgb", "prev.aaa", "r0.rgb", "r0.aaa", "r1.rgb", "r1.aaa", "r2.rgb", "r2.aaa",
                                    "texc.rgb", "texc.aaa", "rasc.rgb", "rasc.aaa", "vec3(1.0)", "vec3(0.5)",
                                    "vec3(1.0)", "vec3(0.0)" };
    static const char *AARG[8] = { "prev.a", "r0.a", "r1.a", "r2.a", "texc.a", "rasc.a", "1.0", "0.0" };
    static const char *REG[4] = { "prev", "r0", "r1", "r2" };
    static const char *BIAS[4] = { "", " + 0.5", " - 0.5", "" };
    static const char *SCALE[4] = { "1.0", "2.0", "4.0", "0.5" };
    static const char CH[4] = { 'r', 'g', 'b', 'a' };
    char *src = (char *)malloc(32768), *p = src;
    Program *prog;
    GLuint vs, fs;
    GLint ok = 0;
    int i;

    if (g_num_programs == MAX_PROGRAMS) rt_fatal(NULL, "too many TEV shader variants");
    p += sprintf(p, "#ifdef GL_ES\nprecision mediump float;\n#endif\n"
                    "uniform sampler2D u_tex0, u_tex1, u_tex2, u_tex3, u_tex4, u_tex5, u_tex6, u_tex7;\n"
                    "uniform vec4 u_aref; uniform vec4 u_fog; uniform vec4 u_fogcolor; varying float v_fog;\n"
                    "varying vec4 v_c0; varying vec4 v_c1;\n"
                    "varying vec2 v_tc0; varying vec2 v_tc1; varying vec2 v_tc2; varying vec2 v_tc3;\n"
                    "void main() {\n"
                    "  vec4 prev = vec4(0.0), r0 = vec4(1.0), r1 = vec4(1.0), r2 = vec4(1.0), texc, rasc;\n"
                    "  vec3 nc; float na;\n");
    for (i = 0; i < k->num_tev && i < 16; i++) {
        const GxTevStage *t = &k->tev[i];
        const u8 *ts = k->swap[t->tex_swap & 3], *rs = k->swap[t->ras_swap & 3];
        if (t->map != 0xFF && t->coord != 0xFF)
            p += sprintf(p, "  texc = texture2D(u_tex%d, v_tc%d).%c%c%c%c;\n", t->map & 7,
                         t->coord < GX_OUT_TEXCOORDS ? t->coord : 0, CH[ts[0]], CH[ts[1]], CH[ts[2]], CH[ts[3]]);
        else
            p += sprintf(p, "  texc = vec4(1.0);\n");
        if (t->chan == 0 || t->chan == 2 || t->chan == 4)
            p += sprintf(p, "  rasc = v_c0.%c%c%c%c;\n", CH[rs[0]], CH[rs[1]], CH[rs[2]], CH[rs[3]]);
        else if (t->chan == 1 || t->chan == 3 || t->chan == 5)
            p += sprintf(p, "  rasc = v_c1.%c%c%c%c;\n", CH[rs[0]], CH[rs[1]], CH[rs[2]], CH[rs[3]]);
        else
            p += sprintf(p, "  rasc = vec4(0.0);\n");
        p += sprintf(p, "  nc = (%s %c mix(%s, %s, %s)%s) * %s;\n", CARG[t->cd & 15], t->cop == 1 ? '-' : '+',
                     CARG[t->ca & 15], CARG[t->cb & 15], CARG[t->cc & 15], BIAS[t->cbias & 3], SCALE[t->cscale & 3]);
        p += sprintf(p, "  na = (%s %c mix(%s, %s, %s)%s) * %s;\n", AARG[t->ad & 7], t->aop == 1 ? '-' : '+',
                     AARG[t->aa & 7], AARG[t->ab & 7], AARG[t->ac & 7], BIAS[t->abias & 3], SCALE[t->ascale & 3]);
        if (t->cclamp) p += sprintf(p, "  nc = clamp(nc, 0.0, 1.0);\n");
        if (t->aclamp) p += sprintf(p, "  na = clamp(na, 0.0, 1.0);\n");
        p += sprintf(p, "  %s.rgb = nc; %s.a = na;\n", REG[t->cout & 3], REG[t->aout & 3]);
    }
    if (!(k->acomp0 == 7 && k->acomp1 == 7)) {
        const char *a = alpha_cmp(k->acomp0, "u_aref.x"), *b = alpha_cmp(k->acomp1, "u_aref.y");
        static const char *OP[4] = { "&&", "||", "!=", "==" };
        p += sprintf(p, "  if (!(%s %s %s)) discard;\n", a, OP[k->aop & 3], b);
    }
    if (k->fog) {
        /* u_fog = (start, 1 / (end - start)).  Linear, exponential and reverse-exponential curves as GX defines them. */
        static const char *CURVE[8] = { "f", "f", "f", "f", "1.0 - exp2(-8.0 * f)", "1.0 - exp2(-8.0 * f * f)",
                                        "exp2(-8.0 * (1.0 - f))", "exp2(-8.0 * (1.0 - f) * (1.0 - f))" };
        p += sprintf(p, "  { float f = clamp((v_fog - u_fog.x) * u_fog.y, 0.0, 1.0); f = %s;\n"
                        "    prev.rgb = mix(prev.rgb, u_fogcolor.rgb, clamp(f, 0.0, 1.0)); }\n", CURVE[k->fog & 7]);
    }
    p += sprintf(p, "  gl_FragColor = prev;\n}\n");

    prog = &g_programs[g_num_programs++];
    prog->key = *k;
    vs = compile(GL_VERTEX_SHADER, VS_SOURCE);
    fs = compile(GL_FRAGMENT_SHADER, src);
    prog->prog = glCreateProgram();
    glAttachShader(prog->prog, vs);
    glAttachShader(prog->prog, fs);
    glBindAttribLocation(prog->prog, 0, "a_pos");
    glBindAttribLocation(prog->prog, 1, "a_c0");
    glBindAttribLocation(prog->prog, 2, "a_c1");
    glBindAttribLocation(prog->prog, 3, "a_tc0");
    glBindAttribLocation(prog->prog, 4, "a_tc1");
    glBindAttribLocation(prog->prog, 5, "a_tc2");
    glBindAttribLocation(prog->prog, 6, "a_tc3");
    glBindAttribLocation(prog->prog, 7, "a_fog");
    glLinkProgram(prog->prog);
    glGetProgramiv(prog->prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[2048];
        glGetProgramInfoLog(prog->prog, sizeof log, NULL, log);
        rt_fatal(NULL, "shader link failed:\n%s\n--- source ---\n%s", log, src);
    }
    glUseProgram(prog->prog);
    for (i = 0; i < 8; i++) {
        char name[16];
        sprintf(name, "u_tex%d", i);
        glUniform1i(glGetUniformLocation(prog->prog, name), i);
    }
    prog->u_aref = glGetUniformLocation(prog->prog, "u_aref");
    prog->u_fog = glGetUniformLocation(prog->prog, "u_fog");
    prog->u_fogcolor = glGetUniformLocation(prog->prog, "u_fogcolor");
    free(src);
    return prog;
}

/* Building a shader takes tens of milliseconds on the PS4 (hundreds for a burst when a new area
 * loads).  Every variant the game has needed is recorded in <save>/shaders.bin and built during
 * start-up on later runs, so the stutter happens once per variant, ever. */
#define SHADER_LIST_MAGIC (0x50534F31u ^ (u32)sizeof(ShaderKey))
static void shader_list_path(char *out, size_t cap) { snprintf(out, cap, "%s/shaders.bin", g_save_dir ? g_save_dir : "."); }

static void shader_list_add(const ShaderKey *k) {
    char path[512];
    FILE *f;
    long size;
    u32 magic = SHADER_LIST_MAGIC;
    shader_list_path(path, sizeof path);
    f = fopen(path, "ab");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    if (size == 0) fwrite(&magic, sizeof magic, 1, f);
    fwrite(k, sizeof *k, 1, f);
    fclose(f);
}

static void shader_list_prebuild(void) {
    char path[512];
    ShaderKey k;
    FILE *f;
    u32 magic = 0;
    int n = 0, i;
    u64 t0 = rt_host_nanos();
    shader_list_path(path, sizeof path);
    f = fopen(path, "rb");
    if (!f) return;
    if (fread(&magic, sizeof magic, 1, f) != 1 || magic != SHADER_LIST_MAGIC) { /* written by another build */
        fclose(f);
        remove(path);
        return;
    }
    while (fread(&k, sizeof k, 1, f) == 1 && g_num_programs < MAX_PROGRAMS - 16) {
        for (i = 0; i < g_num_programs; i++)
            if (!memcmp(&g_programs[i].key, &k, sizeof k)) break;
        if (i == g_num_programs) { build_program(&k); n++; }
    }
    fclose(f);
    printf("[gl] %d shaders built ahead of time in %d ms\n", n, (int)((rt_host_nanos() - t0) / 1000000));
}

static Program *get_program_impl(const GxState *st);
static Program *get_program(const GxState *st) {
    Program *p;
    PF_BEGIN();
    p = get_program_impl(st);
    PF_END(PF_PROG);
    return p;
}
static Program *get_program_impl(const GxState *st) {
    /* Fast path: the same TEV setup as the previous draw (the usual case), checked on the state itself. */
    static Program *fast;
    static GxTevStage f_tev[16];
    static u8 f_swap[4][4], f_n, f_ac0, f_aop, f_ac1, f_fog;
    ShaderKey k;
    int i, n = st->num_tev ? st->num_tev : 1;
    u8 fog = 0;
    if (n > 16) n = 16;
    if (st->fog_type && st->fog_end > st->fog_start) {
        fog = (u8)(st->fog_type & 7);
        if (fog < 2) fog = 2;
    }
    if (fast && f_n == n && f_ac0 == st->acomp0 && f_aop == st->aop && f_ac1 == st->acomp1 && f_fog == fog &&
        !memcmp(f_tev, st->tev, sizeof(GxTevStage) * (size_t)n) && !memcmp(f_swap, st->swap, sizeof f_swap))
        return fast;
    memset(&k, 0, sizeof k);
    k.num_tev = st->num_tev ? st->num_tev : 1;
    for (i = 0; i < k.num_tev && i < 16; i++) k.tev[i] = st->tev[i];
    memcpy(k.swap, st->swap, sizeof k.swap);
    k.acomp0 = st->acomp0; k.aop = st->aop; k.acomp1 = st->acomp1;
    if (st->fog_type && st->fog_end > st->fog_start) {
        k.fog = (u8)(st->fog_type & 7);
        if (k.fog < 2) k.fog = 2; /* unknown curve: linear */
    }
    {
        Program *found = NULL;
        for (i = 0; i < g_num_programs && !found; i++)
            if (!memcmp(&g_programs[i].key, &k, sizeof k)) found = &g_programs[i];
        if (!found) {
            found = build_program(&k);
            shader_list_add(&k);
        }
        fast = found;
        f_n = (u8)n; f_ac0 = (u8)st->acomp0; f_aop = (u8)st->aop; f_ac1 = (u8)st->acomp1; f_fog = fog;
        memcpy(f_tev, st->tev, sizeof(GxTevStage) * (size_t)n);
        memcpy(f_swap, st->swap, sizeof f_swap);
        return found;
    }
}

/* ---- textures ---------------------------------------------------------- */
typedef struct TexEntry {
    u32 image, hash;
    u8 tlut_name;
    u16 w, h;
    u8 fmt, tlut_fmt, is_copy;
    u32 gen;
    int checked_frame;
    int params; /* sampling parameters last set on the GL texture (0 = none yet) */
    int cw, ch; /* size of a framebuffer copy */
    u8 samp;    /* wrap and filter modes this entry was made for */
    GLuint tex;
} TexEntry;

#define MAX_TEXTURES 2048
static TexEntry g_textures[MAX_TEXTURES];
static u32 g_tex_table_gen = 1, g_tex_slot_gen; /* bumped whenever entries are added or moved */
static int g_num_textures;

static u32 g_tex_gen = 1; /* bumped by GXInvalidateTexAll / GXLoadTlut */

static u32 hash_bytes(u32 h, u32 addr, u32 len, int full) {
    u32 step = (!full && len > 0x8000) ? len / 1024 : 1, i;
    const u8 *p = (const u8 *)GUEST_PTR(addr);
    for (i = 0; i < len; i += step) h = (h ^ p[i]) * 16777619u;
    g_stat_hashed += len / step;
    return h;
}

/* Small textures (font atlases the game redraws in place) are hashed in
 * full on every bind; large ones are sampled unless the game invalidated. */
static u32 texture_hash(const GxTexBind *t, int full) {
    u32 h = hash_bytes(2166136261u, t->image, gx_texture_bytes(t->w, t->h, t->fmt), full);
    if (t->tlut) {
        u32 i;
        for (i = 0; i < (u32)t->tlut_n * 2; i++) h = (h ^ t->tlut[i]) * 16777619u;
    }
    return h;
}

/* Change detection, run for every texture in use once per frame: the same coverage as texture_hash
 * but eight bytes at a time (the byte-wise loop cost about 15 ms per frame on the PS4).  Its value is
 * only compared with itself; texture_hash stays the texture's identity for dumps and packs. */
static u32 texture_check(const GxTexBind *t, int full) {
    u32 len = gx_texture_bytes(t->w, t->h, t->fmt), i;
    const u8 *p = (const u8 *)GUEST_PTR(t->image);
    u64 h = 0x9E3779B97F4A7C15ull ^ len;
    if (!full && len > 0x8000) {
        u32 step = len / 1024;
        for (i = 0; i < len; i += step) h = (h ^ p[i]) * 0x100000001B3ull;
        g_stat_hashed += len / step;
    } else {
        for (i = 0; i + 8 <= len; i += 8) {
            u64 w;
            memcpy(&w, p + i, 8);
            h = (h ^ w) * 0x9E3779B97F4A7C15ull;
            h ^= h >> 29;
        }
        for (; i < len; i++) h = (h ^ p[i]) * 0x100000001B3ull;
        g_stat_hashed += len;
    }
    if (t->tlut)
        for (i = 0; i < (u32)t->tlut_n * 2; i++) h = (h ^ t->tlut[i]) * 0x100000001B3ull;
    return (u32)(h ^ (h >> 32));
}

static int g_bound_is_copy; /* set by bind_texture */

/* ---- texture dump / replacement ------------------------------------------
 * Every texture is identified by the hash of its pixel data and palette.
 *   PSO_TEXDUMP=1                 writes each texture once to textures/dump/<hash>.tga
 *   psorecomp.cfg texture_pack=D  loads D/<hash>.tga instead of the original, any size
 * Files are uncompressed 32-bit TGA (BGRA, top-left origin on dump; either origin on load). */
static void tga_write(const char *path, const u8 *rgba, int w, int h) {
    u8 hdr[18] = { 0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 32, 0x28 };
    FILE *f = fopen(path, "wb");
    int i;
    if (!f) return;
    hdr[12] = (u8)w; hdr[13] = (u8)(w >> 8); hdr[14] = (u8)h; hdr[15] = (u8)(h >> 8);
    fwrite(hdr, 1, 18, f);
    for (i = 0; i < w * h; i++) {
        u8 px[4];
        px[0] = rgba[i * 4 + 2]; px[1] = rgba[i * 4 + 1]; px[2] = rgba[i * 4]; px[3] = rgba[i * 4 + 3];
        fwrite(px, 1, 4, f);
    }
    fclose(f);
}

static u8 *tga_read(const char *path, int *w, int *h) {
    u8 hdr[18], *out;
    FILE *f = fopen(path, "rb");
    int x, y, bpp;
    if (!f) return NULL;
    if (fread(hdr, 1, 18, f) != 18 || hdr[2] != 2 || (hdr[16] != 32 && hdr[16] != 24)) { fclose(f); return NULL; }
    *w = hdr[12] | (hdr[13] << 8);
    *h = hdr[14] | (hdr[15] << 8);
    bpp = hdr[16] / 8;
    fseek(f, hdr[0], SEEK_CUR);
    out = (u8 *)malloc((size_t)*w * *h * 4);
    for (y = 0; y < *h; y++) {
        int row = (hdr[17] & 0x20) ? y : *h - 1 - y;
        for (x = 0; x < *w; x++) {
            u8 px[4] = { 0, 0, 0, 255 }, *o = out + ((size_t)row * *w + x) * 4;
            if (fread(px, 1, (size_t)bpp, f) != (size_t)bpp) break;
            o[0] = px[2]; o[1] = px[1]; o[2] = px[0]; o[3] = px[3];
        }
    }
    fclose(f);
    return out;
}

#ifdef __PS4__
#define TEXDUMP_ROOT "/data/psorecomp/textures" /* relative paths do not work there */
#else
#define TEXDUMP_ROOT "textures"
#endif

/* Called with freshly decoded pixels; may dump them and may return replacement pixels. */
static u8 *texture_pack_hook(u32 hash, u8 *px, int *w, int *h) {
    static int dump = -1;
    static char pack[256];
    char path[400];
    if (dump < 0) {
        const char *d = rt_config("texture_pack");
        const char *td = rt_config("texdump"); /* psorecomp.cfg texdump=1, or PSO_TEXDUMP=1 */
        dump = getenv("PSO_TEXDUMP") != NULL || (td && atoi(td) != 0);
        if (d) strncpy(pack, d, sizeof pack - 1);
        if (dump) { rt_make_dir(TEXDUMP_ROOT); rt_make_dir(TEXDUMP_ROOT "/dump"); }
    }
    {
        static int texlog = -1;
        if (texlog < 0) {
            const char *v = rt_config("texlog");
            texlog = v && atoi(v) != 0;
        }
        if (texlog) fprintf(stderr, "[tex] %08X %dx%d\n", hash, *w, *h); /* psorecomp.cfg texlog=1 */
    }
    if (dump && px) {
        snprintf(path, sizeof path, TEXDUMP_ROOT "/dump/%08X.tga", hash);
        tga_write(path, px, *w, *h);
    }
    if (pack[0]) {
        int rw, rh;
        u8 *r;
        snprintf(path, sizeof path, "%s/%08X.tga", pack, hash);
        r = tga_read(path, &rw, &rh);
        if (r) {
            free(px);
            *w = rw;
            *h = rh;
            return r;
        }
    }
    /* the textures with button icons (menu hints; the HUD's palette and shortcut row): PlayStation
     * ones from tools/make_ps_buttons.py */
    if (hash == 0xCBE29DD1u || hash == 0xD66C0884u || hash == 0xCA75E765u || hash == 0x3439219Du) {
        const char *b = rt_config("buttons");
#ifdef __PS4__
        int ps = !b || strcmp(b, "gc") != 0;
        static const char *const DIRS[] = { "/data/psorecomp/textures/ps", "/app0/textures/ps" };
#else
        int ps = b && strcmp(b, "ps") == 0;
        static const char *const DIRS[] = { "textures/ps" };
#endif
        size_t i;
        for (i = 0; ps && i < sizeof DIRS / sizeof DIRS[0]; i++) {
            int rw, rh;
            u8 *r;
            snprintf(path, sizeof path, "%s/%08X.tga", DIRS[i], hash);
            if ((r = tga_read(path, &rw, &rh)) == NULL) fprintf(stderr, "[tex] no %s\n", path);
            else {
                fprintf(stderr, "[tex] button icons from %s (%dx%d)\n", path, rw, rh);
                free(px);
                *w = rw;
                *h = rh;
                return r;
            }
        }
    }
    return px;
}

static void batch_flush(void);
static void state_dirty(void);
static int g_cur_unit; /* texture unit gxgl_draw is resolving */
static GLuint bind_texture_impl(const GxTexBind *t);
static GLuint bind_texture(const GxTexBind *t) {
    GLuint r;
    PF_BEGIN();
    r = bind_texture_impl(t);
    PF_END(PF_BIND);
    return r;
}
static GLuint bind_texture_impl(const GxTexBind *t) {
    TexEntry *e = NULL;
    u32 h;
    int i;
    u8 samp = (u8)((t->wrap_s & 3) | (t->wrap_t & 3) << 2 | (t->min_filt == 0 || t->min_filt == 2 ? 0 : 16) | (t->mag_filt == 0 ? 0 : 32));
    g_bound_is_copy = 0;
    if (!t->image || !t->w || !t->h) return 0;
    g_stat_binds++;
    {
        /* The table is searched in order (a framebuffer copy at an address wins over older decoded
         * entries there).  A small direct-mapped cache remembers where the last search for this
         * address and format ended; a stale slot simply fails the checks below. */
        /* The same image used with different wrap or filter modes gets a GL texture for each: changing
         * the modes of one texture back and forth would end a batch every time. */
        static u16 slot[4096];
        u32 hs = ((t->image >> 5) ^ (t->image >> 17) ^ ((u32)t->fmt << 3) ^ ((u32)t->tlut_name << 7) ^ t->w ^ ((u32)samp << 9)) & 4095;
        TexEntry *c = &g_textures[slot[hs]];
        if (slot[hs] < g_num_textures && c->image == t->image &&
            (c->is_copy || (c->w == t->w && c->h == t->h && c->fmt == t->fmt && c->tlut_name == t->tlut_name &&
                            c->tlut_fmt == t->tlut_fmt && c->samp == samp)) &&
            g_tex_table_gen == g_tex_slot_gen) {
            e = c;
        } else {
            if (g_tex_table_gen != g_tex_slot_gen) { /* entries were added or moved: forget everything */
                memset(slot, 0xFF, sizeof slot);
                g_tex_slot_gen = g_tex_table_gen;
            }
            for (i = 0; i < g_num_textures; i++) {
                c = &g_textures[i];
                if (c->image != t->image) continue;
                if (c->is_copy) { e = c; break; }
                if (c->w == t->w && c->h == t->h && c->fmt == t->fmt && c->tlut_name == t->tlut_name && c->tlut_fmt == t->tlut_fmt &&
                    c->samp == samp) { e = c; break; }
            }
            if (e) slot[hs] = (u16)(e - g_textures);
        }
    }
    if (e && !e->is_copy && e->checked_frame == g_frame && e->gen == g_tex_gen) {
        /* already verified this frame; the texture is bound when the draw is issued */
    } else if (e && e->is_copy) {
        g_bound_is_copy = 1;
    } else {
        int full = !e || e->gen != g_tex_gen;
        h = texture_check(t, full);
        if (!e) {
            if (g_num_textures == MAX_TEXTURES) { /* drop everything decoded; copies stay */
                int kept = 0;
                batch_flush();
                state_dirty();
                for (i = 0; i < g_num_textures; i++) {
                    if (g_textures[i].is_copy) g_textures[kept++] = g_textures[i];
                    else glDeleteTextures(1, &g_textures[i].tex);
                }
                g_num_textures = kept;
                g_tex_table_gen++;
            }
            e = &g_textures[g_num_textures++];
            g_tex_table_gen++;
            memset(e, 0, sizeof *e);
            e->samp = samp;
            e->image = t->image; e->w = t->w; e->h = t->h; e->fmt = t->fmt; e->tlut_name = t->tlut_name; e->tlut_fmt = t->tlut_fmt;
            e->hash = ~h;
            e->gen = 0;
            glGenTextures(1, &e->tex);
        }
        e->gen = g_tex_gen;
        e->checked_frame = g_frame;
        if (e->hash != h) {
            PF_BEGIN();
            u8 *px;
            batch_flush(); /* pending draws use the old contents */
            state_dirty();
            glActiveTexture(GL_TEXTURE0 + g_cur_unit);
            glBindTexture(GL_TEXTURE_2D, e->tex);
            px = gx_decode_texture(t);
            int pw = t->w, ph = t->h;
            g_stat_uploads++;
            e->hash = h;
            px = texture_pack_hook(texture_hash(t, full), px, &pw, &ph);
            if (px) {
                glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, pw, ph, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
                free(px);
            } else {
                static const u8 magenta[4] = { 255, 0, 255, 255 };
                static int warned;
                if (!warned++) fprintf(stderr, "[gx] unsupported texture format %d\n", t->fmt);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, magenta);
            }
            PF_END(PF_UPLOAD);
        }
    }
    {
        static const GLint WRAP[4] = { GL_CLAMP_TO_EDGE, GL_REPEAT, GL_MIRRORED_REPEAT, GL_CLAMP_TO_EDGE };
        int want = 0x100 | (t->wrap_s & 3) | (t->wrap_t & 3) << 2 | (t->min_filt == 0 || t->min_filt == 2 ? 0 : 16) |
                   (t->mag_filt == 0 ? 0 : 32);
        if (e->params != want) { /* set only on change: pending draws use the old sampling */
            batch_flush();
            state_dirty();
            glActiveTexture(GL_TEXTURE0 + g_cur_unit);
            glBindTexture(GL_TEXTURE_2D, e->tex);
            e->params = want;
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, WRAP[t->wrap_s & 3]);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, WRAP[t->wrap_t & 3]);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, t->min_filt == 0 || t->min_filt == 2 ? GL_NEAREST : GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, t->mag_filt == 0 ? GL_NEAREST : GL_LINEAR);
        }
    }
    return e->tex;
}

void gxr_invalidate_textures(void) { g_tex_gen++; }

/* ---- drawing ----------------------------------------------------------- */
static GLuint g_white;

static void target_bind(void);
void gxr_init(void) {
    static const u8 white[4] = { 255, 255, 255, 255 };
    glGenTextures(1, &g_white);
    glBindTexture(GL_TEXTURE_2D, g_white);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, white);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    shader_list_prebuild();
    target_bind();
}

/* ---- window layout ------------------------------------------------------
 * psorecomp.cfg  aspect=4:3    picture kept 4:3, black bars (default)
 *                aspect=wide   3D fills the window with a wider view; HUD elements
 *                              keep their shape and move to the edges (see "widescreen
 *                              HUD layout"; hud=stretch stretches them instead)
 *                aspect=stretch  4:3 picture stretched to the window */
enum { ASPECT_43, ASPECT_WIDE, ASPECT_STRETCH };

static volatile int g_aspect;
static int aspect_mode(void) {
    if (g_aspect < 0) {
        const char *v = rt_config("aspect");
        g_aspect = v && !strcmp(v, "wide") ? ASPECT_WIDE : v && !strcmp(v, "stretch") ? ASPECT_STRETCH : ASPECT_43;
    }
    return g_aspect;
}

/* The part of the window the game's 640x480 screen maps to. */
static void content_rect(int force_43, int *x, int *y, int *w, int *h) {
    int ww, wh, mode = force_43 ? ASPECT_43 : aspect_mode();
    rt_gl_size(&ww, &wh);
    *x = 0; *y = 0; *w = ww; *h = wh;
    if (mode == ASPECT_STRETCH) return;
    if (ww * 3 > wh * 4) {            /* wider than 4:3 */
        if (mode == ASPECT_WIDE) return;
        *w = wh * 4 / 3;
        *x = (ww - *w) / 2;
    } else if (ww * 3 < wh * 4) {     /* taller than 4:3: bars above and below */
        *h = ww * 3 / 4;
        *y = (wh - *h) / 2;
    }
}

float gxgl_widen(void) {
    int ww, wh;
    float k;
    if (aspect_mode() != ASPECT_WIDE) return 1.0f;
    rt_gl_size(&ww, &wh);
    k = ((float)ww / (float)wh) / (4.0f / 3.0f);
    return k > 1.0f ? k : 1.0f;
}

static void scale_rect(const GxState *st, float l, float t, float w, float h, int out[4]) {
    int cx, cy, cw, ch;
    float sx, sy;
    content_rect(0, &cx, &cy, &cw, &ch);
    sx = (float)cw / (float)(st->efb_w ? st->efb_w : 640);
    sy = (float)ch / (float)(st->efb_h ? st->efb_h : 480);
    out[0] = cx + (int)(l * sx + 0.5f);
    out[1] = cy + (int)((float)ch - (t + h) * sy + 0.5f);
    out[2] = (int)(w * sx + 0.5f);
    out[3] = (int)(h * sy + 0.5f);
}

static GLenum blend_factor(int f, int is_src) {
    switch (f) {
    case 0: return GL_ZERO;
    case 1: return GL_ONE;
    case 2: return is_src ? GL_DST_COLOR : GL_SRC_COLOR;
    case 3: return is_src ? GL_ONE_MINUS_DST_COLOR : GL_ONE_MINUS_SRC_COLOR;
    case 4: return GL_SRC_ALPHA;
    case 5: return GL_ONE_MINUS_SRC_ALPHA;
    case 6: return GL_DST_ALPHA;
    default: return GL_ONE_MINUS_DST_ALPHA;
    }
}

/* Issue one draw.  xmap, if given, is {pivot, 1/k} in screen NDC: the scissor is narrowed the same way the
 * caller already moved the vertices. */
/* ---- draw batching --------------------------------------------------------
 * Consecutive draws with identical state are merged into one triangle list
 * (the characters of a line of text, the strips of one model...).  Draw
 * calls are expensive in Piglet -- and get more so the more is loaded -- so
 * this is what makes busy screens run at speed on the PS4.  Anything that
 * reads or changes what a pending draw depends on calls batch_flush first. */
typedef struct {
    Program *prog;
    GLuint ids[8];
    int vp[4], sc[4];
    float dr[2], aref[2], fog[2], fogc[3];
    u8 z_enable, z_func, z_update, blend_type, blend_src, blend_dst, color_update, alpha_update, cull, pad[3];
} DrawKey;

/* Solid geometry (no blending, depth-tested and depth-writing) gives the same picture in any order, so
 * while only such draws arrive several batches stay open at once, one per state, and a draw joins the
 * one it matches: models whose parts alternate between a few textures become a few draws instead of
 * one per part.  Any other draw gets a bin of its own after them, in order (or joins the last bin when
 * that has the same state), and solid draws after it start a new run that only merges among itself:
 * bins are drawn in order, so the picture is the same as drawing each as it came.  All open bins
 * share one vertex buffer upload when flushed; before this, see-through draws (rain) flushed at every
 * texture change, each with an upload of its own.  sort=0 in psorecomp.cfg keeps strict order for
 * everything; chain=0 goes back to flushing at every change of state outside the solid runs. */
#define MAX_BINS 192
typedef struct {
    DrawKey key;
    u32 hash;
    GxOutVtx *v;
    int n, cap, solid;
} Bin;
static Bin g_bins[MAX_BINS];
static int g_nbins, g_bins_solid, g_sort = -1, g_chain = -1;
static int g_run_start; /* first bin of the current run of solid bins */

static void make_key(DrawKey *k, const GxState *st, Program *prog, const GLuint ids[8], const float *xmap) {
    int r[4];
    memset(k, 0, sizeof *k);
    k->prog = prog;
    memcpy(k->ids, ids, sizeof k->ids);
    scale_rect(st, st->vp[0] - (float)st->scissor_off[0], st->vp[1] - (float)st->scissor_off[1], st->vp[2], st->vp[3], k->vp);
    k->dr[0] = st->vp[4] < 0 ? 0 : st->vp[4];
    k->dr[1] = st->vp[5] > 1 ? 1 : st->vp[5];
    scale_rect(st, (float)st->scissor[0] - (float)st->scissor_off[0], (float)st->scissor[1] - (float)st->scissor_off[1],
               (float)st->scissor[2], (float)st->scissor[3], r);
    if (xmap) {
        int ww, wh;
        float x0, x1;
        rt_gl_size(&ww, &wh);
        x0 = (float)r[0] / (float)ww * 2.0f - 1.0f;
        x1 = (float)(r[0] + r[2]) / (float)ww * 2.0f - 1.0f;
        if (!(x0 <= -0.99f && x1 >= 0.99f)) { /* a real clip rectangle, not "the whole screen" */
            x0 = xmap[0] + (x0 - xmap[0]) * xmap[1];
            x1 = xmap[0] + (x1 - xmap[0]) * xmap[1];
            r[0] = (int)((x0 + 1.0f) * 0.5f * (float)ww);
            r[2] = (int)((x1 - x0) * 0.5f * (float)ww + 1.0f);
        }
    }
    memcpy(k->sc, r, sizeof r);
    k->aref[0] = st->aref0 / 255.0f;
    k->aref[1] = st->aref1 / 255.0f;
    if (prog->key.fog) {
        k->fog[0] = st->fog_start;
        k->fog[1] = 1.0f / (st->fog_end - st->fog_start);
        k->fogc[0] = st->fog_color[0];
        k->fogc[1] = st->fog_color[1];
        k->fogc[2] = st->fog_color[2];
    }
    k->z_enable = (u8)(st->z_enable != 0);
    k->z_func = (u8)(st->z_func & 7);
    k->z_update = (u8)(st->z_update != 0);
    k->blend_type = (u8)st->blend_type;
    if (st->blend_type == 1) {
        k->blend_src = (u8)st->blend_src;
        k->blend_dst = (u8)st->blend_dst;
    }
    k->color_update = (u8)(st->color_update != 0);
    k->alpha_update = (u8)(st->alpha_update != 0);
    k->cull = (u8)st->cull;
}

/* What GL currently has, as far as apply_key set it.  Anything else that touches GL state calls
 * state_dirty(), after which everything is sent again.  statecache=0 in psorecomp.cfg turns this off. */
static DrawKey g_applied;
static int g_applied_valid, g_state_cache = -1;
static void state_dirty(void) { g_applied_valid = 0; }

static void apply_key(const DrawKey *k) {
    const DrawKey *o;
    int i, prog_changed;
    if (g_state_cache < 0) {
        const char *c = rt_config("statecache");
        g_state_cache = !(c && *c == '0');
    }
    o = g_applied_valid && g_state_cache ? &g_applied : NULL;
    prog_changed = !o || o->prog != k->prog;
    if (prog_changed) glUseProgram(k->prog->prog);
    if (prog_changed || memcmp(o->aref, k->aref, sizeof k->aref)) glUniform4f(k->prog->u_aref, k->aref[0], k->aref[1], 0, 0);
    if (k->prog->key.fog && (prog_changed || memcmp(o->fog, k->fog, sizeof k->fog) || memcmp(o->fogc, k->fogc, sizeof k->fogc))) {
        glUniform4f(k->prog->u_fog, k->fog[0], k->fog[1], 0, 0);
        glUniform4f(k->prog->u_fogcolor, k->fogc[0], k->fogc[1], k->fogc[2], 1);
    }
    for (i = 0; i < 8; i++) {
        if (!k->ids[i] || (o && o->ids[i] == k->ids[i])) continue;
        glActiveTexture(GL_TEXTURE0 + i);
        glBindTexture(GL_TEXTURE_2D, k->ids[i]);
    }
    if (!o || memcmp(o->vp, k->vp, sizeof k->vp)) glViewport(k->vp[0], k->vp[1], k->vp[2], k->vp[3]);
    if (!o || memcmp(o->dr, k->dr, sizeof k->dr)) glDepthRange(k->dr[0], k->dr[1]);
    if (!o) glEnable(GL_SCISSOR_TEST);
    if (!o || memcmp(o->sc, k->sc, sizeof k->sc)) glScissor(k->sc[0], k->sc[1], k->sc[2], k->sc[3]);
    if (!o || o->z_enable != k->z_enable || o->z_func != k->z_func || o->z_update != k->z_update) {
        if (k->z_enable) {
            glEnable(GL_DEPTH_TEST);
            glDepthFunc(GL_NEVER + k->z_func);
            glDepthMask(k->z_update ? GL_TRUE : GL_FALSE);
        } else {
            glDisable(GL_DEPTH_TEST);
            glDepthMask(GL_FALSE);
        }
    }
    if (!o || o->blend_type != k->blend_type || o->blend_src != k->blend_src || o->blend_dst != k->blend_dst) {
        if (k->blend_type == 1) {
            glEnable(GL_BLEND);
            glBlendEquation(GL_FUNC_ADD);
            glBlendFunc(blend_factor(k->blend_src, 1), blend_factor(k->blend_dst, 0));
        } else if (k->blend_type == 3) {
            glEnable(GL_BLEND);
            glBlendEquation(GL_FUNC_REVERSE_SUBTRACT);
            glBlendFunc(GL_ONE, GL_ONE);
        } else {
            glDisable(GL_BLEND);
        }
    }
    if (!o || o->color_update != k->color_update || o->alpha_update != k->alpha_update)
        glColorMask(k->color_update, k->color_update, k->color_update, k->alpha_update);
    if (!o || o->cull != k->cull) {
        if (k->cull == 0) {
            glDisable(GL_CULL_FACE);
        } else {
            glEnable(GL_CULL_FACE);
            glFrontFace(GL_CW);
            glCullFace(k->cull == 1 ? GL_FRONT : k->cull == 2 ? GL_BACK : GL_FRONT_AND_BACK);
        }
    }
    g_applied = *k;
}

/* Vertices go to the GPU through a vertex buffer, filled once per draw: with pointers into client
 * memory Piglet copies the whole interleaved array again for every attribute (vbo=0 in psorecomp.cfg
 * goes back to that). */
static void draw_arrays(const DrawKey *k, int gl_mode, const GxOutVtx *v, int nv) {
    static int use_vbo = -1;
    static GLuint vbo;
    const GxOutVtx *base = v;
    int i, layout_set;
    PF_BEGIN();
    if (use_vbo < 0) {
        const char *c = rt_config("vbo");
        use_vbo = !(c && *c == '0');
    }
    layout_set = g_applied_valid && g_state_cache > 0 && use_vbo; /* the attribute layout is still in place */
    apply_key(k);
    if (use_vbo) {
        if (!vbo) glGenBuffers(1, &vbo);
        glBindBuffer(GL_ARRAY_BUFFER, vbo);
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(sizeof(GxOutVtx) * (size_t)nv), v, GL_STREAM_DRAW);
        base = (const GxOutVtx *)0;
    }
    if (!layout_set) {
        glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, sizeof(GxOutVtx), base->pos);
        glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, sizeof(GxOutVtx), base->c0);
        glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, sizeof(GxOutVtx), base->c1);
        for (i = 0; i < 8; i++) glEnableVertexAttribArray((GLuint)i);
        glVertexAttribPointer(7, 1, GL_FLOAT, GL_FALSE, sizeof(GxOutVtx), &base->fog_z);
        for (i = 0; i < GX_OUT_TEXCOORDS; i++)
            glVertexAttribPointer((GLuint)(3 + i), 2, GL_FLOAT, GL_FALSE, sizeof(GxOutVtx), base->tc[i]);
    }
    glDrawArrays((GLenum)gl_mode, 0, nv);
    if (use_vbo) glBindBuffer(GL_ARRAY_BUFFER, 0); /* other drawing here uses client-memory pointers */
    g_applied_valid = 1;
    g_pf_verts += (u32)nv;
    PF_END(PF_SUBMIT);
}

enum { FL_PROG, FL_TEX, FL_VIEW, FL_DEPTH, FL_BLEND, FL_OTHER, FL_SIZE, FL_N };
static u32 g_flush_why[FL_N], g_flush_total;

/* Batches flushed together share one vertex buffer upload and are drawn as slices of it: the upload
 * is a large part of what a draw call costs in Piglet.  onevbo=0 in psorecomp.cfg uploads per batch. */
static void batch_flush(void) {
    static GxOutVtx *all;
    static int all_cap, one = -1;
    static GLuint vbo;
    int i, total = 0, live = 0, first = 0, layout_set;
    for (i = 0; i < g_nbins; i++) {
        total += g_bins[i].n;
        live += g_bins[i].n != 0;
    }
    if (one < 0) {
        const char *c = rt_config("onevbo"), *v = rt_config("vbo");
        one = !(c && *c == '0') && !(v && *v == '0');
    }
    if (live < 2 || !one) {
        for (i = 0; i < g_nbins; i++) {
            if (!g_bins[i].n) continue;
            g_flush_total++;
            draw_arrays(&g_bins[i].key, GL_TRIANGLES, g_bins[i].v, g_bins[i].n);
            g_bins[i].n = 0;
        }
        g_nbins = g_run_start = 0;
        return;
    }
    {
        PF_BEGIN();
        if (total > all_cap) {
            all_cap = total * 2;
            all = (GxOutVtx *)realloc(all, sizeof(GxOutVtx) * (size_t)all_cap);
        }
        for (i = 0; i < g_nbins; i++) {
            memcpy(all + first, g_bins[i].v, sizeof(GxOutVtx) * (size_t)g_bins[i].n);
            first += g_bins[i].n;
        }
        /* a buffer of its own: its attribute layout is set every time (draw_arrays' layout belongs to
         * the other buffer), which costs nine calls per flush instead of an upload per batch */
        state_dirty();
        layout_set = 0;
        if (!vbo) glGenBuffers(1, &vbo);
        glBindBuffer(GL_ARRAY_BUFFER, vbo);
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(sizeof(GxOutVtx) * (size_t)total), all, GL_STREAM_DRAW);
        first = 0;
        for (i = 0; i < g_nbins; i++) {
            if (!g_bins[i].n) continue;
            apply_key(&g_bins[i].key);
            g_applied_valid = 1; /* state set by apply_key stays known between the slices */
            if (!layout_set) {
                const GxOutVtx *base = (const GxOutVtx *)0;
                int a;
                glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, sizeof(GxOutVtx), base->pos);
                glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, sizeof(GxOutVtx), base->c0);
                glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, sizeof(GxOutVtx), base->c1);
                for (a = 0; a < 8; a++) glEnableVertexAttribArray((GLuint)a);
                glVertexAttribPointer(7, 1, GL_FLOAT, GL_FALSE, sizeof(GxOutVtx), &base->fog_z);
                for (a = 0; a < GX_OUT_TEXCOORDS; a++)
                    glVertexAttribPointer((GLuint)(3 + a), 2, GL_FLOAT, GL_FALSE, sizeof(GxOutVtx), base->tc[a]);
                layout_set = 1;
            }
            glDrawArrays(GL_TRIANGLES, first, g_bins[i].n);
            first += g_bins[i].n;
            g_flush_total++;
            g_pf_verts += (u32)g_bins[i].n;
            g_bins[i].n = 0;
        }
        glBindBuffer(GL_ARRAY_BUFFER, 0);
        state_dirty(); /* the next draw_arrays must set its own buffer's layout again */
        g_nbins = g_run_start = 0;
        PF_END(PF_SUBMIT);
    }
}

static void gxgl_flush_report(char *out, size_t cap) {
    static const char *const WHY[FL_N] = { "shader", "texture", "view", "depth", "blend", "solid/other switch", "full" };
    size_t used = (size_t)snprintf(out, cap, "| GL draws %u, flushes by: ", g_flush_total);
    u32 known = 0;
    int i;
    for (i = 0; i < FL_N; i++) {
        if (used < cap) used += (size_t)snprintf(out + used, cap - used, "%s %u ", WHY[i], g_flush_why[i]);
        known += g_flush_why[i];
        g_flush_why[i] = 0;
    }
    /* "binned": batches drawn as extra slices of a flush that had several open (not real flushes) */
    if (used < cap) snprintf(out + used, cap - used, "binned %u, hashed %u KiB, lights %u", g_flush_total - known,
                             (u32)(g_stat_hashed >> 10), g_pf_lterms);
    g_pf_lterms = 0;
    g_flush_total = 0;
    g_stat_hashed = 0;
}

static void submit_impl(const GxState *st, Program *prog, const GLuint ids[8], int gl_mode, const GxOutVtx *v, int nv,
                        const u16 *idx, int nidx, const float *xmap);
static void submit(const GxState *st, Program *prog, const GLuint ids[8], int gl_mode, const GxOutVtx *v, int nv,
                   const u16 *idx, int nidx, const float *xmap) {
    PF_BEGIN();
    submit_impl(st, prog, ids, gl_mode, v, nv, idx, nidx, xmap);
    PF_END(PF_BATCH);
}
static void submit_impl(const GxState *st, Program *prog, const GLuint ids[8], int gl_mode, const GxOutVtx *v, int nv,
                        const u16 *idx, int nidx, const float *xmap) {
    DrawKey k;
    GxOutVtx *o;
    Bin *bin;
    u32 khash = 0;
    int need, i, solid;
    make_key(&k, st, prog, ids, xmap);
    if (idx) need = nidx;
    else if (gl_mode == GL_TRIANGLES) need = nv - nv % 3;
    else if (gl_mode == GL_TRIANGLE_STRIP || gl_mode == GL_TRIANGLE_FAN) need = nv >= 3 ? (nv - 2) * 3 : 0;
    else { /* lines and points are not merged */
        batch_flush();
        draw_arrays(&k, gl_mode, v, nv);
        return;
    }
    if (need <= 0) return;
    if (g_sort < 0) {
        const char *c = rt_config("sort");
        g_sort = !(c && *c == '0');
    }
    if (g_chain < 0) {
        const char *c = rt_config("chain");
        g_chain = !(c && *c == '0');
    }
    solid = g_sort && k.blend_type == 0 && k.z_enable && k.z_update && (k.z_func == 1 || k.z_func == 3) && k.color_update;
    bin = NULL;
    if (g_chain) {
        if (solid) {
            const u8 *kb = (const u8 *)&k;
            size_t q;
            khash = 2166136261u;
            for (q = 0; q < sizeof k; q += 4) { /* the key was zero-filled, so padding is defined */
                u32 w;
                memcpy(&w, kb + q, sizeof k - q >= 4 ? 4 : sizeof k - q);
                khash = (khash ^ w) * 16777619u;
            }
            for (i = g_nbins - 1; i >= g_run_start; i--)
                if (g_bins[i].hash == khash && !memcmp(&g_bins[i].key, &k, sizeof k)) { bin = &g_bins[i]; break; }
        } else if (g_nbins && !g_bins[g_nbins - 1].solid && !memcmp(&g_bins[g_nbins - 1].key, &k, sizeof k)) {
            bin = &g_bins[g_nbins - 1];
        }
        if ((!bin && g_nbins == MAX_BINS) || (bin && bin->n + need > 30000)) {
            g_flush_why[FL_SIZE]++;
            batch_flush();
            bin = NULL;
        }
        if (!bin) {
            bin = &g_bins[g_nbins++];
            bin->key = k;
            bin->hash = khash;
            bin->n = 0;
            bin->solid = solid;
            if (!solid) g_run_start = g_nbins; /* later solid draws must stay after this one */
        }
        goto fill;
    }
    if (g_nbins && solid != g_bins_solid) {
        g_flush_why[FL_OTHER]++;
        batch_flush();
    }
    if (solid) {
        const u8 *kb = (const u8 *)&k;
        size_t q;
        khash = 2166136261u;
        for (q = 0; q < sizeof k; q += 4) { /* the key was zero-filled, so padding is defined */
            u32 w;
            memcpy(&w, kb + q, sizeof k - q >= 4 ? 4 : sizeof k - q);
            khash = (khash ^ w) * 16777619u;
        }
        for (i = g_nbins - 1; i >= 0; i--)
            if (g_bins[i].hash == khash && !memcmp(&g_bins[i].key, &k, sizeof k)) { bin = &g_bins[i]; break; }
        if ((!bin && g_nbins == MAX_BINS) || (bin && bin->n + need > 30000)) {
            g_flush_why[FL_SIZE]++;
            batch_flush();
            bin = NULL;
        }
    } else if (g_nbins) {
        const DrawKey *o = &g_bins[0].key;
        if (memcmp(&k, o, sizeof k) != 0) {
            int why = k.prog != o->prog ? FL_PROG
                    : memcmp(k.ids, o->ids, sizeof k.ids) ? FL_TEX
                    : memcmp(k.vp, o->vp, sizeof k.vp) || memcmp(k.sc, o->sc, sizeof k.sc) || memcmp(k.dr, o->dr, sizeof k.dr) ? FL_VIEW
                    : k.z_enable != o->z_enable || k.z_func != o->z_func || k.z_update != o->z_update ? FL_DEPTH
                    : FL_BLEND;
            g_flush_why[why]++;
            batch_flush();
        } else if (g_bins[0].n + need > 30000) {
            g_flush_why[FL_SIZE]++;
            batch_flush();
        } else {
            bin = &g_bins[0];
        }
    }
    if (!bin) {
        bin = &g_bins[g_nbins++];
        bin->key = k;
        bin->hash = khash;
        bin->n = 0;
        bin->solid = solid;
    }
fill:
    g_bins_solid = solid;
    if (bin->n + need > bin->cap) {
        bin->cap = (bin->n + need) * 2 + 3000;
        bin->v = (GxOutVtx *)realloc(bin->v, sizeof(GxOutVtx) * (size_t)bin->cap);
    }
    o = bin->v + bin->n;
    if (idx) {
        for (i = 0; i < nidx; i++) o[i] = v[idx[i]];
    } else if (gl_mode == GL_TRIANGLES) {
        memcpy(o, v, sizeof(GxOutVtx) * (size_t)need);
    } else if (gl_mode == GL_TRIANGLE_STRIP) {
        for (i = 0; i + 2 < nv; i++, o += 3) {
            if (i & 1) { o[0] = v[i + 1]; o[1] = v[i]; } /* keep the winding */
            else { o[0] = v[i]; o[1] = v[i + 1]; }
            o[2] = v[i + 2];
        }
    } else {
        for (i = 1; i + 1 < nv; i++, o += 3) {
            o[0] = v[0];
            o[1] = v[i];
            o[2] = v[i + 1];
        }
    }
    bin->n += need;
}

/* ---- widescreen HUD layout ------------------------------------------------
 * In widescreen the game's 2D is laid out for 4:3 and would stretch with the
 * picture.  Instead (psorecomp.cfg hud=stretch turns this off) consecutive 2D
 * draws are held back, grouped into elements -- pieces that touch belong
 * together -- and each element is narrowed to its 4:3 proportions about an
 * anchor: the left screen edge for elements on the left, the right edge for
 * elements on the right, its own centre otherwise (speech bubbles, centred
 * windows).  2D is recognised by an orthographic projection or by drawing
 * without a depth test; pieces covering the whole screen are left alone. */
static volatile int g_hud_fit = -1;   /* 1: HUD keeps its 4:3 shape in widescreen, 0: stretched */
static volatile int g_aspect = -1;    /* ASPECT_*; -1 until read from the configuration */

/* Hotkeys (called from the window thread): F9 HUD stretched / in proportion, F10 next aspect mode. */
void gxgl_toggle_hud(void) { g_hud_fit = g_hud_fit == 0; }
void gxgl_cycle_aspect(void) { g_aspect = ((g_aspect < 0 ? 0 : g_aspect) + 1) % 3; }

/* Settings menu (menu.c). */
static void hud_fit_load(void) {
    if (g_hud_fit < 0) {
        const char *hv = rt_config("hud");
        g_hud_fit = !(hv && !strcmp(hv, "stretch"));
    }
}
int gxgl_get_aspect(void) { return aspect_mode(); }
void gxgl_set_aspect(int mode) { g_aspect = mode; }
int gxgl_get_hud_fit(void) { hud_fit_load(); return g_hud_fit; }
void gxgl_set_hud_fit(int fit) { g_hud_fit = fit; }

/* Draw the settings menu over the finished frame. */
static void draw_menu(void) {
    extern int rt_menu_build(const float **verts, int w, int h);
    static GLuint prog;
    const float *v;
    int ww, wh, n, i;
    rt_gl_surface_size(&ww, &wh);
    n = rt_menu_build(&v, ww, wh);
    if (!n) return;
    state_dirty();
    if (!prog) {
        GLuint vs = compile(GL_VERTEX_SHADER,
                            "attribute vec2 a_pos; attribute vec4 a_col; varying vec4 v_col;\n"
                            "void main() { gl_Position = vec4(a_pos, 0.0, 1.0); v_col = a_col; }\n");
        GLuint fs = compile(GL_FRAGMENT_SHADER,
                            "#ifdef GL_ES\nprecision mediump float;\n#endif\n"
                            "varying vec4 v_col;\nvoid main() { gl_FragColor = v_col; }\n");
        prog = glCreateProgram();
        glAttachShader(prog, vs);
        glAttachShader(prog, fs);
        glBindAttribLocation(prog, 0, "a_pos");
        glBindAttribLocation(prog, 1, "a_col");
        glLinkProgram(prog);
    }
    glUseProgram(prog);
    glViewport(0, 0, ww, wh);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDepthMask(GL_FALSE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    for (i = 2; i < 8; i++) glDisableVertexAttribArray((GLuint)i);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 6 * sizeof(float), v);
    glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, 6 * sizeof(float), v + 2);
    glDrawArrays(GL_TRIANGLES, 0, n);
    glDepthMask(GL_TRUE);
}

typedef struct HudDraw {
    GxState st;
    Program *prog;
    GLuint ids[8];
    int mode, v_off, nv, i_off, nidx, group;
    float x0, x1, y0, y1; /* bounds in screen NDC */
} HudDraw;

static HudDraw *g_hud;
static int g_hud_n, g_hud_cap;
static GxOutVtx *g_hud_v;
static int g_hud_vn, g_hud_vcap;
static u16 *g_hud_i;
static int g_hud_in, g_hud_icap;

static int hud_find(int i) {
    while (g_hud[i].group != i) {
        g_hud[i].group = g_hud[g_hud[i].group].group;
        i = g_hud[i].group;
    }
    return i;
}

/* viewport NDC x -> screen NDC x for this draw's viewport */
static void hud_view_map(const GxState *st, float *scale, float *offset) {
    float ew = (float)(st->efb_w ? st->efb_w : 640);
    float l = (st->vp[0] - (float)st->scissor_off[0]) / ew, w = st->vp[2] / ew;
    *scale = w;                        /* screen = offset + ndc * scale */
    *offset = (l + w * 0.5f) * 2.0f - 1.0f;
}

static int hud_try_defer(const GxState *st, Program *prog, const GLuint ids[8], int gl_mode, const GxOutVtx *v, int nv,
                         const u16 *idx, int nidx) {
    float k = gxgl_widen(), sc, off, x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
    HudDraw *d;
    int q;
    hud_fit_load();
    if (!g_hud_fit || k <= 1.001f || !(st->ortho || !st->z_enable || st->z_func == 7)) return 0;
    hud_view_map(st, &sc, &off);
    for (q = 0; q < nv; q++) {
        float iw = v[q].pos[3] > 1e-6f ? 1.0f / v[q].pos[3] : 1.0f, x = off + v[q].pos[0] * iw * sc, y = v[q].pos[1] * iw;
        if (x < x0) x0 = x;
        if (x > x1) x1 = x;
        if (y < y0) y0 = y;
        if (y > y1) y1 = y;
    }
    if (x0 <= -0.97f && x1 >= 0.97f && y0 <= -0.97f && y1 >= 0.97f) return 0; /* backdrop or fade */

    if (g_hud_n == g_hud_cap) {
        g_hud_cap = g_hud_cap ? g_hud_cap * 2 : 1024;
        g_hud = (HudDraw *)realloc(g_hud, sizeof(HudDraw) * (size_t)g_hud_cap);
    }
    if (g_hud_vn + nv > g_hud_vcap) {
        g_hud_vcap = (g_hud_vn + nv) * 2 + 4096;
        g_hud_v = (GxOutVtx *)realloc(g_hud_v, sizeof(GxOutVtx) * (size_t)g_hud_vcap);
    }
    if (g_hud_in + nidx > g_hud_icap) {
        g_hud_icap = (g_hud_in + nidx) * 2 + 4096;
        g_hud_i = (u16 *)realloc(g_hud_i, sizeof(u16) * (size_t)g_hud_icap);
    }
    d = &g_hud[g_hud_n];
    d->st = *st;
    d->prog = prog;
    memcpy(d->ids, ids, sizeof d->ids);
    d->mode = gl_mode;
    d->v_off = g_hud_vn;
    d->nv = nv;
    d->i_off = g_hud_in;
    d->nidx = idx ? nidx : 0;
    d->group = g_hud_n;
    d->x0 = x0; d->x1 = x1; d->y0 = y0; d->y1 = y1;
    memcpy(g_hud_v + g_hud_vn, v, sizeof(GxOutVtx) * (size_t)nv);
    g_hud_vn += nv;
    if (idx) { memcpy(g_hud_i + g_hud_in, idx, sizeof(u16) * (size_t)nidx); g_hud_in += nidx; }
    g_hud_n++;
    return 1;
}

static int hud_cmp_x0(const void *a, const void *b) {
    float d = g_hud[*(const int *)a].x0 - g_hud[*(const int *)b].x0;
    return d < 0 ? -1 : d > 0 ? 1 : 0;
}

static void hud_flush_impl(void);
static void hud_flush(void) {
    PF_BEGIN();
    hud_flush_impl();
    PF_END(PF_HUD);
}
static void hud_flush_impl(void) {
    static int *order, *active, cap;
    static float *gx0, *gx1;
    const float MX = 0.035f, MY = 0.045f; /* pieces closer than this belong to one element */
    float k = gxgl_widen(), inv = 1.0f / k;
    int n = g_hud_n, i, na = 0;
    if (!n) return;
    g_hud_n = 0; /* submit() below must not re-enter the queue */
    if (n > cap) {
        cap = n * 2;
        order = (int *)realloc(order, sizeof(int) * (size_t)cap);
        active = (int *)realloc(active, sizeof(int) * (size_t)cap);
        gx0 = (float *)realloc(gx0, sizeof(float) * (size_t)cap);
        gx1 = (float *)realloc(gx1, sizeof(float) * (size_t)cap);
    }
    /* group touching pieces: sweep along x */
    for (i = 0; i < n; i++) order[i] = i;
    qsort(order, (size_t)n, sizeof(int), hud_cmp_x0);
    for (i = 0; i < n; i++) {
        HudDraw *d = &g_hud[order[i]];
        int j, keep = 0;
        for (j = 0; j < na; j++) {
            HudDraw *o = &g_hud[active[j]];
            if (o->x1 + MX < d->x0) continue; /* no longer reachable */
            active[keep++] = active[j];
            if (o->y0 - MY <= d->y1 && d->y0 - MY <= o->y1) {
                int a = hud_find(order[i]), b = hud_find(active[keep - 1]);
                if (a != b) g_hud[a].group = b;
            }
        }
        na = keep;
        active[na++] = order[i];
    }
    for (i = 0; i < n; i++) { gx0[i] = 1e9f; gx1[i] = -1e9f; }
    for (i = 0; i < n; i++) {
        int gr = hud_find(i);
        if (g_hud[i].x0 < gx0[gr]) gx0[gr] = g_hud[i].x0;
        if (g_hud[i].x1 > gx1[gr]) gx1[gr] = g_hud[i].x1;
    }
    /* issue in the original order */
    for (i = 0; i < n; i++) {
        HudDraw *d = &g_hud[i];
        int gr = hud_find(i), q;
        float lo = gx0[gr], hi = gx1[gr], xmap[2], sc, off;
        GxOutVtx *v = g_hud_v + d->v_off;
        {   /* an element that starts near a screen edge and sits mostly on that side is pinned to the edge */
            float mid = (lo + hi) * 0.5f;
            xmap[0] = (lo <= -0.55f && mid < 0.0f) ? -1.0f : (hi >= 0.55f && mid > 0.0f) ? 1.0f : mid;
        }
        xmap[1] = inv;
        hud_view_map(&d->st, &sc, &off);
        for (q = 0; q < d->nv; q++) {
            float w = v[q].pos[3] > 1e-6f ? v[q].pos[3] : 1.0f;
            float x = off + v[q].pos[0] / w * sc;        /* screen NDC */
            x = xmap[0] + (x - xmap[0]) * inv;
            v[q].pos[0] = (x - off) / sc * w;
        }
        submit(&d->st, d->prog, d->ids, d->mode, v, d->nv, d->nidx ? g_hud_i + d->i_off : NULL, d->nidx, xmap);
    }
    g_hud_vn = 0;
    g_hud_in = 0;
}

static void gxr_draw_impl(const GxState *st, int gl_mode, const GxOutVtx *v, int nv, const u16 *idx, int nidx);
void gxr_draw(const GxState *st, int gl_mode, const GxOutVtx *v, int nv, const u16 *idx, int nidx) {
    PF_BEGIN();
    gxr_draw_impl(st, gl_mode, v, nv, idx, nidx);
    PF_END(PF_DRAW);
}
static void gxr_draw_impl(const GxState *st, int gl_mode, const GxOutVtx *v, int nv, const u16 *idx, int nidx) {
    Program *prog = get_program(st);
    int flipped = 0;
    g_stat_draws++;
    g_stat_verts += nv;
    {
        GLuint ids[8];
        int i;
        memset(ids, 0, sizeof ids);
        /* Resolve textures now: palettes and texel data may change before a deferred draw is issued. */
        for (i = 0; i < st->num_tev && i < 16; i++) {
            int map = st->tev[i].map;
            if (map == 0xFF) continue;
            g_cur_unit = map & 7;
            ids[map & 7] = bind_texture(&st->tex[map & 7]);
            if (!ids[map & 7]) ids[map & 7] = g_white;
            if (g_bound_is_copy && st->tev[i].coord < GX_OUT_TEXCOORDS && !(flipped & (1 << st->tev[i].coord))) {
                /* framebuffer copies are stored upside down relative to GX textures */
                GxOutVtx *w = (GxOutVtx *)v;
                int c = st->tev[i].coord, k;
                flipped |= 1 << c;
                for (k = 0; k < nv; k++) w[k].tc[c][1] = 1.0f - w[k].tc[c][1];
            }
        }
        {
            int deferred;
            PF_BEGIN();
            deferred = hud_try_defer(st, prog, ids, gl_mode, v, nv, idx, nidx);
            PF_END(PF_DEFER);
            if (deferred) return;
        }
        hud_flush();
        submit(st, prog, ids, gl_mode, v, nv, idx, nidx, NULL);
    }
}

static void clear_efb(const float c[4]) {
    batch_flush();
    state_dirty();
    glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glDepthMask(GL_TRUE);
    glClearColor(c[0], c[1], c[2], c[3]);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
}


/* Everything that happens once per displayed frame. */
/* ---- off-screen target -----------------------------------------------------
 * The game is drawn into a texture of the window's size and shown with one
 * textured quad per frame.  A GX framebuffer copy (GXCopyTex) then is a draw
 * from that texture into another one -- copying out of the window's own
 * framebuffer takes seconds per call in Piglet.  target=window in
 * psorecomp.cfg goes back to drawing straight to the window. */
static GLuint g_fbo, g_fbo_tex, g_fbo_depth, g_copy_fbo, g_blit_prog;
static int g_fbo_w, g_fbo_h, g_fbo_off = -1;

static void blit_quad(GLuint tex, float u0, float v0, float u1, float v1) {
    float q[16];
    int i;
    state_dirty();
    if (!g_blit_prog) {
        GLuint vs = compile(GL_VERTEX_SHADER,
                            "attribute vec2 a_pos; attribute vec2 a_tc; varying vec2 v_tc;\n"
                            "void main() { gl_Position = vec4(a_pos, 0.0, 1.0); v_tc = a_tc; }\n");
        GLuint fs = compile(GL_FRAGMENT_SHADER,
                            "#ifdef GL_ES\nprecision mediump float;\n#endif\n"
                            "uniform sampler2D u_tex; varying vec2 v_tc;\n"
                            "void main() { gl_FragColor = texture2D(u_tex, v_tc); }\n");
        g_blit_prog = glCreateProgram();
        glAttachShader(g_blit_prog, vs);
        glAttachShader(g_blit_prog, fs);
        glBindAttribLocation(g_blit_prog, 0, "a_pos");
        glBindAttribLocation(g_blit_prog, 1, "a_tc");
        glLinkProgram(g_blit_prog);
        glUseProgram(g_blit_prog);
        glUniform1i(glGetUniformLocation(g_blit_prog, "u_tex"), 0);
    }
    q[0] = -1; q[1] = -1; q[2] = u0; q[3] = v0;
    q[4] = 1;  q[5] = -1; q[6] = u1; q[7] = v0;
    q[8] = -1; q[9] = 1;  q[10] = u0; q[11] = v1;
    q[12] = 1; q[13] = 1; q[14] = u1; q[15] = v1;
    glUseProgram(g_blit_prog);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_BLEND);
    glDepthMask(GL_FALSE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, tex);
    for (i = 2; i < 8; i++) glDisableVertexAttribArray((GLuint)i);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), q);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), q + 2);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDepthMask(GL_TRUE);
}

/* Make the off-screen target current (creating or resizing it as needed). */
static void target_bind(void) {
    int ww, wh;
    if (g_fbo_off < 0) {
        const char *v = rt_config("target");
        g_fbo_off = v && !strcmp(v, "window");
    }
    if (g_fbo_off) return;
    rt_gl_size(&ww, &wh);
    if (!g_fbo || ww != g_fbo_w || wh != g_fbo_h) {
        state_dirty();
        /* Depth precision matters: with 16 bits distant layers (the sky) fight each other in stripes.
         * Tried in order; a depth texture is attempted where no high-precision renderbuffer works. */
        static const struct { GLenum fmt; int texture, bits; const char *name; } DEPTH[] = {
            { 0x81A6, 0, 24, "24-bit" },                 /* GL_DEPTH_COMPONENT24(_OES) */
            { 0x88F0, 0, 24, "24-bit + stencil" },       /* GL_DEPTH24_STENCIL8(_OES) */
            { 0x81A7, 0, 32, "32-bit" },                 /* GL_DEPTH_COMPONENT32(_OES) */
            { 0x8CAC, 0, 32, "32-bit float" },           /* GL_DEPTH_COMPONENT32F */
            { 0x1405, 1, 32, "32-bit depth texture" },   /* GL_DEPTH_COMPONENT texture, GL_UNSIGNED_INT */
            { 0x81A5, 0, 16, "16-bit" },                 /* GL_DEPTH_COMPONENT16 */
        };
        static GLuint depth_tex;
        int i, ok = 0;
        if (g_fbo) {
            glDeleteFramebuffers(1, &g_fbo);
            glDeleteRenderbuffers(1, &g_fbo_depth);
            glDeleteTextures(1, &g_fbo_tex);
        }
        if (!g_copy_fbo) glGenFramebuffers(1, &g_copy_fbo);
        glGenFramebuffers(1, &g_fbo);
        glGenTextures(1, &g_fbo_tex);
        glGenRenderbuffers(1, &g_fbo_depth);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, g_fbo_tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, ww, wh, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glBindFramebuffer(GL_FRAMEBUFFER, g_fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_fbo_tex, 0);
        glBindRenderbuffer(GL_RENDERBUFFER, g_fbo_depth);
        {
            const char *ext = (const char *)glGetString(GL_EXTENSIONS);
            static int once;
            if (!once++) printf("[gl] extensions: %s\n", ext ? ext : "(none reported)");
        }
        for (i = 0; i < (int)(sizeof DEPTH / sizeof DEPTH[0]) && !ok; i++) {
            while (glGetError() != 0) {}
            if (DEPTH[i].texture) {
                if (!depth_tex) glGenTextures(1, &depth_tex);
                glBindTexture(GL_TEXTURE_2D, depth_tex);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT, ww, wh, 0, GL_DEPTH_COMPONENT, DEPTH[i].fmt, NULL);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, 0);
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, depth_tex, 0);
            } else {
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
                glRenderbufferStorage(GL_RENDERBUFFER, DEPTH[i].fmt, ww, wh);
                glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, g_fbo_depth);
            }
            ok = glGetError() == 0 && glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
            printf("[gl] off-screen target %dx%d, depth %s: %s\n", ww, wh, DEPTH[i].name, ok ? "ok" : "refused");
        }
        while (glGetError() != 0) {}
        if (!ok) {
            printf("[gl] off-screen target unavailable; drawing to the window\n");
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            g_fbo_off = 1;
            g_fbo = 0;
            return;
        }
        g_fbo_w = ww;
        g_fbo_h = wh;
        glViewport(0, 0, ww, wh);
        glDisable(GL_SCISSOR_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glDepthMask(GL_TRUE);
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, g_fbo);
}

/* Put the finished picture into the window's framebuffer. */
static void target_show(void) {
    int ww, wh;
    if (g_fbo_off || !g_fbo) return;
    rt_gl_surface_size(&ww, &wh);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, ww, wh);
    blit_quad(g_fbo_tex, 0, 0, 1, 1);
}

int gxgl_frames(void) { return (int)g_frame; }

static void finish_frame(void) {
    hud_flush();
    batch_flush();
    target_show();
    g_frame++;
    rt_watchdog_kick();
    /* (the memory card tick runs on the game thread: gx_thread.c gxgl_present) */
    {   /* PSO_STATS=1: once a second, print frame rate and per-frame work */
        static int on = -1, frames;
        static u64 last;
        if (on < 0) on = getenv("PSO_STATS") != NULL;
        frames++;
        if (on && rt_host_nanos() - last >= 1000000000ull) {
            printf("[stats] %d fps, per frame: %d draws, %d verts, %d tex binds, %d tex uploads, %d KiB hashed, audio gap max %d ms\n", frames,
                   g_stat_draws / frames, g_stat_verts / frames, g_stat_binds / frames, g_stat_uploads / frames,
                   (int)(g_stat_hashed / frames / 1024), (int)(g_audio_max_gap_ns / 1000000));
            g_audio_max_gap_ns = 0;
            fflush(stdout);
            frames = 0;
            g_stat_draws = g_stat_verts = g_stat_binds = g_stat_uploads = 0;
            g_stat_hashed = 0;
            last = rt_host_nanos();
        }
    }
    draw_menu();
    {
        PF_BEGIN();
        rt_gl_swap();
        PF_END(PF_SWAP);
    }
    target_bind();
}

void gxr_present(const GxState *st, int clear, const float clear_color[4]) {
    (void)st;
    finish_frame();
    if (clear) clear_efb(clear_color);
}

/* Show an external framebuffer the game filled itself (YUV 4:2:2, two
 * bytes per pixel: Y0 U Y1 V).  Movies are displayed this way. */
void gxr_present_xfb(const u8 *src, int w, int h) {
    batch_flush();
    state_dirty();
    static GLuint tex;
    static u8 *rgba;
    static int cap;
    static const float one[4] = { 0, 0, 0, 1 };
    GxState st;
    GxOutVtx v[4];
    Program *prog;
    int x, y, i, ww, wh;

    if (w * h > cap) { cap = w * h; rgba = (u8 *)realloc(rgba, (size_t)cap * 4); }
    for (y = 0; y < h; y++) {
        for (x = 0; x < w; x += 2) {
            const u8 *p = src + ((size_t)y * w + x) * 2;
            int u = p[1] - 128, vv = p[3] - 128, k;
            for (k = 0; k < 2; k++) {
                int yy = (p[k * 2] - 16) * 298, r = (yy + 409 * vv + 128) >> 8, g2 = (yy - 100 * u - 208 * vv + 128) >> 8,
                    b = (yy + 516 * u + 128) >> 8;
                u8 *o = rgba + ((size_t)y * w + x + k) * 4;
                o[0] = (u8)(r < 0 ? 0 : r > 255 ? 255 : r);
                o[1] = (u8)(g2 < 0 ? 0 : g2 > 255 ? 255 : g2);
                o[2] = (u8)(b < 0 ? 0 : b > 255 ? 255 : b);
                o[3] = 255;
            }
        }
    }
    memset(&st, 0, sizeof st);
    st.num_tev = 1;
    st.tev[0].ca = st.tev[0].cb = st.tev[0].cc = 15; st.tev[0].cd = 8;  /* colour = texture */
    st.tev[0].aa = st.tev[0].ab = st.tev[0].ac = 7; st.tev[0].ad = 6;   /* alpha = 1 */
    st.tev[0].coord = 0; st.tev[0].map = 0; st.tev[0].chan = 0xFF;
    for (i = 0; i < 4; i++) { st.swap[i][0] = 0; st.swap[i][1] = 1; st.swap[i][2] = 2; st.swap[i][3] = 3; }
    st.acomp0 = st.acomp1 = 7;
    prog = get_program(&st);
    glUseProgram(prog->prog);
    if (!tex) glGenTextures(1, &tex);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    {   /* video is always shown 4:3; clear the bars */
        int cx, cy, cw, ch;
        glDisable(GL_SCISSOR_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        content_rect(1, &cx, &cy, &cw, &ch);
        glViewport(cx, cy, cw, ch);
        (void)ww; (void)wh;
    }
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_CULL_FACE);
    glDepthMask(GL_FALSE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    memset(v, 0, sizeof v);
    for (i = 0; i < 4; i++) {
        v[i].pos[0] = (i & 1) ? 1.0f : -1.0f;
        v[i].pos[1] = (i & 2) ? -1.0f : 1.0f;
        v[i].pos[3] = 1.0f;
        v[i].tc[0][0] = (i & 1) ? 1.0f : 0.0f;
        v[i].tc[0][1] = (i & 2) ? 1.0f : 0.0f;
    }
    glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, sizeof(GxOutVtx), v->pos);
    glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, sizeof(GxOutVtx), v->c0);
    glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, sizeof(GxOutVtx), v->c1);
    for (i = 0; i < 8; i++) glEnableVertexAttribArray((GLuint)i);
    glVertexAttribPointer(7, 1, GL_FLOAT, GL_FALSE, sizeof(GxOutVtx), &v->fog_z);
    for (i = 0; i < GX_OUT_TEXCOORDS; i++)
        glVertexAttribPointer((GLuint)(3 + i), 2, GL_FLOAT, GL_FALSE, sizeof(GxOutVtx), v->tc[i]);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    finish_frame();
    (void)one;
}

/* GXCopyTex: the framebuffer region becomes a texture.  The copy stays on
 * the GPU, at window resolution; the game addresses it with normalised
 * coordinates, so the size it asked for does not matter.  GL stores the copy
 * bottom row first, so draws that sample it flip T (see gxgl_draw). */
void gxr_copy_tex(const GxState *st, u32 dest, int src[4], int dw, int dh, int clear, const float clear_color[4]) {
    TexEntry *e = NULL;
    int r[4], i;
    if (dw <= 0 || dh <= 0) return;
    hud_flush();
    batch_flush();
    state_dirty();
    scale_rect(st, (float)src[0], (float)src[1], (float)src[2], (float)src[3], r);
    if (r[2] <= 0 || r[3] <= 0) return;
    for (i = 0; i < g_num_textures; i++)
        if (g_textures[i].image == dest) { e = &g_textures[i]; break; }
    if (!e && g_num_textures < MAX_TEXTURES) {
        e = &g_textures[g_num_textures++];
            g_tex_table_gen++;
        memset(e, 0, sizeof *e);
        e->image = dest;
        glGenTextures(1, &e->tex);
    }
    if (e) {
        if (!e->is_copy) g_tex_table_gen++; /* it now takes precedence at this address */
        e->is_copy = 1;
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, e->tex);
        {
            PF_BEGIN();
            if (g_fbo && !g_fbo_off) {
                /* draw the wanted part of the picture into the copy's own texture */
                if (e->cw != r[2] || e->ch != r[3]) {
                    e->cw = r[2];
                    e->ch = r[3];
                    e->params = 0;
                    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, r[2], r[3], 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                }
                glBindFramebuffer(GL_FRAMEBUFFER, g_copy_fbo);
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, e->tex, 0);
                glViewport(0, 0, r[2], r[3]);
                blit_quad(g_fbo_tex, (float)r[0] / (float)g_fbo_w, (float)r[1] / (float)g_fbo_h,
                          (float)(r[0] + r[2]) / (float)g_fbo_w, (float)(r[1] + r[3]) / (float)g_fbo_h);
                glBindFramebuffer(GL_FRAMEBUFFER, g_fbo);
            } else {
                glCopyTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, r[0], r[1], r[2], r[3], 0);
            }
            PF_END(PF_COPY);
        }
    }
    if (clear && src[0] <= 0 && src[1] <= 0 && src[2] >= (st->efb_w ? st->efb_w : 640) &&
        src[3] >= (st->efb_h ? st->efb_h : 480)) {
        clear_efb(clear_color); /* the whole picture: clear the whole window, as before */
    } else if (clear) {
        /* a GX copy clears only the rectangle it copied, not the whole picture (the character
         * select screen copies just its description text for the fade; a full clear blacked
         * out everything else for those frames) */
        glEnable(GL_SCISSOR_TEST);
        glScissor(r[0], r[1], r[2], r[3]);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glDepthMask(GL_TRUE);
        glClearColor(clear_color[0], clear_color[1], clear_color[2], clear_color[3]);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        state_dirty();
    }
}
