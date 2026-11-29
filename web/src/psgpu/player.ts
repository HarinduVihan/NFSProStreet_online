// ProStreet's GPU command stream (lifter/runtime/gpu_rec.h), replayed with WebGPU.
//
// The game writes the stream into a ring in the shared memory (GrCtl, host kind 10); this player reads it, keeps the
// D3D9 device state the commands set, and turns each draw into a WebGPU draw with the shaders the runtime
// translated (lifter/runtime/sh_wgsl.h has the shaders' interface).  At each GR_FRAME the back buffer goes to the
// canvas and the game is told the frame is done (frames_done), which lets it run ahead by at most GR_MAX_AHEAD.
//
// D3D9 orders uploads between draws, WebGPU's queue writes run before the next submit: a resource written while the
// commands recorded so far still use it ends the submit first (flush), so every draw sees the data it was drawn with.
import { unpackDxt } from '../gpu/dxt';

const enum Op {
  PAD = 0, FRAME = 1, STATE = 2, STATE_END = 3,
  TEX = 10, TEX_DATA = 11, SURF = 12, BUF = 13, BUF_DATA = 14, DECL = 15, SHADER = 16, FREE = 17,
  RS = 20, SS = 21, TSS = 22, TEXTURE = 23, VS = 24, PS = 25, VSC = 26, PSC = 27, VSCI = 28, PSCI = 29, VSCB = 30, PSCB = 31,
  DECL_SET = 32, FVF = 33, STREAM = 34, STREAM_FREQ = 35, INDICES = 36, RT = 37, DS = 38, VIEWPORT = 39, SCISSOR = 40,
  TRANSFORM = 41, CLIPPLANE = 42,
  CLEAR = 50, DRAW = 51, DRAW_INDEXED = 52, DRAW_UP = 53, DRAW_IUP = 54, STRETCH = 55, COLORFILL = 56, UPDATE_SURF = 57,
  UPDATE_TEX = 58,
}
const GR_MAGIC = 0x52475350;
const DXT1 = 0x31545844, DXT2 = 0x32545844, DXT3 = 0x33545844, DXT4 = 0x34545844, DXT5 = 0x35545844;

type Conv = 'copy' | 'x8' | 'l8' | 'a8' | 'a8l8' | 'r5g6b5' | 'a4r4g4b4' | 'a1r5g5b5' | 'x1r5g5b5' | 'r8g8b8' | 'dxt' | 'none';
interface Tex {
  id: number; type: number; w: number; h: number; levels: number; fmt: number; usage: number;
  gpu: GPUTexture; format: GPUTextureFormat; conv: Conv; view: GPUTextureView; dim: number;
}
interface Surf { id: number; parent: number; index: number; w: number; h: number; fmt: number; usage: number; own?: GPUTexture; format?: GPUTextureFormat }
interface Buf { id: number; kind: number; len: number; fmt: number; gpu: GPUBuffer; shadow: Uint8Array; used: number; dyn: boolean }
interface El { stream: number; offset: number; type: number; usage: number; index: number }
interface Shader { kind: number; mod: GPUShaderModule | null; ins: number[]; samp: number; vsamp: number; err: string }
interface Target { view: GPUTextureView; tex: GPUTexture; w: number; h: number; format: GPUTextureFormat; key: string; texId: number }

export interface PlayerStats { frames: number; draws: number; skipped: number; passes: number; pipelines: number; submits: number; errors: number; notes: string[];
  texMB: number; bufMB: number; textures: number; buffers: number }

// D3DDECLTYPE: WebGPU format, the shader's scale for it, its components, BGRA
const VFMT: [GPUVertexFormat, number, number, boolean][] = [
  ['float32', 1, 1, false], ['float32x2', 1, 2, false], ['float32x3', 1, 3, false], ['float32x4', 1, 4, false],
  ['unorm8x4', 1, 4, true], ['unorm8x4', 255, 4, false], ['snorm16x2', 32767, 2, false], ['snorm16x4', 32767, 4, false],
  ['unorm8x4', 1, 4, false], ['snorm16x2', 1, 2, false], ['snorm16x4', 1, 4, false], ['unorm16x2', 1, 2, false],
  ['unorm16x4', 1, 4, false], ['uint32', 1, 1, false], ['uint32', 1, 1, false], ['float16x2', 1, 2, false], ['float16x4', 1, 4, false],
];
const VSIZE = [4, 8, 12, 16, 4, 4, 4, 8, 4, 4, 8, 4, 8, 4, 4, 4, 8];
const CMP: GPUCompareFunction[] = ['always', 'never', 'less', 'equal', 'less-equal', 'greater', 'not-equal', 'greater-equal', 'always'];
const BLEND: GPUBlendFactor[] = ['one', 'zero', 'one', 'src', 'one-minus-src', 'src-alpha', 'one-minus-src-alpha', 'dst-alpha',
  'one-minus-dst-alpha', 'dst', 'one-minus-dst', 'src-alpha-saturated', 'src-alpha', 'one-minus-src-alpha', 'constant', 'one-minus-constant'];
const BLENDOP: GPUBlendOperation[] = ['add', 'add', 'subtract', 'reverse-subtract', 'min', 'max'];
const STENCILOP: GPUStencilOperation[] = ['keep', 'keep', 'zero', 'replace', 'increment-clamp', 'decrement-clamp', 'invert', 'increment-wrap', 'decrement-wrap'];
const ADDR: GPUAddressMode[] = ['repeat', 'repeat', 'mirror-repeat', 'clamp-to-edge', 'clamp-to-edge', 'mirror-repeat'];

function primVerts(type: number, n: number): number {
  switch (type) { case 1: return n; case 2: return 2 * n; case 3: return n + 1; case 4: return 3 * n; case 5: case 6: return n + 2; default: return 0; }
}
const TOPO: GPUPrimitiveTopology[] = ['triangle-list', 'point-list', 'line-list', 'line-strip', 'triangle-list', 'triangle-strip', 'triangle-list'];

function texFormat(fmt: number, rt: boolean, bc: boolean): [GPUTextureFormat, Conv] {
  switch (fmt) {
    case 21: return ['bgra8unorm', 'copy'];
    case 22: return ['bgra8unorm', rt ? 'copy' : 'x8'];
    case 20: return ['rgba8unorm', 'r8g8b8'];
    case 23: return ['rgba8unorm', 'r5g6b5'];
    case 24: return ['rgba8unorm', 'x1r5g5b5'];
    case 25: return ['rgba8unorm', 'a1r5g5b5'];
    case 26: return ['rgba8unorm', 'a4r4g4b4'];
    case 28: return ['rgba8unorm', 'a8'];
    case 50: return ['rgba8unorm', 'l8'];
    case 51: return ['rgba8unorm', 'a8l8'];
    case 31: case 35: return ['rgb10a2unorm', 'copy'];
    case 111: return ['r16float', 'copy'];
    case 112: return ['rg16float', 'copy'];
    case 113: return ['rgba16float', 'copy'];
    case 114: return ['r16float', 'none'];            // R32F: no filterable 32-bit float without a feature
    case 115: return ['rg16float', 'none'];
    case 116: return ['rgba16float', 'none'];
    case DXT1: return bc ? ['bc1-rgba-unorm', 'copy'] : ['bgra8unorm', 'dxt'];
    case DXT2: case DXT3: return bc ? ['bc2-rgba-unorm', 'copy'] : ['bgra8unorm', 'dxt'];
    case DXT4: case DXT5: return bc ? ['bc3-rgba-unorm', 'copy'] : ['bgra8unorm', 'dxt'];
    default: return ['bgra8unorm', 'copy'];
  }
}
const isDepthFmt = (fmt: number) => fmt === 75 || fmt === 77 || fmt === 79 || fmt === 80 || fmt === 71 || fmt === 70 || fmt === 73 || fmt === 0x5A544E49;
const isBC = (f: GPUTextureFormat) => f.startsWith('bc');

// expand a row of `w` texels of a format the GPU lacks into RGBA8
function convRow(conv: Conv, src: Uint8Array, so: number, w: number, dst: Uint8Array, d: number) {
  for (let x = 0; x < w; x++, d += 4) {
    let r = 0, g = 0, b = 0, a = 255;
    switch (conv) {
      case 'x8': dst[d] = src[so + 4 * x]; dst[d + 1] = src[so + 4 * x + 1]; dst[d + 2] = src[so + 4 * x + 2]; dst[d + 3] = 255; continue;
      case 'r8g8b8': b = src[so + 3 * x]; g = src[so + 3 * x + 1]; r = src[so + 3 * x + 2]; break;
      case 'l8': r = g = b = src[so + x]; break;
      case 'a8': r = g = b = 255; a = src[so + x]; break;
      case 'a8l8': r = g = b = src[so + 2 * x]; a = src[so + 2 * x + 1]; break;
      default: {
        const v = src[so + 2 * x] | src[so + 2 * x + 1] << 8;
        if (conv === 'r5g6b5') { r = (v >> 11) * 255 / 31; g = ((v >> 5) & 63) * 255 / 63; b = (v & 31) * 255 / 31; }
        else if (conv === 'a4r4g4b4') { a = (v >> 12) * 17; r = ((v >> 8) & 15) * 17; g = ((v >> 4) & 15) * 17; b = (v & 15) * 17; }
        else { a = conv === 'a1r5g5b5' ? (v >> 15) * 255 : 255; r = ((v >> 10) & 31) * 255 / 31; g = ((v >> 5) & 31) * 255 / 31; b = (v & 31) * 255 / 31; }
      }
    }
    dst[d] = r; dst[d + 1] = g; dst[d + 2] = b; dst[d + 3] = a;
  }
}

// a vertex and pixel shader pair for clears and copies (a quad from vertex_index), and the copy's sampler
const QUAD_WGSL = `
struct QP { rect: vec4f, uv: vec4f, col: vec4f, z: vec4f }
@group(0) @binding(0) var<uniform> Q: QP;
@group(0) @binding(1) var qt: texture_2d<f32>;
@group(0) @binding(2) var qs: sampler;
struct QO { @builtin(position) pos: vec4f, @location(0) uv: vec2f }
@vertex fn vs(@builtin(vertex_index) i: u32) -> QO {
  let c = vec2f(f32(i & 1u), f32(i >> 1u));
  var o: QO;
  o.pos = vec4f(mix(Q.rect.xy, Q.rect.zw, c), Q.z.x, 1.0);
  o.uv = mix(Q.uv.xy, Q.uv.zw, c);
  return o;
}
@fragment fn fill() -> @location(0) vec4f { return Q.col; }
@fragment fn copy(i: QO) -> @location(0) vec4f { return textureSampleLevel(qt, qs, i.uv, 0.0); }
`;

export class Player {
  stats: PlayerStats = { frames: 0, draws: 0, skipped: 0, passes: 0, pipelines: 0, submits: 0, errors: 0, notes: [], texMB: 0, bufMB: 0, textures: 0, buffers: 0 };
  private texBytes = new Map<number, number>();
  private u8!: Uint8Array; private u32!: Uint32Array; private i32!: Int32Array; private f32!: Float32Array;
  private ring = 0; private cap = 0; private tail = 0;
  private texs = new Map<number, Tex>(); private surfs = new Map<number, Surf>(); private bufs = new Map<number, Buf>();
  private decls = new Map<number, El[]>(); private shaders = new Map<number, Shader>();
  // device state
  private rs = new Uint32Array(256); private ss: Uint32Array[] = []; private tex = new Uint32Array(20);
  private vs = 0; private ps = 0; private decl = 0; private fvf = 0; private ib = 0;
  private rt = [0, 0, 0, 0]; private ds = 0; private st = Array.from({ length: 16 }, () => ({ buf: 0, off: 0, stride: 0, freq: 0 }));
  private vp = new Float32Array([0, 0, 1280, 720, 0, 1]); private vpSet = false; private sc = new Int32Array([0, 0, 1280, 720]);
  private vk = new Float32Array(256 * 4); private pk = new Float32Array(224 * 4);
  private dk = new ArrayBuffer(672); private dki = new Int32Array(this.dk); private dku = new Uint32Array(this.dk); private dkf = new Float32Array(this.dk);
  private vkOff = -1; private pkOff = -1;
  private bb = 0; private bbDepth = 0;
  // WebGPU
  private enc: GPUCommandEncoder | null = null; private pass: GPURenderPassEncoder | null = null; private passKey = '';
  private passTargets: Target[] = []; private passDepth: Target | null = null; private passTexIds = new Set<number>();
  private inSubmit = new Set<object>(); private temps: GPUBuffer[] = []; private blackView?: GPUTextureView;
  private ubuf: GPUBuffer; private ustage: Uint8Array; private uoff = 0;
  private vbuf: GPUBuffer; private vstage: Uint8Array; private voff = 0;
  private g0l: GPUBindGroupLayout; private g0: GPUBindGroup;
  private g1ls = new Map<string, GPUBindGroupLayout>(); private pls = new Map<string, GPUPipelineLayout>();
  private pipes = new Map<string, GPURenderPipeline | null>(); private samplers = new Map<string, GPUSampler>();
  private views = new Map<string, Target>(); private scratchDepth = new Map<string, Target>();
  private white: GPUTexture; private whiteCube: GPUTexture; private vol: GPUTexture; private black: GPUTexture; private dflt: GPUBuffer;
  private quadMod: GPUShaderModule; private quadL: GPUBindGroupLayout; private quadPipes = new Map<string, GPURenderPipeline>();
  private bc: boolean;
  private UBUF = 32 << 20; private VBUF = 32 << 20;

  constructor(private dev: GPUDevice, private ctx: GPUCanvasContext | null, private canvasFormat: GPUTextureFormat,
              private mem: { buffer: ArrayBufferLike }, private ctl: number, private log: (s: string) => void) {
    this.bc = dev.features.has('texture-compression-bc');
    for (let i = 0; i < 20; i++) this.ss.push(new Uint32Array([0, 1, 1, 1, 0, 1, 1, 0, 0, 0, 1, 0, 0, 0]));
    const R = this.rs;
    R[7] = 1; R[14] = 1; R[23] = 4; R[22] = 3; R[19] = 2; R[20] = 1; R[25] = 8; R[171] = 1; R[168] = 0xF; R[190] = R[191] = R[192] = 0xF;
    R[56] = 8; R[58] = 0xFFFFFFFF; R[59] = 0xFFFFFFFF; R[53] = R[54] = R[55] = 1; R[189] = 8; R[186] = R[187] = R[188] = 1;
    R[193] = 0xFFFFFFFF; R[207] = 2; R[208] = 1; R[209] = 1;
    this.ubuf = dev.createBuffer({ size: this.UBUF, usage: GPUBufferUsage.UNIFORM | GPUBufferUsage.COPY_DST, label: 'ps.uniforms' });
    this.ustage = new Uint8Array(this.UBUF);
    this.vbuf = dev.createBuffer({ size: this.VBUF, usage: GPUBufferUsage.VERTEX | GPUBufferUsage.INDEX | GPUBufferUsage.COPY_DST, label: 'ps.up' });
    this.vstage = new Uint8Array(this.VBUF);
    const V = GPUShaderStage.VERTEX, F = GPUShaderStage.FRAGMENT;
    this.g0l = dev.createBindGroupLayout({ label: 'ps.g0', entries: [4096, 3584, 672].map((s, b) => ({ binding: b, visibility: V | F, buffer: { type: 'uniform' as const, hasDynamicOffset: true, minBindingSize: s } })) });
    this.g0 = dev.createBindGroup({ layout: this.g0l, entries: [4096, 3584, 672].map((s, b) => ({ binding: b, resource: { buffer: this.ubuf, size: s } })) });
    const tex1 = (cube: boolean, rgba: number[]) => {
      const t = dev.createTexture({ size: [1, 1, cube ? 6 : 1], format: 'rgba8unorm', usage: GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_DST });
      for (let l = 0; l < (cube ? 6 : 1); l++) dev.queue.writeTexture({ texture: t, origin: [0, 0, l] }, new Uint8Array(rgba), { bytesPerRow: 4 }, [1, 1]);
      return t;
    };
    this.vol = dev.createTexture({ size: [1, 1, 1], dimension: '3d', format: 'rgba8unorm', usage: GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_DST });
    dev.queue.writeTexture({ texture: this.vol }, new Uint8Array([0, 0, 0, 255]), { bytesPerRow: 4, rowsPerImage: 1 }, [1, 1, 1]);
    this.white = tex1(false, [0, 0, 0, 255]); this.whiteCube = tex1(true, [0, 0, 0, 255]); this.black = tex1(false, [0, 0, 0, 0]);
    this.dflt = dev.createBuffer({ size: 16, usage: GPUBufferUsage.VERTEX | GPUBufferUsage.COPY_DST });
    dev.queue.writeBuffer(this.dflt, 0, new Float32Array([0, 0, 0, 1]));
    this.quadMod = dev.createShaderModule({ code: QUAD_WGSL, label: 'ps.quad' });
    this.quadL = dev.createBindGroupLayout({ entries: [
      { binding: 0, visibility: V | F, buffer: { type: 'uniform' } },
      { binding: 1, visibility: F, texture: {} }, { binding: 2, visibility: F, sampler: {} }] });
    void dev.lost.then(i => log(`[gpu] device lost (${i.reason}): ${i.message}; last commands: ${this.recent.join(' | ')}`));
    dev.addEventListener('uncapturederror', (e) => {
      this.stats.errors++;
      if (this.stats.errors <= 10) this.log(`[gpu] ${(e as GPUUncapturedErrorEvent).error.message.slice(0, 300)}`);
    });
    this.views8();
    if (this.u32[ctl / 4] !== GR_MAGIC) throw new Error('not a GPU command stream block');
    this.ring = this.u32[ctl / 4 + 3]; this.cap = this.u32[ctl / 4 + 4];
    this.tail = Atomics.load(this.i32, ctl / 4 + 6) >>> 0;
    Atomics.store(this.i32, ctl / 4 + 10, 1);                // attached
    log(`[gpu] replaying the command stream: ring ${this.cap >> 20} MB, ${this.bc ? 'BC textures' : 'DXT unpacked on the CPU'}`);
  }

  private views8() {
    const b = this.mem.buffer;
    if (this.u8 && this.u8.buffer === b) return;
    this.u8 = new Uint8Array(b); this.u32 = new Uint32Array(b); this.i32 = new Int32Array(b); this.f32 = new Float32Array(b);
  }

  // frames submitted and not yet done on the GPU: the player waits at 2.  Without the wait a slow GPU (SwiftShader
  // on a race) fell behind without bound, and the queued work and upload staging took the GPU process to gigabytes.
  private inFlight = 0;

  /** Replays what the game has written, for at most `budget` ms; returns the frames presented. */
  pump(budget = 12): number {
    this.views8();
    if (this.inFlight >= 2) return 0;
    const t0 = performance.now(), c4 = this.ctl / 4;
    let frames = 0;
    for (;;) {
      const head = Atomics.load(this.i32, c4 + 5) >>> 0;
      if (head === this.tail) break;
      let n = 0;
      while (this.tail !== head) {
        const off = this.ring + (this.tail & (this.cap - 1));
        const op = this.u32[off / 4], len = this.u32[off / 4 + 1];
        try { if (this.cmd(op, off + 8, len)) frames++; }
        catch (e) { this.stats.errors++; if (this.stats.errors <= 10) this.log(`[gpu] op ${op}: ${(e as Error).stack ?? e}`); }
        this.tail = (this.tail + 8 + len) >>> 0;
        if (op === Op.FRAME || ++n >= 256) break;
      }
      if (this.inFlight >= 2) {
        Atomics.store(this.i32, c4 + 6, this.tail | 0); Atomics.notify(this.i32, c4 + 6);
        break;
      }
      Atomics.store(this.i32, c4 + 6, this.tail | 0);
      Atomics.notify(this.i32, c4 + 6);
      if (performance.now() - t0 > budget) break;
    }
    return frames;
  }

  // ---- commands ----
  private w(a: number, i: number) { return this.u32[a / 4 + i]; }

  private recent: string[] = [];
  private cmd(op: number, a: number, len: number): boolean {
    const w = (i: number) => this.u32[a / 4 + i];
    this.recent.push(`${op}:${[0, 1, 2, 3, 4, 5, 6].slice(0, Math.min(7, len / 4)).map(i => w(i).toString(16)).join(',')}`);
    if (this.recent.length > 40) this.recent.shift();
    switch (op) {
      case Op.PAD: case Op.STATE: case Op.STATE_END: case Op.TSS: case Op.TRANSFORM: case Op.CLIPPLANE: case Op.STREAM_FREQ:
        if (op === Op.STREAM_FREQ && w(0) < 16) this.st[w(0)].freq = w(1);
        return false;
      case Op.FRAME: this.frame(w(1), w(2)); return true;
      case Op.TEX: this.defTex(w(0), w(1), w(2), w(3), w(4), w(5), w(6)); break;
      case Op.TEX_DATA: this.texData(a, w(0), w(1), w(2), w(3), w(4), w(5), w(6)); break;
      case Op.SURF: this.defSurf(w(0), w(1), w(2), w(3), w(4), w(5), w(6)); break;
      case Op.BUF: this.defBuf(w(0), w(1), w(2), w(3)); break;
      case Op.BUF_DATA: this.bufData(w(0), w(1), a + 12, w(2)); break;
      case Op.DECL: {
        const els: El[] = [];
        for (let i = 0; i < w(1); i++) {
          const e = a + 8 + 8 * i;
          els.push({ stream: this.u8[e] | this.u8[e + 1] << 8, offset: this.u8[e + 2] | this.u8[e + 3] << 8, type: this.u8[e + 4], usage: this.u8[e + 6], index: this.u8[e + 7] });
        }
        this.decls.set(w(0), els); break;
      }
      case Op.SHADER: this.defShader(a); break;
      case Op.FREE: this.free(w(0)); break;
      case Op.RS: if (w(0) < 256) this.rs[w(0)] = w(1); break;
      case Op.SS: if (w(0) < 20 && w(1) < 14) this.ss[w(0)][w(1)] = w(2); break;
      case Op.TEXTURE: if (w(0) < 20) this.tex[w(0)] = w(1); break;
      case Op.VS: this.vs = w(0); break;
      case Op.PS: this.ps = w(0); break;
      case Op.VSC: case Op.PSC: {
        const first = w(0), n = w(1), dst = op === Op.VSC ? this.vk : this.pk;
        dst.set(this.f32.subarray(a / 4 + 2, a / 4 + 2 + 4 * n), 4 * first);
        if (op === Op.VSC) this.vkOff = -1; else this.pkOff = -1;
        break;
      }
      case Op.VSCI: case Op.PSCI: this.dki.set(this.i32.subarray(a / 4 + 2, a / 4 + 2 + 4 * w(1)), (op === Op.VSCI ? 0 : 64) + 4 * w(0)); break;
      case Op.VSCB: case Op.PSCB: this.dku.set(this.u32.subarray(a / 4 + 2, a / 4 + 2 + w(1)), (op === Op.VSCB ? 128 : 144) + w(0)); break;
      case Op.DECL_SET: this.decl = w(0); break;
      case Op.FVF: this.fvf = w(0); break;
      case Op.STREAM: if (w(0) < 16) Object.assign(this.st[w(0)], { buf: w(1), off: w(2), stride: w(3) }); break;
      case Op.INDICES: this.ib = w(0); break;
      case Op.RT:
        if (w(0) < 4) {
          this.rt[w(0)] = w(1);
          if (w(0) === 0 && w(1)) { const t = this.target(w(1)); if (t) { this.vp.set([0, 0, t.w, t.h, 0, 1]); } }
        }
        break;
      case Op.DS: this.ds = w(0); break;
      case Op.VIEWPORT: this.vp.set([w(0), w(1), w(2), w(3), this.f32[a / 4 + 4], this.f32[a / 4 + 5]]); break;
      case Op.SCISSOR: this.sc.set([w(0), w(1), w(2), w(3)]); break;
      case Op.CLEAR: this.clear(a, w(0), w(1), this.f32[a / 4 + 2], w(3), w(4)); break;
      case Op.DRAW: this.draw(w(0), w(1), w(2), -1, 0, 0, 0, null); break;
      case Op.DRAW_INDEXED: this.draw(w(0), 0, w(5), w(4), w(1) | 0, w(2), w(3), null); break;
      case Op.DRAW_UP: this.draw(w(0), 0, w(1), -1, 0, 0, 0, { stride: w(2), at: a + 16, n: w(3) }); break;
      case Op.DRAW_IUP: {
        const ib = w(6), ipad = (ib + 3) & ~3;
        this.draw(w(0), 0, w(3), 0, 0, w(1), w(2), { stride: w(5), at: a + 32 + ipad, n: w(7), idx: a + 32, ib, i32: w(4) === 102 });
        break;
      }
      case Op.STRETCH: this.stretch(w(0), [w(1), w(2), w(3), w(4)], w(5), [w(6), w(7), w(8), w(9)], w(10)); break;
      case Op.COLORFILL: this.colorFill(w(0), [w(1), w(2), w(3), w(4)], w(5)); break;
      case Op.UPDATE_TEX: this.updateTex(w(0), w(1)); break;
      case Op.UPDATE_SURF: this.note('UpdateSurface not replayed'); break;
      default: this.note(`unknown op ${op}`);
    }
    void len;
    return false;
  }

  private note(s: string) { if (!this.stats.notes.includes(s)) { this.stats.notes.push(s); this.log(`[gpu] ${s}`); } }

  // ---- resources ----
  private defTex(id: number, type: number, w: number, h: number, levels: number, fmt: number, usage: number) {
    this.free(id);
    w = Math.max(1, w); h = Math.max(1, h);
    const rt = (usage & 1) !== 0, depth = (usage & 2) !== 0 || isDepthFmt(fmt);
    let [format, conv] = texFormat(fmt, rt, this.bc);
    if (depth) { format = 'depth24plus-stencil8'; conv = 'none'; }
    if (isBC(format) && ((w & 3) || (h & 3))) { format = 'bgra8unorm'; conv = 'dxt'; }
    if (rt && (format === 'rgba8unorm' || isBC(format))) format = 'bgra8unorm';
    let use = GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_DST | GPUTextureUsage.COPY_SRC;
    if (rt || depth) use |= GPUTextureUsage.RENDER_ATTACHMENT;
    const gpu = this.dev.createTexture({ label: `tex ${id.toString(16)}`, size: [w, h, type ? 6 : 1], mipLevelCount: Math.max(1, levels), format, usage: use });
    const view = depth ? gpu.createView({ dimension: '2d', aspect: 'depth-only', mipLevelCount: 1 }) : gpu.createView({ dimension: type ? 'cube' : '2d' });
    this.texs.set(id, { id, type, w, h, levels: Math.max(1, levels), fmt, usage, gpu, format, conv, view, dim: type ? 2 : 1 });
    const bpp = isBC(format) ? (format.startsWith('bc1') ? 0.5 : 1) : format.includes('16float') ? (format.startsWith('rgba') ? 8 : format.startsWith('rg') ? 4 : 2) : 4;
    this.texBytes.set(id, w * h * (type ? 6 : 1) * bpp * (levels > 1 ? 4 / 3 : 1));
    this.memStats();
  }

  private texData(a: number, id: number, index: number, w: number, h: number, pitch: number, row0: number, rows: number) {
    let t = this.texs.get(id), texture: GPUTexture, mip = 0, layer = 0, conv: Conv, format: GPUTextureFormat, fmt: number;
    if (t) {
      mip = index % t.levels; layer = Math.floor(index / t.levels); texture = t.gpu; conv = t.conv; format = t.format; fmt = t.fmt;
    } else {
      const s = this.surfs.get(id);
      if (!s) return;
      const own = this.surfOwn(s);
      if (!own) return;
      texture = own; conv = texFormat(s.fmt, false, this.bc)[1]; format = s.format!; fmt = s.fmt;
    }
    if (conv === 'none') return;
    this.touch(texture);
    const src = a + 28, bc = isBC(format) || conv === 'dxt';
    const pw = bc ? (w + 3) & ~3 : w, y0 = bc ? row0 * 4 : row0;
    const ph = bc ? Math.min(rows * 4, ((h + 3) & ~3) - y0) : Math.min(rows, h - row0);
    if (ph <= 0) return;
    if (conv === 'copy') {
      this.dev.queue.writeTexture({ texture, mipLevel: mip, origin: [0, y0, layer] }, this.u8, { offset: src, bytesPerRow: pitch, rowsPerImage: bc ? rows * 4 : rows }, [pw, ph, 1]);
    } else if (conv === 'dxt') {
      const out = unpackDxt(fmt === DXT1 ? DXT1 : fmt === DXT5 || fmt === DXT4 ? DXT5 : DXT3, this.u8, src, pitch, w, Math.min(rows * 4, h - y0));
      this.dev.queue.writeTexture({ texture, mipLevel: mip, origin: [0, y0, layer] }, out, { bytesPerRow: w * 4 }, [w, Math.min(rows * 4, h - y0), 1]);
    } else {
      const out = new Uint8Array(w * ph * 4);
      for (let y = 0; y < ph; y++) convRow(conv, this.u8, src + y * pitch, w, out, y * w * 4);
      this.dev.queue.writeTexture({ texture, mipLevel: mip, origin: [0, y0, layer] }, out, { bytesPerRow: w * 4 }, [w, ph, 1]);
    }
  }

  private defSurf(id: number, parent: number, index: number, w: number, h: number, fmt: number, usage: number) {
    this.surfs.set(id, { id, parent, index, w, h, fmt, usage });
    if (usage & 4) this.bb = id;
    if ((usage & 2) && !parent && !this.bbDepth && w === 1280) this.bbDepth = id;
  }

  private surfOwn(s: Surf): GPUTexture | null {
    if (s.parent) return null;
    if (!s.own) {
      const depth = (s.usage & 2) !== 0 || isDepthFmt(s.fmt);
      const format: GPUTextureFormat = depth ? 'depth24plus-stencil8' : texFormat(s.fmt, true, false)[0] === 'rgba16float' ? 'rgba16float' : 'bgra8unorm';
      s.format = format;
      s.own = this.dev.createTexture({ label: `surf ${s.id.toString(16)}`, size: [s.w, s.h], format,
        usage: GPUTextureUsage.RENDER_ATTACHMENT | GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_SRC | GPUTextureUsage.COPY_DST });
    }
    return s.own;
  }

  /** a surface as a render target: its texture (or its parent texture's level), a view of it */
  private target(id: number): Target | null {
    const s = this.surfs.get(id);
    if (!s) return null;
    const key = `${id}`;
    const have = this.views.get(key);
    if (have) return have;
    let t: Target;
    if (s.parent) {
      const p = this.texs.get(s.parent);
      if (!p) return null;
      const mip = s.index % p.levels, layer = Math.floor(s.index / p.levels);
      const depth = p.format.startsWith('depth');
      t = { tex: p.gpu, view: p.gpu.createView({ dimension: '2d', baseMipLevel: mip, mipLevelCount: 1, baseArrayLayer: layer, arrayLayerCount: 1, aspect: depth ? 'all' : undefined }),
            w: Math.max(1, p.w >> mip), h: Math.max(1, p.h >> mip), format: p.format, key, texId: p.id };
    } else {
      const own = this.surfOwn(s)!;
      t = { tex: own, view: own.createView(), w: s.w, h: s.h, format: s.format!, key, texId: 0 };
    }
    this.views.set(key, t);
    return t;
  }

  private defBuf(id: number, kind: number, len: number, fmt: number) {
    this.free(id);
    const size = (len + 3) & ~3;
    const gpu = this.dev.createBuffer({ label: `buf ${id.toString(16)}`, size: Math.max(4, size), usage: (kind ? GPUBufferUsage.INDEX : GPUBufferUsage.VERTEX) | GPUBufferUsage.COPY_DST });
    this.bufs.set(id, { id, kind, len, fmt, gpu, shadow: new Uint8Array(Math.max(4, size)), used: 0, dyn: false });
    this.memStats();
  }

  private bufData(id: number, off: number, src: number, n: number) {
    const b = this.bufs.get(id);
    if (!b || off >= b.len) return;
    n = Math.min(n, b.len - off);
    b.shadow.set(this.u8.subarray(src, src + n), off);
    // written again after a draw used it: a dynamic buffer, drawn from copies in the ring from now on (draw)
    if (b.used) b.dyn = true;
    if (b.dyn) return;
    this.touch(b.gpu);
    const lo = off & ~3, hi = Math.min((off + n + 3) & ~3, b.shadow.length);
    this.dev.queue.writeBuffer(b.gpu, lo, b.shadow, lo, hi - lo);
  }

  private defShader(a: number) {
    const w = (i: number) => this.u32[a / 4 + i];
    const id = w(0), kind = w(1), nc = w(2), nw = w(3), ne = w(4);
    const pc = (nc + 3) & ~3, pw = (nw + 3) & ~3;
    const dec = new TextDecoder();
    const text = (o: number, n: number) => dec.decode(this.u8.slice(o, o + n));
    const wgsl = nw ? text(a + 96 + pc, nw) : '';
    const err = ne ? text(a + 96 + pc + pw, ne) : '';
    const ins: number[] = [];
    for (let r = 0; r < 16; r++) ins.push(w(5 + r));
    let mod: GPUShaderModule | null = null;
    if (wgsl) mod = this.dev.createShaderModule({ code: wgsl, label: `${kind ? 'ps' : 'vs'} ${id.toString(16)}` });
    else this.note(`shader ${id.toString(16)} not translated: ${err}`);
    this.shaders.set(id, { kind, mod, ins, samp: w(21), vsamp: w(22), err });
  }

  private free(id: number) {
    const t = this.texs.get(id);
    if (t) {
      this.flushIfUsed(t.gpu); t.gpu.destroy(); this.texs.delete(id);
      for (const k of [...this.g1s.keys()]) if (k.split('|').includes(String(id))) this.g1s.delete(k);
    }
    const b = this.bufs.get(id);
    if (b) { this.flushIfUsed(b.gpu); b.gpu.destroy(); this.bufs.delete(id); }
    const s = this.surfs.get(id);
    if (s) { if (s.own) { this.flushIfUsed(s.own); s.own.destroy(); } this.surfs.delete(id); }
    for (const [k, v] of this.views) if (v.texId === id || k === `${id}`) this.views.delete(k);
    this.decls.delete(id); this.shaders.delete(id);
    if (t || b) { this.texBytes.delete(id); this.memStats(); }
  }

  private memStats() {
    let tb = 0, bb = 0;
    for (const v of this.texBytes.values()) tb += v;
    for (const b of this.bufs.values()) bb += b.shadow.length;
    this.stats.texMB = Math.round(tb / 1048576); this.stats.bufMB = Math.round(bb / 1048576);
    this.stats.textures = this.texs.size; this.stats.buffers = this.bufs.size;
  }

  // ---- submits and passes ----
  /** a resource about to be written: if the commands recorded so far use it, submit them first */
  private touch(o: object) { this.flushIfUsed(o); }
  private flushIfUsed(o: object) { if (this.inSubmit.has(o)) this.submit(); }

  private encoder(): GPUCommandEncoder {
    if (!this.enc) this.enc = this.dev.createCommandEncoder();
    return this.enc;
  }
  private endPass() { if (this.pass) { this.pass.end(); this.pass = null; this.passKey = ''; this.passTexIds.clear(); } }
  private submit() {
    this.endPass();
    if (!this.enc) { this.inSubmit.clear(); return; }
    if (this.uoff) this.dev.queue.writeBuffer(this.ubuf, 0, this.ustage, 0, this.uoff);
    if (this.voff) this.dev.queue.writeBuffer(this.vbuf, 0, this.vstage, 0, (this.voff + 3) & ~3);
    this.dev.queue.submit([this.enc.finish()]);
    for (const b of this.temps) b.destroy();           // freed once the GPU is done with them
    this.temps.length = 0;
    this.enc = null; this.uoff = 0; this.voff = 0; this.vkOff = this.pkOff = -1;
    this.inSubmit.clear(); this.stats.submits++;
  }

  /** the render targets the state names, as one pass's attachments */
  private targets(): { cols: (Target | null)[]; depth: Target | null; w: number; h: number } | null {
    const cols: (Target | null)[] = [];
    let w = 0, h = 0;
    for (let i = 0; i < 4; i++) {
      const id = i === 0 ? (this.rt[0] || this.bb) : this.rt[i];
      const t = id ? this.target(id) : null;
      if (t && t.format.startsWith('depth')) { cols.push(null); continue; }
      if (t && !w) { w = t.w; h = t.h; }
      cols.push(t && t.w === w && t.h === h ? t : null);
    }
    let depth = this.ds ? this.target(this.ds) : null;
    if (depth && !depth.format.startsWith('depth')) depth = null;
    if (!w && depth) { w = depth.w; h = depth.h; }
    if (!w) return null;
    if (depth && (depth.w !== w || depth.h !== h)) {
      // D3D9 lets a depth surface be larger than the target; WebGPU wants one size: a depth of the target's own
      const k = `${this.ds}:${w}x${h}`;
      let d = this.scratchDepth.get(k);
      if (!d) {
        const tex = this.dev.createTexture({ size: [w, h], format: 'depth24plus-stencil8', usage: GPUTextureUsage.RENDER_ATTACHMENT });
        d = { tex, view: tex.createView(), w, h, format: 'depth24plus-stencil8', key: k, texId: 0 };
        this.scratchDepth.set(k, d);
      }
      depth = d;
    }
    return { cols, depth, w, h };
  }

  private beginPass(clear?: { flags: number; color: GPUColor; z: number; stencil: number }) {
    const T = this.targets();
    if (!T) return null;
    const key = T.cols.map(c => c?.key ?? '-').join(',') + '|' + (T.depth?.key ?? '-');
    if (this.pass && this.passKey === key && !clear) return T;
    this.endPass();
    const enc = this.encoder();
    const cc = (c: Target | null): GPURenderPassColorAttachment | null => c ? {
      view: c.view, loadOp: clear && (clear.flags & 1) ? 'clear' : 'load', storeOp: 'store', clearValue: clear?.color } : null;
    const desc: GPURenderPassDescriptor = { colorAttachments: T.cols.map(cc) };
    if (T.depth) desc.depthStencilAttachment = {
      view: T.depth.view,
      depthLoadOp: clear && (clear.flags & 2) ? 'clear' : 'load', depthStoreOp: 'store', depthClearValue: clear?.z ?? 1,
      stencilLoadOp: clear && (clear.flags & 4) ? 'clear' : 'load', stencilStoreOp: 'store', stencilClearValue: clear?.stencil ?? 0 };
    this.pass = enc.beginRenderPass(desc);
    this.passKey = key; this.passTargets = T.cols.filter((c): c is Target => !!c); this.passDepth = T.depth;
    for (const c of T.cols) if (c) { this.inSubmit.add(c.tex); if (c.texId) this.passTexIds.add(c.texId); }
    if (T.depth) { this.inSubmit.add(T.depth.tex); if (T.depth.texId) this.passTexIds.add(T.depth.texId); }
    this.stats.passes++;
    return T;
  }

  // ---- work ----
  private clear(a: number, flags: number, argb: number, z: number, stencil: number, nrects: number) {
    const T = this.targets();
    if (!T) return;
    if (!T.depth) flags &= 1;
    if (!flags) return;
    const color = { r: (argb >>> 16 & 255) / 255, g: (argb >>> 8 & 255) / 255, b: (argb & 255) / 255, a: (argb >>> 24) / 255 };
    const vx = this.vp[0], vy = this.vp[1], vw = this.vp[2], vh = this.vp[3];
    const full = !nrects && vx <= 0 && vy <= 0 && vx + vw >= T.w && vy + vh >= T.h && !(this.rs[174] && (this.sc[0] > 0 || this.sc[1] > 0 || this.sc[2] < T.w || this.sc[3] < T.h));
    if (full || !(flags & 1)) { this.beginPass({ flags, color, z, stencil }); return; }
    // a part of the target: a quad of the colour (depth and stencil of a part: not replayed)
    const r = nrects ? [this.u32[a / 4 + 5], this.u32[a / 4 + 6], this.u32[a / 4 + 7], this.u32[a / 4 + 8]] : [vx, vy, vx + vw, vy + vh];
    this.quad(T, r, null, color, 'fill');
  }

  /** a quad over rectangle r (pixels) of the pass's first target: a colour, or a texture's rectangle uv */
  private quad(T: { cols: (Target | null)[]; w: number; h: number }, r: number[], src: { view: GPUTextureView; uv: number[]; linear: boolean } | null,
               color: GPUColorDict, kind: 'fill' | 'copy', dst?: Target) {
    const tgt = dst ?? T.cols[0];
    if (!tgt) return;
    const fmt = tgt.format;
    const pk = `${kind}:${fmt}`;
    let pipe = this.quadPipes.get(pk);
    if (!pipe) {
      pipe = this.dev.createRenderPipeline({ layout: this.dev.createPipelineLayout({ bindGroupLayouts: [this.quadL] }),
        vertex: { module: this.quadMod, entryPoint: 'vs' }, fragment: { module: this.quadMod, entryPoint: kind, targets: [{ format: fmt }] },
        primitive: { topology: 'triangle-strip' } });
      this.quadPipes.set(pk, pipe);
    }
    const ub = this.dev.createBuffer({ size: 64, usage: GPUBufferUsage.UNIFORM | GPUBufferUsage.COPY_DST });
    this.temps.push(ub);
    const W = tgt.w, H = tgt.h;
    const u = new Float32Array([2 * r[0] / W - 1, 1 - 2 * r[1] / H, 2 * r[2] / W - 1, 1 - 2 * r[3] / H, ...(src?.uv ?? [0, 0, 1, 1]),
      color.r as number, color.g as number, color.b as number, color.a as number, 0, 0, 0, 0]);
    this.dev.queue.writeBuffer(ub, 0, u);
    const bg = this.dev.createBindGroup({ layout: this.quadL, entries: [{ binding: 0, resource: { buffer: ub } },
      { binding: 1, resource: src?.view ?? (this.blackView ??= this.black.createView()) }, { binding: 2, resource: this.sampler(src?.linear ? 'q:l' : 'q:p') }] });
    this.endPass();
    const enc = this.encoder();
    const pass = enc.beginRenderPass({ colorAttachments: [{ view: tgt.view, loadOp: 'load', storeOp: 'store' }] });
    pass.setPipeline(pipe); pass.setBindGroup(0, bg);
    pass.setViewport(0, 0, W, H, 0, 1);
    pass.draw(4); pass.end();
    this.inSubmit.add(tgt.tex);
  }

  private stretch(src: number, sr: number[], dst: number, dr: number[], filter: number) {
    const S = this.target(src) ?? this.texTarget(src), D = this.target(dst);
    if (!S || !D || S.format.startsWith('depth') || D.format.startsWith('depth')) { this.note('StretchRect of a depth surface not replayed'); return; }
    const whole = (r: number[], t: Target) => r[0] === 0xFFFFFFFF ? [0, 0, t.w, t.h] : r;
    const s = whole(sr, S), d = whole(dr, D);
    if (S.tex === D.tex) { this.note('StretchRect within one texture not replayed'); return; }
    this.quad({ cols: [D], w: D.w, h: D.h }, d, { view: S.view, uv: [s[0] / S.w, s[1] / S.h, s[2] / S.w, s[3] / S.h], linear: filter === 2 }, { r: 0, g: 0, b: 0, a: 0 }, 'copy', D);
    this.inSubmit.add(S.tex);
  }
  private texTarget(id: number): Target | null {
    const t = this.texs.get(id);
    return t ? { tex: t.gpu, view: t.gpu.createView({ dimension: '2d', mipLevelCount: 1, arrayLayerCount: 1 }), w: t.w, h: t.h, format: t.format, key: `t${id}`, texId: id } : null;
  }

  private colorFill(id: number, r: number[], argb: number) {
    const D = this.target(id);
    if (!D || D.format.startsWith('depth')) return;
    const rr = r[0] === 0xFFFFFFFF ? [0, 0, D.w, D.h] : r;
    this.quad({ cols: [D], w: D.w, h: D.h }, rr, null, { r: (argb >>> 16 & 255) / 255, g: (argb >>> 8 & 255) / 255, b: (argb & 255) / 255, a: (argb >>> 24) / 255 }, 'fill', D);
  }

  private updateTex(src: number, dst: number) {
    const s = this.texs.get(src), d = this.texs.get(dst);
    if (!s || !d || s.format !== d.format) { this.note('UpdateTexture between formats not replayed'); return; }
    const enc = this.encoder();
    this.endPass();
    const off = Math.max(0, s.levels - d.levels);
    for (let l = 0; l < Math.min(s.levels, d.levels); l++)
      enc.copyTextureToTexture({ texture: s.gpu, mipLevel: l + off }, { texture: d.gpu, mipLevel: l }, [Math.max(1, d.w >> l), Math.max(1, d.h >> l), d.type ? 6 : 1]);
    this.inSubmit.add(s.gpu); this.inSubmit.add(d.gpu);
  }

  private fvfDecl(fvf: number): El[] {
    const els: El[] = []; let o = 0;
    const pos = fvf & 0x400E;
    if (pos === 0x002) { els.push({ stream: 0, offset: 0, type: 2, usage: 0, index: 0 }); o = 12; }
    else if (pos === 0x004) { els.push({ stream: 0, offset: 0, type: 3, usage: 9, index: 0 }); o = 16; }
    else if (pos >= 0x006 && pos <= 0x00E) { els.push({ stream: 0, offset: 0, type: 2, usage: 0, index: 0 }); o = 12 + 4 * ((pos - 4) >> 1); }
    if (fvf & 0x010) { els.push({ stream: 0, offset: o, type: 2, usage: 3, index: 0 }); o += 12; }
    if (fvf & 0x020) { o += 4; }
    if (fvf & 0x040) { els.push({ stream: 0, offset: o, type: 4, usage: 10, index: 0 }); o += 4; }
    if (fvf & 0x080) { els.push({ stream: 0, offset: o, type: 4, usage: 10, index: 1 }); o += 4; }
    const n = (fvf >> 8) & 15;
    for (let i = 0; i < n; i++) {
      const f = (fvf >> (16 + 2 * i)) & 3, sz = [2, 3, 4, 1][f];
      els.push({ stream: 0, offset: o, type: sz - 1, usage: 5, index: i }); o += 4 * sz;
    }
    return els;
  }

  private sampler(key: string): GPUSampler {
    let s = this.samplers.get(key);
    if (s) return s;
    if (key.startsWith('q:')) s = this.dev.createSampler({ magFilter: key === 'q:l' ? 'linear' : 'nearest', minFilter: key === 'q:l' ? 'linear' : 'nearest' });
    else {
      const [u, v, ww, mag, min, mip, aniso] = key.split(',').map(Number);
      const lin = (f: number) => f >= 2 ? 'linear' : 'nearest';
      const desc: GPUSamplerDescriptor = { addressModeU: ADDR[u] ?? 'repeat', addressModeV: ADDR[v] ?? 'repeat', addressModeW: ADDR[ww] ?? 'repeat',
        magFilter: lin(mag), minFilter: lin(min), mipmapFilter: mip >= 2 ? 'linear' : 'nearest', lodMaxClamp: mip === 0 ? 0 : 32 };
      if (mag >= 2 && min >= 2 && mip >= 2 && (min === 3 || mag === 3) && aniso > 1) desc.maxAnisotropy = Math.min(16, aniso);
      s = this.dev.createSampler(desc);
    }
    this.samplers.set(key, s);
    return s;
  }

  private g1Layout(samp: number, vsamp: number): GPUBindGroupLayout {
    const k = `${samp},${vsamp}`;
    let l = this.g1ls.get(k);
    if (l) return l;
    const e: GPUBindGroupLayoutEntry[] = [];
    for (const [mask, base, n, vis] of [[samp, 0, 16, GPUShaderStage.FRAGMENT], [vsamp, 32, 4, GPUShaderStage.VERTEX]])
      for (let s = 0; s < n; s++) {
        const d = (mask >>> (2 * s)) & 3;
        if (!d) continue;
        e.push({ binding: base + 2 * s, visibility: vis, texture: { viewDimension: d === 2 ? 'cube' : d === 3 ? '3d' : '2d' } });
        e.push({ binding: base + 2 * s + 1, visibility: vis, sampler: {} });
      }
    l = this.dev.createBindGroupLayout({ entries: e });
    this.g1ls.set(k, l);
    return l;
  }

  /** for tests (gpurec-play): skip draws by their number in the stream, or describe them */
  debug: { skip?: (n: number) => boolean; describe?: (n: number) => boolean } = {};
  private drawNo = 0;
  /** what draw n reads: shaders, textures, declaration, state (gpurec-play --describe) */
  describe(n: number, prim: number, count: number): string {
    const R = this.rs, tx = [...this.tex].map((t, i) => t ? `s${i}=${t.toString(16)}:${this.texs.get(t)?.fmt.toString(16) ?? '?'}` : '').filter(Boolean);
    return `draw ${n}: vs ${this.vs.toString(16)} ps ${this.ps.toString(16)} prim ${prim}x${count} decl ${this.decl.toString(16)} ${tx.join(' ')} ` +
      `blend ${R[27]}:${R[19]}/${R[20]} atest ${R[15]}:${R[24]}/${R[25]} z ${R[7]}${R[14]}/${R[23]} cull ${R[22]} cw ${R[168].toString(16)} rt ${(this.rt[0] || this.bb).toString(16)}`;
  }

  private draw(prim: number, start: number, count: number, startIndex: number, base: number, minIdx: number, numV: number,
               up: { stride: number; at: number; n: number; idx?: number; ib?: number; i32?: boolean } | null) {
    const dn = this.drawNo++;
    if (this.debug.describe?.(dn)) this.log(this.describe(dn, prim, count));
    if (this.debug.skip?.(dn)) return;
    const VS = this.shaders.get(this.vs), PS = this.shaders.get(this.ps);
    if (!VS?.mod || !PS?.mod || VS.kind !== 0 || PS.kind !== 1) { this.stats.skipped++; if (!this.vs || !this.ps) this.note('draws without a vertex or pixel shader (fixed function) skipped'); return; }
    const els = this.decl ? this.decls.get(this.decl) : this.fvfDecl(this.fvf);
    if (!els) { this.stats.skipped++; return; }
    let nverts = primVerts(prim, count);
    if (!nverts) return;
    const T = this.beginPass();
    if (!T) { this.stats.skipped++; return; }
    const pass = this.pass!;
    const R = this.rs;

    // vertex layout: the elements the shader reads, by stream, plus a stride-0 (0,0,0,1) for what the declaration lacks
    const slots = new Map<number, GPUVertexAttribute[]>(), missing: number[] = [];
    const consts: Record<string, number> = {};
    for (let r = 0; r < 16; r++) {
      const sem = VS.ins[r];
      if (!(sem & 0x10000)) continue;
      const usage = sem & 0xFF, index = (sem >> 8) & 0xFF;
      let e = els.find(x => x.usage === usage && x.index === index);
      if (!e && usage === 0) e = els.find(x => x.usage === 9 && x.index === index);    // POSITIONT for POSITION
      if (!e || e.type > 16) { missing.push(r); continue; }
      const [format, scale, comps, bgra] = VFMT[e.type];
      if (!slots.has(e.stream)) slots.set(e.stream, []);
      slots.get(e.stream)!.push({ shaderLocation: r, offset: e.offset, format });
      consts[`VS${r}`] = scale; consts[`VC${r}`] = comps; consts[`VW${r}`] = bgra ? 1 : 0;
    }
    const streams = [...slots.keys()].sort((x, y) => x - y);
    const vbl: GPUVertexBufferLayout[] = streams.map(s => {
      const stride = up ? up.stride : this.st[s].stride;
      return { arrayStride: stride, attributes: slots.get(s)!, stepMode: 'vertex' as const };
    });
    if (missing.length) vbl.push({ arrayStride: 0, attributes: missing.map(r => ({ shaderLocation: r, offset: 0, format: 'float32x4' as const })) });
    for (const l of vbl) {
      if (l.arrayStride % 4) { this.stats.skipped++; this.note('a vertex stride that is not a multiple of 4: draw skipped'); return; }
      for (const at of l.attributes) if (l.arrayStride && at.offset + VSIZE[VFMT.findIndex(f => f[0] === at.format)] > l.arrayStride) { this.stats.skipped++; return; }
    }

    // topology; a fan becomes a list
    const indexed = startIndex >= 0;
    let topo = TOPO[prim] ?? 'triangle-list';
    let fanIdx: Uint32Array | null = null;
    if (prim === 6) {
      fanIdx = new Uint32Array(3 * count);
      const at = (i: number) => {
        if (up?.idx !== undefined) return up.i32 ? this.u32[up.idx / 4 + i] : this.u8[up.idx + 2 * i] | this.u8[up.idx + 2 * i + 1] << 8;
        if (!indexed) return start + i;
        const b = this.bufs.get(this.ib); if (!b) return 0;
        const sz = b.fmt === 102 ? 4 : 2, o = (startIndex + i) * sz;
        return sz === 4 ? new DataView(b.shadow.buffer).getUint32(o, true) : b.shadow[o] | b.shadow[o + 1] << 8;
      };
      for (let k = 0; k < count; k++) { fanIdx[3 * k] = at(0); fanIdx[3 * k + 1] = at(k + 1); fanIdx[3 * k + 2] = at(k + 2); }
      nverts = 3 * count;
    }
    const strip = topo === 'triangle-strip' || topo === 'line-strip';
    const ibuf = indexed && !up ? this.bufs.get(this.ib) : undefined;
    const ifmt: GPUIndexFormat = fanIdx ? 'uint32' : up?.idx !== undefined ? (up.i32 ? 'uint32' : 'uint16') : ibuf?.fmt === 102 ? 'uint32' : 'uint16';

    // pipeline state
    const blend = R[27] !== 0, sepA = R[206] !== 0;
    const cw = [R[168], R[190], R[191], R[192]];
    const blendS: GPUBlendState | undefined = blend ? {
      color: { srcFactor: BLEND[R[19]] ?? 'one', dstFactor: BLEND[R[20]] ?? 'zero', operation: BLENDOP[R[171]] ?? 'add' },
      alpha: sepA ? { srcFactor: BLEND[R[207]] ?? 'one', dstFactor: BLEND[R[208]] ?? 'zero', operation: BLENDOP[R[209]] ?? 'add' }
                  : { srcFactor: BLEND[R[19]] ?? 'one', dstFactor: BLEND[R[20]] ?? 'zero', operation: BLENDOP[R[171]] ?? 'add' } } : undefined;
    if (blendS) for (const c of [blendS.color, blendS.alpha]) {
      if (c.operation === 'min' || c.operation === 'max') { c.srcFactor = 'one'; c.dstFactor = 'one'; }
      // a colour factor in the alpha equation means its alpha
      const toA = (f: GPUBlendFactor | undefined): GPUBlendFactor => f === 'src' ? 'src-alpha' : f === 'one-minus-src' ? 'one-minus-src-alpha' : f === 'dst' ? 'dst-alpha' : f === 'one-minus-dst' ? 'one-minus-dst-alpha' : (f ?? 'one');
      if (c === blendS.alpha) { c.srcFactor = toA(c.srcFactor); c.dstFactor = toA(c.dstFactor); }
    }
    const depthOn = !!T.depth && R[7] !== 0, stencilOn = !!T.depth && R[52] !== 0;
    const cull = R[22] === 1 ? 'none' : 'back', front: GPUFrontFace = R[22] === 2 ? 'ccw' : 'cw';
    const sf = (f: number, fa: number, zf: number, p: number): GPUStencilFaceState => ({ compare: CMP[f] ?? 'always', failOp: STENCILOP[fa] ?? 'keep', depthFailOp: STENCILOP[zf] ?? 'keep', passOp: STENCILOP[p] ?? 'keep' });
    const front_s = sf(R[56], R[53], R[54], R[55]), back_s = R[185] ? sf(R[189], R[186], R[187], R[188]) : front_s;
    const fmts = T.cols.map(c => c?.format ?? null);
    const key = [this.vs, this.ps, JSON.stringify(vbl), topo, strip ? ifmt : '', blendS ? JSON.stringify(blendS) : '-', cw.join(','), fmts.join(','),
      T.depth ? `${depthOn ? 1 : 0}${R[14] ? 1 : 0}${R[23]}${stencilOn ? JSON.stringify([front_s, back_s, R[58], R[59]]) : ''}` : 'nd', cull, front,
      JSON.stringify(consts)].join('|');
    let pipe = this.pipes.get(key);
    if (pipe === undefined) {
      const layout = this.plLayout(PS.samp, VS.vsamp);
      this.dev.pushErrorScope('validation');
      pipe = this.dev.createRenderPipeline({
        layout,
        vertex: { module: VS.mod, entryPoint: 'main', buffers: vbl, constants: consts },
        fragment: { module: PS.mod, entryPoint: 'main', targets: fmts.map((f, i) => f ? { format: f, blend: blendS && !f.endsWith('32float') ? blendS : undefined, writeMask: cw[i] & 15 } : null) },
        primitive: { topology: topo, stripIndexFormat: strip && (indexed || up?.idx !== undefined) ? ifmt : undefined, cullMode: cull, frontFace: front },
        depthStencil: T.depth ? {
          format: 'depth24plus-stencil8', depthWriteEnabled: depthOn && R[14] !== 0, depthCompare: depthOn ? CMP[R[23]] ?? 'less-equal' : 'always',
          stencilFront: stencilOn ? front_s : undefined, stencilBack: stencilOn ? back_s : undefined,
          stencilReadMask: stencilOn ? R[58] & 0xFF : 0xFF, stencilWriteMask: stencilOn ? R[59] & 0xFF : 0 } : undefined,
      });
      const p = pipe;
      this.pipes.set(key, p);
      this.stats.pipelines++;
      void this.dev.popErrorScope().then(e => { if (e) { this.pipes.set(key, null); this.stats.errors++; if (this.stats.errors <= 10) this.log(`[gpu] pipeline: ${e.message.slice(0, 400)}`); } });
    }
    if (!pipe) { this.stats.skipped++; return; }

    // a dynamic buffer (rewritten after a draw used it) is drawn from a copy of the vertices this draw reads, in the
    // ring: every stream then, numbered from the draw's first vertex (relV); a dynamic index buffer likewise
    const relV = !up && streams.some(s => this.bufs.get(this.st[s].buf)?.dyn);
    const vfirst = relV ? (indexed ? base + minIdx : start) : 0;
    const vcount = relV ? (indexed ? numV : nverts) : 0;
    const relI = !up && !fanIdx && indexed && !!ibuf?.dyn;
    const isz = ifmt === 'uint32' ? 4 : 2;
    let need = (up ? up.n + (up.ib ?? 0) + 64 : 0) + (fanIdx ? fanIdx.byteLength + 8 : 0) + (relI ? nverts * isz + 8 : 0);
    if (relV) for (const s of streams) need += vcount * this.st[s].stride + 8;
    if (need > this.VBUF) { this.stats.skipped++; return; }
    // uniforms: the constant banks when they changed, the draw's own block always
    if (this.uoff + 8448 + 768 > this.UBUF || this.voff + need > this.VBUF) {
      this.submit(); this.beginPass();
    }
    const ualloc = (bytes: Uint8Array) => { const o = this.uoff; this.ustage.set(bytes, o); this.uoff = (o + bytes.length + 255) & ~255; return o; };
    if (this.vkOff < 0) this.vkOff = ualloc(new Uint8Array(this.vk.buffer));
    if (this.pkOff < 0) this.pkOff = ualloc(new Uint8Array(this.pk.buffer));
    this.dkf[160] = this.vp[2]; this.dkf[161] = this.vp[3]; this.dkf[162] = 1; this.dkf[163] = 0;
    this.dkf[164] = R[15] ? (R[24] & 255) / 255 : 0; this.dkf[165] = R[15] ? R[25] : 8;
    const dkOff = ualloc(new Uint8Array(this.dk));
    const p2 = this.pass!;
    void pass;
    p2.setPipeline(pipe);
    p2.setBindGroup(0, this.g0, [this.vkOff, this.pkOff, dkOff]);
    p2.setBindGroup(1, this.g1(PS.samp, VS.vsamp));
    // viewport and scissor, inside the target as WebGPU requires
    const vx = Math.max(0, Math.min(this.vp[0], T.w - 1)), vy = Math.max(0, Math.min(this.vp[1], T.h - 1));
    const vw = Math.max(1, Math.min(this.vp[2], T.w - vx)), vh = Math.max(1, Math.min(this.vp[3], T.h - vy));
    p2.setViewport(vx, vy, vw, vh, Math.min(1, Math.max(0, this.vp[4])), Math.min(1, Math.max(0, this.vp[5])));
    if (R[174]) {
      const x0 = Math.max(0, Math.min(this.sc[0], T.w)), y0 = Math.max(0, Math.min(this.sc[1], T.h));
      p2.setScissorRect(x0, y0, Math.max(0, Math.min(this.sc[2], T.w) - x0), Math.max(0, Math.min(this.sc[3], T.h) - y0));
    } else p2.setScissorRect(0, 0, T.w, T.h);
    if (stencilOn) p2.setStencilReference(R[57] & 0xFF);
    if (blendS) p2.setBlendConstant({ r: (R[193] >>> 16 & 255) / 255, g: (R[193] >>> 8 & 255) / 255, b: (R[193] & 255) / 255, a: (R[193] >>> 24) / 255 });
    // vertex buffers
    let slot = 0;
    for (const s of streams) {
      if (up) {
        const o = (this.voff + 3) & ~3; this.vstage.set(this.u8.subarray(up.at, up.at + up.n), o); this.voff = (o + up.n + 3) & ~3;
        p2.setVertexBuffer(slot++, this.vbuf, o);
      } else {
        const b = this.bufs.get(this.st[s].buf);
        if (!b) { this.stats.skipped++; return; }
        b.used = 1;
        if (relV) {
          const lo = Math.min(b.shadow.length, this.st[s].off + vfirst * this.st[s].stride);
          const hi = Math.min(b.shadow.length, lo + vcount * this.st[s].stride);
          const o = (this.voff + 3) & ~3; this.vstage.set(b.shadow.subarray(lo, hi), o); this.voff = o + (hi - lo);
          p2.setVertexBuffer(slot++, this.vbuf, o);
          continue;
        }
        if (this.st[s].off & 3) { this.stats.skipped++; return; }
        p2.setVertexBuffer(slot++, b.gpu, this.st[s].off); this.inSubmit.add(b.gpu);
      }
    }
    if (missing.length) p2.setVertexBuffer(slot++, this.dflt);
    if (fanIdx) {
      const o = (this.voff + 3) & ~3; this.vstage.set(new Uint8Array(fanIdx.buffer), o); this.voff = o + fanIdx.byteLength;
      p2.setIndexBuffer(this.vbuf, 'uint32', o);
      p2.drawIndexed(nverts, 1, 0, up ? 0 : (indexed ? base : 0) - vfirst);
    } else if (up?.idx !== undefined) {
      const o = (this.voff + 3) & ~3; this.vstage.set(this.u8.subarray(up.idx, up.idx + up.ib!), o); this.voff = (o + up.ib! + 3) & ~3;
      p2.setIndexBuffer(this.vbuf, ifmt, o);
      p2.drawIndexed(nverts);
    } else if (indexed) {
      if (!ibuf) { this.stats.skipped++; return; }
      ibuf.used = 1;
      if (relI) {
        const lo = Math.min(ibuf.shadow.length, startIndex * isz), hi = Math.min(ibuf.shadow.length, lo + nverts * isz);
        const o = (this.voff + 3) & ~3; this.vstage.set(ibuf.shadow.subarray(lo, hi), o); this.voff = o + (hi - lo);
        p2.setIndexBuffer(this.vbuf, ifmt, o);
        p2.drawIndexed(nverts, 1, 0, base - vfirst);
      } else {
        p2.setIndexBuffer(ibuf.gpu, ifmt); this.inSubmit.add(ibuf.gpu);
        p2.drawIndexed(nverts, 1, startIndex, base - vfirst);
      }
    } else p2.draw(nverts, 1, relV ? 0 : start);
    this.stats.draws++;
  }

  private plLayout(samp: number, vsamp: number): GPUPipelineLayout {
    const k = `${samp},${vsamp}`;
    let l = this.pls.get(k);
    if (!l) { l = this.dev.createPipelineLayout({ bindGroupLayouts: [this.g0l, this.g1Layout(samp, vsamp)] }); this.pls.set(k, l); }
    return l;
  }

  // bind groups are cached by what they bind: one made per draw grew the GPU process by gigabytes a minute (the
  // objects go only when the page's garbage collector runs)
  private g1s = new Map<string, GPUBindGroup>();
  private dummyViews: GPUTextureView[] = [];
  private g1(samp: number, vsamp: number): GPUBindGroup {
    if (!this.dummyViews.length)
      this.dummyViews = [this.white.createView(), this.white.createView(), this.whiteCube.createView({ dimension: 'cube' }), this.vol.createView({ dimension: '3d' })];
    const parts: (string | number)[] = [samp, vsamp];
    const res: [GPUTextureView, string][] = [];
    for (const [mask, n, s0] of [[samp, 16, 0], [vsamp, 4, 16]])
      for (let s = 0; s < n; s++) {
        const d = (mask >>> (2 * s)) & 3;
        if (!d) continue;
        const t = this.texs.get(this.tex[s0 + s]);
        const S = this.ss[s0 + s];
        const sk = [S[1], S[2], S[3], S[5], S[6], S[7], S[10]].join(',');
        if (t && t.dim === d && !this.passTexIds.has(t.id) && !t.format.startsWith('depth')) {
          res.push([t.view, sk]); parts.push(t.id, sk); this.inSubmit.add(t.gpu);
        } else { res.push([this.dummyViews[d], sk]); parts.push(-d, sk); }
      }
    const key = parts.join('|');
    let bg = this.g1s.get(key);
    if (bg) return bg;
    const entries: GPUBindGroupEntry[] = [];
    let k = 0;
    for (const [mask, base, n] of [[samp, 0, 16], [vsamp, 32, 4]])
      for (let s = 0; s < n; s++) {
        if (!((mask >>> (2 * s)) & 3)) continue;
        const [view, sk] = res[k++];
        entries.push({ binding: base + 2 * s, resource: view });
        entries.push({ binding: base + 2 * s + 1, resource: this.sampler(sk) });
      }
    bg = this.dev.createBindGroup({ layout: this.g1Layout(samp, vsamp), entries });
    if (this.g1s.size > 20000) this.g1s.clear();
    this.g1s.set(key, bg);
    return bg;
  }

  // ---- frames ----
  private frame(w: number, h: number) {
    this.endPass();
    const bb = this.target(this.bb);
    if (bb && this.ctx) {
      const canvas = this.ctx.canvas as HTMLCanvasElement;
      if (canvas.width !== w || canvas.height !== h) { canvas.width = w; canvas.height = h; }
      const cur = this.ctx.getCurrentTexture();
      this.quad({ cols: [], w, h }, [0, 0, w, h], { view: bb.view, uv: [0, 0, 1, 1], linear: false }, { r: 0, g: 0, b: 0, a: 1 }, 'copy',
        { tex: cur, view: cur.createView(), w: cur.width, h: cur.height, format: this.canvasFormat, key: 'canvas', texId: 0 });
    }
    this.submit();
    this.inFlight++;
    void this.dev.queue.onSubmittedWorkDone().then(() => { this.inFlight--; });
    this.stats.frames++;
    const c4 = this.ctl / 4;
    Atomics.add(this.i32, c4 + 9, 1);
    Atomics.notify(this.i32, c4 + 9);
  }

  /** the back buffer as RGBA bytes (for tests: a picture of what the game drew) */
  async readBack(): Promise<{ w: number; h: number; px: Uint8Array } | null> {
    const bb = this.target(this.bb);
    if (!bb) return null;
    const bpr = (bb.w * 4 + 255) & ~255;
    const buf = this.dev.createBuffer({ size: bpr * bb.h, usage: GPUBufferUsage.COPY_DST | GPUBufferUsage.MAP_READ });
    const enc = this.dev.createCommandEncoder();
    enc.copyTextureToBuffer({ texture: bb.tex }, { buffer: buf, bytesPerRow: bpr }, [bb.w, bb.h]);
    this.dev.queue.submit([enc.finish()]);
    await buf.mapAsync(GPUMapMode.READ);
    const src = new Uint8Array(buf.getMappedRange()), px = new Uint8Array(bb.w * bb.h * 4);
    const bgra = bb.format.startsWith('bgra');
    for (let y = 0; y < bb.h; y++) for (let x = 0; x < bb.w; x++) {
      const s = y * bpr + 4 * x, d = 4 * (y * bb.w + x);
      px[d] = src[s + (bgra ? 2 : 0)]; px[d + 1] = src[s + 1]; px[d + 2] = src[s + (bgra ? 0 : 2)]; px[d + 3] = 255;
    }
    buf.unmap(); buf.destroy();
    return { w: bb.w, h: bb.h, px };
  }
}
