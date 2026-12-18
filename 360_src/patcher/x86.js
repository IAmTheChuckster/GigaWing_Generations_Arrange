// A small x86-32 decoder: the integer subset. Unknown opcodes throw, so nothing is silently mistranslated.
// Operands: {t:'r',r,w} register (w = 8, 16 or 32; for w=8, r 4-7 are ah,ch,dh,bh), {t:'m',base,index,scale,disp,w}
// memory, {t:'i',v} immediate. `rep` is 'rep' | 'repne' on string instructions.
'use strict';

const ALU = ['add', 'or', 'adc', 'sbb', 'and', 'sub', 'xor', 'cmp'];
const SHIFT = ['rol', 'ror', 'rcl', 'rcr', 'shl', 'shr', 'shl', 'sar'];
const CC = ['o', 'no', 'b', 'ae', 'e', 'ne', 'be', 'a', 's', 'ns', 'p', 'np', 'l', 'ge', 'le', 'g'];

function decode(read8, addr) {
  let p = addr;
  const u8 = () => read8(p++);
  const s8 = () => (u8() << 24) >> 24;
  const u16 = () => u8() | (u8() << 8);
  const u32 = () => (u8() | (u8() << 8) | (u8() << 16) | (u8() << 24)) >>> 0;
  const s32 = () => u32() | 0;

  let W = 32, rep = null, seg = null;
  let op;
  for (;;) {
    op = u8();
    if (op === 0x66) W = 16;
    else if (op === 0xF3) rep = 'rep';
    else if (op === 0xF2) rep = 'repne';
    else if (op === 0x64) seg = 'fs';
    else if (op === 0x65 || op === 0x2E || op === 0x3E || op === 0x26 || op === 0x36 || op === 0xF0) {
      throw new Error('prefix ' + op.toString(16));
    } else break;
  }
  const iv = () => (W === 16 ? u16() : u32());       // an Iv immediate

  function modrm(w) {
    const m = u8();
    const mod = m >> 6, reg = (m >> 3) & 7, rm = m & 7;
    let rmOp;
    if (mod === 3) rmOp = { t: 'r', r: rm, w };
    else {
      let base = rm, index = null, scale = 1, disp = 0;
      if (rm === 4) {
        const sib = u8();
        scale = 1 << (sib >> 6);
        const idx = (sib >> 3) & 7;
        index = idx === 4 ? null : idx;
        base = sib & 7;
        if (base === 5 && mod === 0) { base = null; disp = s32(); }
      } else if (rm === 5 && mod === 0) { base = null; disp = s32(); }
      if (mod === 1) disp = s8();
      else if (mod === 2) disp = s32();
      rmOp = { t: 'm', base, index, scale, disp, w };
      if (seg) rmOp.seg = seg;
    }
    return { reg, rm: rmOp };
  }
  const R = (r, w) => ({ t: 'r', r, w });
  const I = (v) => ({ t: 'i', v: v >>> 0 });
  const out = (o) => Object.assign({ addr, len: p - addr, rep }, o);
  const m8 = () => modrm(8);
  const mv = () => modrm(W);

  if (op < 0x40 && (op & 7) < 6) {
    const name = ALU[(op >> 3) & 7], f = op & 7;
    if (f === 0) { const m = m8(); return out({ op: name, w: 8, dst: m.rm, src: R(m.reg, 8) }); }
    if (f === 1) { const m = mv(); return out({ op: name, w: W, dst: m.rm, src: R(m.reg, W) }); }
    if (f === 2) { const m = m8(); return out({ op: name, w: 8, dst: R(m.reg, 8), src: m.rm }); }
    if (f === 3) { const m = mv(); return out({ op: name, w: W, dst: R(m.reg, W), src: m.rm }); }
    if (f === 4) return out({ op: name, w: 8, dst: R(0, 8), src: I(u8()) });
    return out({ op: name, w: W, dst: R(0, W), src: I(iv()) });
  }
  if (op >= 0x40 && op <= 0x47) return out({ op: 'inc', w: W, dst: R(op - 0x40, W) });
  if (op >= 0x48 && op <= 0x4F) return out({ op: 'dec', w: W, dst: R(op - 0x48, W) });
  if (op >= 0x50 && op <= 0x57) return out({ op: 'push', src: R(op - 0x50, 32) });
  if (op >= 0x58 && op <= 0x5F) return out({ op: 'pop', dst: R(op - 0x58, 32) });
  if (op === 0x68) return out({ op: 'push', src: I(u32()) });
  if (op === 0x69) { const m = mv(); return out({ op: 'imul3', w: W, dst: R(m.reg, W), src: m.rm, imm: I(iv()) }); }
  if (op === 0x6A) return out({ op: 'push', src: I(s8()) });
  if (op === 0x6B) { const m = mv(); return out({ op: 'imul3', w: W, dst: R(m.reg, W), src: m.rm, imm: I(s8()) }); }
  if (op >= 0x70 && op <= 0x7F) { const d = s8(); return out({ op: 'jcc', cc: CC[op - 0x70], target: (p + d) >>> 0 }); }
  if (op === 0x80 || op === 0x81 || op === 0x83) {
    const w = op === 0x80 ? 8 : W;
    const m = modrm(w);
    const imm = op === 0x81 ? iv() : op === 0x83 ? s8() : u8();
    return out({ op: ALU[m.reg], w, dst: m.rm, src: I(imm) });
  }
  if (op === 0x84) { const m = m8(); return out({ op: 'test', w: 8, dst: m.rm, src: R(m.reg, 8) }); }
  if (op === 0x85) { const m = mv(); return out({ op: 'test', w: W, dst: m.rm, src: R(m.reg, W) }); }
  if (op === 0x86) { const m = m8(); return out({ op: 'xchg', w: 8, dst: m.rm, src: R(m.reg, 8) }); }
  if (op === 0x87) { const m = mv(); return out({ op: 'xchg', w: W, dst: m.rm, src: R(m.reg, W) }); }
  if (op === 0x88) { const m = m8(); return out({ op: 'mov', w: 8, dst: m.rm, src: R(m.reg, 8) }); }
  if (op === 0x89) { const m = mv(); return out({ op: 'mov', w: W, dst: m.rm, src: R(m.reg, W) }); }
  if (op === 0x8A) { const m = m8(); return out({ op: 'mov', w: 8, dst: R(m.reg, 8), src: m.rm }); }
  if (op === 0x8B) { const m = mv(); return out({ op: 'mov', w: W, dst: R(m.reg, W), src: m.rm }); }
  if (op === 0x8D) { const m = modrm(32); if (m.rm.t !== 'm') throw new Error('lea of a register'); return out({ op: 'lea', dst: R(m.reg, 32), src: m.rm }); }
  if (op === 0x90 || op === 0x9B) return out({ op: 'nop' });                // fwait: nothing is pending here
  if (op >= 0x91 && op <= 0x97) return out({ op: 'xchg', w: W, dst: R(0, W), src: R(op - 0x90, W) });
  if (op === 0x9E) return out({ op: 'sahf' });
  if (op === 0x9C) return out({ op: 'pushfd' });
  if (op === 0x9D) return out({ op: 'popfd' });
  if (op === 0x9F) return out({ op: 'lahf' });
  if (op === 0x98) return out({ op: W === 16 ? 'cbw' : 'cwde' });
  if (op === 0x99) return out({ op: W === 16 ? 'cwd' : 'cdq' });
  if (op === 0xA0 || op === 0xA1 || op === 0xA2 || op === 0xA3) {
    const w = (op & 1) ? W : 8, a = u32();
    const mem = { t: 'm', base: null, index: null, scale: 1, disp: a | 0, w };
    if (seg) mem.seg = seg;
    return op < 0xA2 ? out({ op: 'mov', w, dst: R(0, w), src: mem }) : out({ op: 'mov', w, dst: mem, src: R(0, w) });
  }
  if (op === 0xA4) return out({ op: 'movs', w: 8 });
  if (op === 0xA5) return out({ op: 'movs', w: W });
  if (op === 0xA6) return out({ op: 'cmps', w: 8 });
  if (op === 0xA7) return out({ op: 'cmps', w: W });
  if (op === 0xA8) return out({ op: 'test', w: 8, dst: R(0, 8), src: I(u8()) });
  if (op === 0xA9) return out({ op: 'test', w: W, dst: R(0, W), src: I(iv()) });
  if (op === 0xAA) return out({ op: 'stos', w: 8 });
  if (op === 0xAB) return out({ op: 'stos', w: W });
  if (op === 0xAE) return out({ op: 'scas', w: 8 });
  if (op === 0xAF) return out({ op: 'scas', w: W });
  if (op >= 0xB0 && op <= 0xB7) return out({ op: 'mov', w: 8, dst: R(op - 0xB0, 8), src: I(u8()) });
  if (op >= 0xB8 && op <= 0xBF) return out({ op: 'mov', w: W, dst: R(op - 0xB8, W), src: I(iv()) });
  if (op === 0xC0 || op === 0xC1 || op === 0xD0 || op === 0xD1 || op === 0xD2 || op === 0xD3) {
    const w = (op & 1) ? W : 8;
    const m = modrm(w);
    const cnt = op < 0xD0 ? I(u8()) : (op < 0xD2 ? I(1) : R(1, 8));      // imm8, 1, or cl
    return out({ op: SHIFT[m.reg], w, dst: m.rm, src: cnt });
  }
  if (op === 0xC2) return out({ op: 'ret', pop: u16() });
  if (op === 0xC3) return out({ op: 'ret', pop: 0 });
  if (op === 0xC6) { const m = m8(); if (m.reg) throw new Error('C6 /' + m.reg); return out({ op: 'mov', w: 8, dst: m.rm, src: I(u8()) }); }
  if (op === 0xC7) { const m = mv(); if (m.reg) throw new Error('C7 /' + m.reg); return out({ op: 'mov', w: W, dst: m.rm, src: I(iv()) }); }
  if (op === 0xC9) return out({ op: 'leave' });
  if (op === 0xCC) return out({ op: 'int3' });
  if (op === 0xE8) { const d = s32(); return out({ op: 'call', target: (p + d) >>> 0 }); }
  if (op === 0xE9) { const d = s32(); return out({ op: 'jmp', target: (p + d) >>> 0 }); }
  if (op === 0xEB) { const d = s8(); return out({ op: 'jmp', target: (p + d) >>> 0 }); }
  if (op === 0xF6 || op === 0xF7) {
    const w = op === 0xF6 ? 8 : W;
    const m = modrm(w);
    switch (m.reg) {
      case 0: case 1: return out({ op: 'test', w, dst: m.rm, src: I(w === 8 ? u8() : iv()) });
      case 2: return out({ op: 'not', w, dst: m.rm });
      case 3: return out({ op: 'neg', w, dst: m.rm });
      case 4: return out({ op: 'mul', w, src: m.rm });
      case 5: return out({ op: 'imul1', w, src: m.rm });
      case 6: return out({ op: 'div', w, src: m.rm });
      default: return out({ op: 'idiv', w, src: m.rm });
    }
  }
  if (op === 0xFC) return out({ op: 'cld' });
  if (op === 0xFE || op === 0xFF) {
    const w = op === 0xFE ? 8 : W;
    const m = modrm(op === 0xFF ? 32 : 8);
    if (m.reg === 0) return out({ op: 'inc', w, dst: m.rm });
    if (m.reg === 1) return out({ op: 'dec', w, dst: m.rm });
    if (op === 0xFF && m.reg === 2) return out({ op: 'icall', src: m.rm });
    if (op === 0xFF && m.reg === 4) return out({ op: 'ijmp', src: m.rm });
    if (op === 0xFF && m.reg === 6) return out({ op: 'push', src: m.rm });
    throw new Error('opcode ' + op.toString(16) + ' /' + m.reg);
  }
  if (op >= 0xD8 && op <= 0xDF) {
    const m = modrm(32);
    const mem = m.rm.t === 'm' ? m.rm : null;
    const idx = m.rm.t === 'r' ? m.rm.r : 0;
    const AR = ['fadd', 'fmul', 'fcom', 'fcomp', 'fsub', 'fsubr', 'fdiv', 'fdivr'];
    const F = (name, extra) => out(Object.assign({ op: 'fpu', name, mem, idx }, extra || {}));
    if (mem) {
      switch (op) {
        case 0xD8: return F(AR[m.reg], { sz: 4, kind: 'f' });
        case 0xDC: return F(AR[m.reg], { sz: 8, kind: 'f' });
        case 0xDA: return F('i' + AR[m.reg], { sz: 4, kind: 'i' });
        case 0xDE: return F('i' + AR[m.reg], { sz: 2, kind: 'i' });
        case 0xD9:
          if (m.reg === 0) return F('fld', { sz: 4, kind: 'f' });
          if (m.reg === 2) return F('fst', { sz: 4, kind: 'f' });
          if (m.reg === 3) return F('fstp', { sz: 4, kind: 'f' });
          if (m.reg === 5) return F('fldcw');
          if (m.reg === 7) return F('fnstcw');
          break;
        case 0xDD:
          if (m.reg === 0) return F('fld', { sz: 8, kind: 'f' });
          if (m.reg === 2) return F('fst', { sz: 8, kind: 'f' });
          if (m.reg === 3) return F('fstp', { sz: 8, kind: 'f' });
          if (m.reg === 7) return F('fnstsw');
          break;
        case 0xDB:
          if (m.reg === 0) return F('fild', { sz: 4 });
          if (m.reg === 2) return F('fist', { sz: 4 });
          if (m.reg === 3) return F('fistp', { sz: 4 });
          break;
        case 0xDF:
          if (m.reg === 0) return F('fild', { sz: 2 });
          if (m.reg === 2) return F('fist', { sz: 2 });
          if (m.reg === 3) return F('fistp', { sz: 2 });
          if (m.reg === 5) return F('fild', { sz: 8 });
          if (m.reg === 7) return F('fistp', { sz: 8 });
          break;
      }
      throw new Error('x87 ' + op.toString(16) + ' /' + m.reg + ' memory');
    }
    switch (op) {
      case 0xD8: if (m.reg === 2 || m.reg === 3) return F(AR[m.reg]); return F(AR[m.reg], { dst0: true });
      case 0xDC: if (m.reg === 2 || m.reg === 3) break;
        // DC E0 is fsubr st(i),st and DC E8 fsub, DC F0 fdivr and DC F8 fdiv: the reverse of D8
        return F(['fadd', 'fmul', '', '', 'fsubr', 'fsub', 'fdivr', 'fdiv'][m.reg], { dst0: false });
      case 0xDE:
        if (m.reg === 3 && idx === 1) return F('fcompp');
        if (m.reg === 2 || m.reg === 3) break;
        return F(['fadd', 'fmul', '', '', 'fsubr', 'fsub', 'fdivr', 'fdiv'][m.reg], { dst0: false, pop: true });
      case 0xDA:
        if (m.reg === 5 && idx === 1) return F('fcompp');       // fucompp: unordered is treated like ordered
        break;
      case 0xD9:
        if (m.reg === 0) return F('fld', { reg: true });
        if (m.reg === 1) return F('fxch');
        if (m.reg === 2 && idx === 0) return F('fnop');
        if (m.reg === 4) { const n = ['fchs', 'fabs', null, null, 'ftst'][idx]; if (n) return F(n); }
        if (m.reg === 5) { const n = ['fld1', 'fldl2t', 'fldl2e', 'fldpi', 'fldlg2', 'fldln2', 'fldz'][idx]; if (n) return F(n); }
        if (m.reg === 7 && idx === 2) return F('fsqrt');
        if (m.reg === 7 && idx === 4) return F('frndint');
        if (m.reg === 7 && idx === 6) return F('fsin');
        if (m.reg === 7 && idx === 7) return F('fcos');
        if (m.reg === 6 && idx === 3) return F('fpatan');
        if (m.reg === 6 && idx === 2) return F('fptan');
        if (m.reg === 6 && idx === 0) return F('f2xm1');
        if (m.reg === 6 && idx === 1) return F('fyl2x');
        if (m.reg === 6 && idx === 5) return F('fprem1');
        if (m.reg === 7 && idx === 0) return F('fprem');
        if (m.reg === 7 && idx === 1) return F('fyl2xp1');
        if (m.reg === 7 && idx === 5) return F('fscale');
        break;
      case 0xDD:
        if (m.reg === 2) return F('fst', { reg: true });
        if (m.reg === 3) return F('fstp', { reg: true });
        break;
      case 0xDF:
        if (m.reg === 4 && idx === 0) return F('fnstsw');
        if (m.reg === 5) return F('fcomi', { pop: true });
        if (m.reg === 6) return F('fcomi', { pop: true });
        break;
      case 0xDB:
        if (m.reg === 4 && idx === 2) return F('fnclex');
        if (m.reg === 4 && idx === 3) return F('fninit');
        if (m.reg === 5 || m.reg === 6) return F('fcomi', { pop: false });
        break;
    }
    throw new Error('x87 ' + op.toString(16) + ' ' + m.reg + ' ' + idx);
  }
  if (op === 0x0F) {
    const o2 = u8();
    {
      const ss = rep === 'rep';
      const X = (r) => ({ t: 'x', r });
      const sm = () => { const m = modrm(32); return { reg: X(m.reg), rm: m.rm.t === 'r' ? X(m.rm.r) : m.rm }; };
      if (o2 === 0xAE) {           // ldmxcsr / stmxcsr (the CRT checks the SSE control word): treated as an x87-style memory op
        const m = modrm(32);
        if (m.rm.t === 'm' && (m.reg === 2 || m.reg === 3)) return out({ op: 'fpu', name: m.reg === 3 ? 'stmxcsr' : 'ldmxcsr', mem: m.rm, idx: 0 });
        throw new Error('opcode 0F ae /' + m.reg);
      }
      if (o2 === 0x10 || o2 === 0x11) {
        if (W === 16) throw new Error('movupd');
        const m = sm();
        const name = ss ? 'movss' : 'movaps';
        return o2 === 0x10 ? out({ op: name, dst: m.reg, src: m.rm }) : out({ op: name, dst: m.rm, src: m.reg });
      }
      if (o2 === 0x28 || o2 === 0x29) { if (W === 16) throw new Error('movapd'); const m = sm(); return o2 === 0x28 ? out({ op: 'movaps', dst: m.reg, src: m.rm }) : out({ op: 'movaps', dst: m.rm, src: m.reg }); }
      if (o2 >= 0x54 && o2 <= 0x57 && W !== 16) { const m = sm(); return out({ op: 'bitps', name: ['and', 'andn', 'or', 'xor'][o2 - 0x54], dst: m.reg, src: m.rm }); }
      if (ss && (o2 === 0x51 || o2 === 0x58 || o2 === 0x59 || o2 === 0x5C || o2 === 0x5E)) {
        const m = sm(); return out({ op: 'ssarith', name: { 0x51: 'sqrt', 0x58: 'add', 0x59: 'mul', 0x5C: 'sub', 0x5E: 'div' }[o2], dst: m.reg, src: m.rm });
      }
      if ((o2 === 0x2E || o2 === 0x2F) && W !== 16 && !rep) { const m = sm(); return out({ op: 'comiss', dst: m.reg, src: m.rm }); }
      if (o2 === 0x2A && ss) { const m = modrm(32); return out({ op: 'cvtsi2ss', dst: X(m.reg), src: m.rm }); }
      if ((o2 === 0x2C || o2 === 0x2D) && ss) { const m = sm(); return out({ op: 'cvtss2si', trunc: o2 === 0x2C, dst: R(m.reg.r, 32), src: m.rm }); }
      if (o2 === 0x6E && W === 16) { const m = modrm(32); return out({ op: 'movd', dst: X(m.reg), src: m.rm }); }
      if (o2 === 0x7E && W === 16) { const m = modrm(32); return out({ op: 'movd', dst: m.rm, src: X(m.reg) }); }
    }
    if (o2 >= 0x80 && o2 <= 0x8F) { const d = s32(); return out({ op: 'jcc', cc: CC[o2 - 0x80], target: (p + d) >>> 0 }); }
    if (o2 >= 0x90 && o2 <= 0x9F) { const m = m8(); return out({ op: 'setcc', cc: CC[o2 - 0x90], dst: m.rm }); }
    if (o2 >= 0x40 && o2 <= 0x4F) { const m = mv(); return out({ op: 'cmovcc', cc: CC[o2 - 0x40], w: W, dst: R(m.reg, W), src: m.rm }); }
    if (o2 === 0xA2) return out({ op: 'cpuid' });
    if (o2 === 0xAF) { const m = mv(); return out({ op: 'imul2', w: W, dst: R(m.reg, W), src: m.rm }); }
    if (o2 === 0xB6) { const m = m8(); return out({ op: 'movzx', w: W, sw: 8, dst: R(m.reg, W), src: m.rm }); }
    if (o2 === 0xB7) { const m = modrm(16); return out({ op: 'movzx', w: 32, sw: 16, dst: R(m.reg, 32), src: m.rm }); }
    if (o2 === 0xBE) { const m = m8(); return out({ op: 'movsx', w: W, sw: 8, dst: R(m.reg, W), src: m.rm }); }
    if (o2 === 0xBF) { const m = modrm(16); return out({ op: 'movsx', w: 32, sw: 16, dst: R(m.reg, 32), src: m.rm }); }
    throw new Error('opcode 0F ' + o2.toString(16));
  }
  throw new Error('opcode ' + op.toString(16));
}

if (typeof module !== 'undefined') module.exports = { decode };
