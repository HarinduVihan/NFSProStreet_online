# WebGPU renderer

The wasm build draws its frames with WebGPU. Three pieces do it:

| Piece | Where | What it does |
|---|---|---|
| Recorder | `lifter/runtime/gpu_rec.c`, contract `gpu_rec.h` | Turns the game's D3D9 device calls into a command stream. |
| Shader translator | `lifter/runtime/sh_wgsl.c`, interface `sh_wgsl.h` | D3D9 bytecode (vs_1_1 to vs_3_0, ps_2_0 to ps_3_0) to WGSL, at the shader's first use. |
| Player | `web/src/psgpu/player.ts` | Replays the stream with WebGPU on the page. |

How to run it is in [`wasm-runs.md`](wasm-runs.md#webgpu).

## The command stream

`com.c` calls `gpu_rec_call` after every COM method. The recorder keeps the device state and writes commands: state changes, draws, clears and copies, in the order the game makes them.

- **Resources are defined when they are first used.** A texture, buffer, surface, declaration or shader is sent right before the first draw that needs it. So are the bytes the game wrote through `Lock` / `LockRect` since it was last sent. A dynamic vertex buffer locked whole every frame sends only the vertices that are drawn.
- **A stream can start at any frame.** It starts with a snapshot of the state. Nothing earlier is needed, because every resource comes with its contents.
- **Recording changes nothing the game sees.** It only reads guest memory, and the accessors it uses in `com.c` never allocate.
- **Sinks:**
  - wasm (`PROSTREET_GPU=1`): a 32 MB ring the page reads (`GrCtl`, host kind 10). The game waits when the ring is full, or when it is `GR_MAX_AHEAD` (2) frames ahead of the page.
  - native (`PROSTREET_GPUREC=<file>`, `PROSTREET_GPUREC_FRAMES=A-B`): a file, for offline checks.

Offline tools (they read a native recording; the recording is game data, so keep it in the run directory):

```
node web/tools/gpurec.mjs out/menu.gpurec          # per frame: commands, draws, data; checks every resource is defined before use
node web/tools/gpurec-wgsl.mjs out/race.gpurec     # compiles every shader in Chromium's WebGPU, builds a pipeline per pair drawn
node web/tools/gpurec-play.mjs out/race.gpurec out/race.png --ppm out/frame_9900_rt02_<id>.ppm
                                                   # replays it with the player, saves the last frame, and swrast's dump next to it
```

`gpurec-play.mjs` takes `--skip a-b` to leave draws out and `--describe a-b` to log what they read, to find which draw puts something on the screen. A Race Day frame (9900) replayed this way matches `swrast`'s dump of the same frame, HUD included.

Recorded sizes:

| Recording | Draws a frame | Shaders | Data |
|---|---|---|---|
| Main menu (frame 6000) | 10 | 6, all translated | 10.7 MB the first frame, then up to 1.3 MB |
| Race Day race (frame 9900) | 1045 | 38, all translated; 19 pairs, all compile and link | 37 MB the first frame, then about 6 MB |

## Shaders

One WGSL module per D3D9 shader. The semantics follow `swrast.c`'s interpreter, which draws correct frames: the same source modifiers, and the same results for `rcp`, `rsq` and `log` of 0.

- **Vertex inputs** are WebGPU vertex attributes, one per input register. Override constants (`VS<r>`, `VC<r>`, `VW<r>`) give each one the scale, component count and BGRA swap of the declaration element the page picked.
- **Varyings** are placed by semantic: TEXCOORD0..9 at 0..9, COLOR0..1 at 10..11, FOG at 12, any other at 13. Every vertex shader writes all 14, so any vertex shader links with any pixel shader.
- **Constants** sit in three uniform blocks: vertex floats (256), pixel floats (224), and the draw's integers, BOOLs, viewport and alpha test.
- **Half pixel:** the vertex shader moves the picture by half a pixel, for D3D9's pixel centres.
- **Alpha test** happens in the pixel shader.
- **Refused:** subroutines and ps_1_x. ProStreet's frames so far use neither.

## The player

- **Pipelines** are cached by shader pair, vertex layout, topology, blend, depth/stencil, cull and target formats.
- **Uniforms:** the constant banks are written only when they changed.
- **Upload ordering:** a resource written while recorded commands still use it ends the submit first, so every draw sees the data it was drawn with.
- **Dynamic buffers:** a buffer the game writes again after a draw used it is drawn from then on from a copy of the vertices (and indices) each draw reads, in a ring uploaded with the submit. Without that, the menus submitted after almost every draw.
- **Pacing:** at most two frames are in flight on the GPU; the game waits on the page. Without the wait, SwiftShader fell behind in a race and the GPU process grew to gigabytes.
- **Bind groups** are cached by what they bind. One made per draw grew the GPU process by gigabytes a minute, until the page's garbage collector ran.
- **Formats:** DXT1/3/5 stay compressed (unpacked on the CPU without `texture-compression-bc`). L8, A8, A8L8, the 16-bit formats and X8R8G8B8 are converted on upload.
- **Fans** become lists.
- **Targets:** a depth surface of another size than the target gets a depth of the target's size, because WebGPU wants one size.

Not replayed yet:

- draws without a shader (fixed function): skipped, with a note in the log;
- instancing (`SetStreamSourceFreq`), clip planes, depth bias, sRGB, fog of ps_2_x shaders, wireframe;
- partial clears of depth and stencil, `StretchRect` of depth surfaces or within one texture, `UpdateSurface`;
- R32F and other 32-bit float formats (sampled as 16-bit), depth textures sampled as textures;
- render-target reads by the game (`GetRenderTargetData`, `LockRect` on a target).

Tyres: they were missing, and the rims came out as flat discs, in both renderers. The car effect's `cfScaleUVs` (the scale of its compressed texture coordinates) was 0, so every tyre pixel read one transparent texel and the alpha test discarded it. The game never sets that parameter in this runtime; `d3dx_effect.c` uploads a 0 as 1 until the game-side path that should set it is found (`PROSTREET_UVSCALE_FIX=0` turns that off).

## Next

1. Why the game never sets `cfScaleUVs` (the value probably comes per mesh from the car's geometry data).
2. Fixed function, if a frame needs it.
3. More frames checked against `swrast` with `gpurec-play.mjs`: menus, other events.
4. The real page (`web/src/main.ts`) instead of the test page, with the keyboard, gamepads and the sound the test page already has.

## Ownership

Per `parallel-work.md`, the page side (`web/`) is the wasm owner's. The recorder, the translator and the `com.c` hook are runtime work. The stream format (`gpu_rec.h`) is shared by both sides, so changes to it should be reviewed by both.
