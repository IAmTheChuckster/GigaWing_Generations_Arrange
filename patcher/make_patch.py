#!/usr/bin/env python3
"""Prototype of the web patcher's game.exe patch (the page will do the same in JavaScript).

Usage: make_patch.py <game.exe in> <game.exe out>

Adds a new section ".gwg" (our own flag cell and code, patcher/title_cave.s) to a copy of your
game.exe and redirects the title scene's "PRESS START BUTTON TO START" block to it. Nothing from the
game is stored in this repository: the game build is identified by its SHA-256 and the patch only
holds our own bytes and addresses.
"""
import hashlib, struct, sys

GAME_SHA256 = "b24c41a16293230e815e05f3f2cc15fd1940074cc8023144c5143aaad37cfedc"  # Ver.2.02J
SECTION_VA = 0x5C8000          # image base 0x400000 + the old SizeOfImage 0x1C8000
CAVE_VA = SECTION_VA + 0x40
CAVE_HEAD = bytes.fromhex("c6050080 5c0001".replace(" ", ""))   # mov byte ptr [0x5C8000], 1
PROMPT_VA = 0x51E8FF           # start of the title scene's prompt block: push 0x58895C ("PressStartButton")
PROMPT_ORIG = bytes.fromhex("685c895800")
PROMPT_SKIP_VA = 0x51EA3D      # where the title draw function continues when no prompt is shown
MODE_VA = SECTION_VA + 0x10    # the shim writes the title choice here: 0 ORIGINAL ARCADE, 1 ARRANGE MODE
# ARRANGE MODE: the Reflect Force cool down after launching runs twice as fast. The game counts the cool down
# timer down by one frame step at 0x490A03 (subss xmm0,[esi+0x30]); the cave subtracts it a second time when
# the mode byte is 1, so ORIGINAL ARCADE keeps the exact original behaviour (patcher/arrange_cooldown.s).
COOLDOWN_VA = 0x490A03
COOLDOWN_ORIG = bytes.fromhex("f30f5c4630")
COOLDOWN_BACK_VA = 0x490A08
COOLDOWN_CAVE_VA = SECTION_VA + 0x60


def va_to_off(d, va):
    pe = struct.unpack_from("<I", d, 0x3C)[0]
    nsec = struct.unpack_from("<H", d, pe + 6)[0]
    opt = struct.unpack_from("<H", d, pe + 20)[0]
    base = struct.unpack_from("<I", d, pe + 24 + 28)[0]
    so = pe + 24 + opt
    for i in range(nsec):
        _, vs, rva, rs, ro = struct.unpack_from("<8sIIII", d, so + 40 * i)
        if base + rva <= va < base + rva + max(vs, rs):
            return ro + va - (base + rva)
    raise ValueError("address not in the image: %#x" % va)


def patch(d):
    if hashlib.sha256(d).hexdigest() != GAME_SHA256:
        raise SystemExit("this is not the supported game.exe (Giga Wing Generations Ver.2.02J)")
    d = bytearray(d)
    pe = struct.unpack_from("<I", d, 0x3C)[0]
    nsec = struct.unpack_from("<H", d, pe + 6)[0]
    opt = struct.unpack_from("<H", d, pe + 20)[0]
    o = pe + 24
    size_of_image = struct.unpack_from("<I", d, o + 56)[0]
    assert size_of_image == SECTION_VA - 0x400000 and len(d) % 0x1000 == 0
    sect = o + opt + 40 * nsec
    raw_off = len(d)
    name = b".gwg\0\0\0\0"
    # virtual size 0x1000, rva, raw size 0x1000, raw offset, ..., RWX + code + initialised data
    d[sect:sect + 40] = struct.pack("<8sIIIIIIHHI", name, 0x1000, SECTION_VA - 0x400000, 0x1000, raw_off,
                                    0, 0, 0, 0, 0xE0000060)
    struct.pack_into("<H", d, pe + 6, nsec + 1)
    struct.pack_into("<I", d, o + 56, size_of_image + 0x1000)
    body = bytearray(0x1000)
    body[0x40:0x40 + len(CAVE_HEAD)] = CAVE_HEAD
    body[0x40 + len(CAVE_HEAD)] = 0xE9
    struct.pack_into("<i", body, 0x40 + len(CAVE_HEAD) + 1, PROMPT_SKIP_VA - (CAVE_VA + len(CAVE_HEAD) + 5))
    cave2 = (COOLDOWN_ORIG                                            # subss xmm0,[esi+0x30]
             + b"\x80\x3D" + struct.pack("<I", MODE_VA) + b"\x01"      # cmp byte ptr [MODE],1
             + b"\x75\x05"                                            # jne +5
             + COOLDOWN_ORIG                                            # subss xmm0,[esi+0x30] (second time)
             + b"\xE9")
    cave2 += struct.pack("<i", COOLDOWN_BACK_VA - (COOLDOWN_CAVE_VA + len(cave2) + 4))
    body[0x60:0x60 + len(cave2)] = cave2
    d += body
    c = va_to_off(bytes(d), COOLDOWN_VA)
    assert bytes(d[c:c + 5]) == COOLDOWN_ORIG
    d[c:c + 5] = b"\xE9" + struct.pack("<i", COOLDOWN_CAVE_VA - (COOLDOWN_VA + 5))
    e = va_to_off(bytes(d), PROMPT_VA)
    assert bytes(d[e:e + 5]) == PROMPT_ORIG
    d[e:e + 5] = b"\xE9" + struct.pack("<i", CAVE_VA - (PROMPT_VA + 5))
    return bytes(d)


if __name__ == "__main__":
    if len(sys.argv) != 3:
        raise SystemExit(__doc__)
    out = patch(open(sys.argv[1], "rb").read())
    open(sys.argv[2], "wb").write(out)
    print("wrote", sys.argv[2], len(out), "bytes")
