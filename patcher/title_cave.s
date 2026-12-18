# The title scene's draw function (0x51E2E0) draws "PressStartButton" and "ToStart" in one block that
# starts at 0x51E8FF (push 0x58895C). make_patch.py overwrites that first push with a jump to this cave, so
# the game no longer draws the prompt; the cave tells the shim to draw the mode choice instead.
#   .set FLAG, 0x5C8000          # cell in the new .gwg section; the shim reads it every frame and clears it
        .intel_syntax noprefix
        mov     byte ptr [0x5C8000], 1
        jmp     0x51EA3D         # where the function carries on when the prompt is not shown
