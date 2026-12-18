// node patch_slot.js engine.xex code.bin out.xex
// Puts the translated code into the engine's code slot (the work is in gwg_patch.js, shared with the web patcher).
// The page-hash chain and header digest are recomputed (xexhash.js); the RSA signature is not (the engine is built unsigned).
'use strict';
const fs = require('fs');
const { patchSlot } = require('./gwg_patch.js');
const [xex, bin, out] = process.argv.slice(2);
const r = patchSlot(new Uint8Array(fs.readFileSync(xex)), new Uint8Array(fs.readFileSync(bin)));
fs.writeFileSync(out, r.xex);
console.log('patched slot at file offset 0x' + r.slotOffset.toString(16) + ', ' + fs.statSync(bin).size + ' of ' + r.slotSize + ' bytes used');
