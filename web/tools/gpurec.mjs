#!/usr/bin/env node
// Reads a GPU command stream (lifter/runtime/gpu_rec.h) that a native run wrote (PROSTREET_GPUREC=<file>) and
// checks it: every command is well formed, and every resource a draw, clear or copy uses was defined before it.
//
//   node web/tools/gpurec.mjs <file> [--list]
//
// Prints a line per frame (commands, draws, bytes of resource data) and what the stream defined; --list prints
// every command.  Exits 1 on a malformed stream or a use of an undefined resource.
import fs from 'node:fs';

export const OP = {
  PAD: 0, FRAME: 1, STATE: 2, STATE_END: 3,
  TEX: 10, TEX_DATA: 11, SURF: 12, BUF: 13, BUF_DATA: 14, DECL: 15, SHADER: 16, FREE: 17,
  RS: 20, SS: 21, TSS: 22, TEXTURE: 23, VS: 24, PS: 25, VSC: 26, PSC: 27, VSCI: 28, PSCI: 29, VSCB: 30, PSCB: 31,
  DECL_SET: 32, FVF: 33, STREAM: 34, STREAM_FREQ: 35, INDICES: 36, RT: 37, DS: 38, VIEWPORT: 39, SCISSOR: 40,
  TRANSFORM: 41, CLIPPLANE: 42,
  CLEAR: 50, DRAW: 51, DRAW_INDEXED: 52, DRAW_UP: 53, DRAW_IUP: 54, STRETCH: 55, COLORFILL: 56, UPDATE_SURF: 57,
  UPDATE_TEX: 58,
};
const NAME = Object.fromEntries(Object.entries(OP).map(([k, v]) => [v, k]));

/** Calls fn(op, words: Uint32Array view of the payload, offset of the payload in buf) for each command. */
export function* commands(buf) {
  const dv = new DataView(buf.buffer, buf.byteOffset, buf.byteLength);
  let o = 0;
  while (o + 8 <= buf.byteLength) {
    const op = dv.getUint32(o, true), len = dv.getUint32(o + 4, true);
    if (len % 8 || o + 8 + len > buf.byteLength) throw new Error(`command at ${o}: bad length ${len}`);
    yield { op, len, at: o + 8, w: (i) => dv.getUint32(o + 8 + 4 * i, true), f: (i) => dv.getFloat32(o + 8 + 4 * i, true) };
    o += 8 + len;
  }
  if (o !== buf.byteLength) throw new Error(`${buf.byteLength - o} bytes after the last command`);
}

function main() {
  const args = process.argv.slice(2);
  const file = args.find(a => !a.startsWith('--'));
  if (!file) { console.error('usage: gpurec.mjs <file> [--list]'); process.exit(2); }
  const list = args.includes('--list');
  const buf = fs.readFileSync(file);
  const defined = new Map();                       // id -> kind
  const st = { tex: new Array(20).fill(0), vs: 0, ps: 0, decl: 0, stream: new Array(16).fill(0), ib: 0, rt: [0, 0, 0, 0], ds: 0 };
  let errors = 0, frame = null, f = { cmds: 0, draws: 0, ff: 0, data: 0, defs: 0 };
  const kinds = {};
  const need = (id, what, c) => {
    if (id && !defined.has(id)) { if (errors++ < 20) console.log(`  error: ${NAME[c.op]} uses ${what} ${id.toString(16)}, not defined`); }
  };
  const use = (c, indexed) => {
    for (let s = 0; s < 20; s++) need(st.tex[s], `texture (sampler ${s})`, c);
    need(st.vs, 'vertex shader', c); need(st.ps, 'pixel shader', c); need(st.decl, 'declaration', c);
    if (indexed) need(st.ib, 'index buffer', c);
  };
  const targets = (c) => { for (const r of st.rt) need(r, 'render target', c); need(st.ds, 'depth surface', c); };
  try {
    for (const c of commands(buf)) {
      f.cmds++;
      if (list) console.log(`${NAME[c.op] ?? c.op} ${Array.from({ length: Math.min(c.len / 4, 8) }, (_, i) => c.w(i).toString(16)).join(' ')}`);
      switch (c.op) {
        case OP.TEX: case OP.SURF: case OP.BUF: case OP.DECL: case OP.SHADER:
          defined.set(c.w(0), c.op); f.defs++; kinds[NAME[c.op]] = (kinds[NAME[c.op]] ?? 0) + 1; break;
        case OP.FREE: defined.delete(c.w(0)); break;
        case OP.TEX_DATA: need(c.w(0), 'texture', c); f.data += c.w(4) * c.w(6); break;
        case OP.BUF_DATA: need(c.w(0), 'buffer', c); f.data += c.w(2); break;
        case OP.TEXTURE: if (c.w(0) < 20) st.tex[c.w(0)] = c.w(1); break;
        case OP.VS: st.vs = c.w(0); break;
        case OP.PS: st.ps = c.w(0); break;
        case OP.DECL_SET: st.decl = c.w(0); break;
        case OP.STREAM: if (c.w(0) < 16) st.stream[c.w(0)] = c.w(1); break;
        case OP.INDICES: st.ib = c.w(0); break;
        case OP.RT: if (c.w(0) < 4) st.rt[c.w(0)] = c.w(1); break;
        case OP.DS: st.ds = c.w(0); break;
        case OP.CLEAR: case OP.COLORFILL: targets(c); break;
        case OP.DRAW: case OP.DRAW_UP: case OP.DRAW_IUP: use(c, false); targets(c); f.draws++; if (!st.vs || !st.ps) f.ff++; break;
        case OP.DRAW_INDEXED: use(c, true); targets(c); f.draws++; if (!st.vs || !st.ps) f.ff++; break;
        case OP.STRETCH: need(c.w(0), 'source surface', c); need(c.w(5), 'destination surface', c); break;
        case OP.FRAME:
          console.log(`frame ${c.w(0)} (${c.w(1)}x${c.w(2)}): ${f.cmds} commands, ${f.draws} draws (${f.ff} without a shader), ${f.defs} resources defined, ` +
            `${(f.data / 1048576).toFixed(1)} MB of data`);
          frame = c.w(0); f = { cmds: 0, draws: 0, ff: 0, data: 0, defs: 0 };
          break;
        default:
          if (!(c.op in NAME)) { console.log(`  error: unknown op ${c.op}`); errors++; }
      }
    }
  } catch (e) { console.log(`  error: ${e.message}`); errors++; }
  console.log(`defined: ${Object.entries(kinds).map(([k, n]) => `${n} ${k}`).join(', ')}; last frame ${frame}; ${errors} errors`);
  process.exit(errors ? 1 : 0);
}
if (import.meta.url === `file://${process.argv[1]}`) main();
