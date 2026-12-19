#!/usr/bin/env python3
"""The web patcher's game.exe patch, written in Python (the page runs the same plan in JavaScript).

Usage: make_patch.py <game.exe in> <game.exe out>

Adds a new section ".gwg" (our own data cells and code) to a copy of your game.exe and redirects a few
places in the game's code to it: the title scene's "PRESS START BUTTON TO START" block (mode select),
the Reflect Force cool down (patcher/arrange_cooldown.s) and the bullet cancel (patcher/bullet_cancel.c).
Nothing from the game is stored in this repository: the game build is identified by its SHA-256 and the plan
only holds our own bytes, addresses and the few original bytes each hook replaces.

build_plan() returns the section body and the list of hooks. patcher/embed_plan.py copies that plan into
index.html, so the page and this script can never disagree.
"""
import hashlib, os, struct, sys

GAME_SHA256 = "b24c41a16293230e815e05f3f2cc15fd1940074cc8023144c5143aaad37cfedc"  # Ver.2.02J
SECTION_VA = 0x5C8000          # image base 0x400000 + the old SizeOfImage 0x1C8000
SECTION_VSIZE = 0x28000        # virtual size (scratch tables and the shot queue sit in the zero-filled tail)
SECTION_RAW = 0x2000           # bytes stored in the file
MODE_VA = SECTION_VA + 0x10    # the shim writes the title choice here: 0 ORIGINAL ARCADE, 1 ARRANGE MODE

# --- mode select on the title screen ---
CAVE_VA = SECTION_VA + 0x40
CAVE_HEAD = bytes.fromhex("c6050080 5c0001".replace(" ", ""))   # mov byte ptr [0x5C8000], 1
PROMPT_VA = 0x51E8FF           # start of the title scene's prompt block: push 0x58895C ("PressStartButton")
PROMPT_ORIG = bytes.fromhex("685c895800")
PROMPT_SKIP_VA = 0x51EA3D      # where the title draw function continues when no prompt is shown

# --- ARRANGE MODE: the Reflect Force cool down after launching runs twice as fast ---
# The game counts the cool down timer down by one frame step at 0x490A03 (subss xmm0,[esi+0x30]); the cave
# subtracts it a second time when the mode byte is 1, so ORIGINAL ARCADE keeps the exact original behaviour.
COOLDOWN_VA = 0x490A03
COOLDOWN_ORIG = bytes.fromhex("f30f5c4630")
COOLDOWN_BACK_VA = 0x490A08
COOLDOWN_CAVE_VA = SECTION_VA + 0x60

# --- ARRANGE MODE: bullet cancel ---
# Radii of the cancel, in screen pixels. They are constants of the patch (not ini keys). The game's camera
# shows about PX_PER_UNIT pixels per world unit, so the radii are converted to world units here.
ENEMY_RADIUS_PX = 48           # bullets this close to a destroyed enemy turn into gold
CHAIN_RADIUS_PX = 20           # bullets this close to a cancelled bullet turn into gold too
BODY_RADIUS_PX = 40            # bullets this close to a living enemy (on the ground plane) turn into gold
# --- ARRANGE MODE: medal magnet (the gold medals are pulled toward the ship's pickup circle) ---
MAGNET_RADIUS_PX = 150.0       # medals closer than this (screen px) to the pickup circle centre are pulled
MAGNET_MIN_STEP_PX = 6.0       # pull per frame at the edge of the radius
MAGNET_GAIN = 0.15             # extra px of pull per px the medal is already inside the radius (pull speeds up)
MAGNET_PROBE_H = 0.25          # step (local units) for the numeric screen Jacobian; not a gameplay setting
MAGNET_MIN_DET = 100.0         # skip a medal whose two best axes barely move it on screen (not a gameplay setting)
PX_PER_UNIT = 49.5
QUEUE_COUNT_VA = SECTION_VA + 0xF0       # item drops seen this frame (hook A fills it, the cancel code empties it)
QUEUE_VA = SECTION_VA + 0x100            # up to 16 positions, 16 bytes each
R_ENEMY2_VA = SECTION_VA + 0x200         # squared radii in world units (floats)
R_CHAIN2_VA = SECTION_VA + 0x204
R_BODY2_VA = SECTION_VA + 0x208
EXTEND_SCORE = 50_000_000_000_000_000    # an extra life every this many points (50 quadrillion; the score is a 64-bit number, capped near 1.5e19)
ECHO_RANGE_UNITS = 8.0                    # a shot is repeated only if a living enemy is within this many world units of where it starts
ECHO_DELAY_FRAMES = 30                   # enemy shots are repeated this many frames after the original (60 frames = 1 second)
MAX_STOCK = 4                            # most spare ships the HUD may show; the game's counter also holds the ship in play
MAG_CELLS_VA = SECTION_VA + 0x20C        # five floats: radius, min step, gain, probe step, min determinant
CLASS_COUNT_VA = SECTION_VA + 0x1DFC     # the enemy class table: a count, then the vtable addresses
CLASS_TABLE_VA = SECTION_VA + 0x1E00
# Vtable addresses of the enemy classes (every class whose death handler, vtable slot 0xC0 or 0x188, calls the
# item spawner). The cancel code treats a scene-tree node with one of these vtables as an enemy.
ENEMY_CLASSES = [
    0x58A5E0, 0x58A6A8, 0x58B4C8, 0x58B590, 0x58B658, 0x58B720, 0x58B7E8, 0x58B8B0,
    0x58B978, 0x58BA40, 0x58BB08, 0x58BFB8, 0x58C080, 0x58C8F0, 0x58C9B8, 0x58D248,
    0x58D310, 0x58D4F8, 0x58D5C0, 0x58D6B0, 0x58D778, 0x58DB40, 0x58DC08, 0x58E0C0,
    0x58E188, 0x58E370, 0x58E438, 0x58E620, 0x58E6E8, 0x58E8C8, 0x58E990, 0x58EB70,
    0x58EC38, 0x58EE18, 0x58EEE0, 0x58EFA8, 0x58F460, 0x58F528, 0x58F708, 0x58F7D0,
    0x58F8C0, 0x58F988, 0x58FDB0, 0x58FE78, 0x58FF00, 0x58FFC8, 0x590658, 0x590720,
    0x590AF0, 0x590BB8, 0x591168, 0x591230, 0x5917D0, 0x591898, 0x5919F0, 0x591AB8,
    0x591C30, 0x591CF8, 0x591FC8, 0x592090, 0x592278, 0x592340, 0x592998, 0x592A60,
    0x592B28, 0x592B30, 0x592BF8, 0x592CC0, 0x592CD8, 0x592DA0, 0x592E68, 0x592F30,
    0x592FF8, 0x5930C0, 0x593180, 0x593248, 0x593310, 0x5933D8, 0x5934A0, 0x593568,
    0x593940, 0x593A08, 0x593AF8, 0x593BC0, 0x593C38, 0x593D00, 0x5940C8, 0x594190,
    0x594258, 0x594260, 0x594328, 0x594330, 0x5943F8, 0x594408, 0x5944D0, 0x594598,
]
HOOK_A_VA = 0x4B6AB0                     # the item spawner every enemy kill goes through: queue the drop position
HOOK_A_ORIG = bytes.fromhex("83ec245355")
HOOK_A_BACK_VA = 0x4B6AB5
HOOK_A_CAVE_VA = SECTION_VA + 0x80
CLEAR_RET_VA = 0x4B9BAB                  # return address inside the game's own bullet clear: not an enemy kill
HOOK_B_VA = 0x4BF5E0                     # the stage update: run the cancel once per frame, at a safe point
HOOK_B_ORIG = bytes.fromhex("83ec5456 8bf1".replace(" ", ""))
HOOK_B_BACK_VA = 0x4BF5E6
# --- ARRANGE MODE: enemy shots twice as often. Hook C sits at the start of the game's bullet spawner (0x4B5820) and
# records each call; the blob repeats it ECHO_DELAY_FRAMES later. The first two instructions are moved to the cave.
HOOK_C_VA = 0x4B5820
HOOK_C_ORIG = bytes.fromhex("81ecc8000000" "0f57c0")      # sub esp,0xC8 ; xorps xmm0,xmm0
HOOK_C_BACK_VA = 0x4B5829
HOOK_C_CAVE_VA = SECTION_VA + 0x360
ECHO_VA = SECTION_VA + 0x405                              # arrange_echo, the blob's second entry (offset 5)
HOOK_B_CAVE_VA = SECTION_VA + 0x220
CANCEL_VA = SECTION_VA + 0x400           # the compiled patcher/bullet_cancel.c (entry point first)


def jmp(src_va, dst_va):
    return b"\xE9" + struct.pack("<i", dst_va - (src_va + 5))


def build_plan():
    """Returns (body, hooks): the 0x1000-byte section body and [(va, original bytes, new bytes)]."""
    here = os.path.dirname(os.path.abspath(__file__))
    cancel = bytes.fromhex(open(os.path.join(here, "bullet_cancel.hex")).read().strip())
    assert len(cancel) <= 0x19FC    # the code must end before the class table at +0x1DFC
    body = bytearray(SECTION_RAW)
    hooks = []

    # mode select: the title cave sets the flag cell and skips the prompt
    cave = CAVE_HEAD + jmp(CAVE_VA + len(CAVE_HEAD), PROMPT_SKIP_VA)
    body[0x40:0x40 + len(cave)] = cave
    hooks.append((PROMPT_VA, PROMPT_ORIG, jmp(PROMPT_VA, CAVE_VA)))

    # Reflect Force cool down: twice as fast in ARRANGE MODE
    cave = (COOLDOWN_ORIG + b"\x80\x3D" + struct.pack("<I", MODE_VA) + b"\x01" + b"\x75\x05"
            + COOLDOWN_ORIG + jmp(COOLDOWN_CAVE_VA + 5 + 7 + 2 + 5, COOLDOWN_BACK_VA))
    body[0x60:0x60 + len(cave)] = cave
    hooks.append((COOLDOWN_VA, COOLDOWN_ORIG, jmp(COOLDOWN_VA, COOLDOWN_CAVE_VA)))

    # bullet cancel, hook A: queue the position of every item drop that is not the game's own bullet clear
    q = struct.pack("<I", QUEUE_COUNT_VA)
    skip = b"\x75"   # placeholder, patched below
    a = bytearray()
    a += b"\x80\x3D" + struct.pack("<I", MODE_VA) + b"\x01"          # cmp byte [MODE],1
    j1 = len(a); a += b"\x75\x00"                                      # jne orig
    a += b"\x81\x3C\x24" + struct.pack("<I", CLEAR_RET_VA)            # cmp dword [esp],CLEAR_RET
    j2 = len(a); a += b"\x74\x00"                                      # je orig
    a += b"\x8B\x44\x24\x04\x85\xC0"                                # mov eax,[esp+4]; test eax,eax
    j3 = len(a); a += b"\x74\x00"                                      # jz orig
    a += b"\x8B\x15" + q + b"\x83\xFA\x10"                            # mov edx,[count]; cmp edx,16
    j4 = len(a); a += b"\x73\x00"                                      # jae orig
    a += b"\xFF\x05" + q                                               # inc dword [count]
    a += b"\xC1\xE2\x04\x81\xC2" + struct.pack("<I", QUEUE_VA)         # shl edx,4; add edx,QUEUE
    a += b"\xFF\x30\x8F\x02\xFF\x70\x04\x8F\x42\x04\xFF\x70\x08\x8F\x42\x08"  # copy x,y,z
    orig_at = len(a)
    for j in (j1, j2, j3, j4):
        a[j + 1] = orig_at - (j + 2)
    a += HOOK_A_ORIG
    a += jmp(HOOK_A_CAVE_VA + len(a), HOOK_A_BACK_VA)
    body[0x80:0x80 + len(a)] = a
    assert 0x80 + len(a) <= 0xF0
    hooks.append((HOOK_A_VA, HOOK_A_ORIG, jmp(HOOK_A_VA, HOOK_A_CAVE_VA)))

    # bullet cancel, hook B: call arrange_cancel(stage) before the stage update runs
    b = bytearray(b"\x60\x9C\x51")                                      # pushad; pushfd; push ecx (the stage)
    b += b"\xE8" + struct.pack("<i", CANCEL_VA - (HOOK_B_CAVE_VA + len(b) + 5))
    b += b"\x83\xC4\x04\x9D\x61"                                      # add esp,4; popfd; popad
    b += HOOK_B_ORIG
    b += jmp(HOOK_B_CAVE_VA + len(b), HOOK_B_BACK_VA)
    body[0x220:0x220 + len(b)] = b
    assert 0x220 + len(b) <= 0x300
    hooks.append((HOOK_B_VA, HOOK_B_ORIG, jmp(HOOK_B_VA, HOOK_B_CAVE_VA) + b"\x90"))

    # enemy shots twice as often, hook C: record the spawner call (stage in ecx, stack arguments at esp+4)
    c = bytearray(b"\x80\x3D" + struct.pack("<I", MODE_VA) + b"\x01")  # cmp byte [MODE],1
    j = len(c); c += b"\x75\x00"                                         # jne orig
    c += b"\x60\x9C\x8D\x44\x24\x28\x50\x51"                          # pushad; pushfd; lea eax,[esp+0x28]; push eax; push ecx
    c += b"\xE8" + struct.pack("<i", ECHO_VA - (HOOK_C_CAVE_VA + len(c) + 5))
    c += b"\x83\xC4\x08\x9D\x61"                                      # add esp,8; popfd; popad
    c[j + 1] = len(c) - (j + 2)
    c += HOOK_C_ORIG
    c += jmp(HOOK_C_CAVE_VA + len(c), HOOK_C_BACK_VA)
    body[0x360:0x360 + len(c)] = c
    assert 0x360 + len(c) <= 0x400
    hooks.append((HOOK_C_VA, HOOK_C_ORIG, jmp(HOOK_C_VA, HOOK_C_CAVE_VA) + b"\x90" * 4))

    body[0x200:0x204] = struct.pack("<f", (ENEMY_RADIUS_PX / PX_PER_UNIT) ** 2)
    body[0x204:0x208] = struct.pack("<f", (CHAIN_RADIUS_PX / PX_PER_UNIT) ** 2)
    body[0x208:0x20C] = struct.pack("<f", (BODY_RADIUS_PX / PX_PER_UNIT) ** 2)
    body[0x20C:0x220] = struct.pack("<5f", MAGNET_RADIUS_PX, MAGNET_MIN_STEP_PX, MAGNET_GAIN, MAGNET_PROBE_H, MAGNET_MIN_DET)
    body[0x340:0x348] = struct.pack("<Q", EXTEND_SCORE)
    body[0x348:0x34C] = struct.pack("<I", MAX_STOCK + 1)
    body[0x324:0x328] = struct.pack("<I", ECHO_DELAY_FRAMES)
    body[0x32C:0x330] = struct.pack("<f", ECHO_RANGE_UNITS ** 2)
    body[0x1DFC:0x1E00] = struct.pack("<I", len(ENEMY_CLASSES))
    for k, vt in enumerate(ENEMY_CLASSES):
        body[0x1E00 + 4 * k:0x1E04 + 4 * k] = struct.pack("<I", vt)
    assert 0x1E00 + 4 * len(ENEMY_CLASSES) <= SECTION_RAW
    body[0x400:0x400 + len(cancel)] = cancel
    return bytes(body), hooks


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
    body, hooks = build_plan()
    d = bytearray(d)
    pe = struct.unpack_from("<I", d, 0x3C)[0]
    nsec = struct.unpack_from("<H", d, pe + 6)[0]
    opt = struct.unpack_from("<H", d, pe + 20)[0]
    o = pe + 24
    size_of_image = struct.unpack_from("<I", d, o + 56)[0]
    assert size_of_image == SECTION_VA - 0x400000 and len(d) % 0x1000 == 0
    sect = o + opt + 40 * nsec
    raw_off = len(d)
    # virtual size, rva, raw size, raw offset, ..., RWX + code + initialised data
    d[sect:sect + 40] = struct.pack("<8sIIIIIIHHI", b".gwg\0\0\0\0", SECTION_VSIZE, SECTION_VA - 0x400000,
                                    SECTION_RAW, raw_off, 0, 0, 0, 0, 0xE0000060)
    struct.pack_into("<H", d, pe + 6, nsec + 1)
    struct.pack_into("<I", d, o + 56, size_of_image + SECTION_VSIZE)
    d += body
    for va, orig, new in hooks:
        c = va_to_off(bytes(d), va)
        assert bytes(d[c:c + len(orig)]) == orig, "unexpected game code at %#x" % va
        d[c:c + len(new)] = new
    return bytes(d)


if __name__ == "__main__":
    if len(sys.argv) != 3:
        raise SystemExit(__doc__)
    out = patch(open(sys.argv[1], "rb").read())
    open(sys.argv[2], "wb").write(out)
    print("wrote", sys.argv[2], len(out), "bytes")
