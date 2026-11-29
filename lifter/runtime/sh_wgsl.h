/* D3D9 shader bytecode (vs_1_1 .. vs_3_0, ps_2_0 .. ps_3_0) to WGSL, for the
 * page's WebGPU renderer (gpu_rec.c puts the text in the command stream).
 *
 * The module's interface, which the page builds its pipelines against:
 *
 *   group 0  binding 0  uniform VK { c: array<vec4f, 256> }     vertex shader float constants
 *            binding 1  uniform PK { c: array<vec4f, 224> }     pixel shader float constants
 *            binding 2  uniform DK (SH_DK_BYTES)                 the draw's other constants:
 *                 vi: array<vec4i, 16>   vertex shader integer constants      (offset 0)
 *                 pi: array<vec4i, 16>   pixel shader integer constants       (256)
 *                 vb: array<vec4u, 4>    vertex shader BOOLs b0..b15 (b[n / 4][n % 4])  (512)
 *                 pb: array<vec4u, 4>    pixel shader BOOLs                  (576)
 *                 vp: vec4f              viewport width, height in pixels; z 1: move by half a pixel (D3D9's
 *                                        pixel centres); w unused                  (640)
 *                 at: vec4f              alpha test: reference 0 .. 1, D3DCMP function (8: always) (656)
 *   group 1  binding 2k, 2k + 1   texture and sampler of pixel sampler k (0 .. 15), only those the shader
 *                                 declares: texture_2d, texture_cube or texture_3d as SHI_SAMP says
 *            binding 32 + 2k, 33 + 2k   the same for vertex sampler k (0 .. 3)
 *
 *   vertex inputs   @location(r) for input register v<r>, a vec4f.  The page picks the vertex format of the
 *                   declaration element with the register's usage and index (ShInfo.in) and sets the override
 *                   constants VS<r> (scale), VC<r> (components the format has) and VW<r> (BGRA: swap x and z)
 *                   so the shader sees what D3D9 gives it (sh_wgsl.c vfix).
 *   varyings        by semantic, so that any vertex shader links with any pixel shader: TEXCOORD0..9 at
 *                   locations 0..9, COLOR0..1 at 10..11, FOG at 12, any other at 13.  Every vertex shader
 *                   writes all 14.
 *   outputs         @location(k) for oC<k>; frag_depth when the shader writes oDepth.
 */
#ifndef PROSTREET_SH_WGSL_H
#define PROSTREET_SH_WGSL_H
#include <stddef.h>
#include <stdint.h>

#define SH_DK_BYTES 672u
#define SH_VARYINGS 14

typedef struct {
    uint32_t kind;          /* 0 vertex, 1 pixel */
    uint32_t in[16];        /* vertex shader: input register r's semantic, usage | index << 8 | 0x10000; 0: unused */
    uint32_t samp;          /* 2 bits a pixel sampler (0 .. 15): 0 none, 1 2D, 2 cube, 3 volume */
    uint32_t vsamp;         /* the same for the vertex samplers 0 .. 3 */
    uint32_t flags;         /* SHF_* */
} ShInfo;
#define SHF_DEPTH 1u        /* writes oDepth */
#define SHF_KILL  2u        /* may discard (texkill) */

/* The module for `ntok` tokens of bytecode; its length, or 0 when it cannot
 * be translated (why: in `err`, a short message). */
int sh_wgsl(const uint32_t *code, uint32_t ntok, char *out, size_t cap, ShInfo *info, char *err, size_t errcap);
#endif
