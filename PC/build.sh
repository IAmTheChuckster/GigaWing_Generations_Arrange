#!/bin/sh
# Build the proxy dinput8.dll (32-bit) with MinGW-w64. Run from WSL or any Linux with
# i686-w64-mingw32-gcc installed:  sh PC/build.sh
# Output: release/dinput8.dll  -> copy next to game.exe
set -e
here=$(cd "$(dirname "$0")" && pwd)
out="$here/../release"
mkdir -p "$out"
i686-w64-mingw32-gcc -O2 -Wall -Wextra -shared -static-libgcc \
    -o "$out/dinput8.dll" "$here/shim.c" "$here/../360/d3dtrace.c" "$here/../360/comtrace.c" "$here/dinput8.def" \
    -Wl,--enable-stdcall-fixup -lwinmm -lole32 -ldxguid
echo "built $out/dinput8.dll"
