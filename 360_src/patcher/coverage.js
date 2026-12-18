// node coverage.js game.exe functions.txt   -- how many functions translate, and what blocks the rest
'use strict';
const fs = require('fs');
const { loadPE } = require('./pe.js');
const { translateFunction } = require('./xlate.js');
const [exe, list] = process.argv.slice(2);
const pe = loadPE(new Uint8Array(fs.readFileSync(exe)));
const addrs = fs.readFileSync(list, 'utf8').split(/\s+/).filter(Boolean).map((s) => parseInt(s, 16));
const reasons = new Map();
let ok = 0, insns = 0;
for (const a of addrs) {
  try { const r = translateFunction((va) => pe.read8(va), a); ok++; insns += r.insnCount; }
  catch (e) { const k = e.message.replace(/ at [0-9a-f]+/, ''); reasons.set(k, (reasons.get(k) || 0) + 1); }
}
console.log(ok + ' of ' + addrs.length + ' functions translate (' + insns + ' instructions)');
[...reasons].sort((x, y) => y[1] - x[1]).slice(0, 40).forEach(([k, n]) => console.log(String(n).padStart(5), k));
