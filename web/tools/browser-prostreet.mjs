#!/usr/bin/env node
// Run ProStreet's wasm build in headless Chromium through the page's host (src/test/hostcheck.ts), with
// web/tools/serve-prostreet.mjs serving it, and print the page's console: the runtime's log, as
// scripts/run_wasm.sh prints it under wasmtime.
//
//   node web/tools/browser-prostreet.mjs [--port 8080] [--secs 300] [--pages 40960] [--keep-save | --seed] [--env PROSTREET_X=Y ...]
//
// Needs Playwright's Chromium (npx playwright install chromium) or system Chrome/Chromium.
import { chromium } from 'playwright';
import fs from 'node:fs';

const args = process.argv.slice(2);
const opt = (k, d) => { const i = args.indexOf(k); return i >= 0 ? args[i + 1] : d; };
const envs = args.flatMap((a, i) => a === '--env' ? [args[i + 1]] : []);
const port = +opt('--port', 8080), secs = +opt('--secs', 300);
const q = new URLSearchParams({ wasm: '/prostreet.wasm', pages: opt('--pages', '40960'), pool: opt('--pool', '32'),
  preopen: '.', savepreopen: '/savedata', save: 'prostreet-test' });
if (!args.includes('--keep-save')) q.set('fresh', '1');   // a new profile each run unless --keep-save
if (args.includes('--seed')) { q.set('fresh', '1'); q.set('seed', '1'); }   // ... or the server's savedata.base
q.append('arg', 'artifacts/nfs.exe.unpacked');
// --shot FILE: show the software-drawn frames on the page's canvas (PROSTREET_LIVE, every 60 frames unless given)
// and save a picture of it every --every seconds (FILE gets the time in seconds before its extension)
const shot = opt('--shot', ''), every = +opt('--every', 30);
if (shot) { q.set('canvas', '1'); if (!envs.some(e => e.startsWith('PROSTREET_LIVE='))) envs.push('PROSTREET_LIVE=60'); }
// --press 100:Enter,110:ArrowDown: press those keys (KeyboardEvent.code names) that many seconds after the page opens;
// the page passes its keys to the game (hostcheck.html?canvas, platform_web.c plat_input_poll)
const presses = (opt('--press', '') || '').split(',').filter(Boolean).map(x => { const [t, k] = x.split(':'); return { t: +t, k }; });
if (presses.length) q.set('canvas', '1');
// --gpu: draw with WebGPU instead (the GPU command stream, PROSTREET_GPU=1, hostcheck.html?gpu); --shot then saves
// the back buffer the player read back
const gpu = args.includes('--gpu');
if (gpu) { q.set('gpu', 'offscreen');   // headless Chromium loses the device when a WebGPU canvas presents
  q.delete('canvas'); envs.push('PROSTREET_GPU=1'); for (let i = envs.length - 1; i >= 0; i--) if (envs[i] === 'PROSTREET_LIVE=60' && shot) envs.splice(i, 1); }
for (const e of envs) q.append('env', e);
const url = `http://localhost:${port}/test/hostcheck.html?${q}`;

// No engine flags: the game has to fit the stack a page gets (about 1 MB in a Chrome worker), as players' browsers give.
// A browser profile kept between runs (--profile DIR), so the saves in the page's storage (OPFS) carry over to the
// next run with --keep-save.
const chromePath = opt('--browser', process.env.CHROMIUM || ['/usr/bin/google-chrome-stable', '/usr/bin/chromium'].find(p => fs.existsSync(p)));
const launchOpts = {
  ...(chromePath ? { executablePath: chromePath } : {}),
  args: [...(gpu ? ['--enable-unsafe-webgpu'] : []), '--autoplay-policy=no-user-gesture-required', '--no-sandbox']
};
const browser = await chromium.launchPersistentContext(opt('--profile', `${process.env.HOME}/.cache/prostreet-browser`), launchOpts);
const page = browser.pages()[0] ?? await browser.newPage();
const t0 = Date.now();
const stamp = () => ((Date.now() - t0) / 1000).toFixed(1).padStart(6);
page.on('console', m => console.log(`${stamp()} ${m.text()}`));
page.on('pageerror', e => console.log(`${stamp()} PAGE ERROR ${e.message}`));
page.on('worker', w => w.on('console', m => console.log(`${stamp()} [worker] ${m.text()}`)));
console.log(`opening ${url}`);
await page.goto(url);
for (const { t, k } of presses) setTimeout(() => { console.log(`${stamp()} [press] ${k}`); void page.keyboard.press(k, { delay: 150 }).catch(() => {}); }, t * 1000);
const done = page.waitForFunction(() => document.title === 'DONE', null, { timeout: secs * 1000 }).then(() => 'exited', () => 'timeout');
if (shot) {
  let n = 0;
  const timer = setInterval(async () => {
    n += every;
    const file = shot.replace(/(\.\w+)?$/, m => `_${n}s${m || '.png'}`);
    try {
      const frames = await page.evaluate(() => globalThis.prostreetFrames ?? 0);
      if (frames && gpu) {
        const url = await page.evaluate(() => globalThis.prostreetShot?.());
        const st = await page.evaluate(() => JSON.stringify(globalThis.prostreetGpu ?? {}));
        if (url) { (await import('node:fs')).writeFileSync(file, Buffer.from(url.split(',')[1], 'base64')); console.log(`${stamp()} [shot] ${file} ${st}`); }
      } else if (frames) { await page.locator('#frame').screenshot({ path: file }); console.log(`${stamp()} [shot] ${file} (${frames} frames drawn)`); }
      else console.log(`${stamp()} [shot] no frame drawn yet`);
    } catch (e) { console.log(`${stamp()} [shot] ${e.message}`); }
  }, every * 1000);
  void done.then(() => clearInterval(timer));
}
// the sound's counters every 30 s (hostcheck.html?gpu or ?canvas attaches it): frames queued, played quanta, loud ones
const audioTimer = setInterval(async () => {
  const a = await page.evaluate(() => globalThis.prostreetAudio?.()).catch(() => null);
  if (a) console.log(`${stamp()} [audio] ${a.state} fill ${a.fill} quanta ${a.quanta} loud ${a.loudQuanta} underruns ${a.underruns} mixed ${a.mixedFrames}`);
}, 30000);
void done.then(() => clearInterval(audioTimer));
console.log(`${stamp()} ${await done}`);
await browser.close();
