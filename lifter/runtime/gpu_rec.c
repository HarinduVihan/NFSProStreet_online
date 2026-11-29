/* The D3D9 command stream (gpu_rec.h): every device call a renderer needs,
 * with the resources it uses defined and filled right before they are used.
 *
 * com.c calls gpu_rec_call after each COM method.  The recorder keeps the
 * device state (so a stream can start at any frame with a snapshot), tracks
 * what the game wrote through Lock / LockRect, and writes commands to a sink:
 *
 *   wasm      PROSTREET_GPU=1: a ring in memory that the page replays with
 *             WebGPU (GrCtl, registered through plat_gpu_ring).  Nothing is
 *             written until the page attaches; then the game waits for the
 *             page when the ring is full or GR_MAX_AHEAD frames are queued.
 *   native    PROSTREET_GPUREC=<file>: the stream in a file, for frames
 *             PROSTREET_GPUREC_FRAMES=A-B (default the whole run), which
 *             web/tools/gpurec.mjs reads.
 *
 * Without either variable gpu_rec_enabled() is 0 and nothing here runs.
 * Recording only reads guest memory: it allocates nothing the game can see. */
#include "rt.h"
#include "platform.h"
#include "cpu.h"
#include "com_if.h"
#include "gpu_rec.h"
#include "sh_wgsl.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

extern unsigned com_iface_of(uint32_t obj);
extern int com_tex_desc(uint32_t tex, uint32_t d[6]);
extern uint32_t com_tex_index_data(uint32_t tex, uint32_t index, uint32_t *w, uint32_t *h, uint32_t *pitch, uint32_t *rows);
extern int com_surf_desc(uint32_t s, uint32_t d[6]);
extern uint32_t com_surf_mem(uint32_t s, uint32_t *pitch, uint32_t *rows);
extern uint32_t com_buf_data(uint32_t buf, uint32_t *len, uint32_t *fmt);
extern void com_dev_surfaces(uint32_t *bb, uint32_t *ds);

#define A(i) MR32(c->esp + 4u * (uint32_t)(i))
#define AF(i) MRF32(c->esp + 4u * (uint32_t)(i))
#define CHUNK (1u << 20)               /* the most bytes of data one command carries */

static int g_on = -1;                  /* -1 not decided yet, 0 off, 1 tracking */
static int g_rec;                      /* commands are being written */
static long g_frame;                   /* Presents seen */
static long g_from = 0, g_to = -1;     /* native: the frames to record */
static FILE *g_file;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_bytes, g_cmds, g_draws;
static unsigned g_shader_ok, g_shader_fail;

/* ---- sinks --------------------------------------------------------------- */

static GrCtl *g_ctl;                   /* wasm: the ring */
static uint8_t *g_ring;
static uint32_t g_head;                /* bytes written, published to g_ctl->head now and then */
static uint32_t g_pub;                 /* g_head at the last publish */
static uint8_t *g_stage; static uint32_t g_stage_cap;   /* native: the command being built */

#ifdef __wasm__
static void ring_wait(int32_t *addr, int32_t seen) {
    g_ctl->waits++;
    __builtin_wasm_memory_atomic_wait32((int *)addr, seen, 50 * 1000 * 1000);   /* 50 ms, then look again */
}
#endif
static void publish(void) {
    if (!g_ctl || g_pub == g_head) return;
    __atomic_store_n(&g_ctl->head, (int32_t)g_head, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&g_ctl->bell, 1, __ATOMIC_SEQ_CST);
#ifdef __wasm__
    __builtin_wasm_memory_atomic_notify((int *)&g_ctl->bell, 1u << 30);
#endif
    g_pub = g_head;
}
#ifdef __wasm__
/* room for n bytes at the head, the page having consumed what it needs to free */
static void ring_room(uint32_t n) {
    for (;;) {
        int32_t tail = __atomic_load_n(&g_ctl->tail, __ATOMIC_SEQ_CST);
        if (g_head + n - (uint32_t)tail <= g_ctl->cap) return;
        publish();
        ring_wait(&g_ctl->tail, tail);
    }
}
#endif

/* Space for a command of `len` payload bytes (a multiple of 8): its header is
 * filled; the caller writes the payload, then calls cmd_end. */
static uint8_t *cmd_begin(uint32_t op, uint32_t len) {
    uint32_t n = 8u + len;
    uint8_t *p;
    if (g_ctl) {
#ifdef __wasm__
        uint32_t cap = g_ctl->cap, off = g_head & (cap - 1u);
        if (off + n > cap) {                           /* never wrap: pad to the end */
            ring_room(cap - off);
            GrHdr pad = { GR_PAD, cap - off - 8u };
            memcpy(g_ring + off, &pad, 8);
            g_head += cap - off; off = 0;
        }
        ring_room(n);
        p = g_ring + off;
#else
        return NULL;
#endif
    } else {
        if (n > g_stage_cap) { g_stage = realloc(g_stage, n); g_stage_cap = g_stage ? n : 0; if (!g_stage) return NULL; }
        p = g_stage;
    }
    GrHdr h = { op, len };
    memcpy(p, &h, 8);
    return p + 8;
}
static void cmd_end(uint32_t len) {
    uint32_t n = 8u + len;
    g_bytes += n; g_cmds++;
    if (g_ctl) {
        g_head += n;
        if (g_head - g_pub >= (1u << 20)) publish();
    } else if (g_file) fwrite(g_stage, 1, n, g_file);
}

/* a command of `nw` words and `nb` bytes after them (padded) */
static void cmd(uint32_t op, const uint32_t *w, uint32_t nw, const void *bytes, uint32_t nb) {
    uint32_t len = (4u * nw + nb + 7u) & ~7u;
    uint8_t *p = cmd_begin(op, len);
    if (!p) return;
    memcpy(p, w, 4u * nw);
    if (nb) memcpy(p + 4u * nw, bytes, nb);
    memset(p + 4u * nw + nb, 0, len - 4u * nw - nb);
    cmd_end(len);
}
#define CMD(op, ...) do { const uint32_t w_[] = { __VA_ARGS__ }; cmd((op), w_, sizeof w_ / 4u, NULL, 0); } while (0)

/* ---- the objects the stream has defined ------------------------------------ */

typedef struct {
    uint32_t id;
    uint8_t kind, sent;
    uint32_t lo, hi;                   /* buffer: bytes written since sent (hi 0: none) */
    uint64_t dirty;                    /* texture: levels written since sent (bit 63: index 63 and up) */
} Obj;
static Obj *g_obj; static uint32_t g_nobj, g_objcap;

static Obj *obj_get(uint32_t id, int make) {
    if (!id) return NULL;
    if (make && (g_nobj + 1) * 2 > g_objcap) {
        uint32_t cap = g_objcap ? g_objcap * 2 : 1u << 14;
        Obj *n = calloc(cap, sizeof *n);
        if (!n) return NULL;
        for (uint32_t i = 0; i < g_objcap; i++) if (g_obj[i].id) {
            uint32_t k = (g_obj[i].id * 2654435761u) & (cap - 1);
            while (n[k].id) k = (k + 1) & (cap - 1);
            n[k] = g_obj[i];
        }
        free(g_obj); g_obj = n; g_objcap = cap;
    }
    if (!g_objcap) return NULL;
    uint32_t k = (id * 2654435761u) & (g_objcap - 1);
    while (g_obj[k].id && g_obj[k].id != id) k = (k + 1) & (g_objcap - 1);
    if (g_obj[k].id) return &g_obj[k];
    if (!make) return NULL;
    g_obj[k].id = id; g_obj[k].kind = (uint8_t)com_iface_of(id); g_nobj++;
    return &g_obj[k];
}

static void send_bytes(uint32_t op, uint32_t id, uint32_t off, uint32_t addr, uint32_t n) {
    while (n) {
        uint32_t k = n < CHUNK ? n : CHUNK;
        if (!mem_range_committed(addr, k)) return;
        const uint32_t w[] = { id, off, k };
        cmd(op, w, 3, g_mem + addr, k);
        off += k; addr += k; n -= k;
    }
}
/* rows of one level (or a parentless surface, index 0), in chunks */
static void send_level(uint32_t id, uint32_t index, uint32_t w, uint32_t h, uint32_t pitch, uint32_t rows, uint32_t addr) {
    if (!addr || !pitch || !rows) return;
    uint32_t per = CHUNK / pitch ? CHUNK / pitch : 1;
    for (uint32_t r0 = 0; r0 < rows; r0 += per) {
        uint32_t n = rows - r0 < per ? rows - r0 : per;
        if (!mem_range_committed(addr + r0 * pitch, (uint64_t)n * pitch)) return;
        const uint32_t wd[] = { id, index, w, h, pitch, r0, n };
        cmd(GR_TEX_DATA, wd, 7, g_mem + addr + r0 * pitch, n * pitch);
    }
}

static void need_tex(uint32_t id) {
    uint32_t d[6];
    Obj *o = obj_get(id, 1);
    if (!o || !com_tex_desc(id, d)) return;
    if (!o->sent) {
        CMD(GR_TEX, id, d[4] == 6 ? 1u : 0u, d[0], d[1], d[2], d[3], d[5]);
        o->sent = 1; o->dirty = ~0ull;
    }
    if (!o->dirty || (d[5] & 3)) { o->dirty = 0; return; }    /* render targets and depth: the GPU's */
    for (uint32_t i = 0; i < d[2] * d[4]; i++) {
        if (!(o->dirty & (1ull << (i < 63 ? i : 63)))) continue;
        uint32_t w, h, pitch, rows, a = com_tex_index_data(id, i, &w, &h, &pitch, &rows);
        send_level(id, i, w, h, pitch, rows, a);
    }
    o->dirty = 0;
}

static void need_surf(uint32_t id) {
    uint32_t d[6];
    Obj *o = obj_get(id, 1);
    if (!o || !com_surf_desc(id, d)) return;
    if (d[0]) need_tex(d[0]);
    if (!o->sent) { CMD(GR_SURF, id, d[0], d[1], d[2], d[3], d[4], d[5]); o->sent = 1; o->dirty = d[0] ? 0 : 1; }
    if (o->dirty && !d[0] && !(d[5] & 7)) {                   /* an offscreen surface the game filled */
        uint32_t pitch, rows, a = com_surf_mem(id, &pitch, &rows);
        send_level(id, 0, d[2], d[3], pitch, rows, a);
    }
    o->dirty = 0;
}

/* A buffer, with what the game wrote of bytes [lo, hi) since they were sent
 * (the bytes a draw reads: a dynamic buffer the game locks whole every frame
 * sends only what is drawn).  The written range is kept as one span, and
 * shrinks when what was sent covers one of its ends. */
static void need_buf(uint32_t id, uint64_t lo, uint64_t hi) {
    uint32_t len, fmt, a = com_buf_data(id, &len, &fmt);
    Obj *o = obj_get(id, 1);
    if (!o || !len) return;
    if (!o->sent) {
        CMD(GR_BUF, id, o->kind == IF_IB ? 1u : 0u, len, fmt);
        o->sent = 1; o->lo = 0; o->hi = len;
    }
    if (o->hi > len) o->hi = len;
    if (hi > o->hi) hi = o->hi;
    if (lo < o->lo) lo = o->lo;
    if (o->hi <= o->lo || lo >= hi || !a) return;
    send_bytes(GR_BUF_DATA, id, (uint32_t)lo, a + (uint32_t)lo, (uint32_t)(hi - lo));
    if (lo <= o->lo && hi >= o->hi) o->lo = o->hi = 0;
    else if (lo <= o->lo) o->lo = (uint32_t)hi;
    else if (hi >= o->hi) o->hi = (uint32_t)lo;
}

static void need_decl(uint32_t id) {
    Obj *o = obj_get(id, 1);
    if (!o || o->sent || o->kind != IF_VDECL) return;
    uint32_t el = MR32(id + 4), n = MR32(id + 8);
    if (el && n <= 64 && mem_range_committed(el, 8u * n)) { const uint32_t w[] = { id, n }; cmd(GR_DECL, w, 2, g_mem + el, 8u * n); }
    else CMD(GR_DECL, id, 0);
    o->sent = 1;
}

static void need_shader(uint32_t id) {
    static char wgsl[256 << 10];
    Obj *o = obj_get(id, 1);
    if (!o || o->sent || o->kind != IF_VSHADER) return;
    uint32_t code = MR32(id + 4), n = MR32(id + 8);
    o->sent = 1;
    ShInfo info; char err[160];
    uint32_t w[24] = { id };
    if (!code || n < 8 || n > 0x40000u || !mem_range_committed(code, n)) { cmd(GR_SHADER, w, 24, NULL, 0); return; }
    int len = sh_wgsl((const uint32_t *)(g_mem + code), n / 4, wgsl, sizeof wgsl, &info, err, sizeof err);
    uint32_t el = len ? 0 : (uint32_t)strlen(err);
    w[1] = (MR32(code) >> 16) == 0xFFFFu ? 1u : 0u; w[2] = n; w[3] = (uint32_t)len; w[4] = el;
    memcpy(w + 5, info.in, sizeof info.in); w[21] = info.samp; w[22] = info.vsamp; w[23] = info.flags;
    if (!len) { g_shader_fail++; if (g_shader_fail <= 20) fprintf(stderr, "gpurec: shader %08x not translated: %s\n", id, err); }
    else g_shader_ok++;
    uint32_t pc = (n + 3u) & ~3u, pw = ((uint32_t)len + 3u) & ~3u, pe = (el + 3u) & ~3u;
    uint32_t tot = (96u + pc + pw + pe + 7u) & ~7u;
    uint8_t *p = cmd_begin(GR_SHADER, tot);
    if (!p) return;
    memset(p, 0, tot);
    memcpy(p, w, 96);
    memcpy(p + 96, g_mem + code, n);
    memcpy(p + 96 + pc, wgsl, (size_t)len);
    memcpy(p + 96 + pc + pw, err, el);
    cmd_end(tot);
}

/* ---- the device state ------------------------------------------------------ */

static struct {
    uint32_t rs[256]; uint8_t rs_set[256];
    uint32_t ss[20][14]; uint32_t ss_set[20];
    uint32_t tss[8][33]; uint64_t tss_set[8];
    uint32_t tex[20], vs, ps, decl, fvf, ib, rt[4], ds, vp[6], sc[4], vp_set, sc_set;
    float vsc[256][4], psc[224][4];
    int32_t vsci[16][4], psci[16][4];
    uint32_t vscb[16], pscb[16];
    struct { uint32_t buf, off, stride, freq; } st[16];
    float clip[6][4]; uint8_t clip_set[6];
} S;

static int samp_index(uint32_t s) { return s >= 257 ? (s - 257 < 4 ? 16 + (int)(s - 257) : -1) : s < 16 ? (int)s : -1; }

static void consts(uint32_t op, uint32_t first, uint32_t n, uint32_t esz, uint32_t max, void *dst, uint32_t src) {
    if (first >= max || n > max - first || !n || !mem_range_committed(src, (uint64_t)n * esz)) return;
    memcpy((uint8_t *)dst + (size_t)first * esz, g_mem + src, (size_t)n * esz);
    if (g_rec) { const uint32_t w[] = { first, n }; cmd(op, w, 2, g_mem + src, n * esz); }
}

/* every state the game set, as commands (the start of a recording) */
static void snapshot(void) {
    uint32_t bb, ds;
    com_dev_surfaces(&bb, &ds);
    CMD(GR_STATE);
    for (int i = 0; i < 256; i++) if (S.rs_set[i]) CMD(GR_RS, (uint32_t)i, S.rs[i]);
    for (int s = 0; s < 20; s++) for (int t = 0; t < 14; t++) if (S.ss_set[s] >> t & 1) CMD(GR_SS, (uint32_t)s, (uint32_t)t, S.ss[s][t]);
    for (int s = 0; s < 8; s++) for (int t = 0; t < 33; t++) if (S.tss_set[s] >> t & 1) CMD(GR_TSS, (uint32_t)s, (uint32_t)t, S.tss[s][t]);
    for (int s = 0; s < 20; s++) if (S.tex[s]) CMD(GR_TEXTURE, (uint32_t)s, S.tex[s]);
    CMD(GR_VS, S.vs); CMD(GR_PS, S.ps); CMD(GR_DECL_SET, S.decl); CMD(GR_FVF, S.fvf); CMD(GR_INDICES, S.ib);
    { const uint32_t w[] = { 0, 256 }; cmd(GR_VSC, w, 2, S.vsc, sizeof S.vsc); }
    { const uint32_t w[] = { 0, 224 }; cmd(GR_PSC, w, 2, S.psc, sizeof S.psc); }
    { const uint32_t w[] = { 0, 16 }; cmd(GR_VSCI, w, 2, S.vsci, sizeof S.vsci); cmd(GR_PSCI, w, 2, S.psci, sizeof S.psci);
      cmd(GR_VSCB, w, 2, S.vscb, sizeof S.vscb); cmd(GR_PSCB, w, 2, S.pscb, sizeof S.pscb); }
    for (int i = 0; i < 16; i++) if (S.st[i].buf || S.st[i].freq) {
        CMD(GR_STREAM, (uint32_t)i, S.st[i].buf, S.st[i].off, S.st[i].stride);
        if (S.st[i].freq) CMD(GR_STREAM_FREQ, (uint32_t)i, S.st[i].freq);
    }
    need_surf(bb); if (ds) need_surf(ds);
    CMD(GR_RT, 0, S.rt[0] ? S.rt[0] : bb);
    for (uint32_t i = 1; i < 4; i++) if (S.rt[i]) CMD(GR_RT, i, S.rt[i]);
    CMD(GR_DS, S.ds == 1 ? 0 : S.ds ? S.ds : ds);
    if (S.vp_set) cmd(GR_VIEWPORT, S.vp, 6, NULL, 0);
    if (S.sc_set) cmd(GR_SCISSOR, S.sc, 4, NULL, 0);
    for (uint32_t i = 0; i < 6; i++) if (S.clip_set[i]) { const uint32_t w[] = { i }; cmd(GR_CLIPPLANE, w, 1, S.clip[i], 16); }
    CMD(GR_STATE_END);
}

static uint64_t prim_verts(uint32_t type, uint32_t n) {
    switch (type) {
    case 1: return n; case 2: return 2ull * n; case 3: return n + 1ull;
    case 4: return 3ull * n; case 5: case 6: return n + 2ull; default: return 0;
    }
}

/* the targets a draw or a clear writes */
static void need_targets(void) {
    for (int i = 0; i < 4; i++) if (S.rt[i]) need_surf(S.rt[i]);
    if (S.ds > 1) need_surf(S.ds);
}

/* everything a draw reads, defined and up to date: vertices v0 .. v0 + nv - 1
 * of each stream (nv 0: the streams are not read, a DrawPrimitiveUP), and for
 * an indexed draw indices i0 .. i0 + ni - 1 */
static void need_draw(int indexed, uint64_t v0, uint64_t nv, uint64_t i0, uint64_t ni) {
    for (int s = 0; s < 20; s++) if (S.tex[s]) need_tex(S.tex[s]);
    if (S.vs) need_shader(S.vs);
    if (S.ps) need_shader(S.ps);
    uint32_t used = 1;                                         /* streams the declaration reads (FVF: stream 0) */
    if (S.decl) {
        need_decl(S.decl);
        uint32_t el = MR32(S.decl + 4), n = MR32(S.decl + 8);
        if (el && n <= 64 && mem_range_committed(el, 8u * n)) {
            used = 0;
            for (uint32_t i = 0; i < n; i++) if (MR16(el + 8 * i) < 16) used |= 1u << MR16(el + 8 * i);
        }
    }
    for (int i = 0; i < 16; i++) if ((used >> i & 1) && S.st[i].buf && nv) {
        uint64_t st = S.st[i].stride, lo = S.st[i].off + v0 * st;
        if (S.st[i].freq || !st) need_buf(S.st[i].buf, 0, ~0ull);    /* instanced: the whole buffer */
        else need_buf(S.st[i].buf, lo, lo + nv * st);
    }
    if (indexed && S.ib) {
        uint32_t len, fmt; com_buf_data(S.ib, &len, &fmt);
        uint64_t isz = fmt == 102 ? 4 : 2;
        need_buf(S.ib, i0 * isz, (i0 + ni) * isz);
    }
    need_targets();
}

static void rect_words(uint32_t p, uint32_t w[4]) {
    if (p && mem_range_committed(p, 16)) memcpy(w, g_mem + p, 16);
    else w[0] = w[1] = w[2] = w[3] = 0xFFFFFFFFu;
}


/* ---- methods -------------------------------------------------------------- */

enum {
    M_SKIP = 1, M_UNKNOWN, M_RS, M_SS, M_TSS, M_TEX, M_VS, M_PS, M_VSC, M_PSC, M_VSCI, M_PSCI, M_VSCB, M_PSCB,
    M_DECL, M_FVF, M_STREAM, M_FREQ, M_INDICES, M_RT, M_DS, M_VP, M_SCISSOR, M_TRANSFORM, M_CLIP,
    M_CLEAR, M_DRAW, M_DRAWI, M_DRAWUP, M_DRAWIUP, M_STRETCH, M_FILL, M_UPSURF, M_UPTEX, M_PRESENT,
    M_LOCKRECT, M_LOCK, M_RELEASE
};
static const struct { const char *nm; int op; } k_dev[] = {
    { "SetRenderState", M_RS }, { "SetSamplerState", M_SS }, { "SetTextureStageState", M_TSS }, { "SetTexture", M_TEX },
    { "SetVertexShader", M_VS }, { "SetPixelShader", M_PS },
    { "SetVertexShaderConstantF", M_VSC }, { "SetPixelShaderConstantF", M_PSC },
    { "SetVertexShaderConstantI", M_VSCI }, { "SetPixelShaderConstantI", M_PSCI },
    { "SetVertexShaderConstantB", M_VSCB }, { "SetPixelShaderConstantB", M_PSCB },
    { "SetVertexDeclaration", M_DECL }, { "SetFVF", M_FVF }, { "SetStreamSource", M_STREAM },
    { "SetStreamSourceFreq", M_FREQ }, { "SetIndices", M_INDICES }, { "SetRenderTarget", M_RT },
    { "SetDepthStencilSurface", M_DS }, { "SetViewport", M_VP }, { "SetScissorRect", M_SCISSOR },
    { "SetTransform", M_TRANSFORM }, { "SetClipPlane", M_CLIP }, { "Clear", M_CLEAR },
    { "DrawPrimitive", M_DRAW }, { "DrawIndexedPrimitive", M_DRAWI }, { "DrawPrimitiveUP", M_DRAWUP },
    { "DrawIndexedPrimitiveUP", M_DRAWIUP }, { "StretchRect", M_STRETCH }, { "ColorFill", M_FILL },
    { "UpdateSurface", M_UPSURF }, { "UpdateTexture", M_UPTEX }, { "Present", M_PRESENT },
    { "BeginScene", M_SKIP }, { "EndScene", M_SKIP }, { "TestCooperativeLevel", M_SKIP }, { "Reset", M_SKIP },
    { "SetGammaRamp", M_SKIP }, { "SetDialogBoxMode", M_SKIP }, { "EvictManagedResources", M_SKIP },
    { "GetAvailableTextureMem", M_SKIP }, { "ShowCursor", M_SKIP }, { "SetCursorProperties", M_SKIP },
    { "SetCursorPosition", M_SKIP }, { "SetSoftwareVertexProcessing", M_SKIP }, { "CreateStateBlock", M_SKIP },
    { "BeginStateBlock", M_SKIP }, { "EndStateBlock", M_SKIP },
};

static uint16_t g_opmap[IF_COUNT][160];
static uint32_t g_unknown[160];        /* device methods the stream leaves out, by method index */
static const char *g_unknown_nm[160];

static int op_of(unsigned iface, unsigned m, const char *nm) {
    if (iface >= IF_COUNT || m >= 160) return M_SKIP;
    if (g_opmap[iface][m]) return g_opmap[iface][m];
    int op = M_SKIP;
    if (m == 2) op = M_RELEASE;
    else if (iface == IF_DEV) {
        op = !strncmp(nm, "Get", 3) || !strncmp(nm, "Create", 6) || m < 3 ? M_SKIP : M_UNKNOWN;
        for (unsigned i = 0; i < sizeof k_dev / sizeof *k_dev; i++) if (!strcmp(nm, k_dev[i].nm)) op = k_dev[i].op;
    } else if ((iface == IF_TEX || iface == IF_CUBETEX || iface == IF_SURF) && !strcmp(nm, "LockRect")) op = M_LOCKRECT;
    else if ((iface == IF_VB || iface == IF_IB) && !strcmp(nm, "Lock")) op = M_LOCK;
    g_opmap[iface][m] = (uint16_t)op;
    return op;
}

static void report(void) {
    fprintf(stderr, "gpurec: frame %ld: %llu commands, %llu draws, %.1f MB, %u objects, %u shaders translated, %u not\n", g_frame,
            (unsigned long long)g_cmds, (unsigned long long)g_draws, (double)g_bytes / 1048576.0, g_nobj, g_shader_ok, g_shader_fail);
    for (int i = 0; i < 160; i++) if (g_unknown[i]) fprintf(stderr, "gpurec:   left out: %s x%u\n", g_unknown_nm[i], g_unknown[i]);
}

static void start(void) {
    g_rec = 1;
    fprintf(stderr, "gpurec: recording from frame %ld\n", g_frame);
    snapshot();
}

static void stop(void) {
    g_rec = 0;
    report();
    if (g_file) { fclose(g_file); g_file = NULL; }
}

int gpu_rec_enabled(void) {
    if (g_on >= 0) return g_on;
    const char *f = getenv("PROSTREET_GPUREC"), *g = getenv("PROSTREET_GPU");
    g_on = 0;
#ifdef __wasm__
    if (g && *g && strcmp(g, "0")) {
        static GrCtl ctl;
        uint32_t cap = 32u << 20;
        g_ring = malloc(cap);
        if (!g_ring) { fprintf(stderr, "gpurec: no memory for the ring\n"); return 0; }
        ctl.magic = GR_MAGIC; ctl.version = GR_VERSION; ctl.size = sizeof ctl;
        ctl.ring = (uint32_t)(uintptr_t)g_ring; ctl.cap = cap;
        g_ctl = &ctl;
        plat_gpu_ring(&ctl, sizeof ctl);
        g_on = 1;
        fprintf(stderr, "gpurec: ring of %u MB for the page\n", cap >> 20);
    }
#else
    (void)g;
#endif
    if (!g_on && f && *f) {
        const char *r = getenv("PROSTREET_GPUREC_FRAMES");
        if (r) { char *e; g_from = strtol(r, &e, 10); g_to = *e == '-' ? strtol(e + 1, NULL, 10) : g_from; }
        g_file = fopen(f, "wb");
        if (!g_file) { fprintf(stderr, "gpurec: cannot write %s\n", f); return 0; }
        g_on = 1;
        fprintf(stderr, "gpurec: writing frames %ld-%ld to %s\n", g_from, g_to, f);
    }
    return g_on;
}

void gpu_rec_call(CPU *c, unsigned iface, unsigned m, const char *nm, uint32_t r) {
    int op = op_of(iface, m, nm);
    if (op == M_SKIP) return;
    pthread_mutex_lock(&g_lock);
    if (!g_rec && (g_ctl ? __atomic_load_n(&g_ctl->attached, __ATOMIC_SEQ_CST) && g_frame >= 1 : g_file && g_frame + 1 >= g_from))
        start();
    switch (op) {
    case M_UNKNOWN:
        if (!g_unknown[m]++) g_unknown_nm[m] = nm;
        break;
    case M_RELEASE: {
        Obj *o = r ? NULL : obj_get(A(0), 0);
        if (o && o->sent && g_rec) CMD(GR_FREE, o->id);
        if (o && !r) { o->sent = 0; o->dirty = 0; o->lo = o->hi = 0; }
        break; }
    case M_LOCKRECT: {
        uint32_t self = A(0);
        Obj *o = obj_get(self, 1);
        if (!o) break;
        if (iface == IF_SURF) {
            uint32_t d[6];
            if (com_surf_desc(self, d) && d[0]) { Obj *t = obj_get(d[0], 1); if (t) t->dirty |= 1ull << (d[1] < 63 ? d[1] : 63); }
            else o->dirty = 1;
        } else {
            uint32_t cube = iface == IF_CUBETEX, levels = MR32(self + 0x0C);
            uint32_t index = (cube ? A(1) * levels : 0) + A(1 + cube);
            o->dirty |= 1ull << (index < 63 ? index : 63);
        }
        break; }
    case M_LOCK: {
        uint32_t len, fmt; com_buf_data(A(0), &len, &fmt);
        Obj *o = obj_get(A(0), 1);
        if (!o) break;
        uint32_t lo = A(1), hi = A(2) ? A(1) + A(2) : len;
        if (lo >= hi) break;
        if (o->hi <= o->lo) { o->lo = lo; o->hi = hi; }
        else { if (lo < o->lo) o->lo = lo; if (hi > o->hi) o->hi = hi; }
        break; }
    case M_RS:
        if (A(1) < 256) { S.rs[A(1)] = A(2); S.rs_set[A(1)] = 1; }
        if (g_rec) CMD(GR_RS, A(1), A(2));
        break;
    case M_SS: {
        int s = samp_index(A(1));
        if (s >= 0 && A(2) < 14) { S.ss[s][A(2)] = A(3); S.ss_set[s] |= 1u << A(2); }
        if (g_rec && s >= 0) CMD(GR_SS, (uint32_t)s, A(2), A(3));
        break; }
    case M_TSS:
        if (A(1) < 8 && A(2) < 33) { S.tss[A(1)][A(2)] = A(3); S.tss_set[A(1)] |= 1ull << A(2); }
        if (g_rec) CMD(GR_TSS, A(1), A(2), A(3));
        break;
    case M_TEX: {
        int s = samp_index(A(1));
        if (s >= 0) { S.tex[s] = A(2); if (g_rec) CMD(GR_TEXTURE, (uint32_t)s, A(2)); }
        break; }
    case M_VS: S.vs = A(1); if (g_rec) CMD(GR_VS, A(1)); break;
    case M_PS: S.ps = A(1); if (g_rec) CMD(GR_PS, A(1)); break;
    case M_VSC: consts(GR_VSC, A(1), A(3), 16, 256, S.vsc, A(2)); break;
    case M_PSC: consts(GR_PSC, A(1), A(3), 16, 224, S.psc, A(2)); break;
    case M_VSCI: consts(GR_VSCI, A(1), A(3), 16, 16, S.vsci, A(2)); break;
    case M_PSCI: consts(GR_PSCI, A(1), A(3), 16, 16, S.psci, A(2)); break;
    case M_VSCB: consts(GR_VSCB, A(1), A(3), 4, 16, S.vscb, A(2)); break;
    case M_PSCB: consts(GR_PSCB, A(1), A(3), 4, 16, S.pscb, A(2)); break;
    case M_DECL: S.decl = A(1); if (g_rec) CMD(GR_DECL_SET, A(1)); break;
    case M_FVF: S.fvf = A(1); if (g_rec) CMD(GR_FVF, A(1)); break;
    case M_STREAM:
        if (A(1) < 16) { S.st[A(1)].buf = A(2); S.st[A(1)].off = A(3); S.st[A(1)].stride = A(4); if (g_rec) CMD(GR_STREAM, A(1), A(2), A(3), A(4)); }
        break;
    case M_FREQ: if (A(1) < 16) { S.st[A(1)].freq = A(2); if (g_rec) CMD(GR_STREAM_FREQ, A(1), A(2)); } break;
    case M_INDICES: S.ib = A(1); if (g_rec) CMD(GR_INDICES, A(1)); break;
    case M_RT:
        if (A(1) < 4) {
            S.rt[A(1)] = A(2);
            if (A(1) == 0 && A(2)) {                               /* D3D9: the viewport becomes the whole target */
                uint32_t d[6];
                if (com_surf_desc(A(2), d)) { S.vp[0] = S.vp[1] = 0; S.vp[2] = d[2]; S.vp[3] = d[3]; S.vp[4] = 0; S.vp[5] = 0x3F800000u; S.vp_set = 1; }
            }
            if (g_rec) CMD(GR_RT, A(1), A(2));
        }
        break;
    case M_DS: S.ds = A(1) ? A(1) : 1; if (g_rec) CMD(GR_DS, A(1)); break;
    case M_VP:
        if (mem_range_committed(A(1), 24)) { memcpy(S.vp, g_mem + A(1), 24); S.vp_set = 1; if (g_rec) cmd(GR_VIEWPORT, S.vp, 6, NULL, 0); }
        break;
    case M_SCISSOR:
        if (mem_range_committed(A(1), 16)) { memcpy(S.sc, g_mem + A(1), 16); S.sc_set = 1; if (g_rec) cmd(GR_SCISSOR, S.sc, 4, NULL, 0); }
        break;
    case M_TRANSFORM:
        if (g_rec && mem_range_committed(A(2), 64)) { const uint32_t w[] = { A(1) }; cmd(GR_TRANSFORM, w, 1, g_mem + A(2), 64); }
        break;
    case M_CLIP:
        if (A(1) < 6 && mem_range_committed(A(2), 16)) {
            memcpy(S.clip[A(1)], g_mem + A(2), 16); S.clip_set[A(1)] = 1;
            if (g_rec) { const uint32_t w[] = { A(1) }; cmd(GR_CLIPPLANE, w, 1, g_mem + A(2), 16); }
        }
        break;
    case M_CLEAR: {
        /* (this, Count, pRects, Flags, Color, Z, Stencil) */
        if (!g_rec) break;
        need_targets();
        uint32_t n = A(1) <= 64 && A(2) && mem_range_committed(A(2), 16ull * A(1)) ? A(1) : 0;
        const uint32_t w[] = { A(3), A(4), A(5), A(6), n };
        cmd(GR_CLEAR, w, 5, n ? g_mem + A(2) : NULL, 16 * n);
        break; }
    case M_DRAW:
        if (g_rec) { need_draw(0, A(2), prim_verts(A(1), A(3)), 0, 0); CMD(GR_DRAW, A(1), A(2), A(3)); g_draws++; }
        break;
    case M_DRAWI:
        /* (this, type, BaseVertexIndex, MinVertexIndex, NumVertices, startIndex, primCount) */
        if (g_rec) {
            int64_t v0 = (int64_t)(int32_t)A(2) + A(3);
            need_draw(1, v0 < 0 ? 0 : (uint64_t)v0, A(4), A(5), prim_verts(A(1), A(6)));
            CMD(GR_DRAW_INDEXED, A(1), A(2), A(3), A(4), A(5), A(6)); g_draws++;
        }
        break;
    case M_DRAWUP: {
        /* (this, PrimitiveType, PrimitiveCount, pVertexStreamZeroData, VertexStreamZeroStride) */
        if (!g_rec) break;
        uint64_t len = prim_verts(A(1), A(2)) * A(4);
        if (!len || len > CHUNK * 8ull || !mem_range_committed(A(3), len)) break;
        need_draw(0, 0, 0, 0, 0);
        const uint32_t w[] = { A(1), A(2), A(4), (uint32_t)len };
        cmd(GR_DRAW_UP, w, 4, g_mem + A(3), (uint32_t)len);
        g_draws++;
        break; }
    case M_DRAWIUP: {
        /* (this, type, MinVertexIndex, NumVertices, PrimitiveCount, pIndexData, IndexDataFormat,
         *  pVertexStreamZeroData, VertexStreamZeroStride) */
        if (!g_rec) break;
        uint64_t ilen = prim_verts(A(1), A(4)) * (A(6) == 102 ? 4u : 2u), vlen = ((uint64_t)A(2) + A(3)) * A(8);
        if (!ilen || ilen > CHUNK || vlen > CHUNK * 8ull || !mem_range_committed(A(5), ilen) || !mem_range_committed(A(7), vlen)) break;
        need_draw(0, 0, 0, 0, 0);
        uint32_t ipad = ((uint32_t)ilen + 3u) & ~3u;
        uint32_t len = (8u * 4u + ipad + (uint32_t)vlen + 7u) & ~7u;
        uint8_t *p = cmd_begin(GR_DRAW_IUP, len);
        if (!p) break;
        const uint32_t w[] = { A(1), A(2), A(3), A(4), A(6), A(8), (uint32_t)ilen, (uint32_t)vlen };
        memset(p, 0, len);
        memcpy(p, w, 32); memcpy(p + 32, g_mem + A(5), ilen); memcpy(p + 32 + ipad, g_mem + A(7), vlen);
        cmd_end(len);
        g_draws++;
        break; }
    case M_STRETCH: {
        /* (this, pSourceSurface, pSourceRect, pDestSurface, pDestRect, Filter) */
        if (!g_rec) break;
        need_targets(); need_surf(A(1)); need_surf(A(3));
        uint32_t w[11]; w[0] = A(1); rect_words(A(2), w + 1); w[5] = A(3); rect_words(A(4), w + 6); w[10] = A(5);
        cmd(GR_STRETCH, w, 11, NULL, 0);
        break; }
    case M_FILL: {
        /* (this, pSurface, pRect, color) */
        if (!g_rec) break;
        need_surf(A(1));
        uint32_t w[6]; w[0] = A(1); rect_words(A(2), w + 1); w[5] = A(3);
        cmd(GR_COLORFILL, w, 6, NULL, 0);
        break; }
    case M_UPSURF: {
        /* (this, pSourceSurface, pSourceRect, pDestinationSurface, pDestPoint) */
        if (!g_rec) break;
        need_surf(A(1)); need_surf(A(3));
        uint32_t w[8]; w[0] = A(1); rect_words(A(2), w + 1); w[5] = A(3);
        if (A(4) && mem_range_committed(A(4), 8)) memcpy(w + 6, g_mem + A(4), 8); else w[6] = w[7] = 0;
        cmd(GR_UPDATE_SURF, w, 8, NULL, 0);
        break; }
    case M_UPTEX:
        if (g_rec) { need_tex(A(1)); need_tex(A(2)); CMD(GR_UPDATE_TEX, A(1), A(2)); }
        break;
    case M_PRESENT: {
        g_frame++;
        if (!g_rec) break;
        uint32_t bb, ds, d[6] = { 0, 0, 1280, 720, 22, 4 };
        com_dev_surfaces(&bb, &ds); com_surf_desc(bb, d);
        CMD(GR_FRAME, (uint32_t)g_frame, d[2], d[3]);
        if (g_ctl) {
#ifdef __wasm__
            int32_t fr = __atomic_add_fetch(&g_ctl->frames, 1, __ATOMIC_SEQ_CST);
            publish();
            for (;;) {                                             /* at most GR_MAX_AHEAD frames ahead of the page */
                int32_t done = __atomic_load_n(&g_ctl->frames_done, __ATOMIC_SEQ_CST);
                if (fr - done <= GR_MAX_AHEAD) break;
                ring_wait(&g_ctl->frames_done, done);
            }
#endif
            if (g_frame % 600 == 0) report();
        } else if (g_to >= 0 && g_frame >= g_to) stop();
        break; }
    }
    pthread_mutex_unlock(&g_lock);
}
