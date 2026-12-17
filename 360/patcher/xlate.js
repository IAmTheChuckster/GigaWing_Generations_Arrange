// x86-32 -> PowerPC translation, in plain JS so the web patcher can run it on the player's own game.exe.
//
// Guest state lives in PowerPC registers:
//   eax ecx edx ebx esp ebp esi edi = r14..r21     guest memory base = r22
//   zf sf cf of = r23..r26 (each 0 or 1)           r3..r10 = scratch
// Guest memory keeps its x86 byte order: loads and stores use the byte-reversed forms (lwbrx, stwbrx).
// Only the low 32 bits of a register matter (Xenon is 64-bit), so every address is clamped with clrlwi.
// Every translated function keeps the guest's own call frame on the guest stack and uses LR for control flow.
// Not tracked: the parity and auxiliary flags (a function that reads them is refused).
'use strict';
const { Asm } = require('./ppc.js');
const { decode } = require('./x86.js');

const G = [14, 15, 16, 17, 18, 19, 20, 21];
const EAX = 14, ECX = 15, EDX = 16, ESP = 18, EBP = 19, ESI = 20, EDI = 21;
const BASE = 22, ZF = 23, SF = 24, CF = 25, OF = 26;
const T0 = 3, A = 4, B = 5, RES = 6, X = 7, Y = 8;

class Unsupported extends Error {}

function bitTo(a, dst, src, bit) { a.rlwinm(dst, src, (32 - bit) & 31, 31, 31); }
function trunc(a, r, w) { if (w === 8) a.clrlwi(r, r, 24); else if (w === 16) a.clrlwi(r, r, 16); }
let uniq = 0;
const fresh = (p) => p + (uniq++);

// Effective address of a memory operand into r3 (32-bit clamped).
function ea(a, m) {
  const disp = m.disp | 0;
  if (m.base === null) a.li32(T0, disp >>> 0);
  else if (disp >= -32768 && disp <= 32767) a.addi(T0, G[m.base], disp);
  else { a.li32(T0, disp >>> 0); a.add(T0, T0, G[m.base]); }
  if (m.index !== null) {
    const sh = Math.log2(m.scale);
    if (sh) { a.slwi(X, G[m.index], sh); a.add(T0, T0, X); } else a.add(T0, T0, G[m.index]);
  }
  a.clrlwi(T0, T0, 0);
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
  if (w === 32) a.stwbrx(src, BASE, T0); else if (w === 16) a.sthbrx(src, BASE, T0); else a.stbx(src, BASE, T0);
}

// Flags after res = a op b (a in r4, b in r5, res in r6, all already truncated to w bits).
function flags(a, kind, w, keepCarry) {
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
    default: throw new Unsupported('condition ' + cc + ' (parity flag is not tracked)');
  }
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
  if (rep) { a.label(top); a.cmpwi(ECX, 0); a.beq(end); }
  const srcEa = (r) => a.clrlwi(T0, r, 0);
  const load = (dst, raw) => {              // from [T0]
    if (raw) { if (w === 32) a.lwzx(dst, BASE, T0); else if (w === 16) a.lhzx(dst, BASE, T0); else a.lbzx(dst, BASE, T0); }
    else if (w === 32) a.lwbrx(dst, BASE, T0); else if (w === 16) a.lhbrx(dst, BASE, T0); else a.lbzx(dst, BASE, T0);
  };
  switch (i.op) {
    case 'movs':
      srcEa(ESI); load(A, true);
      a.clrlwi(T0, EDI, 0);
      if (w === 32) a.stwx(A, BASE, T0); else if (w === 16) a.sthx(A, BASE, T0); else a.stbx(A, BASE, T0);
      a.addi(ESI, ESI, sz); a.addi(EDI, EDI, sz);
      break;
    case 'stos':
      a.clrlwi(T0, EDI, 0);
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
      a.addi(ESP, ESP, -4); a.stwbrx(s, BASE, ESP); return;
    }
    case 'pop': {
      a.lwbrx(A, BASE, ESP); a.addi(ESP, ESP, 4); write(a, i.dst, 32, A); return;
    }
    case 'jcc': {
      if (!inFn.has(i.target)) throw new Unsupported('conditional branch out of the function');
      const positive = condition(a, i.cc);
      a.cmpwi(X, 0);
      if (positive) a.bne(lab(i.target)); else a.beq(lab(i.target));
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
      if (inFn.has(i.target)) a.b(lab(i.target));
      else { epilogue(a); a.bExternal(i.target); }       // tail call into another translated function
      return;
    }
    case 'call': {
      a.li32(A, (i.addr + i.len) >>> 0);
      a.addi(ESP, ESP, -4); a.stwbrx(A, BASE, ESP);
      a.blExternal(i.target);
      return;
    }
    case 'icall': {
      const t = read(a, i.src, 32, B); if (t !== B) a.mr(B, t);
      a.li32(A, (i.addr + i.len) >>> 0);
      a.addi(ESP, ESP, -4); a.stwbrx(A, BASE, ESP);
      a.mr(A, B);
      a.blExternal('dispatch');
      return;
    }
    case 'ret': {
      a.addi(ESP, ESP, 4 + i.pop); epilogue(a); a.blr(); return;
    }
    case 'movs': case 'stos': case 'cmps': case 'scas': stringOp(a, i); return;
    default: throw new Unsupported('instruction ' + i.op);
  }
}

// Translate one function. Returns { asm, calls } with calls = guest addresses it needs translated too.
function translateFunction(read8, start) {
  const insns = new Map();
  const work = [start];
  while (work.length) {
    let at = work.pop();
    while (!insns.has(at)) {
      const i = decode(read8, at);
      insns.set(at, i);
      if (i.op === 'jcc') work.push(i.target);
      if (i.op === 'jmp') { if (i.target >= start) work.push(i.target); break; }     // below the start: a tail call into another function
      if (i.op === 'ret' || i.op === 'int3' || i.op === 'ijmp') break;
      at += i.len;
    }
  }
  const inFn = new Set([...insns.keys()]);
  const a = new Asm();
  const lab = (addr) => 'L' + addr.toString(16);
  prologue(a);
  const calls = new Set();
  for (const addr of [...insns.keys()].sort((x, y) => x - y)) {
    const i = insns.get(addr);
    a.label(lab(addr));
    if (i.op === 'jmp' && !inFn.has(i.target)) calls.add(i.target);
    if (i.op === 'call') calls.add(i.target);
    translateInsn(a, i, lab, inFn);
  }
  return { asm: a, calls: [...calls], insnCount: insns.size };
}

// Entry stub: r3 = pointer to a block of 8 big-endian words (eax ecx edx ebx esp ebp esi edi) used for the guest's
// initial registers and overwritten with the final ones, r4 = guest memory base, r5 = PowerPC address of the
// function. The stack pointer for recovery goes to guest address 0x10, so a failed indirect call can unwind to
// `unwind` (see the dispatcher).
function entryStub() {
  const a = new Asm();
  a.mflr(0); a.stwu(1, -96, 1); a.stw(0, 100, 1);
  for (let r = 14; r <= 26; r++) a.stw(r, 8 + (r - 14) * 4, 1);
  a.stw(3, 60, 1);
  for (let i = 0; i < 8; i++) a.lwz(14 + i, i * 4, 3);
  for (let r = ZF; r <= OF; r++) a.li(r, 0);
  a.mr(BASE, 4); a.mtctr(5);
  a.stw(1, 0x10, BASE);
  a.bctrl();
  a.label('unwind');
  a.lwz(3, 60, 1);
  for (let i = 0; i < 8; i++) a.stw(14 + i, i * 4, 3);
  for (let r = 14; r <= 26; r++) a.lwz(r, 8 + (r - 14) * 4, 1);
  a.li(3, 0);
  a.lwz(0, 100, 1); a.addi(1, 1, 96); a.mtlr(0); a.blr();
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
  a.lwz(1, 0x10, BASE); a.li32fixed(14, 0xBAD0CA11); a.bExternal('unwind');
  return { asm: a, hereIndex };
}

// Translate the closure of functions reachable from `roots`. Returns the code blob and the table of guest address -> offset.
function translateProgram(read8, roots) {
  const done = new Map();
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
  const fnAddrs = [...done.keys()].sort((x, y) => x - y);
  const stub = entryStub();
  // size the dispatcher once to learn its length, then build it for real
  const probe = dispatchStub(fnAddrs.length, 0);
  const tableDelta = (probe.asm.words.length - probe.hereIndex) * 4;
  const disp = dispatchStub(fnAddrs.length, tableDelta);
  const table = new Asm();
  for (let i = 0; i < fnAddrs.length * 2; i++) table.emit(0);
  const parts = [{ name: 'entry', asm: stub }, { name: 'dispatch', asm: disp.asm }, { name: 'table', asm: table }];
  for (const addr of fnAddrs) parts.push({ name: addr, asm: done.get(addr).asm });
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
  return { words, offsets: offsetOf, failed, unresolved: [...unresolved] };
}

if (typeof module !== 'undefined') module.exports = { translateProgram, translateFunction, entryStub, Unsupported };
