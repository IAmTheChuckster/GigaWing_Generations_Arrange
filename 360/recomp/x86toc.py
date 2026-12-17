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
import struct, sys, os, collections
from capstone import Cs, CS_ARCH_X86, CS_MODE_32
from capstone import x86_const as X

IMAGE_BASE = 0x400000


class Unsupported(Exception):
    pass


# ---------------------------------------------------------------- PE loading
def load_pe(path):
    d = open(path, 'rb').read()
    pe = struct.unpack_from('<I', d, 0x3c)[0]
    nsec = struct.unpack_from('<H', d, pe + 6)[0]
    opt = pe + 24
    secs = []
    for i in range(nsec):
        name, vsz, va, rsz, roff = struct.unpack_from('<8sIIII', d, opt + 224 + i * 40)
        secs.append((name.rstrip(b'\0').decode(), va, vsz, roff, rsz))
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
        if m.segment != 0:
            raise Unsupported('segment ' + self.rn(m.segment))
        parts = []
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
def translate(insn, labels, fn_end_ok):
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
        return 'abort(); /* int3 */'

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
            if ops[0].size != 4: raise Unsupported('imul8/16')
            return ('{ s64 p = (s64)(s32)eax * (s64)(s32)%s; eax = (u32)p; edx = (u32)((u64)p >> 32); '
                    'cf = of = (p != (s64)(s32)eax); }' % c.get(ops[0]))
        if ops[0].size != 4: raise Unsupported('imul16')
        a = c.get(ops[0]) if len(ops) == 2 else c.get(ops[1])
        b = c.get(ops[1]) if len(ops) == 2 else c.get(ops[2], 4)
        return ('{ s64 p = (s64)(s32)%s * (s64)(s32)%s; %s cf = of = (p != (s64)(s32)(u32)p); }'
                % (a, b, c.set(ops[0], '(u32)p')))
    if mn == 'mul':
        if ops[0].size != 4: raise Unsupported('mul8/16')
        return ('{ u64 p = (u64)eax * (u64)%s; eax = (u32)p; edx = (u32)(p >> 32); cf = of = edx != 0; }'
                % c.get(ops[0]))
    if mn in ('div', 'idiv'):
        if ops[0].size != 4: raise Unsupported('div8/16')
        if mn == 'div':
            return ('{ u64 n = ((u64)edx << 32) | eax; u32 d = %s; if (!d) abort(); '
                    'eax = (u32)(n / d); edx = (u32)(n %% d); }' % c.get(ops[0]))
        return ('{ s64 n = (s64)(((u64)edx << 32) | eax); s32 d = (s32)%s; if (!d) abort(); '
                'eax = (u32)(s32)(n / d); edx = (u32)(s32)(n %% d); }' % c.get(ops[0]))

    # ---- string ops (direction flag assumed clear, as the C runtime keeps it)
    if mn in ('rep movsd', 'rep movsb', 'rep stosd', 'rep stosb', 'movsd', 'movsb', 'stosd', 'stosb') \
            and not (mn == 'movsd' and ops and ops[0].type == X.X86_OP_REG):
        n = 4 if mn.endswith('d') else 1
        body = ('wr%d(edi, rd%d(esi)); esi += %d; edi += %d;' % (n * 8, n * 8, n, n)) if 'movs' in mn \
            else ('wr%d(edi, eax); edi += %d;' % (n * 8, n))
        return ('while (ecx) { %s ecx--; }' % body) if mn.startswith('rep') else body

    # ---- control flow inside the function
    if mn == 'jmp':
        if ops[0].type == X.X86_OP_IMM and ops[0].imm in labels:
            return 'goto L_%x;' % ops[0].imm
        raise Unsupported('jmp ' + ('indirect' if ops[0].type != X.X86_OP_IMM else 'out of function'))
    if mn.startswith('j') and mn[1:] in COND:
        return 'if (%s) goto L_%x;' % (COND[mn[1:]], ops[0].imm)
    if mn == 'jecxz':
        return 'if (!ecx) goto L_%x;' % ops[0].imm
    if mn == 'ret':
        n = ops[0].imm if ops else 0
        return 'esp += %d; goto L_exit;' % (4 + n)
    if mn == 'call':
        raise Unsupported('call')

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

    raise Unsupported(mn)


# ---------------------------------------------------------------- function discovery
def decode_at(md, code, base, addr):
    off = addr - base
    for insn in md.disasm(code[off:off + 16], addr, 1):
        return insn
    return None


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
                break
            if mn.startswith('j') or mn == 'jecxz':
                op = insn.operands[0]
                if op.type == X.X86_OP_IMM: work.append(op.imm)
            a = insn.address + insn.size
    return [seen[k] for k in sorted(seen)]


def translate_function(insns, start):
    labels = set()
    for i in insns:
        if i.mnemonic.startswith('j') and i.operands and i.operands[0].type == X.X86_OP_IMM:
            labels.add(i.operands[0].imm)
    labels.add(start)   # emission is in address order, so enter through a label
    addrs = {i.address for i in insns}
    for l in labels:
        if l not in addrs: raise Unsupported('tail jump to another function')
    body = []
    prev_end = None
    for i in insns:
        if prev_end is not None and i.address != prev_end:
            body.append('    goto L_%x;' % i.address)   # keep fallthrough semantics across gaps
        if i.address in labels or (prev_end is not None and i.address != prev_end):
            body.append('L_%x:' % i.address)
        body.append('    %s /* %s %s */' % (translate(i, addrs, True), i.mnemonic, i.op_str.replace('*/', '* /')))
        prev_end = i.address + i.size
        if i.mnemonic in ('ret', 'jmp', 'int3'):
            prev_end = None
    # an instruction list that can fall off its end would be a bug in discovery
    regs = ', '.join('%s = c->%s' % (r, r) for r in R32)
    xs = ', '.join('x%d = c->xmm[%d]' % (k, k) for k in range(8))
    back = ' '.join('c->%s = %s;' % (r, r) for r in R32) + ' ' + ' '.join('c->xmm[%d] = x%d;' % (k, k) for k in range(8))
    return ('void f_%08x(cpu_t *c)\n{\n    u32 %s;\n    xmm_t %s;\n    int zf = 0, sf = 0, cf = 0, of = 0, pf = 0;\n    goto L_%x;\n'
            '%s\nL_exit:\n    %s\n}\n' % (start, regs, xs, start, '\n'.join(body), back))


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
    ok = []
    out = ['/* generated by x86toc.py from game.exe - do not edit */', '#include <stdlib.h>',
           '#include "runtime.h"', '#pragma GCC diagnostic ignored "-Wunused-label"', '']
    total_insns = ok_insns = 0
    for s in sorted(starts):
        try:
            insns = function_extent(md, code, base, s, starts)
        except Unsupported as e:
            reasons['discovery: ' + str(e)] += 1
            continue
        total_insns += len(insns)
        try:
            src = translate_function(insns, s)
        except Unsupported as e:
            reasons[str(e)] += 1
            continue
        ok.append((s, len(insns)))
        ok_insns += len(insns)
        out.append(src)
    open(os.path.join(outdir, 'gen.c'), 'w').write('\n'.join(out))
    with open(os.path.join(outdir, 'gen_list.h'), 'w') as f:
        f.write('/* generated by x86toc.py */\n')
        for s, n in ok: f.write('void f_%08x(cpu_t *c);\n' % s)
        f.write('static const struct { u32 addr; void (*fn)(cpu_t *); int ninsn; } GEN[] = {\n')
        for s, n in ok: f.write('    { 0x%08xu, f_%08x, %d },\n' % (s, s, n))
        f.write('};\n')
    print('functions found: %d, translated: %d (%.1f%%)' % (len(starts), len(ok), 100.0 * len(ok) / len(starts)))
    print('instructions in discovered functions: %d, in translated ones: %d' % (total_insns, ok_insns))
    print('top reasons a function was skipped:')
    for r, n in reasons.most_common(25):
        print('  %5d  %s' % (n, r))


if __name__ == '__main__':
    main()
