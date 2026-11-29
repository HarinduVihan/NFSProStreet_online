# WebGPU renderer: plan

The wasm build runs the game in a browser ([`wasm-runs.md`](wasm-runs.md)), but nothing draws with the GPU. Frames can be shown only through the software renderer (`PROSTREET_LIVE`), at a few frames per second. This page is the plan for drawing ProStreet's frames with WebGPU, reusing what `web/` already has from the NFSU2 port.

## What exists

| Piece | Where | State |
|---|---|---|
| D3D9 device state | `lifter/runtime/com.c` | Textures, surfaces, vertex and index buffers live in guest memory (`com_tex_level0`, `com_surf_data`, `com_buf_data`). Calls return success; nothing is recorded. |
| Effects | `lifter/runtime/d3dx_effect.c` | Run in software: every pass sets states, shaders and constants on the device. So the device calls are all a renderer needs. |
| Reference renderer | `lifter/runtime/swrast.c` | Tracks exactly the device calls a renderer needs (render states, samplers, textures, VS/PS and their constants, declarations, streams, indices, render targets, viewport). It interprets the shaders and renders correct frames. |
| Shader translation | `web/runtime/web/runtime/vsemu.c` with `-DVSEMU_WGSL` (`lifter/tools/shader2wgsl.c` drives it offline) | D3D9 shader bytecode to WGSL. It passes the whole ProStreet shader corpus (F6 in `milestones.md`). |
| Page encoder | `web/src/gpu` (`encoder.ts`, `proto.ts`, `wgsl.ts`) | Turns NFSU2's frame records into WebGPU work. |
| Game-side recorder | `web/runtime/web/gpu_web.c`, contract `gpu_proto.h` | Shared-memory protocol: frame records, a resource queue (textures, buffer mirrors, shader text), the present handshake, a display clock. |

## The gap

`gpu_web.c` implements NFSU2's `metal_*` backend API, which NFSU2's own `com.c` calls. ProStreet's `com.c` is a different D3D9 layer and calls none of it. The protocol also carries NFSU2 assumptions that don't fit ProStreet:

- **Pixel shader constants:** 32 per draw (`pscn`, 32 × vec4). ProStreet's ps_3_0 shaders address up to c223.
- **Samplers:** 8 packed keys (`smp[8]`). Effects can bind up to 16.
- **NFSU2-only fields:** a fixed-function vertex path (TVerts, `vsid = 0`), plus car-skin, headlight and 4:3 UI-band fields ProStreet doesn't need.
- **Vertex formats:** NFSU2's vertex formats, against ProStreet's vertex declarations (`SetVertexDeclaration`, D3DDECLTYPE).

## Plan

Each step is a PR that the browser test can check. `web/tools/browser-prostreet.mjs --shot` takes screenshots of the canvas, and frame dumps can be compared with `swrast`'s.

1. **A recorder in the runtime, `lifter/runtime/gpu_rec.c`.** Fed by the same calls `swrast` tracks: `com.c` calls it next to `sw_dev_call`.
   - Natively it does nothing.
   - In wasm, `platform_web.c` hands its frames to the page.
   - It records, per draw: render-target and depth surface ids, viewport, blend/depth/stencil/cull/alpha-test state, the bound textures and samplers (16), the VS and PS ids, the VS and PS constant blocks (only the registers the shader reads), the vertex declaration, streams and indices.
2. **Resources through the queue.** Textures (level 0 first, then mips) uploaded when created and when `UnlockRect` changes them. Vertex and index buffers mirrored when `Unlock`ed, keyed by buffer and generation, as `metal_mirror` does.
3. **Shaders.** Translate each VS/PS at `CreateVertexShader` / `CreatePixelShader` with `vsemu.c`'s WGSL emitter, linked into the wasm build, and queue the WGSL text with its id. A shader the translator rejects marks its draws as skipped, so the frame still presents.
4. **Protocol v9.** Extend `gpu_proto.h` and `proto.ts` together (`check-gpu-proto.mjs` keeps them in step):
   - 16 samplers;
   - variable-size constant blocks;
   - a vertex-declaration record (stream, offset, type, usage per element) that the encoder turns into a `GPUVertexBufferLayout`.
   - NFSU2 keeps v8, and the page picks the encoder path by version.
5. **Encoder path for v9.** Pipelines keyed by (VS, PS, vertex layout, blend/depth/cull state, target format), and bind groups for the textures and samplers. Render targets as WebGPU textures, with `StretchRect` as a blit. The back buffer presents to the canvas.
6. **First targets, in order:**
   - the title screen (2D: textured quads, few shaders);
   - the main menu (adds the 3D car and the backdrop);
   - a Race Day race frame;
   - comparing each with `swrast`'s dump of the same frame.
7. **Then:** the real page (`web/src/main.ts`) instead of the test page, with keyboard and gamepad input, and Web Audio from `plat_audio_unlock`.

## Ownership

Per `parallel-work.md`, the page side (`web/`) is the wasm owner's. The recorder (`gpu_rec.c`) and the `com.c` hooks are runtime work. The protocol version bump touches both, so it should be one PR reviewed by both.
