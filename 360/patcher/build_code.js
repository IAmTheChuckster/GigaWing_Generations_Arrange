// node build_code.js game.exe out.bin hexaddr [hexaddr...]
// Translates the named functions (and everything they call) from the player's game.exe into a PowerPC blob.
'use strict';
const fs = require('fs');
const { loadPE } = require('./pe.js');
const { translateProgram, translateFunction } = require('./xlate.js');
const [exe, out, ...addrs] = process.argv.slice(2);
const pe = loadPE(new Uint8Array(fs.readFileSync(exe)));
let roots = addrs.map((s) => parseInt(s, 16));
const read8 = (va) => pe.read8(va);
if (process.env.GWG_ALL) {
  // every function in the list whose whole call tree translates
  const all = fs.readFileSync(process.env.GWG_ALL, 'utf8').split(/\s+/).filter(Boolean).map((s) => parseInt(s, 16));
  const info = new Map();
  for (const f of all) { try { info.set(f, translateFunction(read8, f).calls); } catch (e) { /* not translatable */ } }
  const ok = new Set(info.keys());
  for (let changed = true; changed;) {
    changed = false;
    for (const f of [...ok]) if (info.get(f).some((c) => !ok.has(c))) { ok.delete(f); changed = true; }
  }
  roots = [...ok];
  console.log(roots.length + ' of ' + all.length + ' functions translate with their whole call tree');
  if (process.env.GWG_OKLIST) fs.writeFileSync(process.env.GWG_OKLIST, roots.map((x) => x.toString(16)).join('\n') + '\n');
}
const r = translateProgram(read8, roots);
for (const [a, m] of r.failed) console.log('not translated', a.toString(16), '-', m);
if (r.unresolved.length) console.log('unresolved calls:', r.unresolved.map((x) => x.toString(16)).join(' '));
// header: 'GWGC', count, entry offset, then (guest addr, offset) pairs; code follows, 16-byte aligned
const fns = [...r.offsets].filter(([k]) => typeof k === 'number');
const hdrLen = 16 + fns.length * 8;
const codeAt = (hdrLen + 15) & ~15;
const buf = Buffer.alloc(codeAt + r.words.length * 4);
buf.write('GWGC', 0, 'ascii');
buf.writeUInt32BE(fns.length, 4); buf.writeUInt32BE(codeAt, 8); buf.writeUInt32BE(r.words.length * 4, 12);
fns.forEach(([addr, off], i) => { buf.writeUInt32BE(addr, 16 + i * 8); buf.writeUInt32BE(off | (r.fp.has(addr) ? 1 : 0), 20 + i * 8); });   // bit 0: uses float code
r.words.forEach((w, i) => buf.writeUInt32BE(w, codeAt + i * 4));
fs.writeFileSync(out, buf);
console.log('wrote', out, r.words.length, 'instructions,', fns.length, 'functions; entry stub at +' + r.offsets.get('entry'));
