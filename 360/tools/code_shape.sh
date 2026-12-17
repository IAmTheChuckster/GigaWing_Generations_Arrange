#!/bin/sh
# Size up game.exe's code for a recompiler: instruction count, functions, indirect
# branches and floating-point/SIMD usage. Needs i686-w64-mingw32-objdump (run in WSL).
# Usage: sh code_shape.sh path/to/game.exe
set -e
a=$(mktemp)
i686-w64-mingw32-objdump -d --no-show-raw-insn "$1" > "$a"
echo "instructions: $(grep -cE '^ +[0-9a-f]+:' "$a")"
echo "functions (call targets): $(grep -oE 'call +0x[0-9a-f]+' "$a" | sort -u | wc -l)"
echo "indirect calls: $(grep -cE 'call +\*' "$a")   indirect jmps: $(grep -cE 'jmp +\*' "$a")"
echo "switch-style jmp *table(,reg,4): $(grep -cE 'jmp +\*0x[0-9a-f]+\(,%e..,4\)' "$a")"
echo "x87 ops: $(grep -cE '\b(fld|fstp|fmul|fadd|fdiv|fsub|fild|fistp|fcomp?|fxch|fsqrt|fsin|fcos)[a-z]*\b' "$a")"
echo "SSE scalar/packed ops: $(grep -cE '\b[a-z]+(ss|ps)\b +.*%xmm' "$a")"
echo "SSE2 (sd/pd/integer xmm): $(grep -cE '\b([a-z]+(sd|pd)|p[a-z]+|movdq[au]|cvt[a-z]*2(sd|pd))\b +.*%xmm' "$a")"
echo "MMX: $(grep -cE '%mm[0-7]' "$a")"
echo "cpuid: $(grep -c cpuid "$a")"
rm -f "$a"
