// Replays a native GPU command stream recording (PROSTREET_GPUREC, lifter/runtime/gpu_rec.h) with the page's WebGPU
// player (src/psgpu/player.ts), as if the game had written it into the ring, and hands the back buffer of the last
// frame to web/tools/gpurec-play.mjs.  ?skip=a-b,c skips those draws, ?describe=a-b logs them.
import { Player } from '../psgpu/player';
const q = new URLSearchParams(location.search);
const log = (s: string) => console.log(s);
const ranges = (v: string | null) => (v ?? '').split(',').filter(Boolean).map(r => { const [a, b] = r.split('-').map(Number); return [a, b ?? a]; });
const inR = (rs: number[][], n: number) => rs.some(([a, b]) => n >= a && n <= b);
async function run() {
  const rec = new Uint8Array(await (await fetch('/rec')).arrayBuffer());
  let cap = 1 << 20;
  while (cap < rec.length + 16) cap *= 2;
  const mem = { buffer: new ArrayBuffer(64 + cap) };
  new Uint8Array(mem.buffer).set(rec, 64);
  const u32 = new Uint32Array(mem.buffer);
  u32.set([0x52475350, 1, 64, 64, cap, rec.length, 0, 0, 0, 0, 0, 0]);
  const adapter = await navigator.gpu.requestAdapter();
  const dev = await adapter!.requestDevice({ requiredFeatures: adapter!.features.has('texture-compression-bc') ? ['texture-compression-bc'] : [] });
  const pl = new Player(dev, null, 'bgra8unorm', mem, 0, log);
  const skip = ranges(q.get('skip')), desc = ranges(q.get('describe'));
  pl.debug = { skip: n => inR(skip, n), describe: n => inR(desc, n) };
  while ((Atomics.load(new Int32Array(mem.buffer), 6) >>> 0) !== rec.length) {
    pl.pump(1000);
    await new Promise(r => setTimeout(r, 5));
  }
  await dev.queue.onSubmittedWorkDone();
  log(`[play] ${JSON.stringify(pl.stats)}`);
  const r = await pl.readBack();
  return r ? png(r.w, r.h, r.px) : null;
}
// RGBA -> a PNG data URL
async function png(w: number, h: number, px: Uint8Array): Promise<string> {
  const oc = new OffscreenCanvas(w, h);
  oc.getContext('2d')!.putImageData(new ImageData(new Uint8ClampedArray(px), w, h), 0, 0);
  const b = await oc.convertToBlob({ type: 'image/png' });
  return await new Promise<string>(res => { const fr = new FileReader(); fr.onload = () => res(fr.result as string); fr.readAsDataURL(b); });
}
// the software renderer's dump of the same frame (out/frame_N_rt*.ppm, binary P6) as a PNG, to compare
async function ppm(): Promise<string | null> {
  const r = await fetch('/ppm');
  if (!r.ok) return null;
  const b = new Uint8Array(await r.arrayBuffer());
  const head = new TextDecoder().decode(b.subarray(0, 64)).split(/\s+/);
  const w = +head[1], h = +head[2], off = b.length - w * h * 3, px = new Uint8Array(w * h * 4);
  for (let i = 0; i < w * h; i++) { px[4 * i] = b[off + 3 * i]; px[4 * i + 1] = b[off + 3 * i + 1]; px[4 * i + 2] = b[off + 3 * i + 2]; px[4 * i + 3] = 255; }
  return png(w, h, px);
}
(globalThis as any).gpurecPlay = run;
(globalThis as any).gpurecPpm = ppm;
