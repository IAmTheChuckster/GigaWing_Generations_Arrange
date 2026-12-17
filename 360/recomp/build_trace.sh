#!/bin/sh
# First (Windows):  set TRACE=1 & python x86toc.py game.exe ..\..\build\recomp\trace
# Build the harness with the lockstep tracer: translated code gets a TRACE() hook per instruction and failed trials are re-run
# under single-step so the first diverging instruction is reported.   Then, in WSL:  sh build_trace.sh
set -e
here=$(cd "$(dirname "$0")" && pwd)
out="$here/../../build/recomp/trace"
mkdir -p "$out"
i686-w64-mingw32-gcc -O1 -msse2 -mfpmath=sse -ffp-contract=off -fno-math-errno -fno-strict-aliasing -DGWG_TRACE \
    -I"$here" -I"$out" -o "$out/harness_trace.exe" "$here/harness.c" "$out/gen.c" \
    -Wl,--image-base,0x10000000 -Wl,--disable-dynamicbase -Wl,--stack,0x40000 -static-libgcc
echo "built $out/harness_trace.exe"
