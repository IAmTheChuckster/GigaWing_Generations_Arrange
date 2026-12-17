# Xbox 360 port: feasibility study

Branch `360`. Measured on game.exe Ver.2.02J (2004/09/22), the Taito Type X build, running under the gwg_shim on Windows 10.
Numbers come from the import table, a full disassembly (`objdump -d`), and a runtime trace of every Direct3D 8 call (`[Debug] TraceD3D=1` in `gwg_shim.ini`, output `gwg_d3dtrace.txt`; code in `360/d3dtrace.c`, built into the PC shim). The import, COM and code-shape figures come from the scripts in `360/tools/`.

## Verdict

**Feasible, but large.** The graphics side is more favourable than expected: the game is shader-based, not fixed-function, and fits the 360's memory easily. The hard part is the CPU: about 446,000 x86 instructions must be translated to PowerPC with no off-the-shelf tool. Audio (DirectMusic) is the biggest unknown.

## What the game needs

### CPU code
| Measure | Value |
|---|---|
| x86 instructions | ~446,000 |
| Functions (direct call targets) | ~2,590 |
| Indirect calls / indirect jumps | 4,363 / 334 (206 are switch tables) |
| SSE (single precision) instructions | ~36,700 |
| SSE2 instructions | ~370 |
| x87 FPU instructions | ~13,600 |
| MMX instructions | ~7,500 |
| `cpuid` | 13 |

Microsoft's D3DX8 is statically linked (`D3DX8`, `D3DXPSGP` strings). Its math library picks x87/MMX/SSE code paths at runtime with `cpuid`, which accounts for much of the MMX and duplicate math code. Making `cpuid` report a plain CPU would let D3DX run on its x87 path only. The game's own code still uses SSE directly, so SSE must be translated either way.

Lots of C++ virtual calls, so the translated program needs a lookup from x86 addresses to translated functions at run time.

### Operating system (187 imports)
- **KERNEL32 (111):** mostly C runtime support: heap, threads, TLS, critical sections, files, locale, environment. A thin layer on the 360 kernel/xsdk covers it.
- **USER32 (41), GDI32 (9), IMM32, COMCTL32, SHELL32:** window and message plumbing, mostly stubs. GDI draws only the service menu text (`TextOutA`), which needs a small replacement font renderer.
- **ADVAPI32 (3):** registry reads, can be stubbed.
- **COM serial port calls:** JVS I/O board on COM2; the shim's emulation already exists and maps straight to a 360 pad.
- **WINMM:** timers (`timeSetEvent` etc.).

### Graphics: Direct3D 8 (trace of boot + attract mode)
- **Programmable pipeline:** 28 distinct vertex shaders (`vs_1_1`), 5 pixel shaders (`ps_1_1`), all supplied as compiled bytecode. They're small (18–190 tokens). These can be translated to Xenos shaders once each, ahead of time or at load. There's almost no fixed-function state to imitate.
- **Draws:** triangle lists only, through `DrawPrimitive` and `DrawIndexedPrimitive`.
- **Buffers:** the game creates a new vertex buffer for nearly every draw (~371,000 creates in about 2 minutes). On the 360 this should map onto one ring buffer, not real allocations.
- **Textures:** 489 created, sizes 16×16 up to 1024×1024, nearly all `A4R4G4B4` (format 26), a few `A8R8G8B8`. The 360 supports both, but textures must be tiled and endian-swapped on upload.
- **State used:** 74 distinct render-state values, 82 texture-stage-state values; listed in `gwg_d3dtrace.txt`.
- **Output:** 640×480, game rendered vertical (TATE).

### Audio and video
- **DirectSound** (`DSOUND` ordinal 1 = `DirectSoundCreate`): sound effects. Maps to xsdk's audio thread.
- **DirectMusic** (`CLSID_DirectMusicPerformance`, `CLSID_DirectMusicLoader`): created at startup, but traced through title, attract mode and gameplay (`[Debug] TraceCOM=1`, code in `360/comtrace.c`), the loader is **never asked for any object**: no segments, no DLS instruments. `YOKUSHIN.mbd` contains no DirectMusic files, only raw audio sample data. So music is almost certainly sample playback through DirectSound, and the 360 needs a sample mixer, not a MIDI synthesizer. (Not yet confirmed by hooking the performance's play calls.)
- **DirectShow** (`CLSID_FilterGraph`, `IGraphBuilder`, `IMediaControl`…): plays `demo.mpg`, `ending01.mpg`, `ending02.mpg` (MPEG-1). Replace with a small software decoder such as pl_mpeg.

### Memory
Peak 157 MB working set, 207 MB private, measured on PC (this includes Windows D3D driver allocations). The 360 has 512 MB shared between CPU and GPU: it fits.

### Data
`YOKUSHIN.mbd` (175 MB) plus small `.lights` / `.trace` stage files; models referenced as DirectX `.x` files. All little-endian. If the translated code keeps the x86 memory layout (byte-swapping on every load and store), the data files can be used as they are.

## Recommended approach

Static recompilation plus reimplemented APIs:

1. **x86 → C translator.** Disassemble game.exe, find function boundaries and switch tables, and emit one C function per x86 function. Guest memory stays little-endian. x87 is translated to `double`, SSE to scalar C or VMX, MMX to integer C. Indirect calls go through an address → function table.
2. **Prove it on PC first.** Build the translated C as a Windows program that calls the *real* Win32/D3D8 DLLs. It should run exactly like `game.exe`, which makes translation bugs easy to find by comparing the two side by side. This is the key way to reduce risk.
3. **Platform layer.** Behind the same function names: Win32 subset, D3D8 → Xenos (shader translation, texture tiling, ring-buffer vertices), DirectSound → xsdk audio, DirectMusic → depends on the finding above, DirectShow → pl_mpeg, JVS → 360 pad. Each layer can be tested on PC as well.
4. **Build for 360** with xsdk (PowerPC, big-endian host). Ship as an RGH/JTAG `.xex` first.

Rejected: running an x86 interpreter/emulator on the 360. It would need the same API work and would likely be too slow.

## Risks
- **Translator correctness:** 446k instructions, x87 precision, flag-dependent code, and self-referencing tables. The PC side-by-side build in step 2 is the mitigation.
- **DirectMusic:** most likely unused for music data (see above); low risk.
- **Performance:** byte-swapping every memory access costs speed. The 360 has a large margin over a 2004 PC game, but it isn't measured yet.
- **Tooling:** no ready x86 → PowerPC static recompiler; it would be written for this project (one game, one exe, so it can be specialised).

## Progress

### Translator prototype (`360/recomp/`)
- **`x86toc.py`** translates functions of game.exe to C (needs Python with `capstone`). Each function becomes `void f_XXXXXXXX(cpu_t *c)`. Registers are C locals, flags are computed per instruction into locals (the compiler drops unused ones), and all memory access goes through `runtime.h`'s `rd*`/`wr*` helpers. Those helpers are the only thing to change for the 360 build (base offset + byte swap).
- **Coverage today:** finds 2,586 functions (190,846 instructions). It translates **367 (14%)**: the leaf functions built from integer and SSE instructions.
- **`harness.c`** checks translations against the original. It maps game.exe at 0x400000, runs the original machine code and the translated C from identical random register/stack/heap states, and compares every register, xmm register and byte of heap, stack and game data. It relaunches itself suspended to reserve 0x400000 before Windows maps files there, and has a watchdog for endless loops.
- **Result:** all **350 testable functions match the original exactly**, 5,062 trials, 0 mismatches. 17 can't be tested with random inputs because the original crashes on all of them.
- **Build/run:** `python 360/recomp/x86toc.py <game.exe> build/recomp`, then in WSL `sh 360/recomp/build_harness.sh`, then `build\recomp\harness.exe <game.exe> 30`. The translated C must be compiled with SSE float math (`-mfpmath=sse`), or x87 extended precision breaks bit-exact results.

### Why the remaining functions are skipped (the translator to-do list)
| Reason | Functions |
|---|---|
| Calls another function | 1,785 |
| Tail jump into another function | 197 |
| Indirect `jmp` (switch tables) | 58 |
| x87 FPU instructions (`fld`, `fstp`, `fild`…) | ~75 |
| `fs:` segment access (exception handling / TLS) | 34 |
| `lahf`, string compares, MMX, `rcr`, `bts`… | ~60 |

## Next steps
1. **Calls between functions:** translated functions call each other directly, and calls to Windows/DirectX imports go to a stub table. This alone unlocks most of the 1,785. Tail jumps become calls followed by a return.
2. **Indirect calls and switch tables:** an address → function lookup for `call [reg]`/virtual calls, and decoded jump tables for `jmp [table + reg*4]`.
3. **x87** (translated to `double` with the 80-bit cases checked by the harness), then the remaining odd instructions.
4. **Whole-program PC build:** link all translated functions with the real Windows DLLs and run the game from translated code. This is milestone 2 of the approach above.
5. **Set up xsdk** (WSL, about an hour to build the GCC cross-compiler) and compile `runtime.h` plus a few translated functions for PowerPC, to check the big-endian memory helpers early.
6. Trace a full stage of real gameplay to complete the shader and render-state lists.

## Legal / distribution
A port would only be usable with each person's own copy of the game files. Only the port's own code (translator, platform layer) could be shared, not translated game code or data.
