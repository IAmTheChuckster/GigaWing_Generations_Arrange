// Recomputes the integrity hashes of an unencrypted, basic-compressed XEX2 as xsdk's elf2xex.py writes them, after the patcher has
// changed bytes inside the image (the code slot). Plain JavaScript on Uint8Array and DataView, shared by Node and the web patcher.
//
// Layout (see build/xsdk-src/tools/elf2xex.py): the header starts 'XEX2', module flags, header size (= file offset of the image data),
// 0, security info offset, optional header count; optional headers are (key, value) pairs from 0x18. The security info holds the
// image size at +4, the image info at +0x108 (image digest at +0x114, header digest at +0x164), the page descriptor count at
// +0x180, and the page descriptors (4 bytes of type, 20 bytes of digest) from +0x184.
//   descriptor digest of page i = SHA-1(page i+1, descriptor i+1)   (the last page's is 20 zero bytes)
//   image digest = SHA-1(page 0, descriptor 0)
//   header digest = SHA-1(header from security info +0x17C to the end of the header, header up to security info +8)
'use strict';

function sha1(...parts) {
  let n = 0;
  for (const p of parts) n += p.length;
  const total = (n + 9 + 63) & ~63;
  const msg = new Uint8Array(total);
  let o = 0;
  for (const p of parts) { msg.set(p, o); o += p.length; }
  msg[n] = 0x80;
  const dv = new DataView(msg.buffer);
  dv.setUint32(total - 8, Math.floor(n / 0x20000000));
  dv.setUint32(total - 4, (n << 3) >>> 0);
  let h0 = 0x67452301, h1 = 0xEFCDAB89, h2 = 0x98BADCFE, h3 = 0x10325476, h4 = 0xC3D2E1F0;
  const w = new Uint32Array(80);
  const rol = (x, k) => ((x << k) | (x >>> (32 - k))) >>> 0;
  for (let b = 0; b < total; b += 64) {
    for (let i = 0; i < 16; i++) w[i] = dv.getUint32(b + i * 4);
    for (let i = 16; i < 80; i++) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    let a = h0, bb = h1, c = h2, d = h3, e = h4;
    for (let i = 0; i < 80; i++) {
      let f, k;
      if (i < 20) { f = (bb & c) | (~bb & d); k = 0x5A827999; }
      else if (i < 40) { f = bb ^ c ^ d; k = 0x6ED9EBA1; }
      else if (i < 60) { f = (bb & c) | (bb & d) | (c & d); k = 0x8F1BBCDC; }
      else { f = bb ^ c ^ d; k = 0xCA62C1D6; }
      const t = (rol(a, 5) + (f >>> 0) + e + k + w[i]) >>> 0;
      e = d; d = c; c = rol(bb, 30); bb = a; a = t;
    }
    h0 = (h0 + a) >>> 0; h1 = (h1 + bb) >>> 0; h2 = (h2 + c) >>> 0; h3 = (h3 + d) >>> 0; h4 = (h4 + e) >>> 0;
  }
  const out = new Uint8Array(20);
  const od = new DataView(out.buffer);
  od.setUint32(0, h0); od.setUint32(4, h1); od.setUint32(8, h2); od.setUint32(12, h3); od.setUint32(16, h4);
  return out;
}

const KEY_FILE_FORMAT_INFO = 0x000003FF;
const IMAGE_PAGE_SIZE_4KB = 0x10000000;

function rehashXex(xexBytes) {
  const xex = new Uint8Array(xexBytes);
  const dv = new DataView(xex.buffer, xex.byteOffset, xex.byteLength);
  const magic = String.fromCharCode(xex[0], xex[1], xex[2], xex[3]);
  if (magic !== 'XEX2') throw new Error('not an XEX2 file');
  const headerSize = dv.getUint32(8), sec = dv.getUint32(0x10), count = dv.getUint32(0x14);
  // the compression blocks: [data bytes, zero bytes] pairs; the image is the data with the zero runs put back
  let fmt = -1;
  for (let i = 0; i < count; i++) if (dv.getUint32(0x18 + i * 8) === KEY_FILE_FORMAT_INFO) fmt = dv.getUint32(0x1C + i * 8);
  if (fmt < 0) throw new Error('the XEX has no file format info');
  const encryption = dv.getUint16(fmt + 4), compression = dv.getUint16(fmt + 6);
  if (encryption !== 0 || compression !== 1) throw new Error('only an unencrypted, basic-compressed XEX can be rehashed');
  const nblocks = (dv.getUint32(fmt) - 8) / 8;
  const imageBytes = dv.getUint32(sec + 4);
  const image = new Uint8Array(imageBytes);
  let src = headerSize, dst = 0;
  for (let i = 0; i < nblocks; i++) {
    const data = dv.getUint32(fmt + 8 + i * 8), zeros = dv.getUint32(fmt + 12 + i * 8);
    image.set(xex.subarray(src, src + data), dst);
    src += data; dst += data + zeros;
  }
  if (src !== xex.length) throw new Error('the XEX data does not end where its blocks say');
  const pageBytes = (dv.getUint32(sec + 0x10C) & IMAGE_PAGE_SIZE_4KB) ? 0x1000 : 0x10000;
  const pages = dv.getUint32(sec + 0x180);
  if (pages * pageBytes !== imageBytes) throw new Error('the page count does not match the image size');
  const desc = sec + 0x184;
  let next = new Uint8Array(20);
  for (let p = pages - 1; p >= 0; p--) {
    xex.set(next, desc + p * 24 + 4);
    next = sha1(image.subarray(p * pageBytes, (p + 1) * pageBytes), xex.subarray(desc + p * 24, desc + p * 24 + 24));
  }
  xex.set(next, sec + 0x114);                                   // the image digest
  xex.set(sha1(xex.subarray(sec + 0x17C, headerSize), xex.subarray(0, sec + 8)), sec + 0x164);   // the header digest
  return { xex, pages };
}

if (typeof module !== 'undefined') module.exports = { sha1, rehashXex };
