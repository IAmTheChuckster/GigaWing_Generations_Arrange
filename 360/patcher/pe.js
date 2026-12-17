// Minimal PE32 reader: maps the sections so the translator can read bytes by virtual address.
'use strict';
function loadPE(buf) {
  const dv = new DataView(buf.buffer, buf.byteOffset, buf.byteLength);
  if (dv.getUint16(0, true) !== 0x5A4D) throw new Error('not an MZ file');
  const pe = dv.getUint32(0x3C, true);
  if (dv.getUint32(pe, true) !== 0x4550) throw new Error('not a PE file');
  const nsec = dv.getUint16(pe + 6, true);
  const optSize = dv.getUint16(pe + 20, true);
  const opt = pe + 24;
  const imageBase = dv.getUint32(opt + 28, true);
  const imageSize = dv.getUint32(opt + 56, true);
  const entry = dv.getUint32(opt + 16, true);
  const image = new Uint8Array(imageSize);
  image.set(buf.subarray(0, dv.getUint32(opt + 60, true)));     // headers
  const sections = [];
  for (let i = 0; i < nsec; i++) {
    const s = opt + optSize + i * 40;
    const vsize = dv.getUint32(s + 8, true), rva = dv.getUint32(s + 12, true);
    const rsize = dv.getUint32(s + 16, true), raw = dv.getUint32(s + 20, true);
    image.set(buf.subarray(raw, raw + Math.min(rsize, vsize || rsize)), rva);
    sections.push({ rva, vsize, rsize, characteristics: dv.getUint32(s + 36, true) });
  }
  return {
    imageBase, imageSize, entry: imageBase + entry, image, sections,
    read8(va) { const o = va - imageBase; if (o < 0 || o >= imageSize) throw new Error('read outside image: ' + va.toString(16)); return image[o]; },
  };
}
if (typeof module !== 'undefined') module.exports = { loadPE };
