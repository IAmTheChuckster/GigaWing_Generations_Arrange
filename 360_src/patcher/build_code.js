// node build_code.js game.exe out.bin [hexaddr ...]
// Translates the player's game.exe into the PowerPC blob (the entry point, everything it calls, and the callbacks found in the
// program). The work is in gwg_patch.js, which the web patcher shares; this is the command-line wrapper.
// Development aid: GWG_ALL=list.txt adds the functions in the list (hex addresses) whose whole call tree translates, GWG_OKLIST=file
// writes the roots that remain.
'use strict';
const fs = require('fs');
const { loadPE } = require('./pe.js');
const { translateFunction } = require('./xlate.js');
const { buildCode } = require('./gwg_patch.js');
const [exe, out, ...addrs] = process.argv.slice(2);
const bytes = new Uint8Array(fs.readFileSync(exe));
let extraRoots = addrs.map((s) => parseInt(s, 16));
if (process.env.GWG_ALL) {
  const pe = loadPE(bytes);
  const read8 = (va) => pe.read8(va);
  const all = fs.readFileSync(process.env.GWG_ALL, 'utf8').split(/\s+/).filter(Boolean).map((s) => parseInt(s, 16));
  const info = new Map();
  for (const f of all) { try { info.set(f, translateFunction(read8, f).calls); } catch (e) { /* not translatable */ } }
  const ok = new Set(info.keys());
  for (let changed = true; changed;) {
    changed = false;
    for (const f of [...ok]) if (info.get(f).some((c) => !ok.has(c))) { ok.delete(f); changed = true; }
  }
  extraRoots = [...new Set([...ok, ...extraRoots])];
  console.log(extraRoots.length + ' of ' + all.length + ' functions translate with their whole call tree');
  if (process.env.GWG_OKLIST) fs.writeFileSync(process.env.GWG_OKLIST, extraRoots.map((x) => x.toString(16)).join('\n') + '\n');
}
const r = buildCode(bytes, { extraRoots, log: (s) => console.log(s) });
fs.writeFileSync(out, r.blob);
console.log('wrote', out, r.instructions, 'instructions,', r.functions, 'functions; entry stub at +' + r.entryOffset);
