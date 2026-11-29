/* The D3D9 command stream: what a GPU renderer needs of the game's device
 * calls, in the order the game makes them (gpu_rec.c writes it).
 *
 * The wasm build writes it to a ring in memory that the page reads (GrCtl,
 * registered with the host as kind GR_KIND) and replays with WebGPU.  The
 * native build can write it to a file (PROSTREET_GPUREC, docs/native-runs.md)
 * to check it offline (web/tools/gpurec.mjs).
 *
 * Every command is a GrHdr and `len` bytes of payload, a multiple of 4: the
 * u32 words listed for its op, then the bytes it says it carries.  Floats are
 * IEEE single, all little-endian.  Commands never wrap around the ring's end:
 * a GR_PAD fills what is left of it.
 *
 * Resources are named by their COM object's guest address.  The objects are
 * never reused (com.c's object allocator only grows), so an id names one
 * resource for the whole run.  A resource is defined (GR_TEX, GR_SURF,
 * GR_BUF, GR_DECL, GR_SHADER) right before the first command that uses it,
 * and its contents go with it (GR_TEX_DATA, GR_BUF_DATA), again before each
 * use after the game wrote to it.  So the stream can start at any frame, with
 * a GR_STATE snapshot: nothing earlier is needed to draw it.
 *
 * Only fixed-width fields: the page reads the same layout from TypeScript.
 */
#ifndef PROSTREET_GPU_REC_H
#define PROSTREET_GPU_REC_H
#include <stdint.h>

#define GR_MAGIC   0x52475350u      /* "PSGR" */
#define GR_VERSION 1u
#define GR_KIND    10               /* the host registration kind of GrCtl (platform_web.c has 8 and 9) */

typedef struct { uint32_t op, len; } GrHdr;

enum {
    GR_PAD          = 0,   /* the rest of the ring up to its end: skip it */
    /* frames */
    GR_FRAME        = 1,   /* frame, bb_w, bb_h: Present.  Everything since the last one is the frame's */
    GR_STATE        = 2,   /* (none): a snapshot of the device state follows, as ordinary commands, up to GR_STATE_END */
    GR_STATE_END    = 3,
    /* resources */
    GR_TEX          = 10,  /* id, type (0 2D, 1 cube), w, h, levels, d3dfmt, usage (D3DUSAGE_*: 1 render target, 2 depth) */
    GR_TEX_DATA     = 11,  /* id, index (face * levels + level), w, h, pitch, row0, rows; then rows * pitch bytes.
                            * rows count block rows for the DXTn formats (4 pixels each) */
    GR_SURF         = 12,  /* id, parent texture (0: none), index in it, w, h, d3dfmt, usage (1 render target, 2 depth,
                            * 4 the device's back buffer) */
    GR_BUF          = 13,  /* id, kind (0 vertex, 1 index), bytes, format (FVF, or D3DFMT_INDEX16 101 / INDEX32 102) */
    GR_BUF_DATA     = 14,  /* id, offset, bytes; then the bytes (padded to 4) */
    GR_DECL         = 15,  /* id, elements; then 8 bytes each: D3DVERTEXELEMENT9 {u16 stream, u16 offset, u8 type,
                            * u8 method, u8 usage, u8 usage index} */
    GR_SHADER       = 16,  /* id, kind (0 vertex, 1 pixel), bytecode bytes, WGSL bytes, error bytes, then sh_wgsl.h
                            * ShInfo's in[16], samp, vsamp, flags (24 words); then the D3D9 bytecode, the WGSL module
                            * (sh_wgsl.h; 0 bytes: it could not be translated, and draws with the shader are skipped)
                            * and why not, each padded to 4 */
    GR_FREE         = 17,  /* id: the last reference to a resource went */
    /* state */
    GR_RS           = 20,  /* state, value: SetRenderState */
    GR_SS           = 21,  /* sampler (0..15 pixel, 16..19 the vertex samplers D3DVERTEXTEXTURESAMPLER0..3), type, value */
    GR_TSS          = 22,  /* stage, type, value: SetTextureStageState */
    GR_TEXTURE      = 23,  /* sampler (as GR_SS), texture id (0: none) */
    GR_VS           = 24,  /* shader id (0: none) */
    GR_PS           = 25,  /* shader id (0: none) */
    GR_VSC          = 26,  /* first register, count; then count vec4f: SetVertexShaderConstantF */
    GR_PSC          = 27,  /* the same for SetPixelShaderConstantF */
    GR_VSCI         = 28,  /* first, count; then count ivec4: SetVertexShaderConstantI */
    GR_PSCI         = 29,
    GR_VSCB         = 30,  /* first, count; then count u32 (BOOL): SetVertexShaderConstantB */
    GR_PSCB         = 31,
    GR_DECL_SET     = 32,  /* declaration id (0: none) */
    GR_FVF          = 33,  /* fvf */
    GR_STREAM       = 34,  /* stream, buffer id, offset, stride */
    GR_STREAM_FREQ  = 35,  /* stream, setting */
    GR_INDICES      = 36,  /* buffer id */
    GR_RT           = 37,  /* index, surface id (0: none) */
    GR_DS           = 38,  /* surface id (0: none) */
    GR_VIEWPORT     = 39,  /* x, y, w, h, minz (f32), maxz (f32) */
    GR_SCISSOR      = 40,  /* left, top, right, bottom */
    GR_TRANSFORM    = 41,  /* state; then a 4x4 f32 matrix */
    GR_CLIPPLANE    = 42,  /* index; then 4 f32 */
    /* work */
    GR_CLEAR        = 50,  /* flags (D3DCLEAR_*), colour (ARGB), z (f32), stencil, rects; then rects * {l, t, r, b} */
    GR_DRAW         = 51,  /* primitive type, start vertex, primitives */
    GR_DRAW_INDEXED = 52,  /* primitive type, base vertex (i32), min index, vertices, start index, primitives */
    GR_DRAW_UP      = 53,  /* primitive type, primitives, stride, bytes; then the vertices (padded to 4) */
    GR_DRAW_IUP     = 54,  /* primitive type, min index, vertices, primitives, index format (101/102), stride,
                            * index bytes, vertex bytes; then the indices (padded to 4), then the vertices */
    GR_STRETCH      = 55,  /* source surface, l, t, r, b, destination surface, l, t, r, b, filter (D3DTEXF_*);
                            * a rectangle of four 0xFFFFFFFF: the whole surface */
    GR_COLORFILL    = 56,  /* surface, l, t, r, b (four 0xFFFFFFFF: the whole surface), colour (ARGB) */
    GR_UPDATE_SURF  = 57,  /* source surface, l, t, r, b, destination surface, x, y (UpdateSurface) */
    GR_UPDATE_TEX   = 58,  /* source texture, destination texture (UpdateTexture) */
};

/* The ring (wasm): one per process, registered as kind GR_KIND.  head and
 * tail count bytes and wrap mod 2^32; the bytes at ring + (head % cap) on are
 * free.  The game stores head after the command's bytes (Atomics.load on the
 * page sees them) and notifies `bell`; the page stores tail when it has
 * consumed up to there and notifies it, which the game waits on when the ring
 * is full or GR_MAX_AHEAD frames are queued. */
#define GR_MAX_AHEAD 2
typedef struct {
    uint32_t magic, version, size;  /* GR_MAGIC, GR_VERSION, sizeof(GrCtl) */
    uint32_t ring, cap;             /* the ring's address and size (a power of two) */
    int32_t  head, tail;            /* bytes written (game) / consumed (page) */
    int32_t  bell;                  /* bumped and notified by the game on every flush */
    int32_t  frames;                /* game: GR_FRAME commands written */
    int32_t  frames_done;           /* page: frames drawn; notified */
    int32_t  attached;              /* page: 1 once it reads the ring (the game writes nothing before) */
    uint32_t waits;                 /* game: times it waited for the page */
    uint32_t pad[4];
} GrCtl;

_Static_assert(sizeof(GrHdr) == 8, "GrHdr");
_Static_assert(sizeof(GrCtl) == 64, "GrCtl");

/* com.c: every COM call, after the method ran (r: its result) */
struct CPU;
void gpu_rec_call(struct CPU *c, unsigned iface, unsigned m, const char *nm, uint32_t r);
int gpu_rec_enabled(void);
#endif
