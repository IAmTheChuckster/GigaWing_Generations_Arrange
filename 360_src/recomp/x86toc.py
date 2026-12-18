"""
x86toc — static recompiler prototype: translates functions of game.exe (32-bit x86) to C.

Each x86 function becomes `void f_XXXXXXXX(cpu_t *c)`. Registers live in C locals, flags are
computed per instruction into locals (the C compiler drops the unused ones), and every memory
access goes through runtime.h's rd/wr helpers, so the same output can later target the 360.

Prototype scope: integer instructions, the scalar/packed SSE subset the game uses, leaf
functions only (no calls, no x87, no jump tables). Anything else is reported as the reason
a function was skipped, which gives the to-do list for the full translator.

Usage: python x86toc.py game.exe out_dir
  writes out_dir/gen.c (translated functions), out_dir/gen_list.h (table for the harness)
  and prints coverage statistics.
"""
import struct, sys, os, collections, re
from capstone import Cs, CS_ARCH_X86, CS_MODE_32
from capstone import x86_const as X

IMAGE_BASE = 0x400000


class Unsupported(Exception):
    pass


# ---------------------------------------------------------------- PE loading
IMAGE_SECS = []          # (virtual address, raw bytes, name) of every section, for reading jump tables
JUMPTABLES = {}          # address of an indirect jmp -> list of target addresses


def read32(va):
    for base, data, name in IMAGE_SECS:
        if base <= va and va + 4 <= base + len(data):
            return struct.unpack_from('<I', data, va - base)[0]
    return None


def load_pe(path):
    d = open(path, 'rb').read()
    pe = struct.unpack_from('<I', d, 0x3c)[0]
    nsec = struct.unpack_from('<H', d, pe + 6)[0]
    opt = pe + 24
    secs = []
    for i in range(nsec):
        name, vsz, va, rsz, roff = struct.unpack_from('<8sIIII', d, opt + 224 + i * 40)
        secs.append((name.rstrip(b'\0').decode(), va, vsz, roff, rsz))
    IMAGE_SECS.clear()
    for name, va, vsz, roff, rsz in secs:
        IMAGE_SECS.append((IMAGE_BASE + va, d[roff:roff + min(rsz, vsz)], name))
    text = next(s for s in secs if s[0] == '.text')
    code = d[text[3]:text[3] + text[4]]
    return code, IMAGE_BASE + text[1], secs


# ---------------------------------------------------------------- operands
R32 = ['eax', 'ecx', 'edx', 'ebx', 'esp', 'ebp', 'esi', 'edi']
R16 = {'ax': 'eax', 'cx': 'ecx', 'dx': 'edx', 'bx': 'ebx', 'sp': 'esp', 'bp': 'ebp', 'si': 'esi', 'di': 'edi'}
R8L = {'al': 'eax', 'cl': 'ecx', 'dl': 'edx', 'bl': 'ebx'}
R8H = {'ah': 'eax', 'ch': 'ecx', 'dh': 'edx', 'bh': 'ebx'}


def reg_get(n):
    if n in R32: return n
    if n in R16: return '(%s & 0xffff)' % R16[n]
    if n in R8L: return '(%s & 0xff)' % R8L[n]
    if n in R8H: return '((%s >> 8) & 0xff)' % R8H[n]
    raise Unsupported('reg ' + n)


def reg_set(n, v):
    if n in R32: return '%s = (u32)(%s);' % (n, v)
    if n in R16: r = R16[n]; return '%s = (%s & 0xffff0000u) | ((u32)(%s) & 0xffff);' % (r, r, v)
    if n in R8L: r = R8L[n]; return '%s = (%s & 0xffffff00u) | ((u32)(%s) & 0xff);' % (r, r, v)
    if n in R8H: r = R8H[n]; return '%s = (%s & 0xffff00ffu) | (((u32)(%s) & 0xff) << 8);' % (r, r, v)
    raise Unsupported('reg ' + n)


class Ctx:
    def __init__(self, insn):
        self.i = insn

    def rn(self, r):
        return self.i.reg_name(r)

    def addr(self, op):
        m = op.mem
        parts = []
        if m.segment != 0:
            if self.rn(m.segment) != 'fs': raise Unsupported('segment ' + self.rn(m.segment))
            parts.append('g_fs_base')      # thread information block (SEH chain, TLS, stack limits)
        if m.base: parts.append(reg_get(self.rn(m.base)))
        if m.index:
            parts.append('%s * %d' % (reg_get(self.rn(m.index)), m.scale))
        if m.disp or not parts: parts.append('0x%xu' % (m.disp & 0xffffffff))
        return '(u32)(' + ' + '.join(parts) + ')'

    def get(self, op, size=None):
        size = size or op.size
        if op.type == X.X86_OP_REG:
            n = self.rn(op.reg)
            if n.startswith(('xmm', 'mm', 'st')): raise Unsupported('simd/fpu reg as int')
            return reg_get(n)
        if op.type == X.X86_OP_IMM:
            return '0x%xu' % (op.imm & ((1 << (size * 8)) - 1))
        if op.type == X.X86_OP_MEM:
            return 'rd%d(%s)' % (size * 8, self.addr(op))
        raise Unsupported('operand')

    def set(self, op, v):
        if op.type == X.X86_OP_REG:
            return reg_set(self.rn(op.reg), v)
        if op.type == X.X86_OP_MEM:
            return 'wr%d(%s, %s);' % (op.size * 8, self.addr(op), v)
        raise Unsupported('dest')

    def xreg(self, op):
        if op.type != X.X86_OP_REG: raise Unsupported('expected xmm register')
        n = self.rn(op.reg)
        if not n.startswith('xmm'): raise Unsupported('expected xmm')
        return 'x' + n[3:]


MASKS = {1: 0xff, 2: 0xffff, 4: 0xffffffff}

COND = {
    'o': 'of', 'no': '!of', 'b': 'cf', 'ae': '!cf', 'e': 'zf', 'ne': '!zf', 'be': '(cf || zf)',
    'a': '(!cf && !zf)', 's': 'sf', 'ns': '!sf', 'p': 'pf', 'np': '!pf', 'l': '(sf != of)',
    'ge': '(sf == of)', 'le': '(zf || sf != of)', 'g': '(!zf && sf == of)',
}


def flags_logic(r, w):
    return 'cf = 0; of = 0; zf = (%s) == 0; sf = SIGN(%s, %d); pf = parity8(%s);' % (r, r, w, r)


def flags_add(a, b, r, w):
    return ('cf = (%s) < (%s); zf = (%s) == 0; sf = SIGN(%s, %d); of = SIGN(~(%s ^ %s) & (%s ^ %s), %d); '
            'pf = parity8(%s);' % (r, a, r, r, w, a, b, a, r, w, r))


def flags_sub(a, b, r, w):
    return ('cf = (%s) < (%s); zf = (%s) == 0; sf = SIGN(%s, %d); of = SIGN((%s ^ %s) & (%s ^ %s), %d); '
            'pf = parity8(%s);' % (a, b, r, r, w, a, b, a, r, w, r))


# ---------------------------------------------------------------- instruction translation

# ---------------------------------------------------------------- x87
# State lives in cpu_t (fp[], top, fsw, fcw), not in C locals, so it carries across calls untouched.
# Capstone prints Intel semantics: for the DC/DE forms the destination is ST(i), and "fsub"/"fsubr" and
# "fdiv"/"fdivr" mean what the Intel manual says (fsubp: ST(i) = ST(i) - ST(0); fsubrp: ST(0) - ST(i)).
import re
F_ARITH = {'add': '({d} + {s})', 'sub': '({d} - {s})', 'subr': '({s} - {d})',
           'mul': '({d} * {s})', 'div': '({d} / {s})', 'divr': '({s} / {d})'}
F_CONST = {'fld1': '1.0', 'fldz': '0.0', 'fldpi': '3.14159265358979323846', 'fldl2e': '1.44269504088896340736',
           'fldl2t': '3.32192809488736234787', 'fldlg2': '0.30102999566398119521', 'fldln2': '0.69314718055994530942'}
F_CMOV = {'fcmovb': 'cf', 'fcmove': 'zf', 'fcmovbe': '(cf || zf)', 'fcmovu': 'pf',
          'fcmovnb': '!cf', 'fcmovne': '!zf', 'fcmovnbe': '(!cf && !zf)', 'fcmovnu': '!pf'}


def x87(c, insn, mn, ops):
    n = len(ops)

    def sti(op):
        m = re.match(r'st\((\d)\)$', c.rn(op.reg))
        if m: return int(m.group(1))
        if c.rn(op.reg) == 'st': return 0
        raise Unsupported('x87 operand')

    def fmem(op):                       # float memory operand as a double
        a = c.addr(op)
        if op.size == 4: return '(double)rdf(%s)' % a
        if op.size == 8: return 'rdd(%s)' % a
        if op.size == 10: return 'ld80(%s)' % a
        raise Unsupported('x87 mem size')

    def imem(op):                       # integer memory operand as a double
        a = c.addr(op)
        if op.size == 2: return '(double)(int16_t)rd16(%s)' % a
        if op.size == 4: return '(double)(s32)rd32(%s)' % a
        if op.size == 8: return '(double)(s64)rd64(%s)' % a
        raise Unsupported('x87 int size')

    ISTATE = 'ST(0)'
    if mn in F_CONST: return 'fpush(c, %s);' % F_CONST[mn]
    if mn in ('wait', 'fwait', 'fnop', 'fnclex', 'fclex'): return ''
    if mn in ('fninit', 'finit'): return 'c->top = 0; c->fsw = 0; c->fcw = 0x37fu;'
    if mn == 'fnstcw' or mn == 'fstcw': return 'wr16(%s, c->fcw);' % c.addr(ops[0])
    if mn == 'fldcw': return 'c->fcw = rd16(%s) | 0x40u;   /* reserved bit 6 always reads 1 */' % c.addr(ops[0])
    if mn in ('fnstsw', 'fstsw'):
        USES_FSW[0] = True
        v = '((c->fsw & 0x4500u) | (c->top << 11))'
        if ops[0].type == X.X86_OP_REG: return reg_set(c.rn(ops[0].reg), v)
        return 'wr16(%s, %s);' % (c.addr(ops[0]), v)
    if mn in ('fnstenv', 'fstenv', 'fnsave', 'fsave'):
        a = c.addr(ops[0])
        save = mn in ('fnsave', 'fsave')
        body = ('{ u32 a = %s; u32 tw = 0xffff; for (u32 k = 0; k < ((8 - c->top) & 7); k++) tw &= ~(3u << (2 * ((c->top + k) & 7))); '
                'wr32(a, c->fcw); wr32(a + 4, (c->fsw & ~0x3800u) | (c->top << 11)); wr32(a + 8, tw); '
                'wr32(a + 12, 0); wr32(a + 16, 0); wr32(a + 20, 0); wr32(a + 24, 0);' % a)
        if save: body += ' for (u32 i = 0; i < 8; i++) st80(a + 28 + 10 * i, ST(i)); c->top = 0; c->fsw = 0; c->fcw = 0x37fu;'
        return body + ' }'
    if mn in ('fldenv', 'frstor'):
        a = c.addr(ops[0])
        body = '{ u32 a = %s; c->fcw = rd32(a) | 0x40u; c->fsw = rd32(a + 4) & 0xc7ffu; c->top = (rd32(a + 4) >> 11) & 7;' % a
        if mn == 'frstor': body += ' for (u32 i = 0; i < 8; i++) ST(i) = ld80(a + 28 + 10 * i);'
        return body + ' }'
    if mn == 'fdecstp': return 'c->top = (c->top - 1) & 7;'
    if mn == 'fincstp': return 'c->top = (c->top + 1) & 7;'
    if mn == 'ffree': return ''
    if mn == 'ffreep': return 'fpop(c);'

    if mn == 'fld':
        if ops[0].type == X.X86_OP_MEM: return 'fpush(c, %s);' % fmem(ops[0])
        return '{ double t = ST(%d); fpush(c, t); }' % sti(ops[0])
    if mn == 'fild': return 'fpush(c, %s);' % imem(ops[0])
    if mn in ('fst', 'fstp'):
        pop = ' fpop(c);' if mn == 'fstp' else ''
        o = ops[0]
        if o.type == X.X86_OP_REG:
            i = sti(o)
            return ('ST(%d) = ST(0);%s' % (i, pop)) if i else pop.strip()
        a = c.addr(o)
        if o.size == 4: return 'wrf(%s, (float)ST(0));%s' % (a, pop)
        if o.size == 8: return 'wrd(%s, ST(0));%s' % (a, pop)
        if o.size == 10 and mn == 'fstp': return 'st80(%s, ST(0));%s' % (a, pop)
        raise Unsupported('fst size')
    if mn in ('fist', 'fistp'):
        pop = ' fpop(c);' if mn == 'fistp' else ''
        o = ops[0]
        a = c.addr(o)
        bits = o.size * 8
        if bits == 64 and mn == 'fist': raise Unsupported('fist m64')
        w = {16: 'wr16(%s, (u32)fist(ST(0), (c->fcw >> 10) & 3, 16));', 32: 'wr32(%s, (u32)fist(ST(0), (c->fcw >> 10) & 3, 32));',
             64: 'wr64(%s, fist(ST(0), (c->fcw >> 10) & 3, 64));'}[bits]
        return (w % a) + pop
    if mn == 'fxch':
        i = sti(ops[-1]) if n else 1
        return '{ double t = ST(0); ST(0) = ST(%d); ST(%d) = t; }' % (i, i)
    if mn == 'fchs': return 'ST(0) = -ST(0);'
    if mn == 'fabs': return 'ST(0) = fabs(ST(0));'
    if mn == 'fsqrt': return 'ST(0) = FPR(sqrt(ST(0)));'
    if mn == 'frndint': return 'ST(0) = fp_round(ST(0), (c->fcw >> 10) & 3);'
    if mn == 'fscale': return 'ST(0) = ldexp(ST(0), (int)trunc(ST(1)));'
    if mn in ('f2xm1', 'fyl2x', 'fyl2xp1', 'fpatan', 'fsin', 'fcos', 'fsincos', 'fptan'): USES_TRANSC[0] = True
    if mn == 'f2xm1': return 'ST(0) = expm1(ST(0) * 0.69314718055994530942);'
    if mn == 'fyl2x': return 'ST(1) = ST(1) * log2(ST(0)); fpop(c);'
    if mn == 'fyl2xp1': return 'ST(1) = ST(1) * log2(1.0 + ST(0)); fpop(c);'
    if mn == 'fpatan': return 'ST(1) = atan2(ST(1), ST(0)); fpop(c);'
    if mn == 'fsin': return 'ST(0) = sin(ST(0));'
    if mn == 'fcos': return 'ST(0) = cos(ST(0));'
    if mn == 'fsincos': return '{ double t = ST(0); ST(0) = sin(t); fpush(c, cos(t)); }'
    if mn == 'fptan': return 'ST(0) = tan(ST(0)); fpush(c, 1.0);'
    if mn in ('fprem', 'fprem1'):
        rnd = 'remainder' if mn == 'fprem1' else 'fmod'
        return ('{ double a = ST(0), b = ST(1), r = %s(a, b); double q = trunc(a / b); u32 qi = (u32)(s64)fabs(q); '
                'ST(0) = r; c->fsw = (c->fsw & ~(FSW_C0 | FSW_C2 | FSW_C3)) | ((qi & 4) ? FSW_C0 : 0) | ((qi & 2) ? FSW_C3 : 0); }' % rnd)
    if mn == 'ftst':
        return 'fcom_flags(c, ST(0), 0.0);'

    # ---- arithmetic: fadd fsub fsubr fmul fdiv fdivr, their p forms and the integer-memory forms
    m = re.match(r'^f(i?)(add|subr|sub|mul|divr|div)(p?)$', mn)
    if m and not (m.group(1) and m.group(3)):
        isint, base, pop = m.group(1), m.group(2), m.group(3)
        if ops and ops[0].type == X.X86_OP_MEM:
            src = imem(ops[0]) if isint else fmem(ops[0])
            return 'ST(0) = FPR%s;' % F_ARITH[base].format(d='ST(0)', s='(' + src + ')')
        if pop:
            i = sti(ops[0]) if n else 1
            return 'ST(%d) = FPR%s; fpop(c);' % (i, F_ARITH[base].format(d='ST(%d)' % i, s='ST(0)'))
        if n == 2:
            di, si = sti(ops[0]), sti(ops[1])
        elif n == 1:
            di, si = 0, sti(ops[0])
        else:
            raise Unsupported('x87 arith form')
        return 'ST(%d) = FPR%s;' % (di, F_ARITH[base].format(d='ST(%d)' % di, s='ST(%d)' % si))

    # ---- compares
    m = re.match(r'^f(u?)com(p{0,2})$', mn)
    if m or mn in ('ficom', 'ficomp'):
        npop = len(m.group(2)) if m else (1 if mn == 'ficomp' else 0)
        if m and m.group(2) == 'pp': other = 'ST(1)'
        elif ops and ops[0].type == X.X86_OP_MEM: other = '(' + (imem(ops[0]) if not m else fmem(ops[0])) + ')'
        elif ops: other = 'ST(%d)' % sti(ops[0])
        else: other = 'ST(1)'
        return 'fcom_flags(c, ST(0), %s);%s' % (other, ' fpop(c);' * npop)
    m = re.match(r'^f(u?)comi(p?)$|^f(u?)compi$', mn)
    if m:
        pop = ' fpop(c);' if (m.group(2) or mn.endswith('compi')) else ''
        i = sti(ops[-1]) if n else 1
        return ('{ double a = ST(0), b = ST(%d); of = 0; sf = 0; '
                'if (a != a || b != b) { zf = 1; pf = 1; cf = 1; } else { zf = a == b; pf = 0; cf = a < b; } }%s' % (i, pop))
    if mn in F_CMOV:
        return 'if (%s) ST(0) = ST(%d);' % (F_CMOV[mn], sti(ops[-1]))
    raise Unsupported(mn)



# ---------------------------------------------------------------- SSE2 (doubles and 128-bit integer ops)
# Simple lane-wise integer ops are emitted as small inline helpers at the top of gen.c (SSE2_HELPERS).
LANE = {   # name: (C type, union field, lanes, expression over a (dest lane) and b (source lane))
    'paddb': ('u8', 'b', 16, 'a + b'), 'paddw': ('u16', 'w', 8, 'a + b'), 'paddd': ('u32', 'u', 4, 'a + b'), 'paddq': ('u64', 'q', 2, 'a + b'),
    'psubb': ('u8', 'b', 16, 'a - b'), 'psubw': ('u16', 'w', 8, 'a - b'), 'psubd': ('u32', 'u', 4, 'a - b'), 'psubq': ('u64', 'q', 2, 'a - b'),
    'pand': ('u64', 'q', 2, 'a & b'), 'pandn': ('u64', 'q', 2, '~a & b'), 'por': ('u64', 'q', 2, 'a | b'), 'pxor': ('u64', 'q', 2, 'a ^ b'),
    'pcmpeqb': ('u8', 'b', 16, 'a == b ? 0xff : 0'), 'pcmpeqw': ('u16', 'w', 8, 'a == b ? 0xffff : 0'),
    'pcmpeqd': ('u32', 'u', 4, 'a == b ? 0xffffffffu : 0'),
    'pcmpgtb': ('u8', 'b', 16, '(int8_t)a > (int8_t)b ? 0xff : 0'), 'pcmpgtw': ('u16', 'w', 8, '(int16_t)a > (int16_t)b ? 0xffff : 0'),
    'pcmpgtd': ('u32', 'u', 4, '(s32)a > (s32)b ? 0xffffffffu : 0'),
    'pmullw': ('u16', 'w', 8, '(u16)((s32)(int16_t)a * (int16_t)b)'), 'pmulhw': ('u16', 'w', 8, '(u16)(((s32)(int16_t)a * (int16_t)b) >> 16)'),
    'pmulhuw': ('u16', 'w', 8, '(u16)(((u32)a * b) >> 16)'),
    'pmaxsw': ('u16', 'w', 8, '(int16_t)a > (int16_t)b ? a : b'), 'pminsw': ('u16', 'w', 8, '(int16_t)a < (int16_t)b ? a : b'),
    'pmaxub': ('u8', 'b', 16, 'a > b ? a : b'), 'pminub': ('u8', 'b', 16, 'a < b ? a : b'),
    'pavgb': ('u8', 'b', 16, '(a + b + 1) >> 1'), 'pavgw': ('u16', 'w', 8, '(a + b + 1) >> 1'),
    'addpd': ('double', 'd', 2, 'a + b'), 'subpd': ('double', 'd', 2, 'a - b'), 'mulpd': ('double', 'd', 2, 'a * b'),
    'divpd': ('double', 'd', 2, 'a / b'),
    'minpd': ('double', 'd', 2, 'a < b ? a : b'), 'maxpd': ('double', 'd', 2, 'a > b ? a : b'),
    'andpd': ('u64', 'q', 2, 'a & b'), 'andnpd': ('u64', 'q', 2, '~a & b'), 'orpd': ('u64', 'q', 2, 'a | b'),
    'xorpd': ('u64', 'q', 2, 'a ^ b'),
}
SSE2_HELPERS = [
    'static inline void xl_%s(xmm_t *d, const xmm_t *s) { for (int k = 0; k < %d; k++) { %s a = d->%s[k], b = s->%s[k]; d->%s[k] = (%s)(%s); } }'
    % (nm, n, t, f, f, f, t, e) for nm, (t, f, n, e) in LANE.items()
] + [
    'static inline void xl_pmaddwd(xmm_t *d, const xmm_t *s) { for (int k = 0; k < 4; k++) '
    'd->u[k] = (u32)((s32)(int16_t)d->w[2*k] * (int16_t)s->w[2*k] + (s32)(int16_t)d->w[2*k+1] * (int16_t)s->w[2*k+1]); }',
    'static inline void xl_pmuludq(xmm_t *d, const xmm_t *s) { u64 a = (u64)d->u[0] * s->u[0], b = (u64)d->u[2] * s->u[2]; d->q[0] = a; d->q[1] = b; }',
    'static inline u32 xs_sat16(s32 v) { return (u32)(u16)(v > 32767 ? 32767 : v < -32768 ? -32768 : v); }',
    'static inline u32 xs_sat8(s32 v) { return (u32)(u8)(v > 127 ? 127 : v < -128 ? -128 : v); }',
    'static inline u32 xs_usat8(s32 v) { return (u32)(u8)(v > 255 ? 255 : v < 0 ? 0 : v); }',
    'static inline void xl_packssdw(xmm_t *d, const xmm_t *s) { xmm_t r; for (int k = 0; k < 4; k++) { r.w[k] = (u16)xs_sat16((s32)d->u[k]); r.w[k+4] = (u16)xs_sat16((s32)s->u[k]); } *d = r; }',
    'static inline void xl_packsswb(xmm_t *d, const xmm_t *s) { xmm_t r; for (int k = 0; k < 8; k++) { r.b[k] = (u8)xs_sat8((int16_t)d->w[k]); r.b[k+8] = (u8)xs_sat8((int16_t)s->w[k]); } *d = r; }',
    'static inline void xl_packuswb(xmm_t *d, const xmm_t *s) { xmm_t r; for (int k = 0; k < 8; k++) { r.b[k] = (u8)xs_usat8((int16_t)d->w[k]); r.b[k+8] = (u8)xs_usat8((int16_t)s->w[k]); } *d = r; }',
    'static inline void xl_punpcklbw(xmm_t *d, const xmm_t *s) { xmm_t r; for (int k = 0; k < 8; k++) { r.b[2*k] = d->b[k]; r.b[2*k+1] = s->b[k]; } *d = r; }',
    'static inline void xl_punpckhbw(xmm_t *d, const xmm_t *s) { xmm_t r; for (int k = 0; k < 8; k++) { r.b[2*k] = d->b[k+8]; r.b[2*k+1] = s->b[k+8]; } *d = r; }',
    'static inline void xl_punpcklwd(xmm_t *d, const xmm_t *s) { xmm_t r; for (int k = 0; k < 4; k++) { r.w[2*k] = d->w[k]; r.w[2*k+1] = s->w[k]; } *d = r; }',
    'static inline void xl_punpckhwd(xmm_t *d, const xmm_t *s) { xmm_t r; for (int k = 0; k < 4; k++) { r.w[2*k] = d->w[k+4]; r.w[2*k+1] = s->w[k+4]; } *d = r; }',
    'static inline void xl_punpckldq(xmm_t *d, const xmm_t *s) { xmm_t r; r.u[0] = d->u[0]; r.u[1] = s->u[0]; r.u[2] = d->u[1]; r.u[3] = s->u[1]; *d = r; }',
    'static inline void xl_punpckhdq(xmm_t *d, const xmm_t *s) { xmm_t r; r.u[0] = d->u[2]; r.u[1] = s->u[2]; r.u[2] = d->u[3]; r.u[3] = s->u[3]; *d = r; }',
    'static inline void xl_punpcklqdq(xmm_t *d, const xmm_t *s) { d->q[1] = s->q[0]; }',
    'static inline void xl_punpckhqdq(xmm_t *d, const xmm_t *s) { d->q[0] = d->q[1]; d->q[1] = s->q[1]; }',
    'static inline u32 xl_pmovmskb(const xmm_t *s) { u32 m = 0; for (int k = 0; k < 16; k++) m |= (u32)(s->b[k] >> 7) << k; return m; }',
    'static inline u32 xl_movmskps(const xmm_t *s) { return (s->u[0] >> 31) | ((s->u[1] >> 31) << 1) | ((s->u[2] >> 31) << 2) | ((s->u[3] >> 31) << 3); }',
    'static inline u32 xl_movmskpd(const xmm_t *s) { return (u32)(s->q[0] >> 63) | ((u32)(s->q[1] >> 63) << 1); }',
    # shifts: count >= width gives 0 (or the sign for arithmetic right shifts)
    'static inline void xl_psllw(xmm_t *d, u64 n) { for (int k = 0; k < 8; k++) d->w[k] = n > 15 ? 0 : (u16)(d->w[k] << n); }',
    'static inline void xl_pslld(xmm_t *d, u64 n) { for (int k = 0; k < 4; k++) d->u[k] = n > 31 ? 0 : d->u[k] << n; }',
    'static inline void xl_psllq(xmm_t *d, u64 n) { for (int k = 0; k < 2; k++) d->q[k] = n > 63 ? 0 : d->q[k] << n; }',
    'static inline void xl_psrlw(xmm_t *d, u64 n) { for (int k = 0; k < 8; k++) d->w[k] = n > 15 ? 0 : (u16)(d->w[k] >> n); }',
    'static inline void xl_psrld(xmm_t *d, u64 n) { for (int k = 0; k < 4; k++) d->u[k] = n > 31 ? 0 : d->u[k] >> n; }',
    'static inline void xl_psrlq(xmm_t *d, u64 n) { for (int k = 0; k < 2; k++) d->q[k] = n > 63 ? 0 : d->q[k] >> n; }',
    'static inline void xl_psraw(xmm_t *d, u64 n) { if (n > 15) n = 15; for (int k = 0; k < 8; k++) d->w[k] = (u16)((int16_t)d->w[k] >> n); }',
    'static inline void xl_psrad(xmm_t *d, u64 n) { if (n > 31) n = 31; for (int k = 0; k < 4; k++) d->u[k] = (u32)((s32)d->u[k] >> n); }',
    'static inline void xl_pslldq(xmm_t *d, u32 n) { xmm_t r; for (int k = 0; k < 16; k++) r.b[k] = (n > 15 || k < (int)n) ? 0 : d->b[k - n]; *d = r; }',
    'static inline void xl_psrldq(xmm_t *d, u32 n) { xmm_t r; for (int k = 0; k < 16; k++) r.b[k] = (n > 15 || k + n > 15) ? 0 : d->b[k + n]; *d = r; }',
    'static inline void xl_pshufd(xmm_t *d, const xmm_t *s, u32 i) { xmm_t r; for (int k = 0; k < 4; k++) r.u[k] = s->u[(i >> (2 * k)) & 3]; *d = r; }',
    'static inline void xl_pshuflw(xmm_t *d, const xmm_t *s, u32 i) { xmm_t r = *s; for (int k = 0; k < 4; k++) r.w[k] = s->w[(i >> (2 * k)) & 3]; *d = r; }',
    'static inline void xl_pshufhw(xmm_t *d, const xmm_t *s, u32 i) { xmm_t r = *s; for (int k = 0; k < 4; k++) r.w[4 + k] = s->w[4 + ((i >> (2 * k)) & 3)]; *d = r; }',
    'static inline double xs_d(double a, double b) { (void)b; return a; }',
    'static inline s32 cvtt_d2i(double d) { return (d >= -2147483648.0 && d < 2147483648.0) ? (s32)d : (s32)0x80000000; }',
    'static inline s32 cvt_d2i(double d) { double r = nearbyint(d); return (r >= -2147483648.0 && r < 2147483648.0) ? (s32)r : (s32)0x80000000; }',
]
CMP_PRED = {'eq': '%s == %s', 'lt': '%s < %s', 'le': '%s <= %s', 'unord': '(%s != %s || 1) && (isnan(%s) || isnan(%s))',
            'neq': '!(%s == %s)', 'nlt': '!(%s < %s)', 'nle': '!(%s <= %s)', 'ord': '!(isnan(%s) || isnan(%s))'}


def sse2(c, insn, mn, ops):
    n = len(ops)

    def isx(op): return op.type == X.X86_OP_REG and c.rn(op.reg).startswith('xmm')
    if any(o.type == X.X86_OP_REG and re.match(r'^mm\d$', c.rn(o.reg)) for o in ops): raise Unsupported('mmx')

    def src_x(op, tmp='s'):                   # 128-bit source operand (xmm or memory)
        if isx(op): return '', c.xreg(op)
        return 'xmm_t %s; rd128(%s, &%s);' % (tmp, c.addr(op), tmp), tmp

    def sd(op): return '%s.d[0]' % c.xreg(op) if isx(op) else 'rdd(%s)' % c.addr(op)
    def ss(op): return '%s.f[0]' % c.xreg(op) if isx(op) else 'rdf(%s)' % c.addr(op)
    def q0(op): return '%s.q[0]' % c.xreg(op) if isx(op) else 'rd64(%s)' % c.addr(op)

    if mn == 'movsd' and isx(ops[0]) or mn == 'movsd' and isx(ops[1]):
        d, s_ = ops
        if isx(d) and isx(s_): return '%s.q[0] = %s.q[0];' % (c.xreg(d), c.xreg(s_))
        if isx(d): return '%s.q[0] = rd64(%s); %s.q[1] = 0;' % (c.xreg(d), c.addr(s_), c.xreg(d))
        return 'wr64(%s, %s.q[0]);' % (c.addr(d), c.xreg(s_))
    if mn == 'movq' and (isx(ops[0]) or isx(ops[1])):
        d, s_ = ops
        if isx(d): return '{ u64 t = %s; %s.q[0] = t; %s.q[1] = 0; }' % (q0(s_), c.xreg(d), c.xreg(d))
        return 'wr64(%s, %s.q[0]);' % (c.addr(d), c.xreg(s_))
    if mn in ('movapd', 'movupd'):
        d, s_ = ops
        if isx(d) and isx(s_): return '%s = %s;' % (c.xreg(d), c.xreg(s_))
        if isx(d): return 'rd128(%s, &%s);' % (c.addr(s_), c.xreg(d))
        return 'wr128(%s, &%s);' % (c.addr(d), c.xreg(s_))
    if mn in ('movlpd', 'movhpd'):
        d, s_ = ops; k = 0 if mn == 'movlpd' else 1
        if isx(d): return '%s.q[%d] = rd64(%s);' % (c.xreg(d), k, c.addr(s_))
        return 'wr64(%s, %s.q[%d]);' % (c.addr(d), c.xreg(s_), k)
    sdops = {'addsd': '+', 'subsd': '-', 'mulsd': '*', 'divsd': '/'}
    if mn in sdops: d = c.xreg(ops[0]); return '%s.d[0] = %s.d[0] %s %s;' % (d, d, sdops[mn], sd(ops[1]))
    if mn == 'minsd': d = c.xreg(ops[0]); return '{ double a = %s.d[0], b = %s; %s.d[0] = a < b ? a : b; }' % (d, sd(ops[1]), d)
    if mn == 'maxsd': d = c.xreg(ops[0]); return '{ double a = %s.d[0], b = %s; %s.d[0] = a > b ? a : b; }' % (d, sd(ops[1]), d)
    if mn == 'sqrtsd': return '%s.d[0] = sqrt(%s);' % (c.xreg(ops[0]), sd(ops[1]))
    if mn == 'cvtsd2ss': return '%s.f[0] = (float)%s;' % (c.xreg(ops[0]), sd(ops[1]))
    if mn == 'cvtss2sd': return '%s.d[0] = (double)%s;' % (c.xreg(ops[0]), ss(ops[1]))
    if mn == 'cvtsi2sd': return '%s.d[0] = (double)(s32)%s;' % (c.xreg(ops[0]), c.get(ops[1], 4))
    if mn == 'cvttsd2si': return c.set(ops[0], '(u32)cvtt_d2i(%s)' % sd(ops[1]))
    if mn == 'cvtsd2si': return c.set(ops[0], '(u32)cvt_d2i(%s)' % sd(ops[1]))
    if mn == 'cvtdq2pd':
        pre, s_ = src_x(ops[1]); d = c.xreg(ops[0])
        return '{ %s double a = (double)(s32)%s.u[0], b = (double)(s32)%s.u[1]; %s.d[0] = a; %s.d[1] = b; }' % (pre, s_, s_, d, d)
    if mn in ('comisd', 'ucomisd'):
        return ('{ double a = %s.d[0], b = %s; of = sf = 0; if (a != a || b != b) { zf = pf = cf = 1; } '
                'else { pf = 0; zf = a == b; cf = a < b; } }' % (c.xreg(ops[0]), sd(ops[1])))
    if mn in LANE and (isx(ops[0])):
        pre, s_ = src_x(ops[1]); return '{ %s xl_%s(&%s, &%s); }' % (pre, mn, c.xreg(ops[0]), s_)
    if mn in ('pmaddwd', 'pmuludq', 'packssdw', 'packsswb', 'packuswb', 'punpcklbw', 'punpckhbw', 'punpcklwd', 'punpckhwd',
              'punpckldq', 'punpckhdq', 'punpcklqdq', 'punpckhqdq') and isx(ops[0]):
        pre, s_ = src_x(ops[1]); return '{ %s xl_%s(&%s, &%s); }' % (pre, mn, c.xreg(ops[0]), s_)
    if mn == 'unpcklpd':
        pre, s_ = src_x(ops[1]); return '{ %s %s.q[1] = %s.q[0]; }' % (pre, c.xreg(ops[0]), s_)
    if mn == 'unpckhpd':
        pre, s_ = src_x(ops[1]); d = c.xreg(ops[0]); return '{ %s %s.q[0] = %s.q[1]; %s.q[1] = %s.q[1]; }' % (pre, d, d, d, s_)
    if mn in ('psllw', 'pslld', 'psllq', 'psrlw', 'psrld', 'psrlq', 'psraw', 'psrad') and isx(ops[0]):
        if ops[1].type == X.X86_OP_IMM: cnt = '%du' % (ops[1].imm & 0xff)
        else: cnt = q0(ops[1])
        return 'xl_%s(&%s, %s);' % (mn, c.xreg(ops[0]), cnt)
    if mn in ('pslldq', 'psrldq'): return 'xl_%s(&%s, %d);' % (mn, c.xreg(ops[0]), ops[1].imm & 0xff)
    if mn in ('pshufd', 'pshuflw', 'pshufhw'):
        pre, s_ = src_x(ops[1]); return '{ %s xl_%s(&%s, &%s, %d); }' % (pre, mn, c.xreg(ops[0]), s_, ops[2].imm & 0xff)
    if mn == 'pmovmskb': return c.set(ops[0], 'xl_pmovmskb(&%s)' % c.xreg(ops[1]))
    if mn in ('movmskps', 'movmskpd'): return c.set(ops[0], 'xl_%s(&%s)' % (mn, c.xreg(ops[1])))
    if mn == 'pextrw': return c.set(ops[0], '%s.w[%d]' % (c.xreg(ops[1]), ops[2].imm & 7))
    if mn == 'pinsrw': return '%s.w[%d] = (u16)%s;' % (c.xreg(ops[0]), ops[2].imm & 7, c.get(ops[1], 4))
    m = re.match(r'^cmp(eq|lt|le|unord|neq|nlt|nle|ord)(ps|pd|ss|sd)$', mn)
    if m:
        pred, kind = m.groups()
        pre, s_ = src_x(ops[1]) if kind in ('ps', 'pd') else ('', None)
        d = c.xreg(ops[0])
        def test(a, b):
            e = CMP_PRED[pred]
            return e % ((a, b, a, b) if pred == 'unord' else (a, b, a, b)[:e.count('%s')])
        if kind == 'ps':
            return '{ %s for (int k = 0; k < 4; k++) %s.u[k] = (%s) ? 0xffffffffu : 0; }' % (pre, d, test('%s.f[k]' % d, '%s.f[k]' % s_))
        if kind == 'pd':
            return '{ %s for (int k = 0; k < 2; k++) %s.q[k] = (%s) ? ~0ull : 0; }' % (pre, d, test('%s.d[k]' % d, '%s.d[k]' % s_))
        if kind == 'ss':
            b = ss(ops[1]); return '%s.u[0] = (%s) ? 0xffffffffu : 0;' % (d, test('%s.f[0]' % d, b))
        b = sd(ops[1]); return '%s.q[0] = (%s) ? ~0ull : 0;' % (d, test('%s.d[0]' % d, b))
    return None


TRACE = bool(os.environ.get('TRACE'))   # emit TRACE(addr) before every instruction (lockstep debugging)
USES_TRANSC = [False]   # set when the function uses x87 sin/cos/tan/atan/log/exp: results differ from libm in the last bits
USES_FSW = [False]   # set when the function being translated reads the x87 status word
DEPS = set()      # direct callees of the function being translated


def translate(insn, labels, starts):
    """Return C statements for one instruction."""
    c = Ctx(insn)
    mn = insn.mnemonic
    ops = insn.operands
    out = []
    E = out.append

    def w_of(op):
        return op.size * 8

    if mn in ('nop',) or mn.startswith('nop'):
        return ''
    if mn == 'int3':
        return 'GUEST_FAULT(); /* int3 */'

    # ---- data movement
    if mn == 'mov':
        if ops[0].type == X.X86_OP_REG and c.rn(ops[0].reg).startswith(('cr', 'dr')): raise Unsupported(mn)
        return c.set(ops[0], c.get(ops[1], ops[0].size))
    if mn in ('movzx', 'movsx'):
        sw = ops[1].size * 8
        v = c.get(ops[1])
        if mn == 'movsx':
            v = '(u32)(s32)(%s)(%s)' % ({8: 'int8_t', 16: 'int16_t'}[sw], v)
        return c.set(ops[0], v)
    if mn == 'lea':
        return c.set(ops[0], c.addr(ops[1]))
    if mn == 'xchg':
        return '{ u32 t = %s; %s %s }' % (c.get(ops[0]), c.set(ops[0], c.get(ops[1])), c.set(ops[1], 't'))
    if mn == 'push':
        v = c.get(ops[0], 4)
        return '{ u32 t = %s; esp -= 4; wr32(esp, t); }' % v
    if mn == 'pop':
        return '{ u32 t = rd32(esp); esp += 4; %s }' % c.set(ops[0], 't')
    if mn == 'leave':
        return 'esp = ebp; ebp = rd32(esp); esp += 4;'
    if mn == 'cdq':
        return 'edx = (eax & 0x80000000u) ? 0xffffffffu : 0;'
    if mn == 'cwde':
        return 'eax = (u32)(s32)(int16_t)eax;'
    if mn.startswith('set') and mn[3:] in COND:
        return c.set(ops[0], COND[mn[3:]])
    if mn.startswith('cmov') and mn[4:] in COND:
        return 'if (%s) { %s }' % (COND[mn[4:]], c.set(ops[0], c.get(ops[1])))

    # ---- arithmetic / logic
    if mn in ('add', 'sub', 'cmp', 'and', 'or', 'xor', 'test', 'adc', 'sbb'):
        w = w_of(ops[0])
        a, b = c.get(ops[0]), c.get(ops[1], ops[0].size)
        E('{ u32 a = %s, b = %s, r;' % (a, b))
        if mn in ('add', 'adc'):
            if mn == 'adc':
                E('u32 ci = cf; r = (a + b + ci) & MASK(%d);' % w)
                E('cf = ci ? (r <= a) : (r < a); zf = r == 0; sf = SIGN(r, %d); of = SIGN(~(a ^ b) & (a ^ r), %d); pf = parity8(r);' % (w, w))
            else:
                E('r = (a + b) & MASK(%d);' % w)
                E(flags_add('a', 'b', 'r', w))
        elif mn in ('sub', 'cmp', 'sbb'):
            if mn == 'sbb':
                E('u32 ci = cf; r = (a - b - ci) & MASK(%d);' % w)
                E('cf = ci ? (a <= b) : (a < b); zf = r == 0; sf = SIGN(r, %d); of = SIGN((a ^ b) & (a ^ r), %d); pf = parity8(r);' % (w, w))
            else:
                E('r = (a - b) & MASK(%d);' % w)
                E(flags_sub('a', 'b', 'r', w))
        else:
            E('r = (a %s b) & MASK(%d);' % ({'and': '&', 'test': '&', 'or': '|', 'xor': '^'}[mn], w))
            E(flags_logic('r', w))
        if mn not in ('cmp', 'test'):
            E(c.set(ops[0], 'r'))
        E('}')
        return ' '.join(out)
    if mn in ('inc', 'dec'):
        w = w_of(ops[0])
        op = '+' if mn == 'inc' else '-'
        f = flags_add if mn == 'inc' else flags_sub
        s = f('a', '1u', 'r', w).split('; ', 1)[1]   # inc/dec leave CF alone
        return '{ u32 a = %s, r = (a %s 1u) & MASK(%d); %s %s }' % (c.get(ops[0]), op, w, s, c.set(ops[0], 'r'))
    if mn == 'neg':
        w = w_of(ops[0])
        return ('{ u32 a = %s, r = (0u - a) & MASK(%d); cf = a != 0; zf = r == 0; sf = SIGN(r, %d); '
                'of = a == (1u << %d); pf = parity8(r); %s }' % (c.get(ops[0]), w, w, w - 1, c.set(ops[0], 'r')))
    if mn == 'not':
        w = w_of(ops[0])
        return c.set(ops[0], '(~%s) & MASK(%d)' % (c.get(ops[0]), w))
    if mn in ('shl', 'sal', 'shr', 'sar', 'rol', 'ror'):
        w = w_of(ops[0])
        cnt = c.get(ops[1], 1) if len(ops) > 1 else '1u'
        a = c.get(ops[0])
        E('{ u32 a = %s, n = (%s) & 31, r;' % (a, cnt))
        E('if (n) {')
        if mn in ('shl', 'sal'):
            E('r = (u32)((u64)a << n) & MASK(%d); cf = (u32)(((u64)a << n) >> %d) & 1;' % (w, w))
            E('of = SIGN(r, %d) ^ cf; zf = r == 0; sf = SIGN(r, %d); pf = parity8(r);' % (w, w))
        elif mn == 'shr':
            E('r = (u32)((u64)a >> n); cf = (u32)(((u64)a >> (n - 1)) & 1);')
            E('of = SIGN(a, %d); zf = r == 0; sf = SIGN(r, %d); pf = parity8(r);' % (w, w))
        elif mn == 'sar':
            sty = {8: 'int8_t', 16: 'int16_t', 32: 's32'}[w]
            E('s32 sa = (s32)(%s)a; r = (u32)(sa >> (n > %d ? %d : n)) & MASK(%d); cf = (u32)(sa >> (n - 1 > %d ? %d : n - 1)) & 1;'
              % (sty, w - 1, w - 1, w, w - 1, w - 1))
            E('of = 0; zf = r == 0; sf = SIGN(r, %d); pf = parity8(r);' % w)
        else:
            if w != 32: raise Unsupported('rotate %d' % w)
            if mn == 'rol':
                E('r = (a << n) | (a >> ((32 - n) & 31)); cf = r & 1; of = SIGN(r, 32) ^ cf;')
            else:
                E('r = (a >> n) | (a << ((32 - n) & 31)); cf = SIGN(r, 32); of = SIGN(r, 32) ^ ((r >> 30) & 1);')
        E(c.set(ops[0], 'r'))
        E('} }')
        return ' '.join(out)
    if mn == 'imul':
        if len(ops) == 1:
            sz = ops[0].size
            if sz == 1:
                return ('{ s32 r = (s32)(int8_t)(eax & 0xff) * (int8_t)%s; %s cf = of = (r != (int8_t)r); }'
                        % (c.get(ops[0]), reg_set('ax', 'r')))
            if sz == 2:
                return ('{ s32 r = (s32)(int16_t)(eax & 0xffff) * (int16_t)%s; %s %s cf = of = (r != (int16_t)r); }'
                        % (c.get(ops[0]), reg_set('ax', 'r'), reg_set('dx', '(u32)r >> 16')))
            return ('{ s64 p = (s64)(s32)eax * (s64)(s32)%s; eax = (u32)p; edx = (u32)((u64)p >> 32); '
                    'cf = of = (p != (s64)(s32)eax); }' % c.get(ops[0]))
        a = c.get(ops[0]) if len(ops) == 2 else c.get(ops[1])
        b = c.get(ops[1]) if len(ops) == 2 else c.get(ops[2], ops[0].size)
        if ops[0].size == 2:
            return ('{ s32 p = (s32)(int16_t)%s * (s32)(int16_t)%s; %s cf = of = (p != (int16_t)p); }'
                    % (a, b, c.set(ops[0], '(u32)p')))
        if ops[0].size != 4: raise Unsupported('imul8')
        return ('{ s64 p = (s64)(s32)%s * (s64)(s32)%s; %s cf = of = (p != (s64)(s32)(u32)p); }'
                % (a, b, c.set(ops[0], '(u32)p')))
    if mn == 'mul':
        sz = ops[0].size
        if sz == 1:
            return '{ u32 r = (eax & 0xff) * %s; %s cf = of = (r > 0xff); }' % (c.get(ops[0]), reg_set('ax', 'r'))
        if sz == 2:
            return ('{ u32 r = (eax & 0xffff) * %s; %s %s cf = of = (r > 0xffff); }'
                    % (c.get(ops[0]), reg_set('ax', 'r'), reg_set('dx', 'r >> 16')))
        return ('{ u64 p = (u64)eax * (u64)%s; eax = (u32)p; edx = (u32)(p >> 32); cf = of = edx != 0; }'
                % c.get(ops[0]))
    if mn in ('div', 'idiv'):
        sz = ops[0].size
        sg = mn == 'idiv'
        if sz == 1:
            if sg:
                return ('{ s32 n = (int16_t)(eax & 0xffff); s32 d = (int8_t)%s; if (!d) GUEST_FAULT(); s32 q = n / d, r = n %% d; '
                        'if (q != (int8_t)q) GUEST_FAULT(); %s %s }' % (c.get(ops[0]), reg_set('al', 'q'), reg_set('ah', 'r')))
            return ('{ u32 n = eax & 0xffff; u32 d = %s; if (!d) GUEST_FAULT(); u32 q = n / d, r = n %% d; '
                    'if (q > 0xff) GUEST_FAULT(); %s %s }' % (c.get(ops[0]), reg_set('al', 'q'), reg_set('ah', 'r')))
        if sz == 2:
            if sg:
                return ('{ s32 n = (s32)(((u32)(edx & 0xffff) << 16) | (eax & 0xffff)); s32 d = (int16_t)%s; if (!d) GUEST_FAULT(); '
                        's32 q = n / d, r = n %% d; if (q != (int16_t)q) GUEST_FAULT(); %s %s }'
                        % (c.get(ops[0]), reg_set('ax', 'q'), reg_set('dx', 'r')))
            return ('{ u32 n = ((edx & 0xffff) << 16) | (eax & 0xffff); u32 d = %s; if (!d) GUEST_FAULT(); u32 q = n / d, r = n %% d; '
                    'if (q > 0xffff) GUEST_FAULT(); %s %s }' % (c.get(ops[0]), reg_set('ax', 'q'), reg_set('dx', 'r')))
        if not sg:
            return ('{ u64 n = ((u64)edx << 32) | eax; u32 d = %s; if (!d) GUEST_FAULT(); '
                    'eax = (u32)(n / d); edx = (u32)(n %% d); }' % c.get(ops[0]))
        return ('{ s64 n = (s64)(((u64)edx << 32) | eax); s32 d = (s32)%s; if (!d) GUEST_FAULT(); '
                'eax = (u32)(s32)(n / d); edx = (u32)(s32)(n %% d); }' % c.get(ops[0]))

    # ---- bit test family, rotate through carry, double shifts
    if mn in ('bt', 'bts', 'btr', 'btc'):
        d, bit = ops
        if bit.type == X.X86_OP_IMM: bv = '%du' % (bit.imm & 31)
        else: bv = c.get(bit, 4)
        if d.type == X.X86_OP_REG:
            v = c.get(d, 4)
            op = {'bt': '', 'bts': '%s | m' % v, 'btr': '%s & ~m' % v, 'btc': '%s ^ m' % v}[mn]
            return '{ u32 b = %s & 31, m = 1u << b; cf = (%s >> b) & 1; %s }' % (bv, v, c.set(d, op) if op else '')
        # memory operand with a register bit offset addresses a bit *string*: the offset may reach past the dword
        addr = c.addr(d)
        body = {'bt': '', 'bts': 'wr32(a, v | m);', 'btr': 'wr32(a, v & ~m);', 'btc': 'wr32(a, v ^ m);'}[mn]
        if bit.type == X.X86_OP_IMM:
            return '{ u32 a = %s, v = rd32(a), m = 1u << (%s & 31); cf = (v & m) != 0; %s }' % (addr, bv, body)
        return ('{ u32 bo = %s; u32 a = %s + (u32)(((s32)bo >> 5) * 4), v = rd32(a), m = 1u << (bo & 31); cf = (v & m) != 0; %s }'
                % (bv, addr, body))
    if mn in ('rcl', 'rcr') and ops[0].size == 4:
        cnt = '(%s & 31)' % (c.get(ops[1], 1) if ops[1].type != X.X86_OP_IMM else '%du' % (ops[1].imm & 31))
        if mn == 'rcr':
            step = 'u32 nc = v & 1; v = (v >> 1) | ((u32)cf << 31); cf = nc;'
        else:
            step = 'u32 nc = v >> 31; v = (v << 1) | (u32)cf; cf = nc;'
        return '{ u32 v = %s; for (u32 k = %s; k; k--) { %s } %s }' % (c.get(ops[0]), cnt, step, c.set(ops[0], 'v'))
    if mn in ('shld', 'shrd') and ops[0].size == 4:
        cnt = '(%s & 31)' % (c.get(ops[2], 1) if ops[2].type != X.X86_OP_IMM else '%du' % (ops[2].imm & 31))
        if mn == 'shld':
            calc = 'r = (a << n) | (b >> (32 - n)); cf = (a >> (32 - n)) & 1;'
        else:
            calc = 'r = (a >> n) | (b << (32 - n)); cf = (a >> (n - 1)) & 1;'
        return ('{ u32 a = %s, b = %s, n = %s, r = a; if (n) { %s %s zf = r == 0; sf = SIGN(r, 32); pf = parity8(r); } }'
                % (c.get(ops[0]), c.get(ops[1]), cnt, calc, c.set(ops[0], 'r')))
    if mn == 'pushal':
        return '{ u32 t = esp; esp -= 4; wr32(esp, eax); esp -= 4; wr32(esp, ecx); esp -= 4; wr32(esp, edx); esp -= 4; wr32(esp, ebx); esp -= 4; wr32(esp, t); esp -= 4; wr32(esp, ebp); esp -= 4; wr32(esp, esi); esp -= 4; wr32(esp, edi); }'
    if mn == 'popal':
        return 'edi = rd32(esp); esp += 4; esi = rd32(esp); esp += 4; ebp = rd32(esp); esp += 8; ebx = rd32(esp); esp += 4; edx = rd32(esp); esp += 4; ecx = rd32(esp); esp += 4; eax = rd32(esp); esp += 4;'
    if mn == 'pushfd':
        return ('{ u32 f = (u32)cf | 2u | ((u32)pf << 2) | ((u32)zf << 6) | ((u32)sf << 7) | ((u32)df << 10) | ((u32)of << 11) | 0x200u; '
                'f |= xfl; esp -= 4; wr32(esp, f); }')
    if mn == 'popfd':
        return '{ u32 f = rd32(esp); esp += 4; cf = f & 1; pf = (f >> 2) & 1; zf = (f >> 6) & 1; sf = (f >> 7) & 1; df = (f >> 10) & 1; of = (f >> 11) & 1; xfl = f & 0x240000u; }'
    if mn == 'cpuid':
        return '{ SAVE rt_cpuid(c); LOAD }'
    if mn == 'stmxcsr': return 'wr32(%s, 0x1f80u);' % c.addr(ops[0])
    if mn == 'ldmxcsr': return ';   /* rounding/exception modes are not modelled */'
    if mn in ('emms', 'femms'): return ''

    # ---- string ops (direction flag assumed clear, as the C runtime keeps it)
    sm = re.match(r'^(rep|repe|repz|repne|repnz)? ?(movs|stos|lods|cmps|scas)([bwd])$', mn)
    if sm and not any(o.type == X.X86_OP_REG and c.rn(o.reg).startswith('xmm') for o in ops) and not (sm.group(2) == 'cmps' and len(ops) == 3):
        pre, kind, sz = sm.groups()
        n = {'b': 1, 'w': 2, 'd': 4}[sz]
        w = n * 8
        st = 'DFSTEP(%d)' % n          # +n, or -n when the direction flag is set
        if kind == 'movs': body = 'wr%d(edi, rd%d(esi)); esi += %s; edi += %s;' % (w, w, st, st)
        elif kind == 'stos': body = 'wr%d(edi, eax); edi += %s;' % (w, st)
        elif kind == 'lods':
            body = ('eax = rd32(esi);' if n == 4 else 'eax = (eax & ~%su) | rd%d(esi);' % (hex(MASKS[n]), w)) + ' esi += %s;' % st
        elif kind == 'cmps':
            body = ('{ u32 a = rd%d(esi), b = rd%d(edi), r = (a - b) & MASK(%d); %s } esi += %s; edi += %s;'
                    % (w, w, w, flags_sub('a', 'b', 'r', w), st, st))
        else:
            body = ('{ u32 a = eax & MASK(%d), b = rd%d(edi), r = (a - b) & MASK(%d); %s } edi += %s;'
                    % (w, w, w, flags_sub('a', 'b', 'r', w), st))
        if not pre: return body
        if pre == 'rep': return 'while (ecx) { %s ecx--; }' % body
        stop = '!zf' if pre in ('repe', 'repz') else 'zf'
        return 'while (ecx) { %s ecx--; if (%s) break; }' % (body, stop)

    if mn == 'cld': return 'df = 0;'
    if mn == 'std': return 'df = 1;'
    if mn == 'lahf':
        return 'eax = (eax & 0xffff00ffu) | ((u32)((sf << 7) | (zf << 6) | (pf << 2) | 2 | cf) << 8);   /* AF is not modelled */'
    if mn == 'sahf':
        return '{ u32 v = eax >> 8; cf = v & 1; pf = (v >> 2) & 1; zf = (v >> 6) & 1; sf = (v >> 7) & 1; }'

    # ---- control flow inside the function
    if mn == 'jmp':
        if ops[0].type == X.X86_OP_IMM and ops[0].imm in labels:
            return 'goto L_%x;' % ops[0].imm
        if insn.address in JUMPTABLES:
            idx = reg_get(c.rn(ops[0].mem.index))
            cases = ' '.join('case %d: goto L_%x;' % (k, t) for k, t in sorted(JUMPTABLES[insn.address].items()))
            return 'switch ((s32)(%s)) { %s default: GUEST_FAULT(); }' % (idx, cases)
        if ops[0].type != X.X86_OP_IMM and ops[0].type != X.X86_OP_REG and ops[0].type != X.X86_OP_MEM:
            raise Unsupported('jmp operand')
        if ops[0].type == X.X86_OP_REG:
            return '{ u32 t = %s; SAVE rt_call(c, t); LOAD goto L_exit; }' % c.get(ops[0], 4)
        if ops[0].type == X.X86_OP_MEM and not ops[0].mem.index:
            # jmp [import slot]: a tail call through the import table / vtable
            return '{ u32 t = %s; SAVE rt_call(c, t); LOAD goto L_exit; }' % c.get(ops[0], 4)
        if ops[0].type == X.X86_OP_IMM and ops[0].imm in starts:
            # tail call: the callee returns to our caller, so just run it and leave
            DEPS.add(ops[0].imm)
            return '{ SAVE f_%08x(c); LOAD goto L_exit; }' % ops[0].imm
        raise Unsupported('jmp ' + ('indirect' if ops[0].type != X.X86_OP_IMM else 'out of function'))
    if mn.startswith('j') and mn[1:] in COND:
        return 'if (%s) goto L_%x;' % (COND[mn[1:]], ops[0].imm)
    if mn == 'jecxz':
        return 'if (!ecx) goto L_%x;' % ops[0].imm
    if mn == 'ret':
        n = ops[0].imm if ops else 0
        return 'esp += %d; goto L_exit;' % (4 + n)
    if mn == 'call':
        op = ops[0]
        if op.type != X.X86_OP_IMM:
            # virtual call / call through the import table: look the target up at run time.
            # The target is read before the return address is pushed (it may be esp-relative).
            return ('{ u32 t = %s; esp -= 4; wr32(esp, 0x%xu); SAVE rt_call(c, t); LOAD }'
                    % (c.get(op, 4), insn.address + insn.size))
        if op.imm not in starts: raise Unsupported('call outside .text')
        DEPS.add(op.imm)
        return '{ esp -= 4; wr32(esp, 0x%xu); SAVE f_%08x(c); LOAD }' % (insn.address + insn.size, op.imm)

    # ---- SSE
    if mn in ('movss',):
        d, s = ops
        if d.type == X.X86_OP_REG and s.type == X.X86_OP_REG:
            return '%s.u[0] = %s.u[0];' % (c.xreg(d), c.xreg(s))
        if d.type == X.X86_OP_REG:
            x = c.xreg(d)
            return '%s.u[0] = rd32(%s); %s.u[1] = %s.u[2] = %s.u[3] = 0;' % (x, c.addr(s), x, x, x)
        return 'wr32(%s, %s.u[0]);' % (c.addr(d), c.xreg(s))
    if mn in ('movaps', 'movups', 'movdqa', 'movdqu'):
        d, s = ops
        if d.type == X.X86_OP_REG and s.type == X.X86_OP_REG: return '%s = %s;' % (c.xreg(d), c.xreg(s))
        if d.type == X.X86_OP_REG: return 'rd128(%s, &%s);' % (c.addr(s), c.xreg(d))
        return 'wr128(%s, &%s);' % (c.addr(d), c.xreg(s))
    if mn == 'movd':
        d, s = ops
        for o in ops:
            if o.type == X.X86_OP_REG and c.rn(o.reg).startswith('mm'): raise Unsupported('mmx')
        if d.type == X.X86_OP_REG and c.rn(d.reg).startswith('xmm'):
            x = c.xreg(d)
            return '%s.u[0] = %s; %s.u[1] = %s.u[2] = %s.u[3] = 0;' % (x, c.get(s, 4), x, x, x)
        return c.set(d, '%s.u[0]' % c.xreg(s))
    if mn in ('movlps', 'movhps'):
        d, s = ops
        lo = 0 if mn == 'movlps' else 2
        if d.type == X.X86_OP_REG:
            x = c.xreg(d)
            return '{ u32 a = %s; %s.u[%d] = rd32(a); %s.u[%d] = rd32(a + 4); }' % (c.addr(s), x, lo, x, lo + 1)
        x = c.xreg(s)
        return '{ u32 a = %s; wr32(a, %s.u[%d]); wr32(a + 4, %s.u[%d]); }' % (c.addr(d), x, lo, x, lo + 1)
    if mn in ('movlhps', 'movhlps'):
        d, s = c.xreg(ops[0]), c.xreg(ops[1])
        if mn == 'movlhps': return '%s.u[2] = %s.u[0]; %s.u[3] = %s.u[1];' % (d, s, d, s)
        return '%s.u[0] = %s.u[2]; %s.u[1] = %s.u[3];' % (d, s, d, s)

    def src_ss(op):
        return '%s.f[0]' % c.xreg(op) if op.type == X.X86_OP_REG else 'rdf(%s)' % c.addr(op)

    def src_ps(op, tmp='s'):
        if op.type == X.X86_OP_REG: return '', c.xreg(op)
        return 'xmm_t %s; rd128(%s, &%s);' % (tmp, c.addr(op), tmp), tmp

    ss_ops = {'addss': '+', 'subss': '-', 'mulss': '*', 'divss': '/'}
    if mn in ss_ops:
        d = c.xreg(ops[0])
        return '%s.f[0] = %s.f[0] %s %s;' % (d, d, ss_ops[mn], src_ss(ops[1]))
    if mn in ('minss', 'maxss'):
        d = c.xreg(ops[0])
        return '%s.f[0] = sse_%s(%s.f[0], %s);' % (d, mn[:3], d, src_ss(ops[1]))
    if mn == 'sqrtss':
        d = c.xreg(ops[0])
        return '%s.f[0] = sqrtf(%s);' % (d, src_ss(ops[1]))
    ps_ops = {'addps': '+', 'subps': '-', 'mulps': '*', 'divps': '/'}
    if mn in ps_ops or mn in ('minps', 'maxps', 'sqrtps'):
        d = c.xreg(ops[0])
        pre, s = src_ps(ops[1])
        if mn in ps_ops: body = '%s.f[k] = %s.f[k] %s %s.f[k];' % (d, d, ps_ops[mn], s)
        elif mn == 'sqrtps': body = '%s.f[k] = sqrtf(%s.f[k]);' % (d, s)
        else: body = '%s.f[k] = sse_%s(%s.f[k], %s.f[k]);' % (d, mn[:3], d, s)
        return '{ %s for (int k = 0; k < 4; k++) %s }' % (pre, body)
    bit_ops = {'andps': '%s.u[k] & %s.u[k]', 'orps': '%s.u[k] | %s.u[k]', 'xorps': '%s.u[k] ^ %s.u[k]',
               'andnps': '~%s.u[k] & %s.u[k]'}
    if mn in bit_ops:
        d = c.xreg(ops[0])
        pre, s = src_ps(ops[1])
        return '{ %s for (int k = 0; k < 4; k++) %s.u[k] = %s; }' % (pre, d, bit_ops[mn] % (d, s))
    if mn == 'cvtsi2ss':
        d = c.xreg(ops[0])
        return '%s.f[0] = (float)(s32)%s;' % (d, c.get(ops[1], 4))
    if mn in ('cvttss2si', 'cvtss2si'):
        fn = 'cvtt_f2i' if mn == 'cvttss2si' else 'cvt_f2i'
        return c.set(ops[0], '%s(%s)' % (fn, src_ss(ops[1])))
    if mn in ('comiss', 'ucomiss'):
        a = '%s.f[0]' % c.xreg(ops[0])
        b = src_ss(ops[1])
        return ('{ float a = %s, b = %s; of = sf = 0; if (a != a || b != b) { zf = pf = cf = 1; } '
                'else { pf = 0; zf = a == b; cf = a < b; } }' % (a, b))
    if mn == 'shufps':
        d = c.xreg(ops[0])
        pre, s = src_ps(ops[1])
        imm = ops[2].imm
        return ('{ %s xmm_t t; t.u[0] = %s.u[%d]; t.u[1] = %s.u[%d]; t.u[2] = %s.u[%d]; t.u[3] = %s.u[%d]; %s = t; }'
                % (pre, d, imm & 3, d, (imm >> 2) & 3, s, (imm >> 4) & 3, s, (imm >> 6) & 3, d))
    if mn in ('unpcklps', 'unpckhps'):
        d = c.xreg(ops[0])
        pre, s = src_ps(ops[1])
        o = 0 if mn == 'unpcklps' else 2
        return ('{ %s xmm_t t; t.u[0] = %s.u[%d]; t.u[1] = %s.u[%d]; t.u[2] = %s.u[%d]; t.u[3] = %s.u[%d]; %s = t; }'
                % (pre, d, o, s, o, d, o + 1, s, o + 1, d))

    if mn[0] == 'f' or mn == 'wait':
        return x87(c, insn, mn, ops)
    r = sse2(c, insn, mn, ops)
    if r is not None: return r
    raise Unsupported(mn)


# ---------------------------------------------------------------- function discovery
def decode_at(md, code, base, addr):
    off = addr - base
    for insn in md.disasm(code[off:off + 16], addr, 1):
        return insn
    return None


def scan_table(tbl, start, nxt):
    """Entries of a switch table at tbl that point into [start, nxt). Tolerates a few unused leading slots
    (an index that can't occur) and entries *before* tbl (negative indices, as in the CRT's memmove)."""
    def ok(t): return t is not None and start <= t < nxt
    ent, skipped, k = {}, 0, 0
    while k < 512:
        t = read32(tbl + 4 * k)
        if ok(t): ent[k] = t
        elif ent or skipped >= 4: break
        else: skipped += 1
        k += 1
    k = -1
    while k >= -64:
        t = read32(tbl + 4 * k)
        if not ok(t): break
        ent[k] = t; k -= 1
    return ent


def function_extent(md, code, base, start, starts):
    """Recursive descent from start; returns sorted instruction list."""
    seen = {}
    work = [start]
    while work:
        a = work.pop()
        while a not in seen:
            if not (base <= a < base + len(code)): raise Unsupported('flow leaves .text')
            insn = decode_at(md, code, base, a)
            if insn is None: raise Unsupported('bad decode')
            seen[a] = insn
            if len(seen) > 20000: raise Unsupported('too big')
            mn = insn.mnemonic
            if mn == 'ret' or mn == 'int3': break
            if mn == 'jmp':
                op = insn.operands[0]
                if op.type == X.X86_OP_IMM and op.imm not in starts:
                    a = op.imm
                    continue
                if op.type == X.X86_OP_MEM and op.mem.index and not op.mem.base and op.mem.scale == 4 and not op.mem.segment:
                    # switch: table of code addresses; they all lie inside this function
                    nxt = min([t for t in starts if t > start] or [base + len(code)])
                    ent = scan_table(op.mem.disp & 0xffffffff, start, nxt)
                    if ent:
                        JUMPTABLES[insn.address] = ent
                        work.extend(ent.values())
                break
            if mn.startswith('j') or mn == 'jecxz':
                op = insn.operands[0]
                if op.type == X.X86_OP_IMM: work.append(op.imm)
            a = insn.address + insn.size
    return [seen[k] for k in sorted(seen)]


def translate_function(insns, start, starts):
    DEPS.clear()
    USES_FSW[0] = False
    USES_TRANSC[0] = False
    labels = set()
    for i in insns:
        if i.mnemonic.startswith('j') and i.operands and i.operands[0].type == X.X86_OP_IMM:
            labels.add(i.operands[0].imm)
        if i.address in JUMPTABLES: labels.update(JUMPTABLES[i.address].values())
    labels.add(start)   # emission is in address order, so enter through a label
    addrs = {i.address for i in insns}
    for l in labels:
        if l not in addrs and l not in starts: raise Unsupported('jump into middle of another function')
    body = []
    prev_end = None
    for i in insns:
        if prev_end is not None and i.address != prev_end:
            body.append('    goto L_%x;' % i.address)   # keep fallthrough semantics across gaps
        if i.address in labels or (prev_end is not None and i.address != prev_end):
            body.append('L_%x:' % i.address)
        if TRACE: body.append('    TRACE(0x%x)' % i.address)
        body.append('    %s /* %s %s */' % (translate(i, addrs, starts), i.mnemonic, i.op_str.replace('*/', '* /')))
        prev_end = i.address + i.size
        if i.mnemonic in ('ret', 'jmp', 'int3'):
            prev_end = None
    # an instruction list that can fall off its end would be a bug in discovery
    regs = ', '.join('%s = c->%s' % (r, r) for r in R32)
    xs = ', '.join('x%d = c->xmm[%d]' % (k, k) for k in range(8))
    back = ' '.join('c->%s = %s;' % (r, r) for r in R32) + ' ' + ' '.join('c->xmm[%d] = x%d;' % (k, k) for k in range(8))
    return ('void f_%08x(cpu_t *c)\n{\n    u32 %s;\n    xmm_t %s;\n    int zf = 0, sf = 0, cf = 0, of = 0, pf = 0, df = 0; u32 xfl = 0x200000u;   /* xfl: AC/ID flag bits (the CPU supports CPUID) */\n    goto L_%x;\n'
            '%s\nL_exit:\n    %s\n}\n' % (start, regs, xs, start, '\n'.join(body), back)), set(DEPS), USES_FSW[0] | (2 if USES_TRANSC[0] else 0)


def main():
    exe, outdir = sys.argv[1], sys.argv[2]
    os.makedirs(outdir, exist_ok=True)
    code, base, secs = load_pe(exe)
    md = Cs(CS_ARCH_X86, CS_MODE_32)
    md.detail = True

    # function starts = direct call targets inside .text
    starts = set()
    off = 0
    while off < len(code):          # linear sweep; capstone stops at undecodable bytes, so resume past them
        last = off
        for insn in md.disasm(code[off:], base + off):
            last = insn.address - base + insn.size
            if insn.mnemonic == 'call' and insn.operands[0].type == X.X86_OP_IMM:
                t = insn.operands[0].imm
                if base <= t < base + len(code): starts.add(t)
        off = last + 1 if last == off else last
    reasons = collections.Counter()
    outdir_trace = TRACE
    out = ['/* generated by x86toc.py from game.exe - do not edit */', '#include <stdlib.h>',
           '#include "runtime.h"', '#pragma GCC diagnostic ignored "-Wunused-label"', '',
           '\n'.join(SSE2_HELPERS), '',
           '#define SAVE ' + ' '.join('c->%s = %s;' % (r, r) for r in R32) + ' '
           + ' '.join('c->xmm[%d] = x%d;' % (k, k) for k in range(8)),
           '#define LOAD ' + ' '.join('%s = c->%s;' % (r, r) for r in R32) + ' '
           + ' '.join('x%d = c->xmm[%d];' % (k, k) for k in range(8)), '']
    fail_reason = {}
    stubs = set()
    cand = {}          # start -> (source, deps, ninsns)
    total_insns = 0
    for s_ in sorted(starts):
        try:
            insns = function_extent(md, code, base, s_, starts)
        except Unsupported as e:
            reasons['discovery: ' + str(e)] += 1
            fail_reason[s_] = 'discovery: ' + str(e)
            continue
        total_insns += len(insns)
        try:
            src, deps, fsw = translate_function(insns, s_, starts)
        except Unsupported as e:
            if str(e) == 'mmx' or str(e).startswith(('pf', 'pi2f')):
                # MMX / 3DNow! variants are picked by CPU detection; the port reports a CPU that never selects them
                stubs.add(s_)
                src, deps = ('void f_%08x(cpu_t *c)\n{\n    (void)c;\n    GUEST_FAULT();   /* MMX/3DNow! code path: not translated */\n}\n' % s_), set()
                cand[s_] = (src, deps, 0, False, 0)
                continue
            reasons[str(e)] += 1
            fail_reason[s_] = str(e)
            continue
        has_rep = any(i.mnemonic.startswith('rep') for i in insns)
        cand[s_] = (src, deps, len(insns), has_rep, fsw)
    own_ok = len(cand)
    # a function is usable only if everything it calls is usable (fixpoint)
    good = dict(cand)
    changed = True
    while changed:
        changed = False
        for s_ in list(good):
            if any(d not in good for d in good[s_][1]):
                del good[s_]
                changed = True
    blocked = own_ok - len(good)
    # which untranslatable callees stop the most otherwise-fine functions?
    blockers = collections.Counter()
    for s_ in cand:
        if s_ in good: continue
        for d in cand[s_][1]:
            if d not in cand: blockers[d] += 1
    # transitive impact: how many functions call (directly or not) each untranslatable function
    callers = collections.defaultdict(set)
    for s_ in cand:
        for d in cand[s_][1]: callers[d].add(s_)
    def reach(root):
        seen, st = set(), [root]
        while st:
            x = st.pop()
            for y in callers.get(x, ()):
                if y not in seen: seen.add(y); st.append(y)
        return seen
    if os.environ.get('BLOCKERS'):
        roots = sorted(((len(reach(a)), a) for a in blockers), reverse=True)[:15]
        print('untranslatable functions ranked by how many functions (transitively) call them:')
        for k, a in roots: print('  %08x  %4d  %s' % (a, k, fail_reason.get(a, '?')))
        print('callees that block the most callers (address, callers blocked, why it fails):')
        for a, k in blockers.most_common(25):
            print('  %08x  %4d  %s' % (a, k, fail_reason.get(a, '?')))
    # random inputs make rep movs/stos copy gigabytes over the test harness: flag every function that can reach one
    unsafe = {s_ for s_ in good if good[s_][3]}
    fswset = {s_ for s_ in good if good[s_][4] & 1}
    apxset = {s_ for s_ in good if good[s_][4] & 2}
    changed = True
    while changed:
        changed = False
        for s_ in good:
            if s_ not in unsafe and any(d in unsafe for d in good[s_][1]):
                unsafe.add(s_); changed = True
            if s_ not in fswset and any(d in fswset for d in good[s_][1]):
                fswset.add(s_); changed = True
            if s_ not in apxset and any(d in apxset for d in good[s_][1]):
                apxset.add(s_); changed = True
    ok = [(s_, good[s_][2]) for s_ in sorted(good)]
    ok_insns = sum(n for _, n in ok)
    for s_, _ in ok: pass
    out.insert(3, 'void rt_call(cpu_t *c, u32 target);')
    for s_, _ in ok:
        out.append('void f_%08x(cpu_t *c);' % s_)
    out.append('')
    for s_, _ in ok:
        out.append(good[s_][0])
    out.append('/* run-time dispatch for indirect calls: translated game functions by address; everything\n'
               '   else (Windows imports, unresolved targets) goes to the platform layer */')
    out.append('static const struct { u32 addr; void (*fn)(cpu_t *); } RT_TAB[] = {')
    for s_, _ in ok: out.append('    { 0x%08xu, f_%08x },' % (s_, s_))
    out.append('};')
    out.append('int rt_external_call(cpu_t *c, u32 target);\n'
               'void rt_call(cpu_t *c, u32 t)\n'
               '{\n'
               '    int lo = 0, hi = (int)(sizeof RT_TAB / sizeof RT_TAB[0]) - 1;\n'
               '    while (lo <= hi) {\n'
               '        int mid = (lo + hi) / 2;\n'
               '        if (RT_TAB[mid].addr == t) { RT_TAB[mid].fn(c); return; }\n'
               '        if (RT_TAB[mid].addr < t) lo = mid + 1; else hi = mid - 1;\n'
               '    }\n'
               '    if (!rt_external_call(c, t)) GUEST_FAULT();\n'
               '}')
    open(os.path.join(outdir, 'gen.c'), 'w').write('\n'.join(out))
    with open(os.path.join(outdir, 'gen_list.h'), 'w') as f:
        f.write('/* generated by x86toc.py */\n')
        for s_, n in ok: f.write('void f_%08x(cpu_t *c);\n' % s_)
        f.write('static const struct { u32 addr; void (*fn)(cpu_t *); int ninsn; int unsafe; int fsw; int approx; } GEN[] = {\n')
        for s_, n in ok: f.write('    { 0x%08xu, f_%08x, %d, %d, %d, %d },\n' % (s_, s_, n, 1 if s_ in unsafe else 0, 1 if s_ in fswset else 0, 1 if s_ in apxset else 0))
        f.write('};\n')
    print('own instructions all supported: %d, of which %d dropped because a callee is not translatable' % (own_ok, blocked))
    print('functions found: %d, translated: %d (%.1f%%), of which %d are stubs for MMX/3DNow! paths' % (len(starts), len(ok), 100.0 * len(ok) / len(starts), len(stubs & set(good))))
    print('instructions in discovered functions: %d, in translated ones: %d' % (total_insns, ok_insns))
    print('top reasons a function itself could not be translated:')
    for r, n in reasons.most_common(25):
        print('  %5d  %s' % (n, r))


if __name__ == '__main__':
    main()
