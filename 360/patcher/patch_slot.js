// node patch_slot.js engine.xex code.bin out.xex
// Puts the translated code into the engine's code slot. (Prototype: the page-hash chain is not recomputed yet,
// which Xenia and unsigned-title consoles ignore; the patcher must do it before shipping.)
'use strict';
const fs = require('fs');
const [xex, bin, out] = process.argv.slice(2);
const x = fs.readFileSync(xex), code = fs.readFileSync(bin);
const at = x.indexOf(Buffer.from('GWGCSLOT'));
if (at < 0) throw new Error('code slot not found in ' + xex);
const size = x.readUInt32BE(at + 8);
if (code.length > size - 12) throw new Error('translated code (' + code.length + ' bytes) does not fit the slot (' + (size - 12) + ')');
code.copy(x, at + 12);
fs.writeFileSync(out, x);
console.log('patched slot at file offset 0x' + at.toString(16) + ', ' + code.length + ' of ' + (size - 12) + ' bytes used');
