#!/usr/bin/env node
// Compiles the WGSL modules in a GPU command stream (lifter/runtime/gpu_rec.h GR_SHADER, translated by
// lifter/runtime/sh_wgsl.c) with WebGPU in headless Chromium, and builds a render pipeline for each vertex
// shader with each pixel shader it was drawn with.  The modules are game-derived: run it where the recording is.
//
//   node web/tools/gpurec-wgsl.mjs <file> [--show N]
//
// Prints the shaders translated and refused (and why), then compile and pipeline errors; exits 1 on any error.
import fs from 'node:fs';
import http from 'node:http';
import { chromium } from 'playwright';
import { commands, OP } from './gpurec.mjs';

const args = process.argv.slice(2);
const file = args.find(a => !a.startsWith('--'));
const show = +(args[args.indexOf('--show') + 1] || 0) || 0;
const buf = fs.readFileSync(file);
const dec = new TextDecoder();
const shaders = new Map();               // id -> { kind, wgsl, err }
const pairs = new Set();
let vs = 0, ps = 0;
for (const c of commands(buf)) {
  if (c.op === OP.SHADER) {
    const id = c.w(0), kind = c.w(1), nc = c.w(2), nw = c.w(3), ne = c.w(4);
    const at = c.at + 96, pc = (nc + 3) & ~3, pw = (nw + 3) & ~3;
    const wgsl = dec.decode(buf.subarray(at + pc, at + pc + nw));
    const err = dec.decode(buf.subarray(at + pc + pw, at + pc + pw + ne));
    const ver = nc >= 4 ? buf.readUInt32LE(at) : 0;
    shaders.set(id, { kind, wgsl, err, ver: `${kind ? 'ps' : 'vs'}_${(ver >> 8) & 0xff}_${ver & 0xff}` });
  } else if (c.op === OP.VS) vs = c.w(0);
  else if (c.op === OP.PS) ps = c.w(0);
  else if (c.op >= OP.DRAW && c.op <= OP.DRAW_IUP && vs && ps) pairs.add(`${vs},${ps}`);
}
const ok = [...shaders.values()].filter(s => s.wgsl);
const refused = [...shaders.entries()].filter(([, s]) => !s.wgsl);
console.log(`${shaders.size} shaders: ${ok.length} translated, ${refused.length} refused; ${pairs.size} pairs drawn`);
const why = {};
for (const [, s] of refused) why[`${s.ver}: ${s.err}`] = (why[`${s.ver}: ${s.err}`] ?? 0) + 1;
for (const [k, n] of Object.entries(why)) console.log(`  refused x${n}: ${k}`);

const srv = http.createServer((q, s) => { s.writeHead(200, { 'Content-Type': 'text/html' }); s.end('<p>gpurec-wgsl'); }).listen(0, '127.0.0.1');
await new Promise(r => srv.once('listening', r));
const browser = await chromium.launch({ args: ['--enable-unsafe-webgpu'] });
const page = await browser.newPage();
await page.goto(`http://127.0.0.1:${srv.address().port}/`);
const list = [...shaders.entries()].filter(([, s]) => s.wgsl).map(([id, s]) => ({ id, kind: s.kind, wgsl: s.wgsl }));
const res = await page.evaluate(async ({ list, pairs }) => {
  const a = await navigator.gpu.requestAdapter();
  const dev = await a.requestDevice();
  const out = { compile: [], pipe: [], pipes: 0 };
  const mods = new Map();
  for (const s of list) {
    dev.pushErrorScope('validation');
    const m = dev.createShaderModule({ code: s.wgsl });
    const info = await m.getCompilationInfo();
    const e = await dev.popErrorScope();
    const msgs = info.messages.filter(x => x.type === 'error');
    if (msgs.length || e) out.compile.push({ id: s.id, msg: msgs.map(x => `${x.lineNum}:${x.linePos} ${x.message}`).join('; ') || e.message });
    else mods.set(s.id, { m, s });
  }
  // the module interface (sh_wgsl.h): one layout with every binding either stage may declare
  const V = GPUShaderStage.VERTEX, F = GPUShaderStage.FRAGMENT;
  const g0 = dev.createBindGroupLayout({ entries: [0, 1, 2].map(b => ({ binding: b, visibility: V | F, buffer: { type: 'uniform' } })) });
  const layouts = new Map();
  const g1 = (key) => {
    if (!layouts.has(key)) {
      const e = [];
      for (const [stage, base, n, vis] of [['p', 0, 16, F], ['v', 32, 4, V]])
        for (let k = 0; k < n; k++) {
          const d = key[stage] >> (2 * k) & 3;
          if (!d) continue;
          e.push({ binding: base + 2 * k, visibility: vis, texture: { viewDimension: ['2d', '2d', 'cube', '3d'][d] } });
          e.push({ binding: base + 2 * k + 1, visibility: vis, sampler: {} });
        }
      layouts.set(key, dev.createBindGroupLayout({ entries: e }));
    }
    return layouts.get(key);
  };
  for (const p of pairs) {
    const [v, f] = p.split(',').map(Number);
    const mv = mods.get(v), mf = mods.get(f);
    if (!mv || !mf) continue;
    const ins = [...mv.s.wgsl.matchAll(/@location\((\d+)\) a\d+/g)].map(x => +x[1]);
    const samp = (mf.s.wgsl.match(/var s\d+_t: texture_\w+/g) ?? []).map(x => [+x.match(/s(\d+)/)[1], x.includes('cube') ? 2 : x.includes('3d') ? 3 : 1]);
    const vsamp = (mv.s.wgsl.match(/var vs\d+_t: texture_\w+/g) ?? []).map(x => [+x.match(/vs(\d+)/)[1], x.includes('cube') ? 2 : x.includes('3d') ? 3 : 1]);
    const key = { p: samp.reduce((a, [k, d]) => a | d << (2 * k), 0), v: vsamp.reduce((a, [k, d]) => a | d << (2 * k), 0) };
    dev.pushErrorScope('validation');
    dev.createRenderPipeline({
      layout: dev.createPipelineLayout({ bindGroupLayouts: [g0, g1(key)] }),
      vertex: { module: mv.m, entryPoint: 'main', buffers: ins.map(l => ({ arrayStride: 16, attributes: [{ shaderLocation: l, offset: 0, format: 'float32x4' }] })) },
      fragment: { module: mf.m, entryPoint: 'main', targets: [{ format: 'rgba8unorm' }] },
      depthStencil: { format: 'depth24plus-stencil8', depthWriteEnabled: true, depthCompare: 'less-equal' },
    });
    const e = await dev.popErrorScope();
    out.pipes++;
    if (e) out.pipe.push({ p, msg: e.message.slice(0, 400) });
  }
  return out;
}, { list, pairs: [...pairs] });
await browser.close(); srv.close();
console.log(`compiled ${list.length - res.compile.length} of ${list.length}; ${res.pipes - res.pipe.length} of ${res.pipes} pipelines`);
for (const e of res.compile.slice(0, 20)) {
  console.log(`  compile error ${e.id.toString(16)} (${shaders.get(e.id).ver}): ${e.msg.slice(0, 300)}`);
}
for (const e of res.pipe.slice(0, 10)) console.log(`  pipeline error ${e.p}: ${e.msg}`);
if (show) for (const e of res.compile.slice(0, show)) console.log(`---- ${e.id.toString(16)}\n${shaders.get(e.id).wgsl}`);
process.exit(res.compile.length || res.pipe.length ? 1 : 0);
