#!/usr/bin/env python3
"""Checks the Direct3D 8 shader translator (360_src/engine/d3dshader.c) against the D3D semantics.

Runs in WSL, where xsdk's host tools are built (~/xsdk: libxsc.so, xdis/simulate.py). For each shader:
  D3D token stream --d3dshader.c--> SPIR-V --xsc--> Xenos container --simulate.py--> exports
and the exports are compared with a small reference interpreter of the D3D instruction set written here, on random
inputs. The shaders are my own synthetic ones (one per instruction and modifier) plus, when given, the token streams
the game creates (gwg_shaders.txt from the PC shim's [Debug] TraceD3D=1 + shader dump), which stay on the player's
machine.

  python3 360_src/tests/shader_test.py [gwg_shaders.txt]
"""
import ctypes
import math
import os
import random
import struct
import subprocess
import sys

XSDK = os.path.expanduser("~/xsdk/xenos-toolchain")
sys.path.insert(0, XSDK)
import xdis.simulate as sim  # noqa: E402
import xsc.native as native  # noqa: E402
from xasm.program import XSDK_REGISTERS  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
ENGINE = os.path.join(HERE, "..", "engine")
LIB = os.path.expanduser("~/gwg_d3dshader.so")

f32 = sim.single


def build():
    subprocess.check_call(["gcc", "-O1", "-Wall", "-Wextra", "-shared", "-fPIC", "-o", LIB, os.path.join(ENGINE, "d3dshader.c")])
    lib = ctypes.CDLL(LIB)

    class Info(ctypes.Structure):
        _fields_ = [("inputs", ctypes.c_uint32), ("outputs", ctypes.c_uint32), ("samplers", ctypes.c_uint32), ("error", ctypes.c_char_p)]

    lib.d3dsh_translate.argtypes = [ctypes.POINTER(ctypes.c_uint32), ctypes.c_uint32, ctypes.c_int, ctypes.c_int, ctypes.POINTER(ctypes.c_uint32), ctypes.c_uint32, ctypes.POINTER(Info)]
    lib.d3dsh_translate.restype = ctypes.c_int

    def translate(tokens, pixel, alpha=0):
        arr = (ctypes.c_uint32 * len(tokens))(*tokens)
        out = (ctypes.c_uint32 * 16384)()
        info = Info()
        n = lib.d3dsh_translate(arr, len(tokens), 1 if pixel else 0, alpha, out, 16384, ctypes.byref(info))
        if n < 0:
            raise ValueError(info.error.decode())
        return struct.pack("<%dI" % n, *out[:n]), info

    return translate


# ---- token encoding -----------------------------------------------------------------------------------------------
TEMP, INPUT, CONST, ADDR, RASTOUT, ATTROUT, OUTPUT = range(7)
OPS = {"texkill": 65, "nop": 0, "mov": 1, "add": 2, "sub": 3, "mad": 4, "mul": 5, "rcp": 6, "rsq": 7, "dp3": 8, "dp4": 9, "min": 10, "max": 11,
       "slt": 12, "sge": 13, "exp": 14, "log": 15, "lit": 16, "dst": 17, "lrp": 18, "frc": 19, "m4x4": 20, "m4x3": 21, "m3x4": 22,
       "m3x3": 23, "m3x2": 24, "texcoord": 64, "tex": 66, "cnd": 80, "def": 81, "cmp": 88}
NTOK = {"texkill": 1, "nop": 0, "mov": 2, "add": 3, "sub": 3, "mad": 4, "mul": 3, "rcp": 2, "rsq": 2, "dp3": 3, "dp4": 3, "min": 3, "max": 3, "slt": 3,
        "sge": 3, "exp": 2, "log": 2, "lit": 2, "dst": 3, "lrp": 4, "frc": 2, "m4x4": 3, "m4x3": 3, "m3x4": 3, "m3x3": 3, "m3x2": 3,
        "texcoord": 1, "tex": 1, "cnd": 4, "def": 5, "cmp": 4}
SWZ = {c: i for i, c in enumerate("xyzw")}


def reg_bits(t, n):
    return n | ((t & 7) << 28) | (((t >> 3) & 3) << 11)


def D(t, n, mask="xyzw", sat=False, shift=0):
    m = sum(1 << SWZ[c] for c in mask)
    return 0x80000000 | reg_bits(t, n) | (m << 16) | ((1 if sat else 0) << 20) | ((shift & 15) << 24)


def Sr(t, n, swz="xyzw", mod=0):
    if len(swz) == 1:
        swz *= 4
    s = sum(SWZ[c] << (2 * i) for i, c in enumerate(swz))
    return 0x80000000 | reg_bits(t, n) | (s << 16) | (mod << 24)


def prog(version, *instrs):
    out = [version]
    for name, *toks in instrs:
        if name == "def":
            toks = list(toks[:1]) + [struct.unpack("<I", struct.pack("<f", v))[0] for v in toks[1:]]
        assert len(toks) == NTOK[name], (name, toks)
        out += [OPS[name]] + toks
    return out + [0xFFFF]


# ---- reference interpreter ----------------------------------------------------------------------------------------
def fields(token):
    t = ((token >> 28) & 7) | ((token >> 8) & 0x18)
    return t, token & 0x7FF


def ref_run(tokens, pixel, inputs, consts, tex):
    """inputs: {(type, n): [4 floats]}; consts: {n: [4]}; tex(stage, u, v) -> [4]. Returns the register file."""
    regs = {k: list(v) for k, v in inputs.items()}
    cdefs = {}
    i = 1
    stream = []
    while tokens[i] != 0xFFFF:
        w = tokens[i]
        op = w & 0xFFFF
        if op == 0xFFFE:
            i += 1 + ((w >> 16) & 0x7FFF)
            continue
        name = next(k for k, v in OPS.items() if v == op)
        n = NTOK[name]
        stream.append((name, tokens[i + 1:i + 1 + n]))
        i += 1 + n
    for name, t in stream:
        if name == "def":
            cdefs[reg_bits_num(t[0])] = [f32(struct.unpack("<f", struct.pack("<I", x))[0]) for x in t[1:5]]

    def get(token):
        ty, n = fields(token)
        if ty == CONST:
            v = list(cdefs.get(n) or consts[n])
            if pixel:
                v = [min(1.0, max(-1.0, x)) for x in v]
        else:
            v = list(regs.get((ty, n), [0.0] * 4))
        sw = (token >> 16) & 0xFF
        v = [v[(sw >> (2 * k)) & 3] for k in range(4)]
        mod = (token >> 24) & 15
        if mod == 1: v = [-x for x in v]
        elif mod == 2: v = [f32(x - 0.5) for x in v]
        elif mod == 3: v = [-f32(x - 0.5) for x in v]
        elif mod == 4: v = [f32(f32(x - 0.5) * 2) for x in v]
        elif mod == 5: v = [-f32(f32(x - 0.5) * 2) for x in v]
        elif mod == 6: v = [f32(1 - x) for x in v]
        elif mod == 7: v = [f32(x * 2) for x in v]
        elif mod == 8: v = [-f32(x * 2) for x in v]
        elif mod == 11: v = [abs(x) for x in v]
        elif mod == 12: v = [-abs(x) for x in v]
        return v

    def put(token, v):
        ty, n = fields(token)
        mask = (token >> 16) & 15
        sat = (token >> 20) & 1
        shift = (token >> 24) & 15
        if shift > 7: shift -= 16
        v = [f32(x * (2.0 ** shift)) for x in v]
        if sat: v = [min(1.0, max(0.0, x)) for x in v]
        old = regs.get((ty, n), [0.0] * 4)
        regs[(ty, n)] = [v[k] if mask >> k & 1 else old[k] for k in range(4)]

    def dp(a, b, k):
        s = 0.0
        for x, y in zip(a[:k], b[:k]):
            s = f32(s + f32(x * y))
        return [s] * 4

    for name, t in stream:
        if name == "def" or name == "nop":
            continue
        if name == "mov": put(t[0], get(t[1]))
        elif name == "add": put(t[0], [f32(a + b) for a, b in zip(get(t[1]), get(t[2]))])
        elif name == "sub": put(t[0], [f32(a - b) for a, b in zip(get(t[1]), get(t[2]))])
        elif name == "mul": put(t[0], [f32(a * b) for a, b in zip(get(t[1]), get(t[2]))])
        elif name == "mad": put(t[0], [f32(f32(a * b) + c) for a, b, c in zip(get(t[1]), get(t[2]), get(t[3]))])
        elif name == "dp3": put(t[0], dp(get(t[1]), get(t[2]), 3))
        elif name == "dp4": put(t[0], dp(get(t[1]), get(t[2]), 4))
        elif name == "min": put(t[0], [min(a, b) for a, b in zip(get(t[1]), get(t[2]))])
        elif name == "max": put(t[0], [max(a, b) for a, b in zip(get(t[1]), get(t[2]))])
        elif name == "slt": put(t[0], [1.0 if a < b else 0.0 for a, b in zip(get(t[1]), get(t[2]))])
        elif name == "sge": put(t[0], [1.0 if a >= b else 0.0 for a, b in zip(get(t[1]), get(t[2]))])
        elif name == "rcp": put(t[0], [f32(1.0 / get(t[1])[0])] * 4)
        elif name == "rsq": put(t[0], [f32(1.0 / math.sqrt(abs(x))) for x in get(t[1])])
        elif name == "exp": put(t[0], [f32(2.0 ** x) for x in get(t[1])])
        elif name == "log": put(t[0], [f32(math.log2(abs(x))) for x in get(t[1])])
        elif name == "frc": put(t[0], [f32(x - math.floor(x)) for x in get(t[1])])
        elif name == "dst":
            a, b = get(t[1]), get(t[2])
            put(t[0], [1.0, f32(a[1] * b[1]), a[2], b[3]])
        elif name == "lrp": put(t[0], [f32(f32(a * f32(b - c)) + c) for a, b, c in zip(get(t[1]), get(t[2]), get(t[3]))])
        elif name in ("m4x4", "m4x3", "m3x4", "m3x3", "m3x2"):
            a = get(t[1])
            base = fields(t[2])[1]
            dim = 4 if name in ("m4x4", "m4x3") else 3
            rows = {"m4x4": 4, "m4x3": 3, "m3x4": 4, "m3x3": 3, "m3x2": 2}[name]
            out = [dp(a, list(cdefs.get(base + r) or consts[base + r]), dim)[0] for r in range(rows)] + [0.0] * (4 - rows)
            put(t[0], out)
        elif name == "cnd": put(t[0], [b if get(t[1])[3] > 0.5 else c for b, c in zip(get(t[2]), get(t[3]))])
        elif name == "cmp": put(t[0], [b if a >= 0 else c for a, b, c in zip(get(t[1]), get(t[2]), get(t[3]))])
        elif name == "tex":
            _, n = fields(t[0])
            uv = regs.get((ADDR, n), [0.0] * 4)
            regs[(ADDR, n)] = tex(n, uv[0], uv[1])
        elif name == "texcoord":
            pass
        else:
            raise NotImplementedError(name)
    return regs


def reg_bits_num(token):
    return token & 0x7FF


# ---- running the translated shader on the simulator ----------------------------------------------------------------------
def tex_fn(stage, u, v):
    return [f32(0.25 + 0.5 * abs(math.sin(u * 3 + stage))), f32(0.5 + 0.4 * math.cos(v * 2 - stage)), f32(abs(u * v) % 1.0), f32(0.75 - 0.25 * math.sin(u + v))]


def rand4(rng, lo=-2.0, hi=2.0):
    return [f32(rng.uniform(lo, hi)) for _ in range(4)]


def check_one(translate, name, tokens, pixel, rng, trials=6):
    spirv, info = translate(tokens, pixel)
    container, manifest, resources = native.compile_spirv(spirv, XSDK_REGISTERS.pixel, XSDK_REGISTERS.vertex, False)
    literals = {e[0]: list(e[1]) for e in manifest if len(e) == 2}
    block = [r for r in resources if r[0] == "uniform"]
    base = block[0][3] if block else None
    used = [n for n in range(16) if info.inputs >> n & 1]
    ncon = 8 if pixel else 96
    worst = 0.0
    for _ in range(trials):
        consts = {n: rand4(rng, -1.5, 1.5) for n in range(ncon)}
        cregs = dict(literals)
        if base is not None:
            for n in range(ncon):
                cregs[base + n] = consts[n]
        if pixel:
            ins = {(INPUT, 0): rand4(rng, 0, 1), (INPUT, 1): rand4(rng, 0, 1)}
            for n in range(4):
                ins[(ADDR, n)] = rand4(rng, 0, 1)
            regs0 = {0: ins[(INPUT, 0)], 1: ins[(INPUT, 1)]}
            for n in range(4):
                regs0[2 + n] = ins[(ADDR, n)]
            res = sim.run(container, regs0, cregs, texture_fetch=lambda slot, c: tex_fn(slot_stage(slot, info), c[0], c[1]))
            want = ref_run(tokens, True, ins, consts, tex_fn)
            r0 = [min(1.0, max(0.0, x)) for x in want.get((TEMP, 0), [0.0] * 4)]
            got = res.exports[0]
            compare(name, "r0", got, r0)
            worst = max(worst, err(got, r0))
        else:
            vin = {n: rand4(rng, -3, 3) for n in used}
            ins = {(INPUT, n): v for n, v in vin.items()}
            order = dict(enumerate(sorted(used, reverse=True)))   # xsc issues the fetches from the highest Location down
            res = sim.run(container, {}, cregs, vertex_fetch=lambda k, fetch, index: vin[order[k]])
            want = ref_run(tokens, False, ins, consts, None)
            checks = [("oPos", (RASTOUT, 0), 62)] if info.outputs & 256 else []
            checks += [(f"oD{n}", (ATTROUT, n), n) for n in range(2) if info.outputs >> n & 1]
            # interpolators pack from 0 in location order
            slot = 0
            checks = [c for c in checks if c[0] == "oPos"]
            outs = [(f"oD{n}", (ATTROUT, n)) for n in range(2) if info.outputs >> n & 1] + [(f"oT{n}", (OUTPUT, n)) for n in range(4) if info.outputs >> (2 + n) & 1]
            for label, key in outs:
                checks.append((label, key, key[1] + (2 if key[0] == OUTPUT else 0)))   # exports are keyed by Location
            for label, key, ex in checks:
                g = res.exports.get(ex)
                if g is None: print('   exports', sorted(res.exports), 'wanted', label, ex)
                w = want.get(key, [0.0] * 4)
                compare(name, label, g, w)
                worst = max(worst, err(g, w))
    return worst


def slot_stage(slot, info):
    used = [n for n in range(4) if info.samplers >> n & 1]
    return used[slot] if slot < len(used) else slot


def err(g, w):
    return max((abs(a - b) / max(1.0, abs(b)) for a, b in zip(g, w) if not (math.isinf(a) and math.isinf(b) and (a > 0) == (b > 0))), default=0.0)


def compare(name, what, got, want):
    if got is None or err(got, want) > 2e-5:
        raise AssertionError("%s: %s got %s, want %s" % (name, what, got, want))


# ---- synthetic shaders --------------------------------------------------------------------------------------------------
VS, PS = 0xFFFE0101, 0xFFFF0101


def synthetic():
    r = lambda n, m="xyzw": D(TEMP, n, m)
    pos = D(RASTOUT, 0)
    out = []
    def vs(name, *ins, tail=True):
        # every vertex shader must write oPos; finish by moving r0 to it
        body = list(ins)
        if tail:
            body.append(("mov", pos, Sr(TEMP, 0)))
        out.append((name, prog(VS, *body), False))
    def ps(name, *ins):
        out.append((name, prog(PS, *ins), True))
    v0, v1 = lambda s="xyzw", m=0: Sr(INPUT, 0, s, m), lambda s="xyzw", m=0: Sr(INPUT, 1, s, m)
    c = lambda n, s="xyzw", m=0: Sr(CONST, n, s, m)
    t = lambda n, s="xyzw", m=0: Sr(TEMP, n, s, m)
    for op in ("add", "sub", "mul", "min", "max", "slt", "sge", "dp3", "dp4", "dst"):
        vs("vs " + op, (op, r(0), v0(), c(1)))
    vs("vs mad", ("mad", r(0), v0(), c(1), v1()))
    vs("vs mov swizzle neg", ("mov", r(0), v0("wzyx", 1)))
    vs("vs write mask", ("mov", r(0), c(5)), ("mov", r(0, "yw"), v0("zzxx")))
    vs("vs rcp", ("rcp", r(0), c(2, "w")))
    vs("vs rsq", ("rsq", r(0), v0()))
    vs("vs exp log", ("exp", r(0), v0("xxxx")), ("log", r(1), v1()), ("add", r(0), t(0), t(1)))
    vs("vs frc", ("frc", r(0), v0()))
    vs("vs lrp", ("lrp", r(0), v0(), v1(), c(3)))
    for op in ("m4x4", "m4x3", "m3x4", "m3x3", "m3x2"):
        vs("vs " + op, (op, r(0), v0(), c(10)))
    vs("vs outputs", ("m4x4", pos, v0(), c(0)), ("mov", D(ATTROUT, 0), v1()), ("mov", D(OUTPUT, 1), v0("yxwz")), ("add", D(OUTPUT, 0), v1(), c(4)), tail=False)
    vs("vs def", ("def", D(CONST, 7), 0.5, -1.25, 2.0, 3.0), ("add", r(0), v0(), c(7)))
    vs("vs temp chain", ("m4x4", r(0), v0(), c(0)), ("dp3", r(1), t(0), c(8)), ("rcp", r(2), t(1, "x")), ("mul", r(0), t(0), t(2)))
    c1, c0 = (lambda n, s="xyzw", m=0: Sr(CONST, n, s, m)), None
    vin = lambda n, s="xyzw", m=0: Sr(INPUT, n, s, m)
    r0 = D(TEMP, 0)
    ps("ps mov v0", ("mov", r0, vin(0)))
    ps("ps mul v0 v1", ("mul", r0, vin(0), vin(1)))
    ps("ps add sat x2", ("add", D(TEMP, 0, "xyzw", True, 1), vin(0), vin(1)))
    ps("ps sub d2", ("sub", D(TEMP, 0, "xyzw", False, 15), vin(0), vin(1)))
    ps("ps mad const", ("mad", r0, vin(0), c1(0), c1(1)))
    ps("ps tex", ("tex", D(ADDR, 0)), ("mov", r0, Sr(ADDR, 0)))
    ps("ps tex mul", ("tex", D(ADDR, 0)), ("tex", D(ADDR, 1)), ("mul", r0, Sr(ADDR, 0), Sr(ADDR, 1)), ("mul", r0, Sr(TEMP, 0), vin(0)))
    ps("ps lrp", ("lrp", r0, vin(0), vin(1), c1(2)))
    ps("ps dp3 mask", ("dp3", D(TEMP, 0, "xyz"), vin(0), vin(1)), ("mov", D(TEMP, 0, "w"), vin(1, "w")))
    ps("ps cnd", ("cnd", r0, vin(0, "w"), vin(0), vin(1)))
    ps("ps cmp", ("cmp", r0, vin(0, "xyzw", 1), vin(0), vin(1)))
    ps("ps modifiers", ("mul", r0, vin(0, "xyzw", 6), vin(1, "xyzw", 4)), ("add", D(TEMP, 1), Sr(TEMP, 0), vin(0, "xyzw", 2)), ("mov", r0, Sr(TEMP, 1, "xyzw", 7)))
    ps("ps def", ("def", D(CONST, 3), 0.25, 0.5, 0.75, 1.0), ("mul", r0, vin(0), c1(3)))
    ps("ps t input", ("texcoord", D(ADDR, 2)), ("mul", r0, Sr(ADDR, 2), vin(0)))
    return out


def alpha_tests(translate):
    """ps_1_1 mov r0, v0 with each alpha test: the pixel is killed exactly when alpha FUNC ref fails."""
    toks = prog(PS, ("mov", D(TEMP, 0), Sr(INPUT, 0)))
    funcs = {1: lambda a, r: False, 2: lambda a, r: a < r, 3: lambda a, r: a == r, 4: lambda a, r: a <= r, 5: lambda a, r: a > r,
             6: lambda a, r: a != r, 7: lambda a, r: a >= r}
    bad = 0
    for func, fn in funcs.items():
        spirv, info = translate(toks, True, func)
        container, manifest, resources = native.compile_spirv(spirv, XSDK_REGISTERS.pixel, XSDK_REGISTERS.vertex, False)
        base = [r for r in resources if r[0] == "uniform"][0][3]
        literals = {e[0]: list(e[1]) for e in manifest if len(e) == 2}
        for a in (0.0, 0.25, 0.5, 0.75, 1.0):
            ref = f32(0.5)
            cregs = dict(literals)
            cregs[base + 8] = [ref, 0.0, 0.0, 0.0]
            res = sim.run(container, {0: [0.1, 0.2, 0.3, f32(a)]}, cregs)
            ok = res.killed == (not fn(f32(a), ref))
            if not ok:
                bad += 1
                print("  FAIL alpha test func %d alpha %.2f killed=%s" % (func, a, res.killed))
    print("  %s alpha test: 7 compare functions x 5 alphas" % ("FAIL" if bad else "PASS"))
    return bad


def captured(path):
    shaders = []
    for ln in open(path):
        p = ln.split()
        if len(p) > 2 and p[1] == "fn":
            toks = [int(x, 16) for x in p[2:]]
            shaders.append((p[0] + " " + str(len(shaders)), toks, p[0] == "ps"))
    return shaders


def main():
    translate = build()
    rng = random.Random(1234)
    cases = synthetic()
    if len(sys.argv) > 1:
        cases += captured(sys.argv[1])
    failed = alpha_tests(translate)
    for name, toks, pixel in cases:
        try:
            worst = check_one(translate, name, toks, pixel, rng)
            print("  PASS %-28s (worst relative error %.1e)" % (name, worst))
        except Exception as e:
            failed += 1
            print("  FAIL %-28s %s: %s" % (name, type(e).__name__, str(e)[:200]))
    print("%d shaders, %d failed" % (len(cases), failed))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
