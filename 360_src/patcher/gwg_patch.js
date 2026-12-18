// The patcher core: turns the player's own game.exe into the PowerPC code blob and puts it into the engine's code slot.
// Plain JavaScript on Uint8Array and DataView only (no fs, no Buffer, no process), so the same code runs under Node
// (build_code.js, patch_slot.js) and inside the web patcher (bundle.js packs these modules for the browser).
'use strict';
const { loadPE } = require('./pe.js');
const { translateProgram, translateFunction } = require('./xlate.js');
const { parseImports } = require('./imports.js');
const { rehashXex } = require('./xexhash.js');

const ENTRY = 0x5274B6;                                // the CRT entry point of game.exe Ver.2.02J, where the engine starts the game
// CRT helpers of this build that the translator can't do, replaced by host functions (memcpy, memmove, the SEH handler, the 64-bit
// divides, and the x87 instructions that have no PowerPC counterpart)
const OVERRIDES = [[0x5278f0, 'memcpy'], [0x52e0d0, 'memmove'], [0x52970e, 'seh_handler'], [0x527320, 'aulldiv'], [0x5297c0, 'alldiv'], [0x00EFFF00, 'fsin'], [0x00EFFF10, 'fcos'], [0x00EFFF20, 'fpatan'], [0x00EFFF30, 'fptan'], [0x00EFFF40, 'frndint'], [0x00EFFF50, 'fyl2x'], [0x00EFFF60, 'fyl2xp1'], [0x00EFFF70, 'fprem'], [0x00EFFF80, 'fscale'], [0x00EFFF90, 'f2xm1'], [0x00EFFFA0, 'fprem1']];
const STUB_BASE = 0x00F00000;                          // guest addresses of the host stand-ins (nothing executes there)
const SPARE = 1024;                                    // stand-ins the engine hands out to COM methods (vtable entries)

// Code addresses that the call graph from the entry point cannot reach: window procedures, thread entries, COM methods and other
// callbacks, which the program only holds as data.
//  - code addresses used as immediates (push imm32 / mov reg, imm32 / mov [m], imm32);
//  - function pointers in data (initializer tables, vtables, handler tables): only those that land right after padding or a ret,
//    or sit in a run of code pointers, so switch-table entries in the middle of a function are left out.
function findCallbacks(pe, roots, read8, log) {
  const text = pe.sections.find((x) => x.characteristics & 0x20000000) || pe.sections[0];     // the first executable section
  const lo = pe.imageBase + text.rva, hi = lo + text.vsize;
  const have = new Set(roots);
  const found = new Set();
  const word = (a) => (pe.read8(a) | (pe.read8(a + 1) << 8) | (pe.read8(a + 2) << 16) | (pe.read8(a + 3) << 24)) >>> 0;
  for (let a = lo; a < hi - 5; a++) {
    const op = pe.read8(a);
    const at = [];
    if (op === 0x68 || (op >= 0xB8 && op <= 0xBF)) at.push(a + 1);
    if (op === 0xC7) { const m = pe.read8(a + 1); if ((m & 0x38) === 0) at.push(a + 2 + (m >> 6 === 1 ? 1 : m >> 6 === 2 || (m & 7) === 5 && m >> 6 === 0 ? 4 : 0) + ((m & 7) === 4 && m >> 6 !== 3 ? 1 : 0)); }
    for (const q of at) {
      const v = word(q);
      if (v >= lo && v < hi && !have.has(v)) found.add(v);
    }
  }
  for (const sec of pe.sections) {
    if (sec.characteristics & 0x20000000) continue;
    const base = pe.imageBase + sec.rva, end = base + sec.vsize;
    for (let a = base; a + 4 <= end; a += 4) {
      const v = word(a);
      if (v < lo || v >= hi || have.has(v)) continue;
      const prev = pe.read8(v - 1), prev3 = pe.read8(v - 3);
      const afterPadding = prev === 0xCC || prev === 0xC3 || prev3 === 0xC2 || (prev === 0x90 && pe.read8(v - 2) === 0x90);
      const inRun = (a - 4 >= base && word(a - 4) >= lo && word(a - 4) < hi) || (a + 8 <= end && word(a + 4) >= lo && word(a + 4) < hi);
      if (afterPadding || inRun) found.add(v);
    }
  }
  // accept a candidate only if it is not inside the body of a function already accepted (a switch target, say)
  const covered = new Set();
  const take = (f) => { try { const r = translateFunction(read8, f); for (const x of r.addrs) covered.add(x); return r; } catch (e) { return null; } };
  for (const f of roots) take(f);
  const added = [];
  for (const f of [...found].sort((x, y) => x - y)) {
    // a function that an adjustor thunk (`sub ecx, N; jmp f`) jumps into counts as covered, but still gets its own entry when it follows padding
    if (covered.has(f) && pe.read8(f - 1) !== 0xCC) continue;
    if (take(f)) added.push(f);
  }
  log(added.length + ' callback candidates of ' + found.size + ' code addresses used as immediates');
  return added;
}

// Layout of the blob the engine reads (all big-endian):
//   'GWGC', function count, offset of the code, code size in bytes, then (guest address, code offset | uses-float bit) per function;
//   the code follows, 16-byte aligned; then 'GWGI', import count, spare stub count, (iat address, stub address, name offset) per
//   import and the 'dll!name' strings.
// opts.extraRoots: more function addresses to translate (a development aid), opts.log: a function that takes a line of text.
function buildCode(exeBytes, opts) {
  opts = opts || {};
  const log = opts.log || (() => {});
  const pe = loadPE(exeBytes);
  const read8 = (va) => pe.read8(va);
  const roots = [pe.entry === ENTRY ? ENTRY : pe.entry, ...(opts.extraRoots || [])];
  if (pe.entry !== ENTRY) log('warning: the entry point is ' + pe.entry.toString(16) + ', not the ' + ENTRY.toString(16) + ' of game.exe Ver.2.02J');
  roots.push(...findCallbacks(pe, roots, read8, log));
  const imports = parseImports(pe);
  const overrides = new Map();
  for (const [addr, name] of OVERRIDES) { overrides.set(addr, imports.length); imports.push({ dll: 'GWG', name, iat: 0x600 }); }
  const stubs = Array.from({ length: imports.length + SPARE }, (_, i) => STUB_BASE + 16 * i);
  const r = translateProgram(read8, roots, stubs, overrides);
  for (const [a, m] of r.failed) log('not translated ' + a.toString(16) + ' - ' + m);
  if (r.unresolved.length) log('unresolved calls: ' + r.unresolved.map((x) => x.toString(16)).join(' '));
  const fns = [...r.offsets].filter(([k]) => typeof k === 'number').sort((p, q) => p[0] - q[0]);
  const hdrLen = 16 + fns.length * 8;
  const codeAt = (hdrLen + 15) & ~15;
  const names = imports.map((m) => m.dll + '!' + m.name + '\0').join('');
  const impAt = codeAt + r.words.length * 4;
  const out = new Uint8Array(impAt + 12 + imports.length * 12 + names.length);
  const dv = new DataView(out.buffer);
  const tag = (at, s) => { for (let i = 0; i < 4; i++) out[at + i] = s.charCodeAt(i); };
  tag(0, 'GWGC');
  dv.setUint32(4, fns.length); dv.setUint32(8, codeAt); dv.setUint32(12, r.words.length * 4);
  fns.forEach(([addr, off], i) => { dv.setUint32(16 + i * 8, addr); dv.setUint32(20 + i * 8, (off | (r.fp.has(addr) ? 1 : 0)) >>> 0); });   // bit 0: uses float code
  r.words.forEach((w, i) => dv.setUint32(codeAt + i * 4, w >>> 0));
  tag(impAt, 'GWGI'); dv.setUint32(impAt + 4, imports.length); dv.setUint32(impAt + 8, SPARE);
  let so = 0;
  imports.forEach((m, i) => {
    const e = impAt + 12 + i * 12;
    dv.setUint32(e, m.iat); dv.setUint32(e + 4, stubs[i]); dv.setUint32(e + 8, so);
    so += m.dll.length + m.name.length + 2;
  });
  for (let i = 0; i < names.length; i++) out[impAt + 12 + imports.length * 12 + i] = names.charCodeAt(i);
  return { blob: out, functions: fns.length, instructions: r.words.length, entryOffset: r.offsets.get('entry'), failed: r.failed.size };
}

// Puts the blob into the engine's code slot (the 'GWGCSLOT' marker, a big-endian size, then the room for the blob), recomputes the
// XEX's page-hash chain and header digest (xexhash.js) and returns the patched XEX. The RSA signature is not redone: the engine
// is built unsigned (elf2xex), so it only runs where signature checks are off (Xenia, a console with a patched kernel, RGH/JTAG).
function patchSlot(xexBytes, blob) {
  const marker = 'GWGCSLOT';
  let at = -1;
  outer: for (let i = 0; i + marker.length <= xexBytes.length; i++) {
    for (let k = 0; k < marker.length; k++) if (xexBytes[i + k] !== marker.charCodeAt(k)) continue outer;
    at = i; break;
  }
  if (at < 0) throw new Error('code slot not found in the engine');
  const size = new DataView(xexBytes.buffer, xexBytes.byteOffset, xexBytes.byteLength).getUint32(at + 8);
  if (blob.length > size - 12) throw new Error('translated code (' + blob.length + ' bytes) does not fit the slot (' + (size - 12) + ')');
  const out = new Uint8Array(xexBytes);
  out.set(blob, at + 12);
  const r = rehashXex(out);
  return { xex: r.xex, slotOffset: at, slotSize: size - 12, pages: r.pages };
}

if (typeof module !== 'undefined') module.exports = { ENTRY, buildCode, patchSlot };
