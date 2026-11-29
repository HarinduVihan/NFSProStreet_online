// Host self-test page: runs a test module (?wasm=...) through the real host
// (pool, I/O worker, mounts) and reports its output; title becomes DONE.
import { startProcess } from '../host/process';
import { attachNet } from '../net/index';
import { attachNetWorker } from '../net/remote';
import { mainBurn } from './burn';
const q = new URLSearchParams(location.search);
const pre = document.createElement('pre'); document.body.append(pre);
const log = (s: string) => { pre.append(s + '\n'); console.log(s); };
const t0 = performance.now();
const mod = await WebAssembly.compileStreaming(fetch(q.get('wasm') ?? '/test/hostcheck.wasm'));
log(`compiled in ${(performance.now() - t0).toFixed(0)} ms`);
if (q.has('fresh')) {
  const root = await navigator.storage.getDirectory();
  for await (const [name] of root.entries()) if (name === (q.get('save') ?? 'save-test')) await root.removeEntry(name, { recursive: true });
}
// ?seed: the server's saved profile (/seed-manifest, serve-prostreet.mjs) copied into the save folder, as the native
// runs restore savedata.base before each run
if (q.has('seed')) {
  const names = await (await fetch('/seed-manifest', { cache: 'no-store' })).json() as string[];
  let dir0 = await (await navigator.storage.getDirectory()).getDirectoryHandle(q.get('save') ?? 'save-test', { create: true });
  for (const name of names) {
    const parts = name.split('/');
    let d = dir0;
    for (const part of parts.slice(0, -1)) d = await d.getDirectoryHandle(part, { create: true });
    const w = await (await d.getFileHandle(parts[parts.length - 1], { create: true })).createWritable();
    await w.write(await (await fetch('/seed/' + name.split('/').map(encodeURIComponent).join('/'), { cache: 'no-store' })).arrayBuffer());
    await w.close();
  }
  log(`[seed] ${names.length} files of the saved profile copied in`);
}
// ?reg=/tests/web/seed/x.txt: registry seed, copied in as /save/registry.txt
async function preload(url: string, name: string) {
  const txt = await (await fetch(url, { cache: 'no-store' })).text();
  const dir = await (await navigator.storage.getDirectory()).getDirectoryHandle(q.get('save') ?? 'save-test', { create: true });
  const w = await (await dir.getFileHandle(name, { create: true })).createWritable();
  await w.write(txt); await w.close();
}
const env0: Record<string, string> = {};
if (q.get('reg')) { await preload(q.get('reg')!, 'registry.txt'); env0.NFSU2_REGFILE = '/save/registry.txt'; }
// ?script=/tests/scripts/x.txt: an autotest input script, copied into the save dir
const env: Record<string, string> = env0;
const script = q.get('script');
if (script) {
  const txt = await (await fetch(script, { cache: 'no-store' })).text();
  const dir = await (await navigator.storage.getDirectory()).getDirectoryHandle(q.get('save') ?? 'save-test', { create: true });
  const w = await (await dir.getFileHandle('autotest-script.txt', { create: true })).createWritable();
  await w.write(txt); await w.close();
  env.NFSU2_INPUT_SCRIPT = '/save/autotest-script.txt';
}
const allEnv: Record<string, string> = { HOME: '/save', NFSU2_DATA: '/data', ...env, ...Object.fromEntries(q.getAll('env').map(e => [e.slice(0, e.indexOf('=')), e.slice(e.indexOf('=') + 1)])) };
const p = await startProcess({
  module: mod, pool: +(q.get('pool') ?? 24), initialPages: +(q.get('pages') ?? 1024),
  cfg: { args: ['nfsu2', ...(q.getAll('arg'))], env: allEnv, dataBase: '/data/', manifestUrl: '/data-manifest', saveDir: q.get('save') ?? 'save-test',
         dataPreopen: q.get('preopen') ?? undefined, savePreopen: q.get('savepreopen') ?? undefined },
  onLog: (s, fd, tid) => log(`[${tid}${fd === 2 ? '!' : ''}] ${s}`),
  onNote: log,
});
// ?canvas: draw the frames the module hands over as host kind 8 (ProStreet's software frames, PROSTREET_LIVE:
// platform_web.c plat_frame) on a canvas: magic "FRM1", a sequence (odd while being written), width, height, RGBA
if (q.has('canvas')) {
  const cv = document.createElement('canvas'); cv.id = 'frame'; document.body.prepend(cv);
  const g = cv.getContext('2d')!;
  void p.registered(8).then(({ ptr }) => {
    let last = 0;
    const draw = () => {
      const h32 = new Uint32Array(p.memory.buffer, ptr, 4);
      const seq = Atomics.load(h32, 1), w = h32[2], h = h32[3];
      if (seq !== last && !(seq & 1) && w && h) {
        const px = new Uint8ClampedArray(w * h * 4);
        px.set(new Uint8Array(p.memory.buffer, ptr + 16, w * h * 4));    // ImageData can't sit on a shared buffer
        if (Atomics.load(h32, 1) === seq) {                              // not rewritten while copying
          if (cv.width !== w || cv.height !== h) { cv.width = w; cv.height = h; }
          g.putImageData(new ImageData(px, w, h), 0, 0);
          last = seq; (globalThis as any).prostreetFrames = ((globalThis as any).prostreetFrames ?? 0) + 1;
        }
      }
      requestAnimationFrame(draw);
    };
    requestAnimationFrame(draw);
  });
}
// ?gpu: replay the GPU command stream the module registers as kind 10 (lifter/runtime/gpu_rec.h, with
// PROSTREET_GPU=1) with WebGPU on the canvas (src/psgpu/player.ts).  globalThis.prostreetShot() gives the back
// buffer as a PNG data URL, globalThis.prostreetGpu the player's counters.  ?gpu=offscreen draws without showing the
// frames: headless Chromium loses the device when a WebGPU canvas presents (browser-prostreet.mjs --gpu uses it).
if (q.has('gpu')) {
  const cv = document.createElement('canvas'); cv.id = 'frame'; cv.width = 1280; cv.height = 720; document.body.prepend(cv);
  const adapter = await navigator.gpu?.requestAdapter();
  if (!adapter) log('[gpu] no WebGPU adapter');
  else {
    const dev = await adapter.requestDevice({ requiredFeatures: adapter.features.has('texture-compression-bc') ? ['texture-compression-bc'] : [] });
    (globalThis as any).prostreetGpuRefs = { adapter, dev };      // held: Chrome drops a device whose adapter is collected
    const format = navigator.gpu.getPreferredCanvasFormat();
    const ctx = q.get('gpu') === 'offscreen' ? null : cv.getContext('webgpu')!;
    ctx?.configure({ device: dev, format, alphaMode: 'opaque' });
    const { Player } = await import('../psgpu/player');
    void p.registered(10).then(({ ptr }) => {
      const pl = new Player(dev, ctx, format, p.memory, ptr, log);
      (globalThis as any).prostreetGpu = pl.stats;
      (globalThis as any).prostreetShot = async () => {
        const r = await pl.readBack();
        if (!r) return null;
        const oc = new OffscreenCanvas(r.w, r.h);
        oc.getContext('2d')!.putImageData(new ImageData(new Uint8ClampedArray(r.px), r.w, r.h), 0, 0);
        const b = await oc.convertToBlob({ type: 'image/png' });
        return await new Promise<string>(res => { const fr = new FileReader(); fr.onload = () => res(fr.result as string); fr.readAsDataURL(b); });
      };
      let lastLog = performance.now();
      const tick = () => {
        pl.pump(); (globalThis as any).prostreetFrames = pl.stats.frames;
        if (performance.now() - lastLog > 30000) { lastLog = performance.now(); log(`[gpu] ${JSON.stringify({ ...pl.stats, notes: pl.stats.notes.length })}`); }
        requestAnimationFrame(tick);
      };
      requestAnimationFrame(tick);
    });
  }
}
// ... the sound: the ring of 44.1 kHz frames the module registers as kind 2 once the game plays its stream buffer
// (platform_web.c plat_audio_*), played by src/audio's AudioWorklet; the first click or key press starts it
if (q.has('canvas') || q.has('gpu')) {
  const { attachAudio } = await import('../audio/index');
  void attachAudio(p, { log }).then(audio => { (globalThis as any).prostreetAudio = () => audio.status(); });
}
// ... and the keyboard and mouse buttons into the block the module registers as kind 9 (platform_web.c
// plat_input_poll): 256 DirectInput scan codes, then 8 mouse buttons, 0x80 while held
if (q.has('canvas') || q.has('gpu')) {
  const DIK: Record<string, number> = {
    Escape: 1, Digit1: 2, Digit2: 3, Digit3: 4, Digit4: 5, Digit5: 6, Digit6: 7, Digit7: 8, Digit8: 9, Digit9: 10, Digit0: 11,
    Minus: 12, Equal: 13, Backspace: 14, Tab: 15, KeyQ: 16, KeyW: 17, KeyE: 18, KeyR: 19, KeyT: 20, KeyY: 21, KeyU: 22,
    KeyI: 23, KeyO: 24, KeyP: 25, BracketLeft: 26, BracketRight: 27, Enter: 28, ControlLeft: 29, KeyA: 30, KeyS: 31,
    KeyD: 32, KeyF: 33, KeyG: 34, KeyH: 35, KeyJ: 36, KeyK: 37, KeyL: 38, Semicolon: 39, Quote: 40, Backquote: 41,
    ShiftLeft: 42, Backslash: 43, KeyZ: 44, KeyX: 45, KeyC: 46, KeyV: 47, KeyB: 48, KeyN: 49, KeyM: 50, Comma: 51,
    Period: 52, Slash: 53, ShiftRight: 54, NumpadMultiply: 55, AltLeft: 56, Space: 57, CapsLock: 58, F1: 59, F2: 60,
    F3: 61, F4: 62, F5: 63, F6: 64, F7: 65, F8: 66, F9: 67, F10: 68, NumpadEnter: 156, ControlRight: 157, AltRight: 184,
    Home: 199, ArrowUp: 200, PageUp: 201, ArrowLeft: 203, ArrowRight: 205, End: 207, ArrowDown: 208, PageDown: 209,
    Insert: 210, Delete: 211,
  };
  void p.registered(9).then(({ ptr }) => {
    const keys = new Uint8Array(p.memory.buffer, ptr, 264);
    const set = (i: number, down: boolean) => Atomics.store(keys, i, down ? 0x80 : 0);
    addEventListener('keydown', (e: KeyboardEvent) => { const k = DIK[e.code]; if (k) { set(k, true); e.preventDefault(); } });
    addEventListener('keyup', (e: KeyboardEvent) => { const k = DIK[e.code]; if (k) { set(k, false); e.preventDefault(); } });
    addEventListener('blur', () => keys.fill(0));
    const cv = document.getElementById('frame');
    cv?.addEventListener('mousedown', (e: MouseEvent) => set(256 + Math.min(e.button, 7), true));
    addEventListener('mouseup', (e: MouseEvent) => set(256 + Math.min(e.button, 7), false));
    log('[input] keyboard and mouse buttons go to the game');
  });
}
// ?net=<name>: the virtual LAN (web/src/net) under that player name; the notices the app shows over the game, logged.
// Free roam's friends (app/friends.ts), for tests: NFSU2_TEST_CLAIM is the keyphrase token the hello claims with,
// front bumpers and the server's friend messages are logged ([bump], [friend]), the touched player is asked about at
// once, and with NFSU2_TEST_FRIEND=add the page asks to befriend it (or accepts) as soon as the server says it may
const autoAdd = allEnv.NFSU2_TEST_FRIEND === 'add';
// ?networker=0: the link on the page's main thread (attachNet) instead of its worker (attachNetWorker, as the app)
const net = q.has('net') ? (q.get('networker') === '0' ? attachNet : attachNetWorker)(p, {
  name: q.get('net') || 'test', log, claim: allEnv.NFSU2_TEST_CLAIM || undefined,
  onNotice: t => log(`[notice] ${t}`), onLobby: j => log(`[lobby] ${j}`),
  onBump: j => {
    log(`[bump] ${j}`);
    const m = JSON.parse(j);
    if (m.on === 1) net?.friend({ op: 'can', name: m.name });
  },
  onFriend: m => {
    log(`[friend] ${JSON.stringify(m)}`);
    if (autoAdd && ((m.op === 'can' && (m.st === 'new' || m.st === 'asks')) || m.op === 'asks')) net?.friend({ op: 'add', name: m.name });
  },
}) : null;
void net?.online.then(() => { net.friend({ op: 'list' }); });
(globalThis as any).nfsu2Net = net;
mainBurn(q, log);
const code = await p.exited;
if (net) log(`NET ${JSON.stringify(net.stats())}`);
log(`EXIT ${code}`); document.title = 'DONE';
