#!/bin/sh
# Builds patcher/bullet_cancel.c into patcher/bullet_cancel.hex (our own bytes, placed at VA 0x5C8400).
# Run from WSL: sh patcher/build_cancel.sh   (needs i686-w64-mingw32-gcc)
set -e
cd "$(dirname "$0")"
i686-w64-mingw32-gcc -O2 -ffreestanding -fno-builtin -fno-asynchronous-unwind-tables -fno-stack-protector \
  -fno-tree-loop-distribute-patterns -mno-sse -mno-stack-arg-probe -fno-pic -c bullet_cancel.c -o ../build/tmp/bullet_cancel.o
i686-w64-mingw32-objcopy -O binary -j .text ../build/tmp/bullet_cancel.o ../build/tmp/bullet_cancel.bin
i686-w64-mingw32-objdump -dr ../build/tmp/bullet_cancel.o | grep -c "R_386" >/dev/null && echo "relocations present" || echo "no relocations"
od -An -v -tx1 ../build/tmp/bullet_cancel.bin | tr -d ' \n' > bullet_cancel.hex
echo "bullet_cancel.hex: $(wc -c < ../build/tmp/bullet_cancel.bin) bytes"
