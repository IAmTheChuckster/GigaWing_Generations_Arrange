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
  roots = [...new Set([...ok, ...roots])];
  console.log(roots.length + ' of ' + all.length + ' functions translate with their whole call tree');
  if (process.env.GWG_OKLIST) fs.writeFileSync(process.env.GWG_OKLIST, roots.map((x) => x.toString(16)).join('\n') + '\n');
}
if (process.env.GWG_CALLBACKS) {
  // code addresses used as immediates (push imm32 / mov reg, imm32 / mov [m], imm32): callbacks, window procedures, thread entries
  const text = pe.sections.find((x) => x.characteristics & 0x20000000) || pe.sections[0];     // the first executable section
  const lo = pe.imageBase + text.rva, hi = lo + text.vsize;
  const have = new Set(roots);
  const found = new Set();
  for (let a = lo; a < hi - 5; a++) {
    const op = pe.read8(a);
    const at = [];
    if (op === 0x68 || (op >= 0xB8 && op <= 0xBF)) at.push(a + 1);
    if (op === 0xC7) { const m = pe.read8(a + 1); if ((m & 0x38) === 0) at.push(a + 2 + (m >> 6 === 1 ? 1 : m >> 6 === 2 || (m & 7) === 5 && m >> 6 === 0 ? 4 : 0) + ((m & 7) === 4 && m >> 6 !== 3 ? 1 : 0)); }
    for (const q of at) {
      const v = (pe.read8(q) | (pe.read8(q + 1) << 8) | (pe.read8(q + 2) << 16) | (pe.read8(q + 3) << 24)) >>> 0;
      if (v >= lo && v < hi && !have.has(v)) found.add(v);
    }
  }
  // function pointers in data (initializer tables, vtables, handler tables): only those that land right after padding or a ret,
  // so switch-table entries in the middle of a function are left out
  const word = (a) => (pe.read8(a) | (pe.read8(a + 1) << 8) | (pe.read8(a + 2) << 16) | (pe.read8(a + 3) << 24)) >>> 0;
  for (const sec of pe.sections) {
    if (sec.characteristics & 0x20000000) continue;
    const base = pe.imageBase + sec.rva, end = base + sec.vsize;
    for (let a = base; a + 4 <= end; a += 4) {
      const v = word(a);
      if (v < lo || v >= hi || have.has(v)) continue;
      const prev = pe.read8(v - 1), prev3 = pe.read8(v - 3);
      const afterPadding = prev === 0xCC || prev === 0xC3 || prev3 === 0xC2 || (prev === 0x90 && pe.read8(v - 2) === 0x90);
      // a vtable: two or more code pointers side by side (a function that follows a jump table has no padding before it)
      const inRun = (a - 4 >= base && word(a - 4) >= lo && word(a - 4) < hi) || (a + 8 <= end && word(a + 4) >= lo && word(a + 4) < hi);
      if (afterPadding || inRun) found.add(v);
    }
  }
  // accept a candidate only if it is not inside the body of a function already accepted (a switch target, say)
  const covered = new Set();
  const take = (f) => { try { const r = translateFunction(read8, f); for (const x of r.addrs) covered.add(x); return r; } catch (e) { return null; } };
  for (const f of roots) take(f);
  let added = 0;
  for (const f of [...found].sort((x, y) => x - y)) {
    // a function that an adjustor thunk (`sub ecx, N; jmp f`) jumps into counts as covered, but still gets its own entry when it follows padding
    if (covered.has(f) && pe.read8(f - 1) !== 0xCC) continue;
    if (take(f)) { roots.push(f); added++; }
  }
  console.log(added + ' callback candidates of ' + found.size + ' code addresses used as immediates');
}
const { parseImports } = require('./imports.js');
const imports = parseImports(pe);
// CRT helpers of this build that the translator can't do, replaced by host functions (memcpy, memmove, the SEH handler)
const OVERRIDES = [[0x5278f0, 'memcpy'], [0x52e0d0, 'memmove'], [0x52970e, 'seh_handler'], [0x527320, 'aulldiv'], [0x5297c0, 'alldiv'], [0x00EFFF00, 'fsin'], [0x00EFFF10, 'fcos'], [0x00EFFF20, 'fpatan'], [0x00EFFF30, 'fptan'], [0x00EFFF40, 'frndint'], [0x00EFFF50, 'fyl2x'], [0x00EFFF60, 'fyl2xp1'], [0x00EFFF70, 'fprem'], [0x00EFFF80, 'fscale'], [0x00EFFF90, 'f2xm1'], [0x00EFFFA0, 'fprem1']];
const overrides = new Map();
for (const [addr, name] of OVERRIDES) { overrides.set(addr, imports.length); imports.push({ dll: 'GWG', name, iat: 0x600 }); }
const STUB_BASE = 0x00F00000;                          // guest addresses of the host stand-ins (nothing executes there)
const SPARE = 1024;                                    // stand-ins the engine hands out to COM methods (vtable entries)
const stubs = Array.from({ length: imports.length + SPARE }, (_, i) => STUB_BASE + 16 * i);
const r = translateProgram(read8, roots, stubs, overrides);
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
