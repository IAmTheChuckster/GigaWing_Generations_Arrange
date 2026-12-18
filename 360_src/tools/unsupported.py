"""List every instruction x86toc cannot translate yet, ranked by how many functions contain it.
Usage: PYTHONPATH=360_src/recomp python 360_src/tools/unsupported.py game.exe"""
import sys, collections
import x86toc as T
from capstone import Cs, CS_ARCH_X86, CS_MODE_32
from capstone import x86_const as X

code, base, secs = T.load_pe(sys.argv[1])
md = Cs(CS_ARCH_X86, CS_MODE_32); md.detail = True
starts = set(); off = 0
while off < len(code):
    last = off
    for i in md.disasm(code[off:], base + off):
        last = i.address - base + i.size
        if i.mnemonic == 'call' and i.operands[0].type == X.X86_OP_IMM and base <= i.operands[0].imm < base + len(code):
            starts.add(i.operands[0].imm)
    off = last + 1 if last == off else last
funcs_with = collections.defaultdict(set); count = collections.Counter(); ex = {}
for s in sorted(starts):
    try: insns = T.function_extent(md, code, base, s, starts)
    except T.Unsupported: continue
    addrs = {i.address for i in insns}
    for i in insns:
        try: T.translate(i, addrs | starts, starts)
        except T.Unsupported as e:
            key = '%s (%s)' % (i.mnemonic, e) if str(e) != i.mnemonic else i.mnemonic
            funcs_with[key].add(s); count[key] += 1; ex.setdefault(key, '%08x: %s %s' % (i.address, i.mnemonic, i.op_str))
        except Exception as e:
            key = 'CRASH %s: %s' % (i.mnemonic, e); funcs_with[key].add(s); count[key] += 1; ex.setdefault(key, '%08x: %s %s' % (i.address, i.mnemonic, i.op_str))
for k, n in sorted(count.items(), key=lambda kv: -len(funcs_with[kv[0]]))[:200]:
    print('%5d funcs %5d uses  %-34s e.g. %s' % (len(funcs_with[k]), n, k, ex[k]))
