# ARRANGE MODE: the Reflect Force cool down after launching runs twice as fast.
# The Reflect Force controller's per-frame update (0x4908D0) counts its cool down timer [esi+0x57C] (3.5 s, set
# when a launch happens) down by the frame step [esi+0x30] at 0x490A03: subss xmm0,[esi+0x30]. make_patch.py
# replaces that 5-byte instruction with a jump to this cave (in the new .gwg section at 0x5C8060).
#   .set MODE, 0x5C8010          # 0 = ORIGINAL ARCADE, 1 = ARRANGE MODE; written by the shim's title overlay
        .intel_syntax noprefix
        subss   xmm0, dword ptr [esi+0x30]      # the original instruction
        cmp     byte ptr [0x5C8010], 1
        jne     1f
        subss   xmm0, dword ptr [esi+0x30]      # ARRANGE MODE: a second step, so the cool down takes half the time
1:      jmp     0x490A08                        # the original code carries on (comiss xmm1,xmm0)
