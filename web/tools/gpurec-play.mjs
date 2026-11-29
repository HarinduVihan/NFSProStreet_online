#!/usr/bin/env node
// Replays a native GPU command stream recording (PROSTREET_GPUREC=<file>) with the page's WebGPU player in headless
// Chromium, and saves the back buffer of its last frame as a PNG; with --ppm, also the software renderer's dump of
// the same frame (PROSTREET_FRAMEDUMP, the last out/frame_N_rt*.ppm) as a PNG next to it, to compare.  Both pictures
// are game-derived: keep them in the run directory.
//
//   node web/tools/gpurec-play.mjs <recording> <out.png> [--ppm out/frame_N_rt02_x.ppm] [--skip 10-20,31] [--describe 0-99]
//
// --skip leaves those draws out (by their number in the stream), --describe logs what they read: with both, one
// finds which draw puts a thing on the screen.  Needs web/dist-dev (node web/build.mjs).
import fs from 'node:fs';
import http from 'node:http';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { chromium } from 'playwright';

const args = process.argv.slice(2);
const opt = (k) => { const i = args.indexOf(k); return i >= 0 ? args[i + 1] : null; };
const pos = args.filter((a, i) => !a.startsWith('--') && !(i > 0 && args[i - 1].startsWith('--')));
const [rec, out] = pos;
if (!rec || !out) { console.error('usage: gpurec-play.mjs <recording> <out.png> [--ppm f] [--skip r] [--describe r]'); process.exit(2); }
const WEB = path.dirname(path.dirname(fileURLToPath(import.meta.url)));
const ppmFile = opt('--ppm');
const srv = http.createServer((q, s) => {
  const u = new URL(q.url, 'http://x');
  const file = u.pathname === '/rec' ? rec : u.pathname === '/ppm' ? ppmFile : path.join(WEB, 'dist-dev', path.normalize(u.pathname));
  if (!file || !fs.existsSync(file)) { s.writeHead(404); return s.end(); }
  s.writeHead(200, { 'Content-Type': file.endsWith('.js') ? 'text/javascript' : file.endsWith('.html') ? 'text/html' : 'application/octet-stream' });
  fs.createReadStream(file).pipe(s);
}).listen(0, '127.0.0.1');
await new Promise(r => srv.once('listening', r));
const browser = await chromium.launch({ args: ['--enable-unsafe-webgpu'] });
const page = await browser.newPage();
page.on('console', m => console.log(m.text()));
page.on('pageerror', e => console.log(`PAGE ERROR ${e.message}`));
const qs = new URLSearchParams();
if (opt('--skip')) qs.set('skip', opt('--skip'));
if (opt('--describe')) qs.set('describe', opt('--describe'));
await page.goto(`http://127.0.0.1:${srv.address().port}/test/gpurecplay.html?${qs}`);
await page.waitForFunction(() => globalThis.gpurecPlay);
const save = (url, f) => { fs.writeFileSync(f, Buffer.from(url.split(',')[1], 'base64')); console.log(`wrote ${f}`); };
const url = await page.evaluate(() => globalThis.gpurecPlay());
if (url) save(url, out); else console.log('no back buffer');
if (ppmFile) { const p = await page.evaluate(() => globalThis.gpurecPpm()); if (p) save(p, out.replace(/\.png$/, '') + '-swrast.png'); }
await browser.close(); srv.close();
