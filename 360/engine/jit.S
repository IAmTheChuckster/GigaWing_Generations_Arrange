# The slot the web patcher fills with the PowerPC made from the player's own game.exe. It is ordinary code in the XEX
# (not the run-time .jit pool, which Xenia keeps read-only): the patcher overwrites the bytes after the 12-byte header,
# then fixes the XEX's page hashes. Header: "GWGCSLOT", the slot size in bytes. Left unpatched, the body is nops.
	.section .text.gwgslot,"ax",@progbits
	.balign 0x10000
	.globl gwg_code_slot
gwg_code_slot:
	.ascii "GWGCSLOT"
	.long 0x00200000
	.fill (0x00200000 - 12) / 4, 4, 0x60000000
