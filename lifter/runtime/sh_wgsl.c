/* D3D9 shader bytecode to WGSL (sh_wgsl.h has the module's interface).
 *
 * The semantics follow swrast.c's interpreter, which renders the game's
 * frames correctly in software: the same source modifiers, the same results
 * for rcp / rsq / log of 0, the same register files.  What WGSL cannot say
 * the way D3D9 does:
 *
 *  - a texture read inside a branch on a varying value (ifc, a loop with a
 *    breakc) reads level 0, and dsx / dsy there are 0: WGSL allows implicit
 *    derivatives only in uniform control flow;
 *  - relative addressing reads the constant registers as the game set them,
 *    never a def in the shader (swrast does the same through m->c, which a
 *    def overwrites: a shader that both defines and indexes a register is
 *    reported in a comment);
 *  - subroutines (call, label, ret) and ps_1_x are refused.
 */
#include "sh_wgsl.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <math.h>

typedef struct { char *p; size_t n, cap; int ok; } WB;

static void put(WB *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void put(WB *b, const char *fmt, ...) {
    if (!b->ok) return;
    va_list ap; va_start(ap, fmt);
    int w = vsnprintf(b->p + b->n, b->cap - b->n, fmt, ap);
    va_end(ap);
    if (w < 0 || (size_t)w >= b->cap - b->n) { b->ok = 0; if (b->cap) b->p[b->cap - 1] = 0; return; }
    b->n += (size_t)w;
}

#define NSTACK 16
typedef struct {
    const uint32_t *code, *end;
    int ps, major;
    ShInfo *info;
    char *err; size_t errcap; int fail;
    uint32_t temps; int a0, aL, p0, vpos, vface;
    uint8_t def_f[256]; float defv[256][4];
    uint8_t def_i[16]; int32_t defi[16][4];
    uint8_t def_b[16]; uint32_t defb[16];
    int in_loc[16];        /* pixel shader: input v<n>'s location, -1 none */
    uint32_t vs_in;        /* vertex shader: input registers declared */
    int out_loc[16];       /* vs_3_0: o<n>'s location, -1 position, -2 dropped, -3 not declared */
    uint32_t ps_t;         /* ps_2_x: t<n> declared */
    uint32_t oc; int odepth, dropped, kill, rel_def;
    int nest; int nonuni[NSTACK]; char loop_i[NSTACK][160]; int is_loop[NSTACK];
    int nloops;
    WB body;
} Tr;

static void fail(Tr *t, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void fail(Tr *t, const char *fmt, ...) {
    if (t->fail) return;
    t->fail = 1;
    if (!t->err || !t->errcap) return;
    va_list ap; va_start(ap, fmt); vsnprintf(t->err, t->errcap, fmt, ap); va_end(ap);
}

static int rtype(uint32_t tok) { return (int)(((tok >> 28) & 7) | ((tok >> 8) & 0x18)); }
static int rnum(uint32_t tok) { return (int)(tok & 0x7FF); }

/* instruction length in tokens after the opcode token: sm2+ encodes it; in
 * vs_1_1 the parameter tokens are the ones with bit 31 set (def's four
 * floats are not marked) */
static int ilen(const Tr *t, const uint32_t *p) {
    uint32_t op = *p & 0xFFFFu;
    if (op == 0xFFFEu) return (int)(*p >> 16);
    if (t->major >= 2) return (int)((*p >> 24) & 0xF);
    if (op == 81) return 5;
    int n = 0;
    while (p + 1 + n < t->end && (p[1 + n] & 0x80000000u)) n++;
    return n;
}

/* the place of a varying by its semantic (sh_wgsl.h): TEXCOORD0..9, COLOR0..1, FOG, any other */
static int sem_loc(int usage, int index) {
    if (usage == 5 && index < 10) return index;
    if (usage == 10 && index < 2) return 10 + index;
    if (usage == 11) return 12;
    return 13;
}

static void fmtf(char *o, size_t cap, float f) {
    if (isnan(f)) f = 0;
    if (isinf(f)) f = f > 0 ? 3.402823466e38f : -3.402823466e38f;
    char s[48]; snprintf(s, sizeof s, "%.9g", (double)f);
    snprintf(o, cap, "%s%s", s, strpbrk(s, ".eEn") ? "" : ".0");
}

static int nonuniform(const Tr *t) {
    for (int i = 0; i < t->nest; i++) if (t->nonuni[i]) return 1;
    return 0;
}

/* register name of a source (no swizzle, no modifier), num offset by `plus` (the m4x4 rows) */
static void reg_name(Tr *t, uint32_t tok, uint32_t rel, int plus, char *o, size_t cap) {
    int ty = rtype(tok), n = rnum(tok) + plus;
    switch (ty) {
    case 0:
        if (n >= 32) { fail(t, "temp r%d", n); n = 0; }
        t->temps |= 1u << n; snprintf(o, cap, "r%d", n); return;
    case 1:
        if (!t->ps) {
            if (n < 16 && (t->vs_in >> n & 1)) snprintf(o, cap, "v%d", n);
            else snprintf(o, cap, "vec4f(0.0, 0.0, 0.0, 1.0)");
        } else if (n < 16 && t->in_loc[n] >= 0) snprintf(o, cap, "v%d", n);
        else snprintf(o, cap, "vec4f(0.0)");
        return;
    case 2: case 11: case 12: case 13: {
        if (ty == 11) n += 2048; else if (ty == 12) n += 4096; else if (ty == 13) n += 6144;
        const char *bank = t->ps ? "PK.c" : "VK.c";
        int max = t->ps ? 224 : 256;
        if (tok & 0x2000u) {
            char ix[32];
            int rty = rtype(rel);
            char comp = "xyzw"[(rel >> 16) & 3];
            if (t->major < 2 || rty == 3) { t->a0 = 1; snprintf(ix, sizeof ix, "a0.%c", t->major < 2 ? 'x' : comp); }
            else if (rty == 15) { t->aL = 1; snprintf(ix, sizeof ix, "aL"); }
            else { fail(t, "relative register type %d", rty); snprintf(ix, sizeof ix, "0"); }
            if (n < 256 && t->def_f[n]) t->rel_def = 1;
            snprintf(o, cap, "%s[clamp(%s + %d, 0, %d)]", bank, ix, n, max - 1);
            return;
        }
        if (n < 256 && t->def_f[n]) snprintf(o, cap, "D%d", n);
        else if (n < max) snprintf(o, cap, "%s[%d]", bank, n);
        else snprintf(o, cap, "vec4f(0.0)");
        return; }
    case 3:
        if (!t->ps) { t->a0 = 1; snprintf(o, cap, "vec4f(a0)"); return; }
        if (n < 8 && (t->ps_t >> n & 1)) snprintf(o, cap, "t%d", n);
        else snprintf(o, cap, "vec4f(0.0)");
        return;
    case 15: t->aL = 1; snprintf(o, cap, "vec4f(f32(aL))"); return;
    case 17:
        if (n == 0) { t->vpos = 1; snprintf(o, cap, "vpos"); return; }
        if (n == 1) { t->vface = 1; snprintf(o, cap, "vface"); return; }
        break;
    case 0 + 4: case 5: case 6:   /* vertex outputs read back (vs_3_0 can) */
        break;
    default: break;
    }
    fail(t, "source register type %d", ty);
    snprintf(o, cap, "vec4f(0.0)");
}

static void swz(uint32_t tok, char *o) {
    uint32_t sw = (tok >> 16) & 0xFF;
    if (sw == 0xE4u) { o[0] = 0; return; }
    o[0] = '.';
    for (int i = 0; i < 4; i++) o[1 + i] = "xyzw"[(sw >> (2 * i)) & 3];
    o[5] = 0;
}

static void src_str(Tr *t, uint32_t tok, uint32_t rel, char *o, size_t cap) {
    char r[160], s[8], b[200];
    reg_name(t, tok, rel, 0, r, sizeof r);
    swz(tok, s);
    snprintf(b, sizeof b, "%s%s", r, s);
    switch ((tok >> 24) & 0xF) {
    case 1:  snprintf(o, cap, "(-%s)", b); break;
    case 2:  snprintf(o, cap, "(%s - 0.5)", b); break;
    case 3:  snprintf(o, cap, "(0.5 - %s)", b); break;
    case 4:  snprintf(o, cap, "(2.0 * (%s - 0.5))", b); break;
    case 5:  snprintf(o, cap, "(-2.0 * (%s - 0.5))", b); break;
    case 6:  snprintf(o, cap, "(1.0 - %s)", b); break;
    case 7:  snprintf(o, cap, "(2.0 * %s)", b); break;
    case 8:  snprintf(o, cap, "(-2.0 * %s)", b); break;
    case 11: snprintf(o, cap, "abs(%s)", b); break;
    case 12: snprintf(o, cap, "(-abs(%s))", b); break;
    case 0:  snprintf(o, cap, "%s", b); break;
    default: fail(t, "source modifier %u", (tok >> 24) & 0xF); snprintf(o, cap, "%s", b); break;
    }
}

/* an integer constant register's value (vec4i) */
static void int_str(Tr *t, uint32_t tok, char *o, size_t cap) {
    int n = rnum(tok);
    if (rtype(tok) != 7 || n >= 16) { fail(t, "integer register type %d", rtype(tok)); snprintf(o, cap, "vec4i(0)"); return; }
    if (t->def_i[n]) snprintf(o, cap, "vec4i(%d, %d, %d, %d)", t->defi[n][0], t->defi[n][1], t->defi[n][2], t->defi[n][3]);
    else snprintf(o, cap, "DK.%ci[%d]", t->ps ? 'p' : 'v', n);
}

/* a boolean condition: a BOOL constant or the predicate */
static void bool_str(Tr *t, uint32_t tok, char *o, size_t cap) {
    int n = rnum(tok), ty = rtype(tok);
    if (ty == 14 && n < 16) {
        if (t->def_b[n]) snprintf(o, cap, "%s", t->defb[n] ? "true" : "false");
        else snprintf(o, cap, "(DK.%cb[%d][%d] != 0u)", t->ps ? 'p' : 'v', n / 4, n % 4);
        return;
    }
    if (ty == 19) {
        char s[8]; swz(tok, s);
        t->p0 = 1;
        snprintf(o, cap, "%s(p0%s.x)", ((tok >> 24) & 0xF) == 13 ? "!" : "", s);
        return;
    }
    fail(t, "condition register type %d", ty);
    snprintf(o, cap, "false");
}

static const char *cmp_op(uint32_t ins) {
    switch ((ins >> 16) & 7) { case 1: return ">"; case 2: return "=="; case 3: return ">="; case 4: return "<";
                               case 5: return "!="; case 6: return "<="; default: return NULL; }
}

static void indent(Tr *t) { for (int i = 0; i <= t->nest; i++) put(&t->body, "  "); }

/* store `val` (a vec4f expression; vec4<bool> for p0) to the destination */
static void store(Tr *t, uint32_t dst, const char *val, const char *pred) {
    int ty = rtype(dst), n = rnum(dst), sat = (dst >> 20) & 1;
    uint32_t mask = (dst >> 16) & 0xF;
    char name[32]; int kind = 0;   /* 0 float vec4, 1 a0, 2 p0 (oDepth: store_depth) */
    switch (ty) {
    case 0: if (n >= 32) { fail(t, "temp r%d", n); return; } t->temps |= 1u << n; snprintf(name, sizeof name, "r%d", n); break;
    case 3: if (t->ps) { fail(t, "write to t%d", n); return; } t->a0 = 1; kind = 1; snprintf(name, sizeof name, "a0"); break;   /* mova, or vs_1_1's mov */
    case 4: if (n == 0) snprintf(name, sizeof name, "oPos"); else if (n == 1) snprintf(name, sizeof name, "oFog");
            else { t->dropped = 1; snprintf(name, sizeof name, "dropv"); } break;
    case 5: snprintf(name, sizeof name, "oD%d", n & 1); break;
    case 6:
        if (t->major >= 3) {
            if (n >= 16 || t->out_loc[n] == -3) { t->dropped = 1; snprintf(name, sizeof name, "dropv"); }
            else snprintf(name, sizeof name, "o%d", n);
        } else if (n < 8) snprintf(name, sizeof name, "oT%d", n);
        else { t->dropped = 1; snprintf(name, sizeof name, "dropv"); }
        break;
    case 8: if (n >= 4) { fail(t, "oC%d", n); return; } t->oc |= 1u << n; snprintf(name, sizeof name, "oC%d", n); break;
    case 19: t->p0 = 1; kind = 2; snprintf(name, sizeof name, "p0"); break;
    default: fail(t, "destination register type %d", ty); return;
    }
    indent(t);
    char v[8300];
    if (sat && kind == 0) snprintf(v, sizeof v, "saturate(%s)", val); else snprintf(v, sizeof v, "%s", val);
    if (mask == 0xF && !pred && kind == 0) { put(&t->body, "%s = %s;\n", name, v); return; }
    put(&t->body, "{ let q = %s;", v);
    for (int i = 0; i < 4; i++) {
        if (!(mask >> i & 1)) continue;
        char c = "xyzw"[i];
        if (pred) put(&t->body, " if (%s.%c) {", pred, c);
        if (kind == 1) put(&t->body, " a0.%c = i32(floor(q.%c + 0.5));", c, c);
        else put(&t->body, " %s.%c = q.%c;", name, c, c);
        if (pred) put(&t->body, " }");
    }
    put(&t->body, " }\n");
}

static void store_depth(Tr *t, uint32_t dst, const char *val) {
    int sat = (dst >> 20) & 1;
    t->odepth = 1;
    indent(t);
    put(&t->body, sat ? "oDepth = saturate((%s).x);\n" : "oDepth = (%s).x;\n", val);
}

/* the texture read `texld`-like ops make; sampler s of the shader's stage */
static void tex_expr(Tr *t, int ldl, const char *coord, const char *lod, int s, char *o, size_t cap) {
    uint32_t dims = t->ps ? t->info->samp : t->info->vsamp;
    int max = t->ps ? 16 : 4;
    if (s >= max) { fail(t, "sampler s%d", s); snprintf(o, cap, "vec4f(0.0)"); return; }
    int dim = (int)(dims >> (2 * s) & 3);
    if (!dim) { dim = 1; if (t->ps) t->info->samp |= 1u << (2 * s); else t->info->vsamp |= 1u << (2 * s); }
    const char *c = dim == 1 ? "xy" : "xyz";
    char tn[16];
    snprintf(tn, sizeof tn, "%s%d", t->ps ? "s" : "vs", s);
    if (!t->ps || ldl || nonuniform(t))
        snprintf(o, cap, "textureSampleLevel(%s_t, %s_s, (%s).%s, %s)", tn, tn, coord, c, ldl && lod ? lod : "0.0");
    else snprintf(o, cap, "textureSample(%s_t, %s_s, (%s).%s)", tn, tn, coord, c);
}

static int has_dst(uint32_t op) {
    switch (op) {
    case 25: case 26: case 27: case 28: case 29: case 30: case 38: case 39: case 40: case 41: case 42: case 43:
    case 44: case 45: case 65: case 96: case 0: return 0;
    default: return 1;
    }
}

static void emit(Tr *t, const uint32_t *p, int L) {
    uint32_t ins = *p, op = ins & 0xFFFFu;
    int pred = (ins >> 28) & 1, idx = 1, ns = 0;
    uint32_t dst = 0, ptok = 0, s[4] = { 0 }, rel[4] = { 0 };
    if (has_dst(op) && idx <= L) { dst = p[idx++]; if (dst & 0x2000u) { fail(t, "relative destination"); return; } }
    if (pred && idx <= L) ptok = p[idx++];
    while (idx <= L && ns < 4) {
        s[ns] = p[idx++];
        if ((s[ns] & 0x2000u) && t->major >= 2 && idx <= L) rel[ns] = p[idx++];
        ns++;
    }
    char a[1024] = "", b[1024] = "", c[1024] = "", d[1024] = "", e[8192] = "", pv[64] = "";   /* e holds any mix of a..d */
    /* pv names the predicate vector (with its swizzle, maybe negated) for a per-component store */
    if (pred) {
        char sw[8]; swz(ptok, sw); t->p0 = 1;
        snprintf(pv, sizeof pv, "%sp0%s", ((ptok >> 24) & 0xF) == 13 ? "!" : "", sw);
    }
    int tex = op == 66 || op == 95 || op == 93;
    if (ns > 0 && !(op >= 38 && op <= 40) && op != 27 && op != 96) src_str(t, s[0], rel[0], a, sizeof a);
    if (ns > 1 && !tex && op != 27) src_str(t, s[1], rel[1], b, sizeof b);
    if (ns > 2 && !tex) src_str(t, s[2], rel[2], c, sizeof c);
    if (ns > 3 && op == 93) { src_str(t, s[2], rel[2], c, sizeof c); src_str(t, s[3], rel[3], d, sizeof d); }
    const char *P = pred ? pv : NULL;
    switch (op) {
    case 0: return;
    case 1:  snprintf(e, sizeof e, "%s", a); break;
    case 2:  snprintf(e, sizeof e, "(%s + %s)", a, b); break;
    case 3:  snprintf(e, sizeof e, "(%s - %s)", a, b); break;
    case 4:  snprintf(e, sizeof e, "(%s * %s + %s)", a, b, c); break;
    case 5:  snprintf(e, sizeof e, "(%s * %s)", a, b); break;
    case 6:  snprintf(e, sizeof e, "rcp4(%s)", a); break;
    case 7:  snprintf(e, sizeof e, "rsq4(%s)", a); break;
    case 8:  snprintf(e, sizeof e, "vec4f(dot((%s).xyz, (%s).xyz))", a, b); break;
    case 9:  snprintf(e, sizeof e, "vec4f(dot(%s, %s))", a, b); break;
    case 10: snprintf(e, sizeof e, "min(%s, %s)", a, b); break;
    case 11: snprintf(e, sizeof e, "max(%s, %s)", a, b); break;
    case 12: snprintf(e, sizeof e, "select(vec4f(0.0), vec4f(1.0), %s < %s)", a, b); break;
    case 13: snprintf(e, sizeof e, "select(vec4f(0.0), vec4f(1.0), %s >= %s)", a, b); break;
    case 14: case 78: snprintf(e, sizeof e, "exp2(%s)", a); break;
    case 15: case 79: snprintf(e, sizeof e, "log4(%s)", a); break;
    case 16: snprintf(e, sizeof e, "lit4(%s)", a); break;
    case 17: snprintf(e, sizeof e, "vec4f(1.0, (%s).y * (%s).y, (%s).z, (%s).w)", a, b, a, b); break;
    case 18: snprintf(e, sizeof e, "mix(%s, %s, %s)", c, b, a); break;
    case 19: snprintf(e, sizeof e, "fract(%s)", a); break;
    case 20: case 21: case 22: case 23: case 24: {
        int rows = op == 20 ? 4 : op == 21 ? 3 : op == 22 ? 4 : op == 23 ? 3 : 2, v3 = op >= 22;
        WB w = { e, 0, sizeof e, 1 };
        put(&w, "vec4f(");
        for (int r = 0; r < 4; r++) {
            if (r < rows) {
                char row[160]; reg_name(t, s[1], rel[1], r, row, sizeof row);
                put(&w, "%sdot((%s)%s, %s%s)", r ? ", " : "", a, v3 ? ".xyz" : "", row, v3 ? ".xyz" : "");
            } else put(&w, ", 0.0");
        }
        put(&w, ")");
        if (!w.ok) fail(t, "expression too long");
        break; }
    case 32: snprintf(e, sizeof e, "pow(abs(%s), %s)", a, b); break;
    case 33: snprintf(e, sizeof e, "vec4f(cross((%s).xyz, (%s).xyz), 0.0)", a, b); break;
    case 34: snprintf(e, sizeof e, "sign(%s)", a); break;
    case 35: snprintf(e, sizeof e, "abs(%s)", a); break;
    case 36: snprintf(e, sizeof e, "nrm4(%s)", a); break;
    case 37: snprintf(e, sizeof e, "vec4f(cos((%s).x), sin((%s).x), 0.0, 0.0)", a, a); break;
    case 46: snprintf(e, sizeof e, "%s", a); break;                      /* mova: store rounds */
    case 88: snprintf(e, sizeof e, "select(%s, %s, %s >= vec4f(0.0))", c, b, a); break;
    case 90: snprintf(e, sizeof e, "vec4f(dot((%s).xy, (%s).xy) + (%s).x)", a, b, c); break;
    case 91: case 92:
        if (!t->ps || nonuniform(t)) snprintf(e, sizeof e, "vec4f(0.0)");
        else snprintf(e, sizeof e, "%s(%s)", op == 91 ? "dpdx" : "dpdy", a);
        break;
    case 66: case 95: case 93: {
        if (ns < 2) { fail(t, "texld operands"); return; }
        int sn = rnum(s[1]);
        uint32_t ctl = (ins >> 16) & 3;
        char co[2200], lod[1100] = "", sw[8], tx[4096];
        if (op == 66 && ctl == 1) {
            uint32_t dims = t->ps ? t->info->samp : t->info->vsamp;
            if ((dims >> (2 * sn) & 3) <= 1) snprintf(co, sizeof co, "vec4f((%s).xy / (%s).w, 0.0, 0.0)", a, a);
            else snprintf(co, sizeof co, "%s", a);
        } else snprintf(co, sizeof co, "%s", a);
        if (op == 95) snprintf(lod, sizeof lod, "(%s).w", a);
        if (op == 66 && ctl == 2 && t->ps && !nonuniform(t)) {
            uint32_t dims = t->info->samp; int dim = (int)(dims >> (2 * sn) & 3);
            if (!dim) { dim = 1; t->info->samp |= 1u << (2 * sn); }
            snprintf(tx, sizeof tx, "textureSampleBias(s%d_t, s%d_s, (%s).%s, (%s).w)", sn, sn, a, dim == 1 ? "xy" : "xyz", a);
        } else if (op == 93 && t->ps && !nonuniform(t)) {
            uint32_t dims = t->info->samp; int dim = (int)(dims >> (2 * sn) & 3);
            if (!dim) { dim = 1; t->info->samp |= 1u << (2 * sn); }
            const char *k = dim == 1 ? "xy" : "xyz";
            snprintf(tx, sizeof tx, "textureSampleGrad(s%d_t, s%d_s, (%s).%s, (%s).%s, (%s).%s)", sn, sn, a, k, c, k, d, k);
        } else tex_expr(t, op == 95, co, lod, sn, tx, sizeof tx);
        swz(s[1], sw);
        snprintf(e, sizeof e, "%s%s", tx, sw);
        break; }
    case 65: {                                                            /* texkill: the operand is a destination token */
        char r[160]; reg_name(t, s[0] & ~0x00FF0000u, 0, 0, r, sizeof r);
        t->kill = 1;
        indent(t); put(&t->body, "if (any((%s).xyz < vec3f(0.0))) { discard; }\n", r);
        return; }
    case 94: {                                                            /* setp */
        const char *k = cmp_op(ins);
        if (!k) { fail(t, "setp comparison"); return; }
        snprintf(e, sizeof e, "(%s %s %s)", a, k, b);
        break; }
    /* flow control */
    case 40: {
        char cnd[160]; bool_str(t, s[0], cnd, sizeof cnd);
        indent(t); put(&t->body, "if (%s) {\n", cnd);
        if (t->nest + 1 >= NSTACK) { fail(t, "nesting"); return; }
        t->nonuni[t->nest] = rtype(s[0]) == 19; t->is_loop[t->nest] = 0; t->nest++;
        return; }
    case 41: {
        const char *k = cmp_op(ins);
        if (!k) { fail(t, "ifc comparison"); return; }
        indent(t); put(&t->body, "if ((%s).x %s (%s).x) {\n", a, k, b);
        if (t->nest + 1 >= NSTACK) { fail(t, "nesting"); return; }
        t->nonuni[t->nest] = 1; t->is_loop[t->nest] = 0; t->nest++;
        return; }
    case 42:
        if (!t->nest) { fail(t, "else outside if"); return; }
        t->nest--; indent(t); put(&t->body, "} else {\n"); t->nest++;
        return;
    case 43: case 39:
        if (!t->nest) { fail(t, "end of a block outside one"); return; }
        t->nest--; indent(t); put(&t->body, "}\n");
        return;
    case 38: case 27: {
        char iv[160]; int_str(t, op == 38 ? s[0] : s[1], iv, sizeof iv);
        if (t->nest + 1 >= NSTACK) { fail(t, "nesting"); return; }
        int k = t->nloops++;
        indent(t);
        if (op == 38) put(&t->body, "for (var k%d = 0; k%d < (%s).x; k%d++) {\n", k, k, iv, k);
        else { t->aL = 1; put(&t->body, "aL = (%s).y; for (var k%d = 0; k%d < (%s).x; k%d++) {\n", iv, k, k, iv, k); }
        /* a loop with a breakc / breakp anywhere in it is not uniform (scanned in sh_wgsl) */
        t->nonuni[t->nest] = 0;
        t->is_loop[t->nest] = op == 27 ? 2 : 1;
        snprintf(t->loop_i[t->nest], sizeof t->loop_i[0], "%s", iv);
        t->nest++;
        return; }
    case 29:
        if (!t->nest || t->is_loop[t->nest - 1] != 2) { fail(t, "endloop"); return; }
        indent(t); put(&t->body, "aL += (%s).z;\n", t->loop_i[t->nest - 1]);
        t->nest--; indent(t); put(&t->body, "}\n");
        return;
    case 44: indent(t); put(&t->body, "break;\n"); return;
    case 45: {
        const char *k = cmp_op(ins);
        if (!k) { fail(t, "breakc comparison"); return; }
        indent(t); put(&t->body, "if ((%s).x %s (%s).x) { break; }\n", a, k, b);
        return; }
    case 96: {
        char cnd[160]; bool_str(t, s[0], cnd, sizeof cnd);
        indent(t); put(&t->body, "if (%s) { break; }\n", cnd);
        return; }
    case 25: case 26: case 28: case 30: fail(t, "subroutines (opcode %u)", op); return;
    default: fail(t, "opcode %u", op); return;
    }
    if (rtype(dst) == 9) { store_depth(t, dst, e); return; }
    store(t, dst, e, P);
}

int sh_wgsl(const uint32_t *code, uint32_t ntok, char *out, size_t cap, ShInfo *info, char *err, size_t errcap) {
    static Tr T;          /* large; one translation at a time (gpu_rec.c holds its lock) */
    Tr *t = &T;
    memset(t, 0, sizeof *t);
    memset(info, 0, sizeof *info);
    if (err && errcap) err[0] = 0;
    t->err = err; t->errcap = errcap; t->info = info;
    if (!code || ntok < 2 || cap < 4096) { fail(t, "no code"); return 0; }
    t->code = code; t->end = code + ntok;
    t->ps = (code[0] >> 16) == 0xFFFFu;
    t->major = (int)((code[0] >> 8) & 0xFF);
    info->kind = (uint32_t)t->ps;
    if ((code[0] >> 16) != 0xFFFFu && (code[0] >> 16) != 0xFFFEu) { fail(t, "not a shader"); return 0; }
    if ((t->ps && t->major < 2) || t->major < 1 || t->major > 3) { fail(t, "%cs_%d_%d", t->ps ? 'p' : 'v', t->major, (int)(code[0] & 0xFF)); return 0; }
    for (int i = 0; i < 16; i++) { t->in_loc[i] = -1; t->out_loc[i] = -3; }

    /* declarations and definitions; which loops break on a varying value */
    int depthv = 0, loopstack[NSTACK], nl = 0, nonuni_loop[256] = { 0 }, nloop = 0;
    for (const uint32_t *p = code + 1; p < t->end && *p != 0x0000FFFFu; ) {
        uint32_t op = *p & 0xFFFFu; int L = ilen(t, p);
        if (p + 1 + L > t->end) { fail(t, "truncated"); return 0; }
        if (op == 31 && L >= 2) {
            uint32_t u = p[1], reg = p[2]; int ty = rtype(reg), n = rnum(reg);
            int usage = (int)(u & 0x1F), index = (int)((u >> 16) & 0xF);
            if (ty == 1 && n < 16) {
                if (!t->ps) { t->vs_in |= 1u << n; info->in[n] = (uint32_t)usage | (uint32_t)index << 8 | 0x10000u; }
                else t->in_loc[n] = t->major >= 3 ? sem_loc(usage, index) : 10 + (n & 1);
            } else if (ty == 3 && t->ps && n < 8) t->ps_t |= 1u << n;
            else if (ty == 6 && !t->ps && n < 16) t->out_loc[n] = usage == 0 && index == 0 ? -1 : usage == 4 ? -2 : sem_loc(usage, index);
            else if (ty == 10) {
                uint32_t tt = (u >> 27) & 0xF, dim = tt == 3 ? 2 : tt == 4 ? 3 : 1;
                if (t->ps && n < 16) info->samp |= dim << (2 * n);
                else if (!t->ps && n < 4) info->vsamp |= dim << (2 * n);
            } else if (ty == 17 && n == 0) t->vpos = 1;
            else if (ty == 17 && n == 1) t->vface = 1;
        } else if (op == 81 && L >= 5) {
            int n = rnum(p[1]);
            if (n < 256) { t->def_f[n] = 1; memcpy(t->defv[n], p + 2, 16); }
        } else if (op == 48 && L >= 5) {
            int n = rnum(p[1]);
            if (n < 16) { t->def_i[n] = 1; memcpy(t->defi[n], p + 2, 16); }
        } else if (op == 47 && L >= 2) {
            int n = rnum(p[1]);
            if (n < 16) { t->def_b[n] = 1; t->defb[n] = p[2]; }
        } else if (op == 38 || op == 27) {
            if (nl < NSTACK && nloop < 256) loopstack[nl++] = nloop++;
        } else if (op == 39 || op == 29) { if (nl) nl--; }
        else if ((op == 45 || op == 96) && nl) for (int i = 0; i < nl; i++) nonuni_loop[loopstack[i]] = 1;
        (void)depthv;
        p += 1 + L;
    }
    if (t->fail) return 0;

    /* the body */
    char *bodybuf = (char *)out;            /* written to the end of `out`, moved after the header */
    size_t bcap = cap / 2;
    t->body = (WB){ bodybuf + cap - bcap, 0, bcap, 1 };
    for (const uint32_t *p = code + 1; p < t->end && *p != 0x0000FFFFu && !t->fail; ) {
        uint32_t op = *p & 0xFFFFu; int L = ilen(t, p);
        if (op != 0xFFFEu && op != 31 && op != 81 && op != 48 && op != 47 && op != 0) {
            if (op == 38 || op == 27) {
                int k = t->nloops;
                emit(t, p, L);
                if (t->nest && k < 256) t->nonuni[t->nest - 1] = nonuni_loop[k];
            } else emit(t, p, L);
        }
        p += 1 + L;
    }
    if (!t->fail && t->nest) fail(t, "unclosed block");
    if (!t->body.ok) fail(t, "module too long");
    if (t->fail) return 0;
    if (t->odepth) info->flags |= SHF_DEPTH;
    if (t->kill) info->flags |= SHF_KILL;

    /* the module: header, then the body */
    char *hb = out;
    size_t hcap = cap - bcap;
    WB h = { hb, 0, hcap, 1 };
    put(&h, "// %cs_%d_%d%s\n", t->ps ? 'p' : 'v', t->major, (int)(code[0] & 0xFF),
        t->rel_def ? " (relative addressing reads the set constants, not this shader's defs)" : "");
    put(&h, "struct VKs { c: array<vec4f, 256> }\nstruct PKs { c: array<vec4f, 224> }\n"
            "struct DKs { vi: array<vec4i, 16>, pi: array<vec4i, 16>, vb: array<vec4u, 4>, pb: array<vec4u, 4>, vp: vec4f, at: vec4f }\n"
            "@group(0) @binding(0) var<uniform> VK: VKs;\n@group(0) @binding(1) var<uniform> PK: PKs;\n"
            "@group(0) @binding(2) var<uniform> DK: DKs;\n");
    put(&h, "fn rcp4(a: vec4f) -> vec4f { return select(vec4f(1.0) / a, vec4f(3.4e38), a == vec4f(0.0)); }\n"
            "fn rsq4(a: vec4f) -> vec4f { return select(inverseSqrt(abs(a)), vec4f(3.4e38), a == vec4f(0.0)); }\n"
            "fn log4(a: vec4f) -> vec4f { return select(log2(abs(a)), vec4f(-3.4e38), a == vec4f(0.0)); }\n"
            "fn nrm4(a: vec4f) -> vec4f { let d = dot(a.xyz, a.xyz); return a * select(inverseSqrt(d), 0.0, d <= 0.0); }\n"
            "fn lit4(a: vec4f) -> vec4f { return vec4f(1.0, max(a.x, 0.0), select(0.0, pow(max(a.y, 1e-37), a.w), a.x > 0.0 && a.y > 0.0), 1.0); }\n");
    for (int n = 0; n < 256; n++) if (t->def_f[n]) {
        char x[4][64];
        for (int i = 0; i < 4; i++) fmtf(x[i], sizeof x[i], t->defv[n][i]);
        put(&h, "const D%d = vec4f(%s, %s, %s, %s);\n", n, x[0], x[1], x[2], x[3]);
    }
    uint32_t dims = t->ps ? info->samp : info->vsamp;
    for (int s = 0; s < (t->ps ? 16 : 4); s++) {
        int dim = (int)(dims >> (2 * s) & 3);
        if (!dim) continue;
        int bnd = (t->ps ? 0 : 32) + 2 * s;
        const char *ty = dim == 1 ? "texture_2d<f32>" : dim == 2 ? "texture_cube<f32>" : "texture_3d<f32>";
        put(&h, "@group(1) @binding(%d) var %s%d_t: %s;\n@group(1) @binding(%d) var %s%d_s: sampler;\n",
            bnd, t->ps ? "s" : "vs", s, ty, bnd + 1, t->ps ? "s" : "vs", s);
    }
    put(&h, "struct VO { @builtin(position) pos: vec4f");
    for (int l = 0; l < SH_VARYINGS; l++) put(&h, ", @location(%d) l%d: vec4f", l, l);
    put(&h, " }\n");
    if (!t->ps) {
        put(&h, "fn vfix(a: vec4f, s: f32, n: u32, w: bool) -> vec4f {\n"
                "  let b = select(a, a.zyxw, w);\n"
                "  return vec4f(b.x * s, select(b.y, b.y * s, n > 1u), select(b.z, b.z * s, n > 2u), select(b.w, b.w * s, n > 3u));\n}\n");
        for (int r = 0; r < 16; r++) if (t->vs_in >> r & 1)
            put(&h, "override VS%d: f32 = 1.0;\noverride VC%d: u32 = 4u;\noverride VW%d: bool = false;\n", r, r, r);
        put(&h, "struct VI { @builtin(vertex_index) vid: u32");
        for (int r = 0; r < 16; r++) if (t->vs_in >> r & 1) put(&h, ", @location(%d) a%d: vec4f", r, r);
        put(&h, " }\n@vertex fn main(i: VI) -> VO {\n");
        for (int r = 0; r < 16; r++) if (t->vs_in >> r & 1) put(&h, "  let v%d = vfix(i.a%d, VS%d, VC%d, VW%d);\n", r, r, r, r, r);
        if (t->major >= 3) {
            for (int n = 0; n < 16; n++) if (t->out_loc[n] != -3) put(&h, "  var o%d = vec4f(0.0);\n", n);
        } else put(&h, "  var oPos = vec4f(0.0, 0.0, 0.0, 1.0); var oFog = vec4f(1.0); var oD0 = vec4f(1.0); var oD1 = vec4f(0.0);\n"
                       "  var oT0 = vec4f(0.0); var oT1 = vec4f(0.0); var oT2 = vec4f(0.0); var oT3 = vec4f(0.0);\n"
                       "  var oT4 = vec4f(0.0); var oT5 = vec4f(0.0); var oT6 = vec4f(0.0); var oT7 = vec4f(0.0);\n");
    } else {
        put(&h, "struct PI { @builtin(position) fp: vec4f, @builtin(front_facing) ff: bool");
        uint32_t locs = 0;
        for (int n = 0; n < 16; n++) if (t->in_loc[n] >= 0) {
            if (locs >> t->in_loc[n] & 1) continue;
            locs |= 1u << t->in_loc[n];
            put(&h, ", @location(%d) l%d: vec4f", t->in_loc[n], t->in_loc[n]);
        }
        for (int n = 0; n < 8; n++) if (t->ps_t >> n & 1 && !(locs >> n & 1)) { locs |= 1u << n; put(&h, ", @location(%d) l%d: vec4f", n, n); }
        put(&h, " }\nstruct PO { @location(0) c0: vec4f");
        for (int k = 1; k < 4; k++) if (t->oc >> k & 1) put(&h, ", @location(%d) c%d: vec4f", k, k);
        if (t->odepth) put(&h, ", @builtin(frag_depth) depth: f32");
        put(&h, " }\n"
                "fn atest(a: f32) -> bool {\n"
                "  let r = DK.at.x;\n"
                "  switch (u32(DK.at.y)) {\n"
                "    case 1u: { return false; } case 2u: { return a < r; } case 3u: { return a == r; } case 4u: { return a <= r; }\n"
                "    case 5u: { return a > r; } case 6u: { return a != r; } case 7u: { return a >= r; } default: { return true; }\n"
                "  }\n}\n"
                "@fragment fn main(i: PI) -> PO {\n");
        for (int n = 0; n < 16; n++) if (t->in_loc[n] >= 0) put(&h, "  let v%d = i.l%d;\n", n, t->in_loc[n]);
        for (int n = 0; n < 8; n++) if (t->ps_t >> n & 1) put(&h, "  let t%d = i.l%d;\n", n, n);
        if (t->vpos) put(&h, "  let vpos = vec4f(i.fp.xy - vec2f(0.5), 0.0, 0.0);\n");
        if (t->vface) put(&h, "  let vface = vec4f(select(-1.0, 1.0, i.ff));\n");
        put(&h, "  var oC0 = vec4f(0.0); var oC1 = vec4f(0.0); var oC2 = vec4f(0.0); var oC3 = vec4f(0.0); var oDepth = i.fp.z;\n");
    }
    for (int r = 0; r < 32; r++) if (t->temps >> r & 1) put(&h, "  var r%d = vec4f(0.0);\n", r);
    if (t->a0) put(&h, "  var a0 = vec4i(0);\n");
    if (t->aL) put(&h, "  var aL = 0;\n");
    if (t->p0) put(&h, "  var p0 = vec4<bool>(false);\n");
    if (t->dropped) put(&h, "  var dropv = vec4f(0.0);\n");
    if (!h.ok) { fail(t, "module too long"); return 0; }
    /* move the body right after the header, then the epilogue */
    if (h.n + t->body.n + 2048 > cap) { fail(t, "module too long"); return 0; }
    memmove(out + h.n, t->body.p, t->body.n);
    WB w = { out, h.n + t->body.n, cap, 1 };
    out[w.n] = 0;
    if (!t->ps) {
        put(&w, "  var o: VO;\n");
        if (t->major >= 3) {
            int havepos = 0;
            for (int l = 0; l < SH_VARYINGS; l++) put(&w, "  o.l%d = vec4f(%s);\n", l, l == 10 ? "1.0" : "0.0");
            for (int n = 0; n < 16; n++) {
                if (t->out_loc[n] == -1) { put(&w, "  let oPos = o%d;\n", n); havepos = 1; }
                else if (t->out_loc[n] >= 0) put(&w, "  o.l%d = o%d;\n", t->out_loc[n], n);
            }
            if (!havepos) put(&w, "  let oPos = vec4f(0.0, 0.0, 0.0, 1.0);\n");
        } else {
            for (int l = 0; l < 8; l++) put(&w, "  o.l%d = oT%d;\n", l, l);
            put(&w, "  o.l8 = vec4f(0.0); o.l9 = vec4f(0.0); o.l10 = oD0; o.l11 = oD1; o.l12 = vec4f(oFog.x); o.l13 = vec4f(0.0);\n");
        }
        /* D3D9 samples a pixel at its corner, WebGPU at its centre: move the picture half a pixel */
        put(&w, "  let hp = select(vec2f(0.0), vec2f(1.0, -1.0) / max(DK.vp.xy, vec2f(1.0)), DK.vp.z != 0.0);\n"
                "  o.pos = vec4f(oPos.xy + hp * oPos.w, oPos.zw);\n  return o;\n}\n");
    } else {
        put(&w, "  if (!atest(oC0.a)) { discard; }\n  var o: PO;\n  o.c0 = oC0;\n");
        for (int k = 1; k < 4; k++) if (t->oc >> k & 1) put(&w, "  o.c%d = oC%d;\n", k, k);
        if (t->odepth) put(&w, "  o.depth = oDepth;\n");
        put(&w, "  return o;\n}\n");
    }
    if (!w.ok) { fail(t, "module too long"); return 0; }
    return (int)w.n;
}
