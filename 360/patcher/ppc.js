// A small PowerPC (32-bit subset, Xenon-safe: no lmw/stmw) assembler. Works in the browser and in Node.
// Words are big-endian; `asm.words` holds them, labels resolve branch displacements.
'use strict';

const R = (n) => {
  if (!Number.isInteger(n) || n < 0 || n > 31) throw new Error('bad register ' + n);
  return n;
};
const s16 = (v) => {
  if (v < -32768 || v > 65535) throw new Error('16-bit immediate out of range: ' + v);
  return v & 0xFFFF;
};

class Asm {
  constructor() {
    this.words = [];
    this.labels = new Map();   // name -> word index
    this.fixups = [];          // { at, label, kind }
    this.relocs = [];          // { at, target }  external bl, resolved by the linker
  }
  get pc() { return this.words.length; }
  emit(w) { this.words.push(w >>> 0); }
  label(name) {
    if (this.labels.has(name)) throw new Error('duplicate label ' + name);
    this.labels.set(name, this.pc);
  }

  // D-form
  d(op, rd, ra, imm) { this.emit((op << 26) | (R(rd) << 21) | (R(ra) << 16) | s16(imm)); }
  addi(rd, ra, imm) { this.d(14, rd, ra, imm); }
  addis(rd, ra, imm) { this.d(15, rd, ra, imm); }
  li(rd, imm) { this.addi(rd, 0, imm); }
  lis(rd, imm) { this.addis(rd, 0, imm); }
  ori(ra, rs, imm) { this.d(24, rs, ra, imm); }
  oris(ra, rs, imm) { this.d(25, rs, ra, imm); }
  andi_(ra, rs, imm) { this.d(28, rs, ra, imm); }
  xori(ra, rs, imm) { this.d(26, rs, ra, imm); }
  lwz(rd, off, ra) { this.d(32, rd, ra, off); }
  lbz(rd, off, ra) { this.d(34, rd, ra, off); }
  lhz(rd, off, ra) { this.d(40, rd, ra, off); }
  stw(rs, off, ra) { this.d(36, rs, ra, off); }
  stb(rs, off, ra) { this.d(38, rs, ra, off); }
  sth(rs, off, ra) { this.d(44, rs, ra, off); }
  stwu(rs, off, ra) { this.d(37, rs, ra, off); }
  cmpwi(ra, imm, crf = 0) { this.emit((11 << 26) | (crf << 23) | (R(ra) << 16) | s16(imm)); }
  cmplwi(ra, imm, crf = 0) { this.emit((10 << 26) | (crf << 23) | (R(ra) << 16) | s16(imm)); }

  // 32-bit constant
  li32(rd, v) {
    v >>>= 0;
    const hi = v >>> 16, lo = v & 0xFFFF;
    if (v < 0x8000) { this.li(rd, v); return; }
    if (v >= 0xFFFF8000) { this.li(rd, v - 0x100000000); return; }
    this.lis(rd, hi & 0x8000 ? hi - 0x10000 : hi);
    if (lo) this.ori(rd, rd, lo);
    // lis sign-extends into the upper 32 bits on a 64-bit core: harmless, only the low word is used.
  }

  // X-form: (S/D, A, B, xo)
  x(rd, ra, rb, xo, rc = 0) { this.emit((31 << 26) | (R(rd) << 21) | (R(ra) << 16) | (R(rb) << 11) | (xo << 1) | rc); }
  // arithmetic: rD, rA, rB
  add(rd, ra, rb) { this.x(rd, ra, rb, 266); }
  subf(rd, ra, rb) { this.x(rd, ra, rb, 40); }        // rd = rb - ra
  sub(rd, ra, rb) { this.subf(rd, rb, ra); }          // rd = ra - rb
  mullw(rd, ra, rb) { this.x(rd, ra, rb, 235); }
  neg(rd, ra) { this.x(rd, ra, 0, 104); }
  // logical / shift: rA, rS, rB (dest is rA)
  and(ra, rs, rb) { this.x(rs, ra, rb, 28); }
  andc(ra, rs, rb) { this.x(rs, ra, rb, 60); }
  or(ra, rs, rb) { this.x(rs, ra, rb, 444); }
  xor(ra, rs, rb) { this.x(rs, ra, rb, 316); }
  nor(ra, rs, rb) { this.x(rs, ra, rb, 124); }
  slw(ra, rs, rb) { this.x(rs, ra, rb, 24); }
  srw(ra, rs, rb) { this.x(rs, ra, rb, 536); }
  sraw(ra, rs, rb) { this.x(rs, ra, rb, 792); }
  cntlzw(ra, rs) { this.x(rs, ra, 0, 26); }
  extsb(ra, rs) { this.x(rs, ra, 0, 954); }
  extsh(ra, rs) { this.x(rs, ra, 0, 922); }
  mr(ra, rs) { this.or(ra, rs, rs); }
  nop() { this.ori(0, 0, 0); }
  // byte-reversed (x86 little-endian) and plain indexed memory
  lwbrx(rd, ra, rb) { this.x(rd, ra, rb, 534); }
  lhbrx(rd, ra, rb) { this.x(rd, ra, rb, 790); }
  stwbrx(rs, ra, rb) { this.x(rs, ra, rb, 662); }
  sthbrx(rs, ra, rb) { this.x(rs, ra, rb, 918); }
  lbzx(rd, ra, rb) { this.x(rd, ra, rb, 87); }
  stbx(rs, ra, rb) { this.x(rs, ra, rb, 215); }
  cmpw(ra, rb, crf = 0) { this.emit((31 << 26) | (crf << 23) | (R(ra) << 16) | (R(rb) << 11)); }
  cmplw(ra, rb, crf = 0) { this.emit((31 << 26) | (crf << 23) | (R(ra) << 16) | (R(rb) << 11) | (32 << 1)); }

  // more arithmetic (X-form, rD, rA, rB)
  mulhw(rd, ra, rb) { this.x(rd, ra, rb, 75); }
  mulhwu(rd, ra, rb) { this.x(rd, ra, rb, 11); }
  mulld(rd, ra, rb) { this.x(rd, ra, rb, 233); }
  divwu(rd, ra, rb) { this.x(rd, ra, rb, 459); }
  divw(rd, ra, rb) { this.x(rd, ra, rb, 491); }
  divdu(rd, ra, rb) { this.x(rd, ra, rb, 457); }
  divd(rd, ra, rb) { this.x(rd, ra, rb, 489); }
  extsw(ra, rs) { this.x(rs, ra, 0, 986); }
  srawi(ra, rs, sh) { this.x(rs, ra, sh, 824); }
  lwzx(rd, ra, rb) { this.x(rd, ra, rb, 23); }
  stwx(rs, ra, rb) { this.x(rs, ra, rb, 151); }
  lhzx(rd, ra, rb) { this.x(rd, ra, rb, 279); }
  sthx(rs, ra, rb) { this.x(rs, ra, rb, 407); }
  // 64-bit: rldicr ra, rs, sh, me (sldi = rldicr sh, 63-sh)
  rldicr(ra, rs, sh, me) {
    this.emit((30 << 26) | (R(rs) << 21) | (R(ra) << 16) | ((sh & 31) << 11) | ((me & 31) << 6) | (((me >> 5) & 1) << 5) | (1 << 2) | (((sh >> 5) & 1) << 1));
  }
  sldi(ra, rs, n) { this.rldicr(ra, rs, n, 63 - n); }
  rlwnm(ra, rs, rb, mb, me) { this.emit((23 << 26) | (R(rs) << 21) | (R(ra) << 16) | (R(rb) << 11) | ((mb & 31) << 6) | ((me & 31) << 1)); }
  trap() { this.emit(0x7FE00008); }
  // a 32-bit constant always taking two instructions (so code size does not depend on the value)
  li32fixed(rd, v) { v >>>= 0; this.lis(rd, (v >>> 16) & 0x8000 ? (v >>> 16) - 0x10000 : v >>> 16); this.ori(rd, rd, v & 0xFFFF); }

  // ---- floating point. Registers are f0..f31 (the FR argument is a plain 0..31 number).
  lfs(fd, off, ra) { this.d(48, fd, ra, off); }
  lfd(fd, off, ra) { this.d(50, fd, ra, off); }
  stfs(fs, off, ra) { this.d(52, fs, ra, off); }
  stfd(fs, off, ra) { this.d(54, fs, ra, off); }
  lfsx(fd, ra, rb) { this.x(fd, ra, rb, 535); }
  lfdx(fd, ra, rb) { this.x(fd, ra, rb, 599); }
  stfsx(fs, ra, rb) { this.x(fs, ra, rb, 663); }
  stfdx(fs, ra, rb) { this.x(fs, ra, rb, 727); }
  // A-form: op 63 = double, 59 = single. fadd fsub fdiv take (frD, frA, frB); fmul takes (frD, frA, frC).
  fa(op, xo, frd, fra, frb, frc) { this.emit((op << 26) | (R(frd) << 21) | (R(fra) << 16) | (R(frb) << 11) | (R(frc) << 6) | (xo << 1)); }
  fadd(d, a, b) { this.fa(63, 21, d, a, b, 0); }
  fsub(d, a, b) { this.fa(63, 20, d, a, b, 0); }
  fmul(d, a, c) { this.fa(63, 25, d, a, 0, c); }
  fdiv(d, a, b) { this.fa(63, 18, d, a, b, 0); }
  fsqrt(d, b) { this.fa(63, 22, d, 0, b, 0); }
  fadds(d, a, b) { this.fa(59, 21, d, a, b, 0); }
  fsubs(d, a, b) { this.fa(59, 20, d, a, b, 0); }
  fmuls(d, a, c) { this.fa(59, 25, d, a, 0, c); }
  fdivs(d, a, b) { this.fa(59, 18, d, a, b, 0); }
  fsqrts(d, b) { this.fa(59, 22, d, 0, b, 0); }
  fsel(d, a, c, b) { this.fa(63, 23, d, a, b, c); }
  // X-form on op 63: frD, frB
  fx(xo, frd, frb) { this.emit((63 << 26) | (R(frd) << 21) | (R(frb) << 11) | (xo << 1)); }
  frsp(d, b) { this.fx(12, d, b); }
  fctiw(d, b) { this.fx(14, d, b); }
  fctiwz(d, b) { this.fx(15, d, b); }
  fctid(d, b) { this.fx(814, d, b); }
  fctidz(d, b) { this.fx(815, d, b); }
  fcfid(d, b) { this.fx(846, d, b); }
  fneg(d, b) { this.fx(40, d, b); }
  fmr(d, b) { this.fx(72, d, b); }
  fabs(d, b) { this.fx(264, d, b); }
  fcmpu(crf, fa, fb) { this.emit((63 << 26) | (crf << 23) | (R(fa) << 16) | (R(fb) << 11)); }
  mfcr(rd) { this.emit((31 << 26) | (R(rd) << 21) | (19 << 1)); }
  // special registers
  mflr(rd) { this.emit((31 << 26) | (R(rd) << 21) | (8 << 16) | (339 << 1)); }
  mtlr(rs) { this.emit((31 << 26) | (R(rs) << 21) | (8 << 16) | (467 << 1)); }
  mtctr(rs) { this.emit((31 << 26) | (R(rs) << 21) | (9 << 16) | (467 << 1)); }
  // rotates (M-form): rlwinm ra, rs, sh, mb, me
  m(op, rs, ra, sh, mb, me) {
    this.emit((op << 26) | (R(rs) << 21) | (R(ra) << 16) | ((sh & 31) << 11) | ((mb & 31) << 6) | ((me & 31) << 1));
  }
  rlwinm(ra, rs, sh, mb, me) { this.m(21, rs, ra, sh, mb, me); }
  rlwimi(ra, rs, sh, mb, me) { this.m(20, rs, ra, sh, mb, me); }
  clrlwi(ra, rs, n) { this.rlwinm(ra, rs, 0, n, 31); }
  slwi(ra, rs, n) { this.rlwinm(ra, rs, n, 0, 31 - n); }
  srwi(ra, rs, n) { this.rlwinm(ra, rs, 32 - n, n, 31); }
  // branches
  blr() { this.emit(0x4E800020); }
  bctr() { this.emit(0x4E800420); }
  bctrl() { this.emit(0x4E800421); }
  b(label) { this.fixups.push({ at: this.pc, label, kind: 'b' }); this.emit(18 << 26); }
  bl(label) { this.fixups.push({ at: this.pc, label, kind: 'b' }); this.emit((18 << 26) | 1); }
  blExternal(target) { this.relocs.push({ at: this.pc, target }); this.emit((18 << 26) | 1); }
  bExternal(target) { this.relocs.push({ at: this.pc, target }); this.emit(18 << 26); }
  // bc: BO 12 = branch if the CR bit is set, 4 = if clear; BI 0 lt, 1 gt, 2 eq
  bc(bo, bi, label) { this.fixups.push({ at: this.pc, label, kind: 'bc' }); this.emit((16 << 26) | (bo << 21) | (bi << 16)); }
  beq(l) { this.bc(12, 2, l); }
  bne(l) { this.bc(4, 2, l); }

  // Resolve branch displacements to labels in this unit.
  resolve() {
    for (const f of this.fixups) {
      if (!this.labels.has(f.label)) throw new Error('undefined label ' + f.label);
      const off = (this.labels.get(f.label) - f.at) * 4;
      if (f.kind === 'b') {
        if (off < -0x2000000 || off >= 0x2000000) throw new Error('branch too far');
        this.words[f.at] = (this.words[f.at] | (off & 0x03FFFFFC)) >>> 0;
      } else {
        if (off < -0x8000 || off >= 0x8000) throw new Error('conditional branch too far: ' + off);
        this.words[f.at] = (this.words[f.at] | (off & 0xFFFC)) >>> 0;
      }
    }
    this.fixups = [];
  }
  bytes() {
    const out = new Uint8Array(this.words.length * 4);
    this.words.forEach((w, i) => { out[i * 4] = w >>> 24; out[i * 4 + 1] = (w >>> 16) & 255; out[i * 4 + 2] = (w >>> 8) & 255; out[i * 4 + 3] = w & 255; });
    return out;
  }
}

if (typeof module !== 'undefined') module.exports = { Asm };
