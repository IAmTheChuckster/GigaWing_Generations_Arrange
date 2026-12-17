// Reads the import table of a PE image: [{ dll, name, iat }], iat = virtual address of the slot the loader would fill.
'use strict';
function parseImports(pe) {
  const u32 = (va) => (pe.read8(va) | (pe.read8(va + 1) << 8) | (pe.read8(va + 2) << 16) | (pe.read8(va + 3) << 24)) >>> 0;
  const str = (va) => { let s = ''; for (let c; (c = pe.read8(va)); va++) s += String.fromCharCode(c); return s; };
  const b = pe.imageBase;
  const dir = u32(b + u32(b + 0x3C) + 24 + 104);              // data directory 1: imports
  const out = [];
  if (!dir) return out;
  for (let d = b + dir; ; d += 20) {
    const ot = u32(d), nameRva = u32(d + 12), ft = u32(d + 16);
    if (!nameRva) break;
    const dll = str(b + nameRva);
    for (let k = 0; ; k++) {
      const v = u32(b + (ot || ft) + 4 * k);
      if (!v) break;
      out.push({ dll, name: v & 0x80000000 ? '#' + (v & 0xFFFF) : str(b + v + 2), iat: b + ft + 4 * k });
    }
  }
  return out;
}
if (typeof module !== 'undefined') module.exports = { parseImports };
