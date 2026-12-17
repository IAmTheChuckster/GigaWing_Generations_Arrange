#!/bin/sh
# Build the differential test harness (run in WSL; needs i686-w64-mingw32-gcc).
# Translate first:  python x86toc.py game.exe ../../build/recomp
# Then:             sh build_harness.sh   ->  ../../build/recomp/harness.exe
# SSE float math (-mfpmath=sse) is required: x87 extended precision would not match the game.
set -e
here=$(cd "$(dirname "$0")" && pwd)
out="$here/../../build/recomp"
i686-w64-mingw32-gcc -O1 -msse2 -mfpmath=sse -ffp-contract=off -fno-math-errno -fno-strict-aliasing \
    -I"$here" -I"$out" -o "$out/harness.exe" "$here/harness.c" "$out/gen.c" \
    -Wl,--image-base,0x10000000 -Wl,--disable-dynamicbase -Wl,--stack,0x40000 -static-libgcc
echo "built $out/harness.exe"
