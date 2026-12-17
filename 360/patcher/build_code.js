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
const { parseImports } = require('./imports.js');
const imports = parseImports(pe);
const STUB_BASE = 0x00F00000;                          // guest addresses of the host stand-ins (nothing executes there)
const SPARE = 1024;                                    // stand-ins the engine hands out to COM methods (vtable entries)
const stubs = Array.from({ length: imports.length + SPARE }, (_, i) => STUB_BASE + 16 * i);
const r = translateProgram(read8, roots, stubs);
for (const [a, m] of r.failed) console.log('not translated', a.toString(16), '-', m);
if (r.unresolved.length) console.log('unresolved calls:', r.unresolved.map((x) => x.toString(16)).join(' '));
// header: 'GWGC', count, entry offset, then (guest addr, offset) pairs; code follows, 16-byte aligned
const fns = [...r.offsets].filter(([k]) => typeof k === 'number').sort((p, q) => p[0] - q[0]);
const hdrLen = 16 + fns.length * 8;
const codeAt = (hdrLen + 15) & ~15;
// imports follow the code: 'GWGI', count, spare stubs, then (iat address, stub address, name offset) and the 'dll!name' strings
const strs = Buffer.from(imports.map((m) => m.dll + '!' + m.name + '\0').join(''), 'latin1');
const impAt = codeAt + r.words.length * 4;
const buf = Buffer.alloc(impAt + 12 + imports.length * 12 + strs.length);
buf.write('GWGC', 0, 'ascii');
buf.writeUInt32BE(fns.length, 4); buf.writeUInt32BE(codeAt, 8); buf.writeUInt32BE(r.words.length * 4, 12);
fns.forEach(([addr, off], i) => { buf.writeUInt32BE(addr, 16 + i * 8); buf.writeUInt32BE(off | (r.fp.has(addr) ? 1 : 0), 20 + i * 8); });   // bit 0: uses float code
r.words.forEach((w, i) => buf.writeUInt32BE(w, codeAt + i * 4));
buf.write('GWGI', impAt, 'ascii'); buf.writeUInt32BE(imports.length, impAt + 4); buf.writeUInt32BE(SPARE, impAt + 8);
let so = 0;
imports.forEach((m, i) => {
  const e = impAt + 12 + i * 12;
  buf.writeUInt32BE(m.iat, e); buf.writeUInt32BE(stubs[i], e + 4); buf.writeUInt32BE(so, e + 8);
  so += m.dll.length + m.name.length + 2;
});
strs.copy(buf, impAt + 12 + imports.length * 12);
fs.writeFileSync(out, buf);
console.log('wrote', out, r.words.length, 'instructions,', fns.length, 'functions; entry stub at +' + r.offsets.get('entry'));
