#!/usr/bin/env node
// Run ProStreet's wasm build in headless Chromium through the page's host (src/test/hostcheck.ts), with
// web/tools/serve-prostreet.mjs serving it, and print the page's console: the runtime's log, as
// scripts/run_wasm.sh prints it under wasmtime.
//
//   node web/tools/browser-prostreet.mjs [--port 8080] [--secs 300] [--pages 40960] [--keep-save] [--env PROSTREET_X=Y ...]
//
// Needs Playwright's Chromium (npx playwright install chromium).
import { chromium } from 'playwright';

const args = process.argv.slice(2);
const opt = (k, d) => { const i = args.indexOf(k); return i >= 0 ? args[i + 1] : d; };
const envs = args.flatMap((a, i) => a === '--env' ? [args[i + 1]] : []);
const port = +opt('--port', 8080), secs = +opt('--secs', 300);
const q = new URLSearchParams({ wasm: '/prostreet.wasm', pages: opt('--pages', '40960'), pool: opt('--pool', '32'),
  preopen: '.', savepreopen: '/savedata', save: 'prostreet-test' });
if (!args.includes('--keep-save')) q.set('fresh', '1');   // a new profile each run unless --keep-save
q.append('arg', 'artifacts/nfs.exe.unpacked');
for (const e of envs) q.append('env', e);
const url = `http://localhost:${port}/test/hostcheck.html?${q}`;

// No engine flags: the game has to fit the stack a page gets (about 1 MB in a Chrome worker), as players' browsers give.
// A browser profile kept between runs (--profile DIR), so the saves in the page's storage (OPFS) carry over to the
// next run with --keep-save.
const browser = await chromium.launchPersistentContext(opt('--profile', `${process.env.HOME}/.cache/prostreet-browser`));
const page = browser.pages()[0] ?? await browser.newPage();
const t0 = Date.now();
const stamp = () => ((Date.now() - t0) / 1000).toFixed(1).padStart(6);
page.on('console', m => console.log(`${stamp()} ${m.text()}`));
page.on('pageerror', e => console.log(`${stamp()} PAGE ERROR ${e.message}`));
page.on('worker', w => w.on('console', m => console.log(`${stamp()} [worker] ${m.text()}`)));
console.log(`opening ${url}`);
await page.goto(url);
const done = page.waitForFunction(() => document.title === 'DONE', null, { timeout: secs * 1000 }).then(() => 'exited', () => 'timeout');
console.log(`${stamp()} ${await done}`);
await browser.close();
