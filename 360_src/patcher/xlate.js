// x86-32 -> PowerPC translation, in plain JS so the web patcher can run it on the player's own game.exe.
//
// Guest state lives in PowerPC registers:
//   eax ecx edx ebx esp ebp esi edi = r14..r21     guest memory base = r22
//   zf sf cf of = r23..r26 (each 0 or 1)           r3..r10 = scratch
// Guest memory keeps its x86 byte order: loads and stores use the byte-reversed forms (lwbrx, stwbrx).
// Only the low 32 bits of a register matter (Xenon is 64-bit), so every address is clamped with clrlwi.
// Every translated function keeps the guest's own call frame on the guest stack and uses LR for control flow.
// The parity flag is computed only in functions that read it; the auxiliary flag is not tracked.
'use strict';
const { Asm } = require('./ppc.js');
const { decode } = require('./x86.js');

const G = [14, 15, 16, 17, 18, 19, 20, 21];
// debugging aids are switched on by environment variables (GWG_TRACE and friends, see dev_notes); a browser has none
const ENV = typeof process !== 'undefined' && process.env ? process.env : {};
const EAX = 14, ECX = 15, EDX = 16, ESP = 18, EBP = 19, ESI = 20, EDI = 21;
const BASE = 22, ZF = 23, SF = 24, CF = 25, OF = 26;
const T0 = 3, A = 4, B = 5, RES = 6, X = 7, Y = 8, Z = 9, W2 = 10;
let needPF = false;       // set per function: only functions that read the parity flag pay for computing it

class Unsupported extends Error {}

function bitTo(a, dst, src, bit) { a.rlwinm(dst, src, (32 - bit) & 31, 31, 31); }
function trunc(a, r, w) { if (w === 8) a.clrlwi(r, r, 24); else if (w === 16) a.clrlwi(r, r, 16); }
let uniq = 0;
const fresh = (p) => p + (uniq++);

// Effective address of a memory operand into r3 (32-bit clamped).
const FS_BASE = 0x400;     // guest address of the thread information block (fs:0 = SEH chain, fs:4 stack base, fs:8 limit)
// debugging aid: log (pc, address) of the first 24 accesses to a 16-byte window at GWG_WATCHADDR, at guest 0x3100;
// `reg` holds the address (clobbers r11 and r12)
function watchWindow(a, reg) {
  if (!ENV.GWG_WATCHADDR) return;
  const [plo, phi] = (ENV.GWG_WATCHPC || '400000-440000').split('-').map((v) => parseInt(v, 16));
  if (curPC < plo || curPC >= phi) return;
  const lo = parseInt(ENV.GWG_WATCHADDR, 16), out = fresh('wa');
  a.li32fixed(11, lo - 3); a.sub(11, reg, 11); a.cmplwi(11, 16 + 3); a.bc(4, 0, out);        // outside [lo-3, lo+16)
  a.lwz(11, 0x3098, BASE); a.cmplwi(11, 24); a.bc(4, 0, out);
  a.slwi(12, 11, 3); a.addi(12, 12, 0x3100); a.addi(11, 11, 1); a.stw(11, 0x3098, BASE);
  a.li32fixed(11, curPC); a.stwx(11, BASE, 12); a.addi(12, 12, 4); a.stwx(reg, BASE, 12);
  a.label(out);
}

// debugging aid: GWG_CALLLOG=lo-hi logs (return address, esp) after each call made from that code range, 60 entries at guest 0x3200
function callLog(a, ret) {
  if (!ENV.GWG_CALLLOG) return;
  const [lo, hi] = ENV.GWG_CALLLOG.split('-').map((v) => parseInt(v, 16));
  if (curPC < lo || curPC >= hi) return;
  const out = fresh('cl');
  a.lwz(11, 0x30A0, BASE); a.cmplwi(11, 60); a.bc(4, 0, out);
  a.slwi(12, 11, 3); a.addi(12, 12, 0x3200); a.addi(11, 11, 1); a.stw(11, 0x30A0, BASE);
  a.li32fixed(11, ret); a.stwx(11, BASE, 12); a.addi(12, 12, 4); a.stwx(ESP, BASE, 12);
  a.label(out);
}

function ea(a, m) {
  const disp = ((m.disp | 0) + (m.seg === 'fs' ? FS_BASE : 0)) | 0;
  if (m.base === null) a.li32(T0, disp >>> 0);
  else if (disp >= -32768 && disp <= 32767) a.addi(T0, G[m.base], disp);
  else { a.li32(T0, disp >>> 0); a.add(T0, T0, G[m.base]); }
  if (m.index !== null) {
    const sh = Math.log2(m.scale);
    if (sh) { a.slwi(X, G[m.index], sh); a.add(T0, T0, X); } else a.add(T0, T0, G[m.index]);
  }
  a.clrlwi(T0, T0, 0);
  watchWindow(a, T0);
}

const MASK = { 8: 0xFF, 16: 0xFFFF, 32: 0xFFFFFFFF };

// Value of an operand, zero-extended to w bits, in a register (the guest register itself for a 32-bit register read).
function read(a, o, w, scratch) {
  if (o.t === 'i') { a.li32(scratch, (o.v & MASK[w]) >>> 0); return scratch; }
  if (o.t === 'r') {
    if (w === 32) return G[o.r];
    if (w === 16) { a.clrlwi(scratch, G[o.r], 16); return scratch; }
    if (o.r < 4) { a.clrlwi(scratch, G[o.r], 24); return scratch; }          // al cl dl bl
    a.rlwinm(scratch, G[o.r - 4], 24, 24, 31); return scratch;                // ah ch dh bh
  }
  ea(a, o);
  if (w === 32) a.lwbrx(scratch, BASE, T0); else if (w === 16) a.lhbrx(scratch, BASE, T0); else a.lbzx(scratch, BASE, T0);
  return scratch;
}

function write(a, o, w, src) {
  if (o.t === 'r') {
    if (w === 32) { if (G[o.r] !== src) a.mr(G[o.r], src); return; }
    if (w === 16) { a.rlwimi(G[o.r], src, 0, 16, 31); return; }
    if (o.r < 4) a.rlwimi(G[o.r], src, 0, 24, 31);
    else a.rlwimi(G[o.r - 4], src, 8, 16, 23);
    return;
  }
  if (o.t !== 'm') throw new Unsupported('write to immediate');
  ea(a, o);
  if (ENV.GWG_TRACE) {         // debugging aid: remember the first store to the null page (guest 0..0x3FF) at guest 0x3000
    const ok = fresh('nullok');
    a.cmplwi(T0, 0x400); a.bc(4, 0, ok);                // branch if not less-than
    a.lwz(11, 0x3000, BASE); a.cmpwi(11, 0); a.bne(ok);
    a.li32fixed(12, curPC); a.stw(12, 0x3000, BASE); a.stw(T0, 0x3004, BASE);
    a.label(ok);
  }
  if (w === 32) a.stwbrx(src, BASE, T0); else if (w === 16) a.sthbrx(src, BASE, T0); else a.stbx(src, BASE, T0);
}

// Flags after res = a op b (a in r4, b in r5, res in r6, all already truncated to w bits).
function flags(a, kind, w, keepCarry) {
  if (needPF) {
    a.clrlwi(X, RES, 24); a.srwi(Y, X, 4); a.xor(X, X, Y); a.srwi(Y, X, 2); a.xor(X, X, Y); a.srwi(Y, X, 1); a.xor(X, X, Y);
    a.rlwinm(PF, X, 0, 31, 31); a.xori(PF, PF, 1);
  }
  a.cntlzw(X, RES); a.srwi(ZF, X, 5);
  bitTo(a, SF, RES, w - 1);
  if (kind === 'logic') {
    if (!keepCarry) a.li(CF, 0);
    a.li(OF, 0);
    return;
  }
  if (kind === 'add') {
    if (!keepCarry) {
      a.and(X, A, B); a.or(Y, A, B); a.andc(Y, Y, RES); a.or(X, X, Y);
      bitTo(a, CF, X, w - 1);
    }
    a.xor(X, A, RES); a.xor(Y, B, RES); a.and(X, X, Y);
    bitTo(a, OF, X, w - 1);
  } else {            // sub
    if (!keepCarry) {
      a.andc(X, B, A); a.xor(Y, A, B); a.andc(Y, RES, Y); a.or(X, X, Y);
      bitTo(a, CF, X, w - 1);
    }
    a.xor(X, A, B); a.xor(Y, A, RES); a.and(X, X, Y);
    bitTo(a, OF, X, w - 1);
  }
}

// Leaves a 0/1 value in r7 that is 1 when the condition holds (inverted-sense conditions return false).
function condition(a, cc) {
  switch (cc) {
    case 'o': a.mr(X, OF); return true;
    case 'no': a.mr(X, OF); return false;
    case 'b': a.mr(X, CF); return true;
    case 'ae': a.mr(X, CF); return false;
    case 'e': a.mr(X, ZF); return true;
    case 'ne': a.mr(X, ZF); return false;
    case 'be': a.or(X, CF, ZF); return true;
    case 'a': a.or(X, CF, ZF); return false;
    case 's': a.mr(X, SF); return true;
    case 'ns': a.mr(X, SF); return false;
    case 'l': a.xor(X, SF, OF); return true;
    case 'ge': a.xor(X, SF, OF); return false;
    case 'le': a.xor(X, SF, OF); a.or(X, X, ZF); return true;
    case 'g': a.xor(X, SF, OF); a.or(X, X, ZF); return false;
    case 'p': a.mr(X, PF); return true;
    case 'np': a.mr(X, PF); return false;
    default: throw new Unsupported('condition ' + cc);
  }
}

// debugging aid (GWG_TRACE): note a value in the ring at guest 0x1000 (index at 0x2C); clobbers r11 and r12 only
function ringNote(a, v) {
  a.lwz(11, 0x2C, BASE); a.addi(12, 11, 1); a.stw(12, 0x2C, BASE);
  a.rlwinm(11, 11, 2, 17, 29); a.addi(11, 11, 0x4000); a.li32fixed(12, v); a.stwx(12, BASE, 11);
}
function ringNoteReg(a, r) {
  a.lwz(11, 0x2C, BASE); a.addi(12, 11, 1); a.stw(12, 0x2C, BASE);
  a.rlwinm(11, 11, 2, 17, 29); a.addi(11, 11, 0x4000); a.stwx(r, BASE, 11);
}
function prologue(a) { a.mflr(0); a.stwu(1, -16, 1); a.stw(0, 20, 1); }
function epilogue(a) { a.lwz(0, 20, 1); a.addi(1, 1, 16); a.mtlr(0); }

// cf = of = (r != 0) from the value in r7
function setCfOfNonZero(a, r) { a.cntlzw(Y, r); a.srwi(Y, Y, 5); a.xori(CF, Y, 1); a.mr(OF, CF); }

function shiftOp(a, i, lab) {
  const w = i.w;
  const isRot = i.op === 'rol' || i.op === 'ror';
  if (isRot && w !== 32) throw new Unsupported('rotate of ' + w + ' bits');
  if (i.op === 'rcl' || i.op === 'rcr') throw new Unsupported(i.op);
  let skip = null;
  if (i.src.t === 'i') {
    const c = i.src.v & 31;
    if (c === 0) return;
    a.li(B, c);
  } else {                                  // by cl
    a.clrlwi(B, ECX, 24); a.rlwinm(B, B, 0, 27, 31);
    skip = fresh('sh_skip'); a.cmpwi(B, 0); a.beq(skip);
  }
  const d = read(a, i.dst, w, A); if (d !== A) a.mr(A, d);
  switch (i.op) {
    case 'shl':
      a.slw(RES, A, B); trunc(a, RES, w);
      a.li(X, w); a.sub(X, X, B); a.srw(Y, A, X); a.rlwinm(CF, Y, 0, 31, 31);
      bitTo(a, X, RES, w - 1); a.xor(OF, X, CF);
      break;
    case 'shr':
      a.srw(RES, A, B);
      a.addi(X, B, -1); a.srw(Y, A, X); a.rlwinm(CF, Y, 0, 31, 31);
      bitTo(a, OF, A, w - 1);
      break;
    case 'sar':
      if (w === 8) a.extsb(A, A); else if (w === 16) a.extsh(A, A);
      a.sraw(RES, A, B); trunc(a, RES, w);
      a.addi(X, B, -1); a.sraw(Y, A, X); a.rlwinm(CF, Y, 0, 31, 31);
      a.li(OF, 0);
      break;
    case 'rol':
      a.rlwnm(RES, A, B, 0, 31); a.rlwinm(CF, RES, 0, 31, 31); bitTo(a, X, RES, 31); a.xor(OF, X, CF);
      write(a, i.dst, w, RES); if (skip) a.label(skip); return;
    case 'ror':
      a.neg(X, B); a.rlwnm(RES, A, X, 0, 31); bitTo(a, CF, RES, 31); bitTo(a, X, RES, 30); a.xor(OF, CF, X);
      write(a, i.dst, w, RES); if (skip) a.label(skip); return;
  }
  a.cntlzw(X, RES); a.srwi(ZF, X, 5);
  bitTo(a, SF, RES, w - 1);
  write(a, i.dst, w, RES);
  if (skip) a.label(skip);
}

function stringOp(a, i) {
  const w = i.w, sz = w / 8, rep = i.rep;
  const top = fresh('str_top'), end = fresh('str_end');
  if (rep && ENV.GWG_TRACE) { ringNoteReg(a, ECX); ringNoteReg(a, ESI); ringNoteReg(a, EDI); }     // count, source, destination
  if (rep) { a.label(top); a.cmpwi(ECX, 0); a.beq(end); }
  const srcEa = (r) => a.clrlwi(T0, r, 0);
  const load = (dst, raw) => {              // from [T0]
    if (raw) { if (w === 32) a.lwzx(dst, BASE, T0); else if (w === 16) a.lhzx(dst, BASE, T0); else a.lbzx(dst, BASE, T0); }
    else if (w === 32) a.lwbrx(dst, BASE, T0); else if (w === 16) a.lhbrx(dst, BASE, T0); else a.lbzx(dst, BASE, T0);
  };
  switch (i.op) {
    case 'movs':
      srcEa(ESI); load(A, true);
      a.clrlwi(T0, EDI, 0); watchWindow(a, T0);
      if (w === 32) a.stwx(A, BASE, T0); else if (w === 16) a.sthx(A, BASE, T0); else a.stbx(A, BASE, T0);
      a.addi(ESI, ESI, sz); a.addi(EDI, EDI, sz);
      break;
    case 'stos':
      a.clrlwi(T0, EDI, 0); watchWindow(a, T0);
      if (w === 32) a.stwbrx(EAX, BASE, T0); else if (w === 16) a.sthbrx(EAX, BASE, T0); else a.stbx(EAX, BASE, T0);
      a.addi(EDI, EDI, sz);
      break;
    case 'cmps':
      srcEa(ESI); load(A, false);
      a.clrlwi(T0, EDI, 0); load(B, false);
      a.sub(RES, A, B); trunc(a, RES, w); flags(a, 'sub', w, false);
      a.addi(ESI, ESI, sz); a.addi(EDI, EDI, sz);
      break;
    case 'scas':
      if (w === 32) a.mr(A, EAX); else a.clrlwi(A, EAX, w === 16 ? 16 : 24);
      a.clrlwi(T0, EDI, 0); load(B, false);
      a.sub(RES, A, B); trunc(a, RES, w); flags(a, 'sub', w, false);
      a.addi(EDI, EDI, sz);
      break;
  }
  if (rep) {
    a.addi(ECX, ECX, -1);
    if (i.op === 'cmps' || i.op === 'scas') {
      a.cmpwi(ZF, 0);
      if (rep === 'rep') a.beq(end); else a.bne(end);       // repe stops when ZF=0, repne when ZF=1
    }
    a.b(top);
    a.label(end);
  }
}


// ---------------------------------------------------------------- floating point
// x87: the stack is eight doubles in the CPU block, r28 holds TOP*8. Like the C translation, results are rounded to
// single precision (the game runs the FPU at 24-bit precision). SSE: scalar single-precision on lane 0 of the
// 16-byte xmm slots; everything else about an xmm register stays in memory.
const F1 = 1, F2 = 2, F3 = 3, F4 = 4;
const xl = (r, k) => XMM + r * 16 + 4 * k;
function stIdx(a, i, dst) { a.addi(dst, TOP8, i * 8); a.rlwinm(dst, dst, 0, 26, 28); }
function ldST(a, i, f) { stIdx(a, i, Z); a.lfdx(f, FPB, Z); }
function stST(a, i, f) { stIdx(a, i, Z); a.stfdx(f, FPB, Z); }
function topDec(a) { a.addi(TOP8, TOP8, -8); a.rlwinm(TOP8, TOP8, 0, 26, 28); }
function topInc(a) { a.addi(TOP8, TOP8, 8); a.rlwinm(TOP8, TOP8, 0, 26, 28); }
function constD(a, f, hi, lo) { a.li32fixed(Z, hi); a.stw(Z, 8, 1); a.li32fixed(Z, lo); a.stw(Z, 12, 1); a.lfd(f, 8, 1); }
function loadF32(a, m, f) { ea(a, m); a.lwbrx(Y, BASE, T0); a.stw(Y, 8, 1); a.lfs(f, 8, 1); }
function loadF64(a, m, f) {
  ea(a, m); a.lwbrx(Y, BASE, T0); a.addi(T0, T0, 4); a.lwbrx(X, BASE, T0);
  a.stw(X, 8, 1); a.stw(Y, 12, 1); a.lfd(f, 8, 1);
}
function loadInt(a, m, sz, f) {
  if (sz === 8) {
    ea(a, m); a.lwbrx(Y, BASE, T0); a.addi(T0, T0, 4); a.lwbrx(X, BASE, T0);
    a.stw(X, 8, 1); a.stw(Y, 12, 1);
  } else {
    ea(a, m);
    if (sz === 4) a.lwbrx(Y, BASE, T0); else { a.lhbrx(Y, BASE, T0); a.extsh(Y, Y); }
    a.srawi(X, Y, 31); a.stw(X, 8, 1); a.stw(Y, 12, 1);
  }
  a.lfd(f, 8, 1); a.fcfid(f, f);
}
function storeF32(a, m, f) { a.stfs(f, 8, 1); a.lwz(Y, 8, 1); ea(a, m); a.stwbrx(Y, BASE, T0); }
function storeF64(a, m, f) {
  a.stfd(f, 8, 1); a.lwz(Y, 8, 1); a.lwz(W2, 12, 1);
  ea(a, m); a.stwbrx(W2, BASE, T0); a.addi(T0, T0, 4); a.stwbrx(Y, BASE, T0);
}
// x86 float->int32 gives 0x80000000 on overflow; PowerPC saturates the positive side. Y holds the result, f the input.
function fixOverflow32(a, f) {
  const L = fresh('fx');
  a.li32fixed(Z, 0x7FFFFFFF); a.cmpw(Y, Z); a.bne(L);
  a.li32fixed(Z, 0x41DFFFFF); a.stw(Z, 8, 1); a.li32fixed(Z, 0xFFC00000); a.stw(Z, 12, 1); a.lfd(F4, 8, 1);
  a.fcmpu(1, f, F4); a.mfcr(Z); bitTo(a, Z, Z, 26); a.cmpwi(Z, 0); a.beq(L);
  a.li32fixed(Y, 0x80000000);
  a.label(L);
}
function cvtToInt(a, f, trunc) {            // f -> r8 (low 32 bits), x86 semantics for out-of-range
  if (trunc) a.fctiwz(F3, f); else a.fctiw(F3, f);
  a.stfd(F3, 8, 1); a.lwz(Y, 12, 1);
  fixOverflow32(a, f);
}
function roundMode(a) {                      // r9 = x87 rounding control; fist rounds to nearest unless it is 3 (truncate)
  a.lwz(Z, FCW, FPB); a.rlwinm(Z, Z, 22, 30, 31);
}
// fcom family: update C0 C2 C3 in the status word
function fcmpToFsw(a, fa, fb) {
  a.fcmpu(1, fa, fb); a.mfcr(Z);
  bitTo(a, X, Z, 27); bitTo(a, Y, Z, 25); bitTo(a, W2, Z, 24);
  a.or(X, X, W2); a.or(Y, Y, W2);
  a.slwi(X, X, 8); a.slwi(W2, W2, 10); a.slwi(Y, Y, 14); a.or(X, X, W2); a.or(X, X, Y);
  a.lwz(Y, FSW, FPB); a.li32fixed(Z, 0xFFFFBAFF); a.and(Y, Y, Z); a.or(Y, Y, X); a.stw(Y, FSW, FPB);
}
// comiss / fcomi: ZF PF CF from the compare, OF = SF = 0
function fcmpToEflags(a, fa, fb) {
  a.fcmpu(1, fa, fb); a.mfcr(Z);
  bitTo(a, X, Z, 24);
  bitTo(a, ZF, Z, 25); a.or(ZF, ZF, X);
  bitTo(a, CF, Z, 27); a.or(CF, CF, X);
  a.mr(PF, X); a.li(SF, 0); a.li(OF, 0);
}
function arith(a, base, fd, fs, out) {       // out = fd op fs (single-rounded)
  switch (base) {
    case 'fadd': a.fadd(out, fd, fs); break;
    case 'fsub': a.fsub(out, fd, fs); break;
    case 'fsubr': a.fsub(out, fs, fd); break;
    case 'fmul': a.fmul(out, fd, fs); break;
    case 'fdiv': a.fdiv(out, fd, fs); break;
    case 'fdivr': a.fdiv(out, fs, fd); break;
  }
  a.frsp(out, out);
}

// Transcendentals go to the host's libm: the arguments (doubles) are pushed on the guest stack in front of a placeholder return
// address, and a host stand-in at a fake address (see build_code.js) leaves its result as a native double at guest 0x30.
const MATH_FN = { fsin: 0x00EFFF00, fcos: 0x00EFFF10, fpatan: 0x00EFFF20, fptan: 0x00EFFF30, frndint: 0x00EFFF40, fyl2x: 0x00EFFF50, fyl2xp1: 0x00EFFF60, fprem: 0x00EFFF70, fscale: 0x00EFFF80, f2xm1: 0x00EFFF90, fprem1: 0x00EFFFA0 };
function hostMath(a, name, args) {
  if (name === 'frndint') { a.lwz(Y, FCW, FPB); a.srwi(Y, Y, 10); a.andi_(Y, Y, 3); a.addi(ESP, ESP, -4); a.stwbrx(Y, BASE, ESP); }      // the rounding-control bits go in as a third argument
  for (let k = args.length - 1; k >= 0; k--) {          // argument 0 ends up lowest on the stack
    ldST(a, args[k], F1);
    a.addi(ESP, ESP, -8); a.stfd(F1, 8, 1); a.lwz(Y, 8, 1); a.lwz(W2, 12, 1);
    a.stwbrx(W2, BASE, ESP); a.addi(T0, ESP, 4); a.stwbrx(Y, BASE, T0);
  }
  a.addi(ESP, ESP, -4);                                  // the return address slot the stand-in pops
  a.stw(EAX, 0x18, BASE);                                // the x87 instruction must leave eax alone, but the call's return value lands in it
  a.blExternal(MATH_FN[name]);
  a.lwz(EAX, 0x18, BASE);
  a.lfd(F1, 0x30, BASE);
}
function fpuOp(a, i) {
  const n = i.name;
  const memF = (f) => (i.sz === 4 ? loadF32(a, i.mem, f) : loadF64(a, i.mem, f));
  if (n === 'fnop') return;
  if (n === 'fld1') { constD(a, F1, 0x3FF00000, 0); topDec(a); stST(a, 0, F1); return; }
  if (n === 'fldz') { constD(a, F1, 0, 0); topDec(a); stST(a, 0, F1); return; }
  const FCONST = { fldl2t: [0x400A934F, 0x0979A371], fldl2e: [0x3FF71547, 0x652B82FE], fldpi: [0x400921FB, 0x54442D18], fldlg2: [0x3FD34413, 0x509F79FF], fldln2: [0x3FE62E42, 0xFEFA39EF] };
  if (FCONST[n]) { constD(a, F1, FCONST[n][0], FCONST[n][1]); topDec(a); stST(a, 0, F1); return; }
  if (n === 'fptan') { hostMath(a, n, [0]); stST(a, 0, F1); constD(a, F1, 0x3FF00000, 0); topDec(a); stST(a, 0, F1); return; }       // st0 = tan(st0), then push 1.0
  if (n === 'fld') {
    if (i.mem) memF(F1); else ldST(a, i.idx, F1);
    topDec(a); stST(a, 0, F1); return;
  }
  if (n === 'fild') { loadInt(a, i.mem, i.sz, F1); topDec(a); stST(a, 0, F1); return; }
  if (n === 'fst' || n === 'fstp') {
    ldST(a, 0, F1);
    if (i.mem) { if (i.sz === 4) storeF32(a, i.mem, F1); else storeF64(a, i.mem, F1); }
    else if (i.idx) stST(a, i.idx, F1);
    if (n === 'fstp') topInc(a);
    return;
  }
  if (n === 'fist' || n === 'fistp') {
    ldST(a, 0, F1);
    if (i.sz === 8) {
      roundMode(a); a.cmpwi(Z, 3);
      const t = fresh('fi'), d = fresh('fi');
      a.beq(t); a.fctid(F3, F1); a.b(d); a.label(t); a.fctidz(F3, F1); a.label(d);
      a.stfd(F3, 8, 1); a.lwz(Y, 8, 1); a.lwz(W2, 12, 1);
      ea(a, i.mem); a.stwbrx(W2, BASE, T0); a.addi(T0, T0, 4); a.stwbrx(Y, BASE, T0);
    } else {
      roundMode(a); a.cmpwi(Z, 3);
      const t = fresh('fi'), d = fresh('fi');
      a.beq(t); a.fctiw(F3, F1); a.b(d); a.label(t); a.fctiwz(F3, F1); a.label(d);
      a.stfd(F3, 8, 1); a.lwz(Y, 12, 1);
      fixOverflow32(a, F1);
      if (i.sz === 2) {
        const ok = fresh('fi16');
        a.extsh(W2, Y); a.cmpw(W2, Y); a.beq(ok); a.li32fixed(Y, 0x8000); a.label(ok);
        ea(a, i.mem); a.sthbrx(Y, BASE, T0);
      } else { ea(a, i.mem); a.stwbrx(Y, BASE, T0); }
    }
    if (n === 'fistp') topInc(a);
    return;
  }
  if (n === 'fxch') { ldST(a, 0, F1); ldST(a, i.idx, F2); stST(a, 0, F2); stST(a, i.idx, F1); return; }
  if (n === 'fchs') { ldST(a, 0, F1); a.fneg(F1, F1); stST(a, 0, F1); return; }
  if (n === 'fabs') { ldST(a, 0, F1); a.fabs(F1, F1); stST(a, 0, F1); return; }
  if (n === 'frndint' || n === 'f2xm1') { hostMath(a, n, [0]); stST(a, 0, F1); return; }
  if (n === 'fyl2x' || n === 'fyl2xp1') { hostMath(a, n, [1, 0]); topInc(a); stST(a, 0, F1); return; }       // st1 = st1 * log2(st0 [+ 1]), pop
  if (n === 'fscale') { hostMath(a, n, [0, 1]); stST(a, 0, F1); return; }                                    // st0 = st0 * 2^trunc(st1)
  if (n === 'fprem' || n === 'fprem1') {                                                                     // st0 = remainder of st0 / st1 (always complete: C2 = 0)
    hostMath(a, n, [0, 1]); stST(a, 0, F1);
    a.lwz(Y, FSW, FPB); a.li32fixed(Z, 0xFFFFFBFF); a.and(Y, Y, Z); a.stw(Y, FSW, FPB); return;
  }
  if (n === 'fsin' || n === 'fcos') { hostMath(a, n, [0]); stST(a, 0, F1); return; }
  if (n === 'fpatan') { hostMath(a, n, [1, 0]); topInc(a); stST(a, 0, F1); return; }          // atan2(st1, st0) replaces st1 and pops
  if (n === 'fsqrt') { ldST(a, 0, F1); a.fsqrt(F1, F1); a.frsp(F1, F1); stST(a, 0, F1); return; }
  if (n === 'fnstsw') {
    a.lwz(Y, FSW, FPB); a.li32fixed(Z, 0x4500); a.and(Y, Y, Z); a.slwi(Z, TOP8, 8); a.or(Y, Y, Z);
    if (i.mem) write(a, i.mem, 16, Y); else a.rlwimi(EAX, Y, 0, 16, 31);
    return;
  }
  if (n === 'fnclex') return;                                   // the exception flags aren't kept
  if (n === 'fninit') { a.li(Y, 0x37F); a.stw(Y, FCW, FPB); a.li(Y, 0); a.stw(Y, FSW, FPB); a.li(TOP8, 0); return; }
  if (n === 'stmxcsr') { a.li32fixed(Y, 0x1F80); write(a, i.mem, 32, Y); return; }       // always the power-on value: all exceptions masked, round to nearest
  if (n === 'ldmxcsr') return;
  if (n === 'fnstcw') { a.lwz(Y, FCW, FPB); write(a, i.mem, 16, Y); return; }
  if (n === 'fldcw') { const v = read(a, i.mem, 16, Y); a.ori(Y, v, 0x40); a.stw(Y, FCW, FPB); return; }
  if (n === 'ftst') { ldST(a, 0, F1); constD(a, F2, 0, 0); fcmpToFsw(a, F1, F2); return; }
  if (n === 'fcom' || n === 'fcomp' || n === 'ficom' || n === 'ficomp') {
    ldST(a, 0, F1);
    if (i.mem) { if (i.kind === 'i') loadInt(a, i.mem, i.sz, F2); else memF(F2); } else ldST(a, i.idx, F2);
    fcmpToFsw(a, F1, F2);
    if (n.endsWith('p')) topInc(a);
    return;
  }
  if (n === 'fcompp') { ldST(a, 0, F1); ldST(a, 1, F2); fcmpToFsw(a, F1, F2); topInc(a); topInc(a); return; }
  if (n === 'fcomi') { ldST(a, 0, F1); ldST(a, i.idx, F2); fcmpToEflags(a, F1, F2); if (i.pop) topInc(a); return; }
  const base = n.replace(/^fi/, 'f');
  if (['fadd', 'fsub', 'fsubr', 'fmul', 'fdiv', 'fdivr'].includes(base)) {
    if (i.mem) {
      ldST(a, 0, F1);
      if (i.kind === 'i') loadInt(a, i.mem, i.sz, F2); else memF(F2);
      arith(a, base, F1, F2, F3); stST(a, 0, F3); return;
    }
    const dst = i.dst0 ? 0 : i.idx, src = i.dst0 ? i.idx : 0;
    ldST(a, dst, F1); ldST(a, src, F2);
    arith(a, base, F1, F2, F3); stST(a, dst, F3);
    if (i.pop) topInc(a);
    return;
  }
  throw new Unsupported('x87 ' + n);
}

function xsrc32(a, o, f) {                   // a float operand (xmm lane 0 or memory) into an FPR
  if (o.t === 'x') a.lfs(f, xl(o.r, 0), FPB); else loadF32(a, o, f);
}
function sseOp(a, i) {
  switch (i.op) {
    case 'movss': {
      if (i.dst.t === 'x') {
        if (i.src.t === 'x') { a.lwz(Y, xl(i.src.r, 0), FPB); a.stw(Y, xl(i.dst.r, 0), FPB); return; }
        ea(a, i.src); a.lwbrx(Y, BASE, T0); a.stw(Y, xl(i.dst.r, 0), FPB);
        a.li(Z, 0); for (let k = 1; k < 4; k++) a.stw(Z, xl(i.dst.r, k), FPB);
        return;
      }
      a.lwz(Y, xl(i.src.r, 0), FPB); ea(a, i.dst); a.stwbrx(Y, BASE, T0); return;
    }
    case 'movaps': {
      if (i.dst.t === 'x' && i.src.t === 'x') { for (let k = 0; k < 4; k++) { a.lwz(Y, xl(i.src.r, k), FPB); a.stw(Y, xl(i.dst.r, k), FPB); } return; }
      if (i.dst.t === 'x') {
        ea(a, i.src);
        for (let k = 0; k < 4; k++) { if (k) { a.addi(T0, T0, 4); } a.lwbrx(Y, BASE, T0); a.stw(Y, xl(i.dst.r, k), FPB); }
        return;
      }
      ea(a, i.dst);
      for (let k = 0; k < 4; k++) { if (k) a.addi(T0, T0, 4); a.lwz(Y, xl(i.src.r, k), FPB); a.stwbrx(Y, BASE, T0); }
      return;
    }
    case 'bitps': {
      if (i.name === 'xor' && i.src.t === 'x' && i.src.r === i.dst.r) { a.li(Y, 0); for (let k = 0; k < 4; k++) a.stw(Y, xl(i.dst.r, k), FPB); return; }
      if (i.src.t !== 'x') ea(a, i.src);
      for (let k = 0; k < 4; k++) {
        if (i.src.t === 'x') a.lwz(B, xl(i.src.r, k), FPB);
        else { if (k) a.addi(T0, T0, 4); a.lwbrx(B, BASE, T0); }
        a.lwz(A, xl(i.dst.r, k), FPB);
        if (i.name === 'and') a.and(Y, A, B); else if (i.name === 'or') a.or(Y, A, B); else if (i.name === 'xor') a.xor(Y, A, B);
        else a.andc(Y, B, A);
        a.stw(Y, xl(i.dst.r, k), FPB);
      }
      return;
    }
    case 'ssarith': {
      a.lfs(F1, xl(i.dst.r, 0), FPB); xsrc32(a, i.src, F2);
      switch (i.name) {
        case 'add': a.fadds(F1, F1, F2); break;
        case 'sub': a.fsubs(F1, F1, F2); break;
        case 'mul': a.fmuls(F1, F1, F2); break;
        case 'div': a.fdivs(F1, F1, F2); break;
        case 'sqrt': a.fsqrts(F1, F2); break;
      }
      a.stfs(F1, xl(i.dst.r, 0), FPB); return;
    }
    case 'comiss': a.lfs(F1, xl(i.dst.r, 0), FPB); xsrc32(a, i.src, F2); fcmpToEflags(a, F1, F2); return;
    case 'cvtsi2ss': {
      const r = read(a, i.src, 32, A);
      a.srawi(X, r, 31); a.stw(X, 8, 1); a.stw(r, 12, 1); a.lfd(F1, 8, 1); a.fcfid(F1, F1); a.frsp(F1, F1);
      a.stfs(F1, xl(i.dst.r, 0), FPB); return;
    }
    case 'cvtss2si': { xsrc32(a, i.src, F1); cvtToInt(a, F1, i.trunc); write(a, i.dst, 32, Y); return; }
    case 'movd': {
      if (i.dst.t === 'x') { const r = read(a, i.src, 32, A); a.stw(r, xl(i.dst.r, 0), FPB); a.li(Z, 0); for (let k = 1; k < 4; k++) a.stw(Z, xl(i.dst.r, k), FPB); return; }
      a.lwz(Y, xl(i.src.r, 0), FPB); write(a, i.dst, 32, Y); return;
    }
  }
  throw new Unsupported('sse ' + i.op);
}

let curPC = 0;
function translateInsn(a, i, lab, inFn) {
  const w = i.w;
  switch (i.op) {
    case 'nop': case 'int3': case 'cld': return;
    case 'mov': { const s = read(a, i.src, w, A); write(a, i.dst, w, s); return; }
    case 'xchg': {
      const d = read(a, i.dst, w, A); if (d !== A) a.mr(A, d);
      const s = read(a, i.src, w, B); if (s !== B) a.mr(B, s);
      write(a, i.dst, w, B); write(a, i.src, w, A); return;
    }
    case 'movzx': { const s = read(a, i.src, i.sw, A); write(a, i.dst, w, s); return; }
    case 'movsx': {
      const s = read(a, i.src, i.sw, A);
      if (i.sw === 8) a.extsb(A, s); else a.extsh(A, s);
      write(a, i.dst, w, A); return;
    }
    case 'cwde': a.extsh(EAX, EAX); return;
    case 'cdq': a.srawi(EDX, EAX, 31); return;
    case 'cbw': case 'cwd': throw new Unsupported(i.op);
    case 'lea': { ea(a, i.src); write(a, i.dst, 32, T0); return; }
    case 'leave': a.mr(ESP, EBP); a.lwbrx(EBP, BASE, ESP); a.addi(ESP, ESP, 4); return;
    case 'add': case 'adc': case 'sub': case 'sbb': case 'cmp': case 'and': case 'or': case 'xor': case 'test': {
      const dstReg = read(a, i.dst, w, A); if (dstReg !== A) a.mr(A, dstReg);
      const srcReg = read(a, i.src, w, B); if (srcReg !== B) a.mr(B, srcReg);
      let kind;
      switch (i.op) {
        case 'add': a.add(RES, A, B); kind = 'add'; break;
        case 'adc': a.add(RES, A, B); a.add(RES, RES, CF); kind = 'add'; break;
        case 'sub': case 'cmp': a.sub(RES, A, B); kind = 'sub'; break;
        case 'sbb': a.sub(RES, A, B); a.sub(RES, RES, CF); kind = 'sub'; break;
        case 'and': case 'test': a.and(RES, A, B); kind = 'logic'; break;
        case 'or': a.or(RES, A, B); kind = 'logic'; break;
        case 'xor': a.xor(RES, A, B); kind = 'logic'; break;
      }
      trunc(a, RES, w);
      if (i.op !== 'cmp' && i.op !== 'test') write(a, i.dst, w, RES);
      flags(a, kind, w, false);
      return;
    }
    case 'inc': case 'dec': {
      const d = read(a, i.dst, w, A); if (d !== A) a.mr(A, d);
      a.li(B, 1);
      if (i.op === 'inc') a.add(RES, A, B); else a.sub(RES, A, B);
      trunc(a, RES, w);
      write(a, i.dst, w, RES);
      flags(a, i.op === 'inc' ? 'add' : 'sub', w, true);
      return;
    }
    case 'not': {
      const d = read(a, i.dst, w, A);
      a.nor(RES, d, d); trunc(a, RES, w); write(a, i.dst, w, RES); return;
    }
    case 'neg': {
      const d = read(a, i.dst, w, B); if (d !== B) a.mr(B, d);
      a.li(A, 0); a.sub(RES, A, B); trunc(a, RES, w);
      write(a, i.dst, w, RES);
      flags(a, 'sub', w, false);
      return;
    }
    case 'shl': case 'shr': case 'sar': case 'rol': case 'ror': case 'rcl': case 'rcr': shiftOp(a, i, lab); return;
    case 'mul': case 'imul1': {
      const s = read(a, i.src, w, B); if (s !== B) a.mr(B, s);
      if (w === 8) {
        a.clrlwi(A, EAX, 24);
        if (i.op === 'imul1') { a.extsb(A, A); a.extsb(B, B); }
        a.mullw(RES, A, B);
        a.rlwimi(EAX, RES, 0, 16, 31);
        if (i.op === 'mul') { a.srwi(X, RES, 8); setCfOfNonZero(a, X); }
        else { a.extsb(X, RES); a.xor(X, X, RES); a.clrlwi(X, X, 16); setCfOfNonZero(a, X); }
        return;
      }
      if (w !== 32) throw new Unsupported(i.op + ' of ' + w + ' bits');
      a.mr(A, EAX);
      if (i.op === 'mul') a.mulhwu(X, A, B); else a.mulhw(X, A, B);
      a.mullw(RES, A, B);
      a.mr(EAX, RES);
      if (i.op === 'mul') { a.mr(EDX, X); setCfOfNonZero(a, X); }
      else { a.mr(EDX, X); a.srawi(Y, RES, 31); a.xor(X, X, Y); setCfOfNonZero(a, X); }
      return;
    }
    case 'imul2': case 'imul3': {
      if (w === 16) {                                       // 16 x 16 bits: the exact product fits in a word; CF = OF = it doesn't fit in 16 bits
        const x16 = i.op === 'imul2' ? i.dst : i.src;
        const l16 = read(a, x16, 16, A); if (l16 !== A) a.mr(A, l16);
        const r16 = i.op === 'imul2' ? read(a, i.src, 16, B) : read(a, i.imm, 16, B); if (r16 !== B) a.mr(B, r16);
        a.extsh(A, A); a.extsh(B, B); a.mullw(RES, A, B);
        write(a, i.dst, 16, RES);
        a.extsh(X, RES); a.xor(X, X, RES); setCfOfNonZero(a, X);
        return;
      }
      if (w !== 32) throw new Unsupported(i.op + ' of ' + w + ' bits');
      const x2 = i.op === 'imul2' ? i.dst : i.src;
      const l = read(a, x2, 32, A); if (l !== A) a.mr(A, l);
      const r = i.op === 'imul2' ? read(a, i.src, 32, B) : read(a, i.imm, 32, B);
      if (r !== B) a.mr(B, r);
      a.mulhw(X, A, B); a.mullw(RES, A, B);
      write(a, i.dst, 32, RES);
      a.srawi(Y, RES, 31); a.xor(X, X, Y); setCfOfNonZero(a, X);
      return;
    }
    case 'div': case 'idiv': {
      if (w === 8 && i.op === 'div') {
        a.clrlwi(A, EAX, 16);
        const s = read(a, i.src, 8, B); if (s !== B) a.mr(B, s);
        a.divwu(RES, A, B); a.mullw(X, RES, B); a.sub(X, A, X);
        a.rlwimi(EAX, RES, 0, 24, 31); a.rlwimi(EAX, X, 8, 16, 23);
        return;
      }
      if (w !== 32) throw new Unsupported(i.op + ' of ' + w + ' bits');
      const s = read(a, i.src, 32, B); if (s !== B) a.mr(B, s);
      if (i.op === 'div') {
        a.clrlwi(B, B, 0);
        a.clrlwi(A, EDX, 0); a.sldi(A, A, 32); a.clrlwi(X, EAX, 0); a.or(A, A, X);
        a.divdu(RES, A, B);
      } else {
        a.extsw(B, B);
        a.extsw(A, EDX); a.sldi(A, A, 32); a.clrlwi(X, EAX, 0); a.or(A, A, X);
        a.divd(RES, A, B);
      }
      a.mulld(X, RES, B); a.sub(X, A, X);
      a.mr(EAX, RES); a.mr(EDX, X);
      return;
    }
    case 'push': {
      const s = read(a, i.src, 32, A);
      a.addi(ESP, ESP, -4); watchWindow(a, ESP); a.stwbrx(s, BASE, ESP); return;
    }
    case 'pop': {
      a.lwbrx(A, BASE, ESP); a.addi(ESP, ESP, 4); write(a, i.dst, 32, A); return;
    }
    case 'jcc': {
      if (!inFn.has(i.target)) throw new Unsupported('conditional branch out of the function');
      const positive = condition(a, i.cc);
      a.cmpwi(X, 0);
      const skip = fresh('jc');
      if (positive) a.beq(skip); else a.bne(skip);        // inverted short branch over a long one: conditional branches only reach 32 KB
      if (ENV.GWG_TRACE) ringNote(a, (i.addr | 0x80000000) >>> 0);       // a taken branch (the address of the branch)
      a.b(lab(i.target)); a.label(skip);
      return;
    }
    case 'setcc': {
      const positive = condition(a, i.cc);
      if (!positive) a.xori(X, X, 1);
      write(a, i.dst, 8, X); return;
    }
    case 'cmovcc': {
      if (w !== 32) throw new Unsupported('16-bit cmov');
      const skip = fresh('cmov');
      const positive = condition(a, i.cc);
      a.cmpwi(X, 0);
      if (positive) a.beq(skip); else a.bne(skip);
      const s = read(a, i.src, 32, B); write(a, i.dst, 32, s);
      a.label(skip); return;
    }
    case 'jmp': {
      if (inFn.has(i.target)) { if (ENV.GWG_TRACE) ringNote(a, (i.addr | 0x80000000) >>> 0); a.b(lab(i.target)); }
      else { epilogue(a); a.bExternal(i.target); }       // tail call into another translated function
      return;
    }
    case 'call': {
      a.li32(A, (i.addr + i.len) >>> 0);
      a.addi(ESP, ESP, -4); watchWindow(a, ESP); a.stwbrx(A, BASE, ESP);
      a.blExternal(i.target);
      if (ENV.GWG_TRACE) ringNote(a, ((i.addr + i.len) | 0x40000000) >>> 0);       // back from the call
      callLog(a, (i.addr + i.len) >>> 0);
      return;
    }
    case 'icall': {
      const t = read(a, i.src, 32, B); if (t !== B) a.mr(B, t);
      a.li32(A, (i.addr + i.len) >>> 0);
      a.addi(ESP, ESP, -4); a.stwbrx(A, BASE, ESP);
      a.mr(A, B);
      a.blExternal('dispatch');
      if (ENV.GWG_TRACE) ringNote(a, ((i.addr + i.len) | 0x40000000) >>> 0);
      callLog(a, (i.addr + i.len) >>> 0);
      return;
    }
    case 'ijmp': {
      if (i.targets) {                                     // switch table: the guest address comes from the table in memory
        ea(a, i.src); a.lwbrx(A, BASE, T0);
        for (const t of new Set(i.targets)) { const skip = fresh('sw'); a.li32(B, t); a.cmpw(A, B); a.bne(skip); a.b(lab(t)); a.label(skip); }
        a.lwz(1, 0x10, BASE); a.li32fixed(14, 0xBAD0CA11); a.bExternal('unwind');   // not a known case
        return;
      }
      const t = read(a, i.src, 32, A); if (t !== A) a.mr(A, t);
      epilogue(a); a.bExternal('dispatch');                // tail jump through a pointer
      return;
    }
    case 'ret': {
      a.addi(ESP, ESP, 4 + i.pop); epilogue(a); a.blr(); return;
    }
    case 'movs': case 'stos': case 'cmps': case 'scas': stringOp(a, i); return;
    case 'fpu': fpuOp(a, i); return;
    case 'movss': case 'movaps': case 'bitps': case 'ssarith': case 'comiss': case 'cvtsi2ss': case 'cvtss2si': case 'movd': sseOp(a, i); return;
    case 'sahf': a.srwi(X, EAX, 8); bitTo(a, SF, X, 7); bitTo(a, ZF, X, 6); bitTo(a, PF, X, 2); bitTo(a, CF, X, 0); return;
    case 'lahf': {
      a.slwi(X, SF, 7); a.slwi(Y, ZF, 6); a.or(X, X, Y); a.slwi(Y, PF, 2); a.or(X, X, Y); a.or(X, X, CF); a.ori(X, X, 2);
      a.rlwimi(EAX, X, 8, 16, 23); return;
    }
    case 'cpuid': {                      // a plain Intel CPU with only an FPU and cmov, so the game takes its x87 paths
      const other = fresh('cpuid'), done = fresh('cpuid');
      a.cmpwi(EAX, 0); a.bne(other);
      a.li(EAX, 1); a.li32fixed(17, 0x756e6547); a.li32fixed(ECX, 0x6c65746e); a.li32fixed(EDX, 0x49656e69); a.b(done);
      a.label(other);
      a.li32fixed(EAX, 0x600); a.li(17, 0); a.li(ECX, 0); a.li32fixed(EDX, 0x8001);
      a.label(done); return;
    }
    case 'pushfd':                       // the arithmetic flags, with the always-set bit 1 and IF
      a.slwi(X, SF, 7); a.slwi(Y, ZF, 6); a.or(X, X, Y); a.slwi(Y, PF, 2); a.or(X, X, Y); a.or(X, X, CF); a.slwi(Y, OF, 11); a.or(X, X, Y); a.ori(X, X, 0x202);
      a.addi(ESP, ESP, -4); a.stwbrx(X, BASE, ESP); return;
    case 'popfd':
      a.lwbrx(X, BASE, ESP); a.addi(ESP, ESP, 4); bitTo(a, SF, X, 7); bitTo(a, ZF, X, 6); bitTo(a, PF, X, 2); bitTo(a, CF, X, 0); bitTo(a, OF, X, 11); return;
    default: throw new Unsupported('instruction ' + i.op);
  }
}

// An instruction the translator cannot do: if it is ever executed, unwind to the entry stub like a missed call, leaving its address at guest 0x28.
function undefStub(a, addr) {
  a.li32fixed(4, addr >>> 0); a.stw(4, 0x28, BASE);
  a.lwz(1, 0x10, BASE); a.li32fixed(14, 0xBAD0CA11); a.bExternal('unwind');
}

// Translate one function. Returns { asm, calls } with calls = guest addresses it needs translated too.
function translateFunction(read8, start) {
  const insns = new Map();
  const work = [start];
  const read32 = (va) => (read8(va) | (read8(va + 1) << 8) | (read8(va + 2) << 16) | (read8(va + 3) << 24)) >>> 0;
  while (work.length) {
    let at = work.pop();
    const hist = [];
    while (!insns.has(at)) {
      let i;
      try { i = decode(read8, at); } catch (e) { insns.set(at, { op: 'undef', addr: at, len: 1, msg: e.message }); break; }     // keep the function: this path just stops with a report if it is ever taken
      insns.set(at, i);
      hist.push(i); if (hist.length > 8) hist.shift();
      if (i.op === 'ijmp' && i.src.t === 'm' && i.src.base === null && i.src.index !== null && i.src.scale === 4) {
        // a switch: the case count comes from the `cmp reg, N` just before it, else scan while entries look like code
        const cmp = [...hist].reverse().find((h) => h.op === 'cmp' && h.src.t === 'i');
        const table = (i.src.disp + (i.src.seg === 'fs' ? FS_BASE : 0)) >>> 0;
        const max = cmp ? Math.min((cmp.src.v >>> 0) + 1, 512) : 64;
        const targets = [];
        for (let k = 0; k < max; k++) {
          let v;
          try { v = read32(table + 4 * k); } catch (e) { break; }
          if (v < start || v >= start + 0x8000) { if (cmp && targets.length < max) { /* a hole: keep going, the count is exact */ continue; } break; }
          targets.push(v);
        }
        if (!targets.length) throw new Unsupported('switch table at ' + table.toString(16));
        i.targets = targets;
        for (const t of new Set(targets)) work.push(t);
      }
      if (i.op === 'jcc') work.push(i.target);
      if (i.op === 'jmp') { if (i.target >= start) work.push(i.target); break; }     // below the start: a tail call into another function
      if (i.op === 'ret' || i.op === 'int3' || i.op === 'ijmp') break;
      at += i.len;
    }
  }
  const inFn = new Set([...insns.keys()]);
  needPF = [...insns.values()].some((i) => i.cc === 'p' || i.cc === 'np' || i.op === 'lahf' || i.op === 'pushfd' || i.op === 'popfd');
  const a = new Asm();
  const lab = (addr) => 'L' + addr.toString(16);
  prologue(a);
  if (ENV.GWG_TRACE) ringNote(a, start);         // the last 256 function entries and loop back-edges
  const calls = new Set();
  for (const addr of [...insns.keys()].sort((x, y) => x - y)) {
    const i = insns.get(addr);
    a.label(lab(addr));
    if (i.op === 'jmp' && !inFn.has(i.target)) calls.add(i.target);
    if (i.op === 'call') calls.add(i.target);
    curPC = i.addr;
    if (ENV.GWG_PROBE) {                 // debugging aid: GWG_PROBE=addr,addr,... keeps esp, ebp, esi at each address in guest 0x3040 + 16 * n (the last visit)
      const list = ENV.GWG_PROBE.split(',').map((v) => parseInt(v, 16)), n = list.indexOf(i.addr);
      if (n >= 0) { a.stw(G[4], 0x3040 + 32 * n, BASE); a.stw(G[5], 0x3044 + 32 * n, BASE); a.stw(G[6], 0x3048 + 32 * n, BASE); a.stw(G[0], 0x304C + 32 * n, BASE); a.stw(G[1], 0x3050 + 32 * n, BASE); }
    }
    if (ENV.GWG_WATCH_BEFORE && i.addr === parseInt(ENV.GWG_WATCH_BEFORE, 16)) {   // debugging aid: remember esi and eax here while ebp is still good
      const ok = fresh('watchb');
      a.lwz(11, 0x3010, BASE); a.cmpwi(11, 0); a.bne(ok);
      a.stw(G[6], 0x3020, BASE); a.stw(G[0], 0x3024, BASE);
      a.label(ok);
    }
    if (ENV.GWG_WATCH_AT && i.addr === parseInt(ENV.GWG_WATCH_AT, 16)) {   // debugging aid: the first time ebp holds the bad value here, keep the pc, esi and eax at guest 0x3010
      const ok = fresh('watchok');
      a.li32fixed(11, 0x80000001); a.cmplw(G[5], 11); a.bne(ok);
      a.lwz(11, 0x3010, BASE); a.cmpwi(11, 0); a.bne(ok);
      a.li32fixed(12, i.addr); a.stw(12, 0x3010, BASE); a.stw(G[6], 0x3014, BASE); a.stw(G[0], 0x3018, BASE);
      a.label(ok);
    }
    if (ENV.GWG_TRACE_RANGE) { const [lo, hi] = ENV.GWG_TRACE_RANGE.split('-').map((v) => parseInt(v, 16)); if (i.addr >= lo && i.addr < hi) { ringNote(a, (i.addr | 0x20000000) >>> 0); ringNoteReg(a, G[5]); ringNoteReg(a, G[4]); } }
    if (i.op === 'undef') { undefStub(a, i.addr); continue; }
    try { translateInsn(a, i, lab, inFn); } catch (e) { if (!(e instanceof Unsupported)) throw e; undefStub(a, i.addr); }
  }
  const usesFP = [...insns.values()].some((i) => i.op === 'fpu' || ['movss', 'movaps', 'bitps', 'ssarith', 'comiss', 'cvtsi2ss', 'cvtss2si', 'movd'].includes(i.op));
  return { asm: a, calls: [...calls], insnCount: insns.size, usesFP, addrs: [...insns.keys()] };
}

// Entry stub: r3 = pointer to the CPU block (big-endian words):
//   +0   eax ecx edx ebx esp ebp esi edi      (initial registers in, final registers out)
//   +32  x87 registers as 8 doubles (physical order)      r27 points here
//   +96  xmm0..xmm7, 16 bytes each: four 32-bit lanes, lane 0 first, each a native word holding the logical value
//   +224 x87 TOP (0..7), +228 status word, +232 control word
// r4 = guest memory base, r5 = PowerPC address of the function. The stack pointer for recovery goes to guest
// address 0x10, so a failed indirect call can unwind to `unwind` (see the dispatcher).
const FPB = 27, TOP8 = 28, PF = 29;
const XMM = 64, FTOP = 192, FSW = 196, FCW = 200;       // offsets from r27
function entryStub() {
  const a = new Asm();
  a.mflr(0); a.stwu(1, -112, 1); a.stw(0, 116, 1);
  for (let r = 14; r <= 29; r++) a.stw(r, 8 + (r - 14) * 4, 1);       // 8..68
  a.stw(3, 72, 1);
  for (let i = 0; i < 8; i++) a.lwz(14 + i, i * 4, 3);
  a.addi(FPB, 3, 32);
  a.lwz(TOP8, FTOP, FPB); a.slwi(TOP8, TOP8, 3);
  for (let r = ZF; r <= OF; r++) a.li(r, 0);
  a.li(PF, 0);
  a.mr(BASE, 4); a.mtctr(5);
  a.stw(1, 0x10, BASE);
  a.bctrl();
  a.label('unwind');
  a.lwz(3, 72, 1);
  for (let i = 0; i < 8; i++) a.stw(14 + i, i * 4, 3);
  a.srwi(TOP8, TOP8, 3); a.stw(TOP8, FTOP + 32, 3);
  for (let r = 14; r <= 29; r++) a.lwz(r, 8 + (r - 14) * 4, 1);
  a.li(3, 0);
  a.lwz(0, 116, 1); a.addi(1, 1, 112); a.mtlr(0); a.blr();
  return a;
}

// Indirect-call dispatcher: r4 = guest target address. Binary-searches the function table that follows it
// (entries: guest address, then the function's offset relative to the `here` point) and jumps there with LR intact.
// An address that is not a translated function traps. Returns { asm, hereIndex }.
function dispatchStub(count, tableDelta) {
  const a = new Asm();
  a.mflr(10);
  a.bl('here');
  a.label('here');
  const hereIndex = a.pc;
  a.mflr(9); a.mtlr(10);
  a.addi(9, 9, tableDelta);                  // r9 = the table
  a.li32fixed(6, count); a.li(5, 0);         // lo = r5, hi = r6
  a.label('loop');
  a.cmplw(5, 6); a.bc(4, 0, 'missing');      // lo >= hi: not found
  a.add(7, 5, 6); a.srwi(7, 7, 1);           // mid
  a.slwi(8, 7, 3); a.lwzx(10, 9, 8);         // key
  a.cmplw(10, 4);
  a.beq('found');
  a.bc(12, 0, 'less');                       // key < target
  a.mr(6, 7); a.b('loop');
  a.label('less');
  a.addi(5, 7, 1); a.b('loop');
  a.label('found');
  a.slwi(8, 7, 3); a.addi(8, 8, 4); a.lwzx(8, 9, 8); a.extsw(8, 8);
  a.addi(9, 9, -tableDelta);                 // back to `here`
  a.add(8, 8, 9); a.mtctr(8); a.bctr();
  a.label('missing');                        // not a translated function: unwind to the entry stub, eax = 0xBAD0CA11
  a.stw(4, 0x28, BASE);                      // and leave the address at guest 0x28 (a native word) for the engine to log
  a.lwz(1, 0x10, BASE); a.li32fixed(14, 0xBAD0CA11); a.bExternal('unwind');
  return { asm: a, hereIndex };
}

// Translate the closure of functions reachable from `roots`. Returns the code blob and the table of guest address -> offset.
// A stand-in for an imported function: the guest stack holds [return address][arguments]. It calls the engine's C
// entry (a native pointer the engine stores at guest 0x20) with (index, guest esp, guest memory), takes eax from the
// result and the stdcall pop size from guest 0x24, then returns like `ret N`.
function hostThunk(index, withRemainder) {
  const a = new Asm();
  a.mflr(0); a.stwu(1, -32, 1); a.stw(0, 36, 1);
  a.li32fixed(3, index); a.mr(4, ESP); a.mr(5, BASE);
  a.lwz(12, 0x20, BASE); a.mtctr(12); a.bctrl();
  a.mr(EAX, 3);
  a.li(T0, 0x34); a.lwbrx(EDX, BASE, T0);               // a 64-bit result's high word, left at guest 0x34 by the host
  if (withRemainder) { a.li(T0, 0x38); a.lwbrx(ECX, BASE, T0); a.li(T0, 0x3C); a.lwbrx(17, BASE, T0); }   // _aulldvrm: remainder in ebx:ecx
  a.li(T0, 0x24); a.lwbrx(A, BASE, T0);
  a.addi(ESP, ESP, 4); a.add(ESP, ESP, A);
  a.lwz(0, 36, 1); a.addi(1, 1, 32); a.mtlr(0); a.blr();
  return a;
}

function translateProgram(read8, roots, hostStubs, overrides) {
  const done = new Map();
  // functions replaced by a host stand-in (CRT helpers the translator can't do): guest address -> index into hostStubs
  for (const [addr, idx] of overrides || []) done.set(addr, { asm: hostThunk(idx, addr === 0x527320), calls: [], usesFP: false });
  const failed = new Map();
  const queue = [...roots];
  while (queue.length) {
    const f = queue.pop();
    if (done.has(f) || failed.has(f)) continue;
    try {
      const r = translateFunction(read8, f);
      done.set(f, r);
      for (const c of r.calls) queue.push(c);
    } catch (e) { failed.set(f, e.message); }
  }
  hostStubs = hostStubs || [];
  const codeAddrs = [...done.keys()].sort((x, y) => x - y);
  const fnAddrs = [...codeAddrs, ...hostStubs];        // stub addresses lie above the image, so the table stays sorted
  const stub = entryStub();
  // size the dispatcher once to learn its length, then build it for real
  const probe = dispatchStub(fnAddrs.length, 0);
  const tableDelta = (probe.asm.words.length - probe.hereIndex) * 4;
  const disp = dispatchStub(fnAddrs.length, tableDelta);
  const table = new Asm();
  for (let i = 0; i < fnAddrs.length * 2; i++) table.emit(0);
  const parts = [{ name: 'entry', asm: stub }, { name: 'dispatch', asm: disp.asm }, { name: 'table', asm: table }];
  // a direct call to a function that didn't translate must not fall into a branch-to-self: send it to the dispatcher with the
  // address in r4, which misses and unwinds (the engine then logs the address)
  const missing = new Set();
  for (const f of codeAddrs) for (const c of done.get(f).calls) if (!done.has(c) && !hostStubs.includes(c)) missing.add(c);
  for (const [addr] of failed) missing.add(addr);
  for (const addr of missing) { const t = new Asm(); t.li32fixed(4, addr); t.bExternal('dispatch'); parts.push({ name: addr, asm: t }); }
  for (const addr of codeAddrs) parts.push({ name: addr, asm: done.get(addr).asm });
  hostStubs.forEach((addr, i) => parts.push({ name: addr, asm: hostThunk(i) }));
  let off = 0;
  for (const p of parts) { p.offset = off; off += p.asm.words.length * 4; }
  const offsetOf = new Map(parts.map((p) => [p.name, p.offset]));
  offsetOf.set('unwind', offsetOf.get('entry') + stub.labels.get('unwind') * 4);
  const here = offsetOf.get('dispatch') + disp.hereIndex * 4;
  fnAddrs.forEach((addr, i) => {
    table.words[i * 2] = addr >>> 0;
    table.words[i * 2 + 1] = (offsetOf.get(addr) - here) >>> 0;
  });
  const words = [];
  const unresolved = new Set();
  for (const p of parts) {
    p.asm.resolve();
    for (const rel of p.asm.relocs) {
      const to = offsetOf.get(rel.target);
      if (to === undefined) { unresolved.add(rel.target); continue; }
      const disp2 = to - (p.offset + rel.at * 4);
      p.asm.words[rel.at] = ((p.asm.words[rel.at] | (disp2 & 0x03FFFFFC)) >>> 0);
    }
    for (const w of p.asm.words) words.push(w);
  }
  // functions that use float code themselves or through anything they call
  const fp = new Set(codeAddrs.filter((f) => done.get(f).usesFP));
  for (let changed = true; changed;) {
    changed = false;
    for (const f of codeAddrs) if (!fp.has(f) && done.get(f).calls.some((c) => fp.has(c))) { fp.add(f); changed = true; }
  }
  return { words, offsets: offsetOf, failed, unresolved: [...unresolved], fp };
}

if (typeof module !== 'undefined') module.exports = { MATH_FN, translateProgram, translateFunction, entryStub, Unsupported };
