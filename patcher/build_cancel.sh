#!/bin/sh
# Builds patcher/bullet_cancel.c into patcher/bullet_cancel.hex (our own bytes, placed at VA 0x5C8400).
# Run from WSL: sh patcher/build_cancel.sh   (needs i686-w64-mingw32-gcc)
set -e
cd "$(dirname "$0")"
i686-w64-mingw32-gcc -Os -ffreestanding -fno-builtin -fno-asynchronous-unwind-tables -fno-stack-protector \
  -fno-toplevel-reorder -fno-math-errno -fno-tree-loop-distribute-patterns -mno-sse -mno-stack-arg-probe -fno-pic -c bullet_cancel.c -o ../build/tmp/bullet_cancel.o
i686-w64-mingw32-objcopy -O binary -j .text ../build/tmp/bullet_cancel.o ../build/tmp/bullet_cancel.bin
# the blob is copied as raw bytes, so it must reference nothing outside itself (float literals land in .rdata)
n=$(i686-w64-mingw32-objdump -r ../build/tmp/bullet_cancel.o | grep -c "IMAGE_REL" || true)
if [ "$n" != "0" ]; then echo "ERROR: the blob has $n relocations (a float literal or a global?)"; exit 1; fi
echo "no relocations"
# hook B calls the blob's first byte, so arrange_cancel must sit at offset 0
a=$(i686-w64-mingw32-nm ../build/tmp/bullet_cancel.o | grep -i " t _arrange_cancel$" | cut -d' ' -f1)
if [ "$a" != "00000000" ]; then echo "ERROR: arrange_cancel is not at offset 0 of the blob (got '$a')"; exit 1; fi
echo "arrange_cancel is at offset 0"
# hook C calls the blob's second entry, arrange_echo, at offset 5 (right after arrange_cancel's 5-byte jump)
e=$(i686-w64-mingw32-nm ../build/tmp/bullet_cancel.o | grep -i " t _arrange_echo$" | cut -d' ' -f1)
if [ "$e" != "00000005" ]; then echo "ERROR: arrange_echo is not at offset 5 of the blob (got '$e')"; exit 1; fi
echo "arrange_echo is at offset 5"
od -An -v -tx1 ../build/tmp/bullet_cancel.bin | tr -d ' \n' > bullet_cancel.hex
echo "bullet_cancel.hex: $(wc -c < ../build/tmp/bullet_cancel.bin) bytes"
