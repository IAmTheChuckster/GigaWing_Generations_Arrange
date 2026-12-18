# developer notes — Xbox 360 shmup (xsdk)

Everything needed to build, deploy and keep working on this project. Update this file whenever the toolchain, layout or workflow changes.

## Current State

- **Target:** Xbox 360, as an unsigned `.xex` built with [xsdk](https://github.com/IAmTheChuckster/xsdk) (a fork of xenosworks/xsdk, MIT).
- **Game:** a port of Giga Wing Generations (Taito Type X) to the 360 by static recompilation of `game.exe` (direction changed 2026-12-17; earlier plans were an original shmup). Players supply their own game files; the repo holds only the translator, runtime and platform code. Study and progress: the "Xbox 360 port" section below; sources in `360/`.
- **Status:** the 360 engine builds with xsdk and runs on Xenia: 2,507 of 2,586 functions translate to PowerPC and replay with 0 differences, with the platform layer, a Direct3D 8 object layer, vs_1_1/ps_1_1 shader translation, and textured, shaded draws through xsdk. Not done: render states, audio, input, file I/O, the GOD patcher. Details in the 360 section below.
- **Removed:** the MiSTer / `.mra` workflow and `mister/` folder. Do not reintroduce it.

## PC shim for the Type X original (`shim_src/`)

Runs your own copy of Giga Wing Generations (Type X) on a normal Windows PC with a USB controller. No TeknoParrot and no JVS hardware are needed. `game.exe` is not modified.

- **What it is:** a proxy `dinput8.dll` placed next to `game.exe`. On load it patches the game's import table so that:
  - **`COM2` becomes an emulated JVS I/O board.** It handles reset/address/ID/features, switches `20`, coins `21`/`30`, and Type X node-0 commands `04`/`05`. The CTS line (JVS sense) goes high once the board is addressed. Input comes from XInput pads, generic USB pads (WinMM) and the keyboard.
  - **`d:\YOKUSHIN.*`** (config, ranking, coin log) are redirected to `<game dir>\save\`. Only files in the root of `d:\` are redirected.
  - **D3D8:** every display mode is also listed as 16-bit, and the device always uses the desktop's 32-bit format. Without this, Windows 10 hides 16-bit modes and the game asks for a 32767×32767 back buffer. Optional windowed mode.
- **Build:** `wsl -d Ubuntu-24.04 -- sh /mnt/d/.../shim_src/build.sh` (needs `i686-w64-mingw32-gcc`). Output: `release/dinput8.dll`.
- **Use:** copy `dinput8.dll` next to `game.exe` and run `game.exe`. `gwg_shim.ini` (button mapping, windowed mode, debug logging) and `gwg_shim.log` are created beside it.
- **Default controls:** XInput: A shot, B bomb, X rapid fire (`RapidFire`, formerly `Button3`, an old ini keeps working; Shot and Bomb take priority, `AutofireRate` shots/s in `[Pad]`, default 15), Y button 4, Start, Back = coin, d-pad or left stick to move. Keyboard: arrows, Z shot, X bomb, C autofire, V button 4, 1 start, 5 coin, F1 service, F2 test.
- **Monitor:** `[Video] Monitor=` in `gwg_shim.ini` picks the display (1 = primary, 2 = next, in Direct3D adapter order), fullscreen or windowed. The shim sends every adapter call (mode lists, caps, CreateDevice) to that adapter and logs the monitors it found to `gwg_shim.log`.
- **Scanlines (untested at runtime):** `[Video] Scanlines=1` hooks the device's `Present`. Before each Present the shim captures a full state block, draws thin black alpha-blended strips over the finished frame with the fixed-function pipeline (pre-transformed vertices, `-0.5` offset so each strip covers exactly one row), then applies the state block back so the game never sees a change. Options: `ScanlineStrength` 0-100 (default 40), `ScanlineSpacing` (every Nth pixel, 2 or more), `ScanlineThickness` (pixels per dark line, 1 up to spacing minus 1), `ScanlineDirection` (0 = along the frame's rows, 1 = along its columns; the game draws its picture on its side). The hook is only installed when the option is on. Without rotation the lines are drawn at the game's resolution, so a window scaled up by Windows softens them; with rotation they are drawn on the output at its own resolution.
- **Rotation (untested at runtime):** `[Video] Rotation=90/180/270` (0 = off; 90 is a quarter turn counter-clockwise, which stands the game's sideways picture upright, same meaning as the 360 option). The shim hooks `GetBackBuffer`, `Present` and `Reset`. At `CreateDevice` it makes the real back buffer the turned picture's size (480x640 times `WindowScale`, or the monitor's size as a borderless window when `Windowed=0`), creates a 640x480 render-target texture, and hands the game that texture's surface whenever it asks for "the back buffer". Auto-depth is turned off for the real device and one depth surface big enough for both passes (`max` of each dimension) is created and shared. At `Present` it captures a state block, sets the real back buffer as the target, clears it black, draws the texture as one rotated quad (pre-transformed vertices, linear filter, `-0.5` offset, picture fitted and centred), draws the scanlines on that at output resolution, presents, then switches the target back, restores the state block and the game's viewport (`SetRenderTarget` resets the viewport). The game's own `D3DPRESENT_PARAMETERS` are restored after each `CreateDevice`/`Reset` so it never sees the changed sizes. The `Reset` path releases the default-pool surfaces first and rebuilds them. One extra GPU quad per frame, no extra buffering.
- **Button 4 is gone:** the game never reads push 3 or push 4, so the ini no longer has `Button4` in any section (an old ini's key is ignored).
- **Key addresses in game.exe:** JVS serial layer `0x520750–0x520a30`, JVS thread `0x51fc10`, reply callback `0x51f8c0`, per-frame poll `0x51fb10`, display-mode search `0x41d440–0x41d560`.
- **Tested:** boots to the title screen, keyboard coin/start/shot work and the tutorial plays (2026-12-17). Not yet tested with a real controller, or fullscreen. The game draws for a vertical (rotated) screen.
- **Game files** live in `[repo]\roms\Gigawing Generations\` (git-ignored, like all of `roms/`). Never commit them.

## Requirements

| Item | Requirement |
|------|-------------|
| Build host | Linux (Debian 13 tested) or Windows 10/11 with WSL 2 (Debian). macOS untested. About 10 GB free. |
| Packages | `build-essential bison flex texinfo libgmp-dev libmpfr-dev libmpc-dev curl xz-utils patch python3 cmake ninja-build git` |
| Versions | CMake 3.25+, Python 3.11+ |
| Console | RGH or JTAG, with a dashboard that launches unsigned `.xex` and serves FTP (e.g. Aurora). Retail consoles will not run the output. |

## Toolchain setup (once)

Clone xsdk into the WSL filesystem (`~/xsdk`), not `/mnt/c`, for speed.

```bash
cd ~/xsdk && PREFIX=$HOME/xsdk-gcc WORK=$HOME/xsdk-gcc-work JOBS=$(nproc) tools/toolchain/build.sh
cd ~/xsdk && make -j$(nproc)
```

- Target triple is `powerpc-xsdk-elf` (GCC 15.3, binutils 2.47, newlib 4.6).
- A non-default `PREFIX` needs `TOOLCHAIN=<PREFIX>/bin/powerpc-xsdk-elf-` on every `make`.
- Shaders need glslang-xenon copied to `~/xsdk-gcc/bin/` (see `XSDK_GLSLANG` in `cmake/xsdk.cmake`).
- `make samples` builds the samples to `build/samples/<name>/<name>.xex`.

## Project layout

| Path | Role |
|------|------|
| `src/` | Game source (C/C++), built with CMake against xsdk. |
| `assets/` | Original art, audio and level data. |
| `shaders/` | GLSL / SM3 HLSL, compiled with `xsdk_add_shaders`. |
| `CMakeLists.txt` | Started from `~/xsdk/samples/template`; use `xsdk_add_xex(<target>)`. |
| `dev_notes/dev_notes.md` | These notes. |
| `build/`, `.claude/` | Scratch and build output. Git-ignored. |

`src/`, `assets/` and `shaders/` do not exist yet; create them when the template is copied in.

## Build

Start from the template, then configure and build:

```bash
cp -r ~/xsdk/samples/template <project dir>
cmake -S . -B build -G Ninja -DCMAKE_TOOLCHAIN_FILE=$HOME/xsdk/cmake/xsdk.cmake -DXSDK_TOOLCHAIN=$HOME/xsdk-gcc -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build
```

Output is `build/<target>.xex`. Renaming the CMake target renames the `.xex` and its log. The template's `AGENTS.md` lists xsdk pitfalls (see also `~/xsdk/docs/PITFALLS.md`); read it before writing GPU code.

## Deploy and test

1. FTP the `.xex` into its own folder, e.g. `Hdd1/xsdk/<title>/`: `curl -T <file>.xex --ftp-create-dirs ftp://<console>/Hdd1/xsdk/<title>/ --user <user>:<password>`.
2. Launch from the dashboard's file browser.
3. Read `<title>.log` (next to the `.xex`) over FTP while it runs.
4. Optional smoke test on PC with Xenia Canary. It is not the console; xsdk's `docs/GETTING_STARTED.md` section 9 lists the differences. Always confirm on hardware.

## xsdk API notes

Taken from the xsdk README and `GETTING_STARTED.md`. Check `docs/GUIDE.md` for per-call detail.

- **Graphics:** `include/xsdk/gpu.h`, `xsc.h`. Present is paced to vblank at 720p. Text via `xsdk_text_*`.
- **Audio:** `audio.h`, `xsdk_audio_*`, 6 channels at 48 kHz, fed from a title-owned thread.
- **Files:** `game:`, HDD, USB, memory units, DVD.
- **Input:** controllers via the kernel/XAM areas; see the `hello` sample.
- **Threads:** six hardware threads, with priorities.
- **Samples to copy from:** `hello` (input, rumble), `triangle` (shaders), `cube` (textures, depth), `sound` (audio thread).

## Xbox 360 port: study and progress

Branch `360`. Measured on game.exe Ver.2.02J (2004/09/22), the Taito Type X build, running under the gwg_shim on Windows 10.
Numbers come from the import table, a full disassembly (`objdump -d`), and a runtime trace of every Direct3D 8 call (`[Debug] TraceD3D=1` in `gwg_shim.ini`, output `gwg_d3dtrace.txt`; code in `shim_src/d3dtrace.c`, built into the PC shim). The import, COM and code-shape figures come from the scripts in `360_src/tools/`.

### Verdict

**Feasible, but large.** The graphics side is more favourable than expected: the game is shader-based, not fixed-function, and fits the 360's memory easily. The hard part is the CPU: about 446,000 x86 instructions must be translated to PowerPC with no off-the-shelf tool. Audio (DirectMusic) is the biggest unknown.

### What the game needs

#### CPU code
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

#### Operating system (187 imports)
- **KERNEL32 (111):** mostly C runtime support: heap, threads, TLS, critical sections, files, locale, environment. A thin layer on the 360 kernel/xsdk covers it.
- **USER32 (41), GDI32 (9), IMM32, COMCTL32, SHELL32:** window and message plumbing, mostly stubs. GDI draws only the service menu text (`TextOutA`), which needs a small replacement font renderer.
- **ADVAPI32 (3):** registry reads, can be stubbed.
- **COM serial port calls:** JVS I/O board on COM2; the shim's emulation already exists and maps straight to a 360 pad.
- **WINMM:** timers (`timeSetEvent` etc.).

#### Graphics: Direct3D 8 (trace of boot + attract mode)
- **Programmable pipeline:** 28 distinct vertex shaders (`vs_1_1`), 5 pixel shaders (`ps_1_1`), all supplied as compiled bytecode. They're small (18–190 tokens). These can be translated to Xenos shaders once each, ahead of time or at load. There's almost no fixed-function state to imitate.
- **Draws:** triangle lists only, through `DrawPrimitive` and `DrawIndexedPrimitive`.
- **Buffers:** the game creates a new vertex buffer for nearly every draw (~371,000 creates in about 2 minutes). On the 360 this should map onto one ring buffer, not real allocations.
- **Textures:** 489 created, sizes 16×16 up to 1024×1024, nearly all `A4R4G4B4` (format 26), a few `A8R8G8B8`. The 360 supports both, but textures must be tiled and endian-swapped on upload.
- **State used:** 74 distinct render-state values, 82 texture-stage-state values; listed in `gwg_d3dtrace.txt`.
- **Output:** 640×480, game rendered vertical (TATE).

#### Audio and video
- **DirectSound** (`DSOUND` ordinal 1 = `DirectSoundCreate`): sound effects. Maps to xsdk's audio thread.
- **DirectMusic** (`CLSID_DirectMusicPerformance`, `CLSID_DirectMusicLoader`): created at startup, but traced through title, attract mode and gameplay (`[Debug] TraceCOM=1`, code in `shim_src/comtrace.c`), the loader is **never asked for any object**: no segments, no DLS instruments. `YOKUSHIN.mbd` contains no DirectMusic files, only raw audio sample data. So music is almost certainly sample playback through DirectSound, and the 360 needs a sample mixer, not a MIDI synthesizer. (Not yet confirmed by hooking the performance's play calls.)
- **DirectShow** (`CLSID_FilterGraph`, `IGraphBuilder`, `IMediaControl`…): plays `demo.mpg`, `ending01.mpg`, `ending02.mpg` (MPEG-1). Replace with a small software decoder such as pl_mpeg.

#### Memory
Peak 157 MB working set, 207 MB private, measured on PC (this includes Windows D3D driver allocations). The 360 has 512 MB shared between CPU and GPU: it fits.

#### Data
`YOKUSHIN.mbd` (175 MB) plus small `.lights` / `.trace` stage files; models referenced as DirectX `.x` files. All little-endian. If the translated code keeps the x86 memory layout (byte-swapping on every load and store), the data files can be used as they are.

### Recommended approach

Static recompilation plus reimplemented APIs:

1. **x86 → C translator.** Disassemble game.exe, find function boundaries and switch tables, and emit one C function per x86 function. Guest memory stays little-endian. x87 is translated to `double`, SSE to scalar C or VMX, MMX to integer C. Indirect calls go through an address → function table.
2. **Prove it on PC first.** Build the translated C as a Windows program that calls the *real* Win32/D3D8 DLLs. It should run exactly like `game.exe`, which makes translation bugs easy to find by comparing the two side by side. This is the key way to reduce risk.
3. **Platform layer.** Behind the same function names: Win32 subset, D3D8 → Xenos (shader translation, texture tiling, ring-buffer vertices), DirectSound → xsdk audio, DirectMusic → depends on the finding above, DirectShow → pl_mpeg, JVS → 360 pad. Each layer can be tested on PC as well.
4. **Build for 360** with xsdk (PowerPC, big-endian host). Ship as an RGH/JTAG `.xex` first.

Rejected: running an x86 interpreter/emulator on the 360. It would need the same API work and would likely be too slow.

### Risks
- **Translator correctness:** 446k instructions, x87 precision, flag-dependent code, and self-referencing tables. The PC side-by-side build in step 2 is the mitigation.
- **DirectMusic:** most likely unused for music data (see above); low risk.
- **Performance:** byte-swapping every memory access costs speed. The 360 has a large margin over a 2004 PC game, but it isn't measured yet.
- **Tooling:** no ready x86 → PowerPC static recompiler; it would be written for this project (one game, one exe, so it can be specialised).

### Progress

- **Translator:** `x86toc.py` translates 2,586 of 2,586 discovered functions (100%; 205,852 of 208,416 instructions, plus 16 MMX/3DNow! stubs that fault if reached).
- **Differential harness** (`harness.c`, native vs translated, 20 random trials per function): 288 functions pass every trial, 5 fail, 361 cannot be tested (the original faults on every random input), 2 crash the test process. 2,776 trials pass, 42 fail.
- **Remaining failures:** `0x420940`/`0x4219F0` (1 trial each, translated code slower than the 1 s watchdog), `0x54CA0C`, `0x54CB20`, `0x567906` (stack byte differences, still to trace), `0x54D45A` (CPUID probe reading real EFLAGS, expected), `0x567100` (NaN vs 0 in an x87 register).
- Functions that use x87 transcendentals are compared on integer state only, since a double cannot match the 64-bit mantissa bit for bit.
- Tools: `harness_trace.exe` (lockstep tracer, `build_trace.sh`), `360_src/tools/unsupported.py`. Scratch files go in `build/tmp`.
- Not started: the 360 platform layer, the PowerPC backend, the JS translator, the XEX and GOD writers.

### Next steps

1. **Calls between functions:** translated functions call each other directly, and calls to Windows/DirectX imports go to a stub table. This alone unlocks most of the 1,785. Tail jumps become calls followed by a return.
2. **Indirect calls and switch tables:** an address → function lookup for `call [reg]`/virtual calls, and decoded jump tables for `jmp [table + reg*4]`.
3. **x87** (translated to `double` with the 80-bit cases checked by the harness), then the remaining odd instructions.
4. **Whole-program PC build:** link all translated functions with the real Windows DLLs and run the game from translated code. This is milestone 2 of the approach above.
5. **Set up xsdk** (WSL, about an hour to build the GCC cross-compiler) and compile `runtime.h` plus a few translated functions for PowerPC, to check the big-endian memory helpers early.
6. Trace a full stage of real gameplay to complete the shader and render-state lists.

### Delivery: a zip with the patched XEX and the game files (decided 2026-12-18, replaces the GOD package below)
The GOD/STFS writer is dropped. The web patcher takes the player's zip (or 7z) of their own game files, translates `game.exe` in the
browser, patches the prebuilt engine XEX and returns one zip: `default.xex` plus the game files, laid out as the engine reads them
from `game:\`. The player copies that folder to the console's drive and starts the XEX from the dashboard. The target console is an
RGH (the user's), which runs unsigned XEXs; Xenia is only the test bench, so memory, speed and saves still have to be proven on the console.
`gwg_vectors.bin` (a development recording made from game.exe, never shipped) is optional: without it the engine logs that the trial
replay and the self-tests are skipped and starts the game (checked on Xenia: the title screen comes up). With it, the replay and the
platform and Direct3D 8 self-tests run first, as before; trials for functions the game cannot reach (the dead CRT helpers the blob
leaves out) are set aside and counted, not failed. Still needed for someone with only their game files: the prebuilt engine XEX ships
with the page (with xsdk's `THIRD_PARTY_NOTICES.md`), and `index.html` (still the unfilled template) needs the build check and 7z intake.
The rest of this section is the earlier GOD plan, kept for the intake and build-check points.

### (earlier plan) Delivery: GOD package built by the web patcher (decided 2026-12-17)

The 360 port ships as a Games on Demand (GOD) package. Users drop a `.zip` or `.7z` of their own game files into the web patcher (`index.html`), and it builds the package in the browser. The page currently reads zips, checks CRC32/SHA-1 and writes zips; it still needs:
- **7z reading** (e.g. a WASM 7z library) alongside the existing zip code;
- **identifying the exact game build** by hash (`game.exe` Ver.2.02J, 2004/09/22) and rejecting anything else, because translated code only fits that build;
- **a GOD/STFS writer** in JS: the STFS header, data files with the SHA-1 hash-table tree, and the XEX inside. Signing is only checked on stock consoles; the target is RGH/JTAG (see `dev_notes.md`);
- **getting a runnable XEX out of the user's files.** This is the open design question below.

#### Decision: translate in the browser at patch time (2026-12-17)
A JavaScript translator turns the user's own `game.exe` into PowerPC code inside the web patcher. Nothing derived from the game is ever distributed or committed. (Rejected: shipping prebuilt translated code, which conflicts with the repo rule; interpreting x86 on the console, which is too slow and a JIT isn't possible on the 360.)

Pieces, in build order:
1. **Shared IR.** `x86toc.py` goes straight from x86 to C. Split it into x86 → IR → backend, so x87, jump tables and the rest are written once. The C backend stays as the test reference on the PC; the PowerPC backend is the product.
2. **Translator in JavaScript** (runs under Node for development and tests, unchanged in the browser). x86 decoding via capstone's WASM build, or a small decoder for the subset the game uses.
3. **PowerPC backend.** Guest registers live in PPC registers, guest memory accesses use byte-reversed loads/stores (`lwbrx`/`stwbrx`) off a base register, and flags are computed only where a later instruction reads them (liveness analysis).
4. **Engine XEX** (ours, built with xsdk): Win32/D3D8/audio/input layers and a loader. It reserves an executable section and a data section for generated code and the address table. The patcher fills those in, which needs the XEX to be stored uncompressed and unencrypted. **To confirm** once xsdk is installed.
5. **Patcher** (`index.html`): 7z/zip intake, game-build hash check, run the translator, patch the engine XEX, write the GOD.
6. **Test** on this PC with the Xenia in `Xenia/` (git-ignored), then on hardware.

**Browser translation works (2026-12-18).** `360_src/patcher/gwg_patch.js` holds the patcher core (`buildCode(exeBytes)` and
`patchSlot(xexBytes, blob)`) on `Uint8Array`/`DataView` only; `build_code.js` and `patch_slot.js` are thin Node wrappers, and
`bundle.js` packs `pe`, `x86`, `ppc`, `xlate`, `imports` and `gwg_patch` into one script (`node bundle.js out.js`) that defines
`GwgPatch` on a page. In the browser pane the whole game translates in about 0.6 s, and the blob and the patched XEX have the
same SHA-256 as the Node output. `patchSlot` also recomputes the XEX's page-hash chain, image digest and header digest
(`xexhash.js`, the same scheme as xsdk's `elf2xex.py`): rehashing the unmodified engine changes 0 bytes, and `elf2xex`'s own functions
agree on the patched one. The RSA signature is not redone (the engine is built unsigned), so it needs a console with signature
checks off; the patched XEX boots and plays the attract mode on Xenia. Function discovery needs no outside list any more: the entry point, everything it calls
and the callbacks found in the program (`findCallbacks`: code addresses used as immediates, and function pointers in data).
That gives 7,837 functions instead of the 7,851 of the old objdump-driven build. The 23 it leaves out are x87/SSE2 CRT helpers
reached only from dead SSE2 code (`cpuid` reports no SSE2), so the game runs the same (attract mode on Xenia, no missed
calls); the only effect is that the replay sets aside 9 trials for one of them (0x565F99), which nothing translated calls.
`GWG_ALL=list.txt` still adds a list's functions for development. Still to do for the patcher: 7z/zip intake, the build hash check and the page itself.

### Legal / distribution
A port would only be usable with each person's own copy of the game files. Only the port's own code (translator, platform layer) could be shared, not translated game code or data.

### 360 toolchain and engine (set up 2026-12-17)

- **xsdk** is built in WSL Ubuntu-24.04: sources in `~/xsdk` (clone of IAmTheChuckster/xsdk, also under git-ignored `build/xsdk-src`), compiler in `~/xsdk-gcc` (GCC 15.3, `powerpc-xsdk-elf`). Build took about 7 minutes. Packages were installed with `wsl -u root`.
- **Build the engine:** `wsl -d Ubuntu-24.04 -- bash build/tmp/eng.sh` style script: `cmake -S 360_src/engine -B ~/gwg_engine_build -G Ninja -DCMAKE_TOOLCHAIN_FILE=~/xsdk/cmake/xsdk.cmake -DXSDK_TOOLCHAIN=~/xsdk-gcc`, then `cmake --build`. Run it from a script file: a `wsl` command inherits the Windows PATH, which breaks inline commands.
- **`360_src/engine/`** is the engine XEX. Step 1 boots, reads the PE header of `game:\game.exe` (base 0x400000, size 0x1C8000, as expected) and clears the screen.
- **Xenia:** copy the XEX and a `game.exe` into `build/xex/`, run `Xenia/xenia.exe build/xex/gwg_engine.xex`. The title's own log is `Xenia/cache/gwg_engine.log`. Xenia has no display-controller LUT autofill, so xsdk's display start-up fails there. For Xenia only, `~/xsdk/src/display.c` was changed to log the failed autofill and carry on (not for the console build). The sample's readback self-check still reports FAIL in Xenia; the screen is correct.

### PowerPC backend, first slice (2026-12-17)

JS, runs in Node now and in the web patcher later: `360_src/patcher/`.
- `ppc.js` assembler (Xenon-safe subset, tests in `test_ppc.js`), `pe.js` PE reader, `x86.js` decoder (integer subset), `xlate.js` translator, `build_code.js` driver, `patch_slot.js` fills the engine.
- **Register map:** eax ecx edx ebx esp ebp esi edi = r14..r21, guest memory base = r22, zf sf cf of = r23..r26, r3..r10 scratch. Guest memory keeps x86 byte order (`lwbrx`/`stwbrx`), so data structures need no swapping. Each function keeps a native frame and uses LR; `call`/`ret` also keep the guest stack consistent.
- **Delivery in the XEX:** the engine reserves a 128 KB code slot (`360_src/engine/jit.S`, marker `GWGCSLOT`). The patcher writes the generated code there. The run-time `.jit` pool works on a console but is read-only in Xenia, so it is not used. Still to do: recompute the XEX page-hash chain after patching (consoles check it, Xenia does not), and size the slot for the whole game.
- **Verified in Xenia:** the CRT `strcmp` at 0x4016B0 translated from the real game.exe passes 7 checks (equal, less, greater, empty, long, unsigned high bytes), covering sbb, cmp, test, byte registers and branches.
- **Known costs / gaps:** every flag-setting instruction computes all flags (the 25-instruction strcmp is 223 PowerPC instructions), so dead-flag elimination is the first optimisation. No parity flag, 16-bit operands, shifts, mul/div, string ops, x87 or SSE2 yet; indirect calls need the RT_TAB lookup.

#### Backend: integer coverage and test vectors (2026-12-17)

- **Coverage:** the JS translator now handles 16/32-bit operands, shifts and rotates, mul/imul/div/idiv, `setcc`/`cmovcc`, `movzx`/`movsx`, `leave`, `cdq`, `xchg`, string operations with `rep`, and indirect calls through a binary-searched function table (`dispatch` stub; a miss unwinds with eax = 0xBAD0CA11). 1,887 of 2,586 functions translate on their own, 654 with their whole call tree (`node 360_src/patcher/coverage.js`, `GWG_ALL=... node 360_src/patcher/build_code.js`). Blocked: SSE (0F 10, 0F 57, ...), x87, `fs:` access, switch-table jumps (`jmp [table]`), the parity flag, 16-bit mul/div.
- **Test vectors:** the C harness with `GWG_VEC=file GWG_ONLY=list` records, for every trial where native x86 and the C translation agree, the RNG state that rebuilds the inputs plus the registers and FNV hashes of stack, heap and game data the original left behind. The engine (`360_src/engine/vectors.c`) rebuilds the inputs with a copy of the same generator, runs the PowerPC translation on guest memory and compares. Engine entry ABI: r3 = register block (eax..edi, in and out), r4 = guest memory base, r5 = function.
- **Result in Xenia:** 4,112 trials over 426 functions, 0 differences. The other 228 translatable functions cannot be tested this way (the original faults on every random input), so they still need targeted vectors. `0x530C31` is left out: it reads memory outside the harness's regions.
- **Slot:** 2 MB now (the 654 functions use 594 KB); the whole game will need more once floats are in.
- **Run:** build `gwg_code.bin` with `build_code.js`, patch with `patch_slot.js`, copy `game.exe` and `gwg_vectors.bin` next to the XEX, run in Xenia; the check line is `translated code reproduces the original's results on every recorded trial`.

#### Backend: floating point (2026-12-17)

- **x87:** the stack is eight doubles in the CPU block (r27 = block, r28 = TOP*8); results are rounded to single like the C translation (the game runs the FPU at 24-bit precision). Covers fld/fild/fst/fstp/fist(p) (m16/m32/m64), the arithmetic family in all forms, fcom/fcomp/fcompp/ftst/fcomi(p), fxch, fchs, fabs, fsqrt, fld1, fldz, fldcw, fnstcw, fnstsw. Float to int follows x86 (0x80000000 on overflow); fist honours rounding control 0 (nearest) and 3 (truncate) only, 1 and 2 behave like nearest.
- **SSE scalar single:** movss, movaps/movups, and/andn/or/xor-ps, add/sub/mul/div/sqrt-ss, comiss/ucomiss, cvtsi2ss, cvt(t)ss2si, movd. Each xmm register is a 16-byte slot in the CPU block (four native words, lane 0 first).
- **Parity flag:** computed only in functions that read it (`jp`/`jnp`, `lahf`), which covers the `fnstsw; test ah,..; jp` compare idiom. `sahf`/`lahf` are in.
- **Not done:** transcendentals (fsin, fcos, fyl2x, fprem, ...), 80-bit loads/stores, packed SSE other than copies and bit ops, `movq`, `shufps`/`unpck`, double-precision SSE, `fs:` access, switch-table jumps (`jmp [table]`).
- **Coverage:** 2,367 of 2,586 functions translate on their own (91%), 797 with their whole call tree.
- **Vectors:** records now also carry hashes of the xmm registers and the x87 state (18 words, 72 bytes). Result in Xenia: 4,649 trials over about 500 functions, 0 differences, 111 trials set aside. The set-aside ones feed a denormal float (the harness reinterprets small integers and pointers as floats) to a function that uses float code; Xenia converts denormals differently from the x87, so those are not compared. The patcher flags float-using functions in the code header (bit 0 of the offset) for this.

#### Backend: switch tables, pointer jumps, fs: (2026-12-17)

- **Switch tables:** `jmp [table + reg*4]` is translated by reading the table from the PE image at patch time (the case count comes from the `cmp reg, N` before it; entries outside the function are skipped) and comparing the loaded address against each distinct target. An address that is not a known case unwinds like a dispatch miss.
- **Other `jmp reg` / `jmp [mem]`:** tail jump through the dispatch stub.
- **`fs:` access:** segment override 0x64 maps to a thread block at guest 0x400 (`FS_BASE`), so `fs:[0]` is the SEH chain head, `fs:[4]`/`fs:[8]` the stack bounds, `fs:[0x18]` the TIB self pointer. The engine's platform layer has to initialise that block.
- **Long branches:** conditional branches reach only 32 KB, so `jcc` and the switch compares are an inverted short branch over an unconditional `b`.
- **Coverage:** 2,507 of 2,586 functions translate on their own (97%), 900 with their whole call tree (1.34 MB of the 2 MB slot).
- **Vectors:** harness records are now written whole (a crash used to leave half a record and shift the rest); the replay takes the data baseline from the first header only. Functions whose result is a host thread value (`fs:[0]`, the SEH prolog 0x52A1F8, `fs:[0x18]`) are excluded from the recorded vectors: 0x529776, 0x52ACB3, 0x530CB0, 0x5312DD, 0x544408, 0x5648C8, 0x5648E7, 0x564945, 0x5649A5, 0x564ADC, 0x565036. Xenia replay: 4,977 trials, 0 differences.

### Platform layer (first slice, 2026-12-17)

- **Import bridge.** `imports.js` reads the import table of the player's `game.exe`; the patcher gives every import a stub address in the guest address space (`0x00F00000 + 16*i`, nothing executes there), generates a native thunk per import, adds the stubs to the dispatch table, and appends a `GWGI` section to the code blob (IAT slot, stub address, `dll!name`). The engine fills the game's IAT with the stub addresses, so `call [iat]` (and the `jmp [iat]` thunks) reach the dispatcher like any other indirect call.
- **Thunk.** Native frame, then `gwg_host_call(index, guest esp, guest memory)` through a native pointer stored at guest 0x20; eax comes from the result, the stdcall pop size from guest 0x24, and it returns like `ret N`. Callee-saved registers hold the guest state, so the C call needs no spill. Float results are not supported yet (no import needs one).
- **`360_src/engine/platform.c`.** Table of all 188 imports with their argument bytes (the part that keeps the guest stack consistent, so unimplemented imports still pop correctly and log their name once). Implemented: guest heap (first fit in 0x800000..0xE00000, also behind VirtualAlloc), TLS, last error, interlocked ops, MulDiv, GetTickCount/timeGetTime/QueryPerformanceCounter/GetSystemTimeAsFileTime from `KeQuerySystemTime`, Sleep via `KeDelayExecutionThread`, module handle, version, command line, environment, std handles, code pages. USER32/GDI32/ole32 return benign values. Critical sections are no-ops (single thread for now).
- **Self test.** Calls the stubs through the entry stub the way translated code would, and checks results and the guest stack pointer afterwards: 13 checks pass on Xenia.
- **Next.** File I/O (CreateFile, ReadFile, FindFirstFile on `game:\`), threads and events (CreateThread, WaitForMultipleObjects, timers), then the three COM-style APIs: Direct3D 8 -> Xenos, DirectSound -> xsdk audio, DirectInput 8 -> the 360 pad; plus the TIB block at guest 0x400 and the CRT start-up path (`GetStringTypeA`, `LCMapString*` and the locale calls return 0 today).

#### Direct3D 8: object layer (2026-12-17)

- **COM in guest memory.** `360_src/engine/d3d8.c`. Every D3D8 object the game holds is a 16-byte guest object `[vtable][object index]`; the vtables are filled with stub addresses from `gwg_stub()` (the patcher reserves 1,024 spare thunks beside the import stubs), so `call [vtable+n]` in translated code lands in C like an import does. `d3d8_methods.h` is generated from the mingw `d3d8.h` (every method of IDirect3D8, Device8, Texture8, VertexBuffer8, IndexBuffer8, Surface8 and SwapChain8 with its stdcall argument bytes; the device has the same 97 methods the trace tool counts). Methods without an implementation log their name once and return S_OK.
- **Implemented.** Direct3DCreate8, adapter queries (one adapter, 1280x720 and 640x480 modes, caps with vs_1_1 / ps_1_1), CreateDevice, Present, BeginScene/EndScene, Clear, render and texture-stage state, viewport, SetTexture, SetStreamSource, SetIndices, vertex/pixel shader creation (token streams are kept for the translator) and constants, CreateTexture with a full mip chain, vertex and index buffers, texture surfaces, and Lock/Unlock on all of them (the data lives in guest memory, so the game fills it itself). Resources are reference counted (a bound vertex buffer survives the game's Release), which matters because the game creates a buffer per draw.
- **Display.** `Present` calls a hook; `main.c` sets one that resolves the frame and flips through xsdk. The engine's display loop is now a game-style frame (BeginScene, Clear, EndScene, Present) made entirely through the D3D8 stubs. Clear is only recorded: the display clears eDRAM to the colour of the *previous* frame's Clear when it resolves, so a game that changes its clear colour every frame shows it one frame late. A real clear (a full-screen draw) comes with the draw path.
- **Draws** (`DrawPrimitive`, `DrawIndexedPrimitive`, `...UP`) are counted by type; nothing is rasterised yet.
- **Test.** 23 checks on Xenia, calling the device through the vtables exactly as translated code would: object and vtable setup, caps, texture create/lock/unlock/mip levels/surface levels, buffers, state round-trips, refcount lifetime of a bound buffer, shader token capture, scene bracketing, Present/Clear/Draw counting.
- **Next for graphics.** Translate the 28 vs_1_1 and 5 ps_1_1 shaders (they are small) to Xenos microcode through xsdk's shader container, convert and upload vertex data (FVF/declaration to the Xenos vertex fetch, endian swap), convert A4R4G4B4 and A8R8G8B8 textures (tiling and byte swap), map the 74 render states and 82 texture-stage states to blend, depth, alpha test and sampler state, and implement Clear as a draw.

### Shader translation (vs_1_1 / ps_1_1)

The game assembles its shaders with D3DX8 at run time and passes the token streams to `CreateVertexShader` /
`CreatePixelShader`; nothing shader-shaped is in `game.exe`, so nothing is derived from the game at build time. The engine
translates at run time on the player's console:

    D3D tokens --engine/d3dshader.c--> SPIR-V --xsdk_xsc_compile--> Xenos container --xsdk_shader_load--> GPU

- `d3dshader.c` has no console dependency (it builds with plain gcc), so `tests/shader_test.py` (run in WSL) checks it:
  each shader goes through the translator, libxsc and xsc's CPU simulator, and the exports are compared with a reference
  interpreter of the D3D instruction set on random inputs. 40 synthetic shaders (every opcode and modifier) plus the 14 the
  game creates in 45 s (captured with the shim's `TraceD3D=1`; the capture file stays local) all pass.
- Interface used with xsc: VS inputs vN at Location N, oD0/oD1 at Location 0/1, oT0..3 at Location 2..5 (the simulator keys
  exports by Location); PS v0/v1 at Location 0/1 and t0..3 at 2..5, so a pair links by location. VS constants c0..c95 are one
  std140 block (set 0 binding 0, `uniform` resource), PS c0..c7 binding 4 (clamped to [-1,1] on read, as ps_1_1 does),
  samplers at bindings 0..3, PS output at Location 0.
- xsc issues vertex fetches from the highest Location down; the fetch's own dest register is not the Location.
- Done: mov add sub mad mul rcp rsq dp3 dp4 min max slt sge exp log frc dst lrp m4x4/m4x3/m3x4/m3x3/m3x2, `def`, swizzles,
  write masks, `_sat`, `_x2.._d8`, source modifiers (neg, bias, bx2, 1-, x2, abs), ps `tex` `texcoord` `cnd` `cmp`.
- Not yet: `lit`, relative addressing / a0, oFog / oPts, texkill, texture-stage combiner state (ps_1_1 `tex` samples 2D
  only), co-issue is treated as sequential (right for ps_1_1 results). Failures are logged and the shader keeps its handle
  with no container.
- Engine self-test compiles a real vs and ps through xsc on Xenia (25 d3d8 checks).
- Next: `xsdk_shader_load` + vertex layout from the declaration + link, constants upload, then the draw path.

### Draw path (first slice)

`DrawPrimitive`, `DrawIndexedPrimitive` and the `UP` variants now draw through xsdk when a translated vertex and pixel shader
are bound. The engine's demo frame draws a Gouraud triangle through the whole D3D path (CreateVertexShader with a
declaration, CreatePixelShader, DrawPrimitiveUP), and Xenia shows red, green and blue corners.

- Vertex/index data is copied into a 16 MB GPU pool, word for word through `G()` (the byte swap); the pool resets at the
  first draw of a frame, after waiting for the last frame's fence. Indices are rebased to `MinIndex`.
- D3D primitive 5 (strip) and 6 (fan) are xsdk 6 and 5.
- Vertex layout comes from the declaration with the real stream stride, rebuilt when the shader pair or stride changes.
- D3DCOLOR is stored whole as a big-endian word, so UBYTE4N needs the component swizzle {Z,Y,X,W} (found by drawing it; the
  component array acts as an inverse permutation).
- Constants: VS c0..c95 and PS c0..c7 go to the register range xsc gave the uniform block (floats byte-swapped from the
  guest copies); xsc's literal constants are written per bind.
- Not yet: textures and samplers, render states (blend, depth, alpha test, cull), viewport/scale to the 1280x720 target,
  stream 1+, a0/relative addressing, pooled `Clear` as a real draw.

#### Textures
- Each D3D texture gets an `XsdkTexture` on first use (tiled when power-of-two, else one linear level), converted from the
  guest's little-endian levels (32-bit, 16-bit and DXT blocks as numeric words; 8-bit as is) and re-uploaded after any
  `LockRect` (waiting for the last fence first). A8R8G8B8, X8R8G8B8, R5G6B5, A1/X1R5G5B5, A4R4G4B4, A8, L8, A8L8 and DXT1/3/5.
  X formats and A8/L8 use the format swizzle for alpha/luminance.
- Sampler state comes from the stage's address and filter states; the fetch slot is the one xsc gave each `ps` sampler.
- The demo frame also draws a textured quad (A8R8G8B8 checker, `tex t0; mul r0, t0, v0`); Xenia shows it correctly.
- A draw is skipped when a texture the pixel shader samples is unbound or in an unsupported format (logged once).

#### Render states
- `apply_states()` runs before every draw: cull (D3D8 default CULL_CCW = xsdk back-face cull with `front_clockwise`; a counter-
  clockwise triangle on screen is culled, checked on Xenia), fill mode, depth test/write/func, blend (factors, op, colour write
  mask; the same factors for colour and alpha), and the viewport scaled by min(1280/w, 720/h) and centred (4:3 in 16:9) with a
  matching scissor. D3D8's defaults are set in CreateDevice.
- Alpha test has no fixed-function hardware: `d3dsh_translate(..., alpha_func, ...)` adds a compare against `c8.x` and an
  `OpKill` to the pixel shader (the failing test, `if (fail) discard`, which xsc lowers to a kill; a pass-form branch gave
  wrong results). Variants are compiled on first use per `D3DCMP` function and cached on the base shader; the reference
  (`ALPHAREF`/255) is uploaded to the block's ninth register. `shader_test.py` checks all 7 functions on the simulator.
- Not done: stencil, fog, point sprites, scissor state, `Clear` as a draw, texture-stage combiners for non-shader paths.

#### Platform layer, second slice (threads, files, CRT support)
- **Scheduling:** translated code and platform state aren't thread-safe, so guest threads run under one lock and hand it over
  only in blocking calls (`Sleep`, waits, contended critical sections) and in `GetTickCount`/`timeGetTime` (a yield, so busy-
  waiters let others run). Each blocking call saves and restores `esp_now`, the thread id and the pop-size cell at guest 0x24,
  which the thunk reads after the call returns (without the restore a thread woken mid-wait popped the wrong size).
- **Threads:** `CreateThread` makes a native pthread that takes the lock, builds its own 256 KB guest stack and calls the guest
  function through the same entry as `gwg_call` (stub addresses work as thread functions, which the self-test uses).
  Suspended start, `ResumeThread`, `GetExitCodeThread` and `ExitThread` are in; `CloseHandle` of a live thread keeps it.
  Critical sections keep their state in the guest struct (+4 count, +12 owner). Events are manual or auto-reset; waits poll
  every millisecond.
- **Files:** `CreateFileA`/`ReadFile`/`WriteFile`/`SetFilePointer`/`GetFileSize`/`FlushFileBuffers`/`CloseHandle` over stdio.
  Reads look in `cache:\` (flattened name) first and then `game:\`; anything opened for writing goes to `cache:\`, so saves
  work whatever `game:\` is. `FindFirstFileA` fails with ERROR_FILE_NOT_FOUND (directory listing isn't done).
- **CRT startup:** `MultiByteToWideChar`/`WideCharToMultiByte`, `GetStringTypeA/W` (ctype flags), `LCMapStringA/W`, `GetCPInfo`,
  `GetSystemInfo`, `GetFullPathNameA`, `GetModuleFileNameA`, `GetCurrentDirectoryA`, and the TIB at guest 0x400 and a PEB at
  0x500 (OS version 5.1 build 2600) are set up in `gwg_platform_init`. Locale queries still return 0.
- The self-test covers events, a guest thread, critical sections, a cache: round trip, `game:\game.exe`, strings and the TIB
  (21 checks). Not done: DirectInput, DirectSound, `timeSetEvent`, running the game's entry point.

#### Running the game's entry point
- **Blob for a game run:** `GWG_CALLBACKS=1 [GWG_ALL=list] node 360_src/patcher/build_code.js game.exe out.bin 5274b6`. The entry (0x5274B6) is a
  root, and `GWG_CALLBACKS` adds code addresses the static call walk can't see: `push`/`mov` immediates and pointers in data
  sections (initializer tables, vtables, window procedures), skipping any inside an already accepted function. That makes about
  7,400 functions and 2.15 M instructions (8.7 MB), so the code slot is now 16 MB (`jit.S`). `GWG_TRACE=1` makes every function
  log its entry in an 8,192-entry ring at guest 0x4000 (index at 0x2C); `gwg_run_game` dumps it when the game hangs or misses a call.
- **Host stand-ins for CRT helpers:** memcpy (0x5278F0), memmove (0x52E0D0) and the SEH handler (0x52970E) can't be translated (switch
  tables, `pop r/m`), so `build_code.js` maps them to `GWG!` imports (`translateProgram`'s `overrides`).
- **Failed direct calls:** a call to a function that didn't translate used to become a branch to itself (a silent hang). It now goes to a
  per-target trap that jumps into the dispatcher, which misses and unwinds with eax = 0xBAD0CA11 and the target at guest 0x28.
- **New instructions:** `fwait`, `fnclex`, `fninit`, `pushfd`/`popfd`, `cpuid` (reports an Intel CPU with only FPU and CMOV, so the
  game takes its x87 paths).
- **Platform:** `GetModuleHandleA("kernel32")` must be non-zero (the CRT probes `FlsAlloc` through it and takes an XP-style fallback when
  `GetProcAddress` returns 0). `CoCreateInstance` fails with REGDB_E_CLASSNOTREG. `dxsup.c` holds a silent DirectSound
  (buffers keep the data the game writes, play cursor follows the clock).
- **Where the game gets to (Xenia):** CRT startup, `WinMain`, window creation, DirectSound and DirectInput (fakes in `dxsup.c`),
  `Direct3DCreate8` and `CreateDevice`, the 37 MB data file, then its main loop with thousands of draws a second, several vertex shaders
  and a JVS handshake. The first picture on screen is the TAKUMI logo (rotated 90 degrees: the game is a tate shooter and its
  projection matrix turns the picture). "DirectMusicLoader object creation failed" is still shown (CLSID D2AC2892 refused) and the game
  carries on. A DirectShow graph (CLSID E436EBB3, the demo movie) is refused too.
- **Run switch:** with the translated game in the code slot `main.c` lets the game own the display (its Present lands in `d3d_present`)
  and only keeps the display fed until the first Present; without it the engine shows its demo frames.
- **Bugs found on the way (all fixed):**
  - `IDirect3D8::GetDeviceCaps` read its output pointer from the wrong argument (ARG(4), it is ARG(3)) and wrote 212 bytes over the
    caller's stack, which corrupted saved registers and silently killed the game thread on a bad store while it held the lock.
    `CheckDeviceMultiSampleType` and `CheckDeviceFormat` read wrong arguments too.
  - The heap had an 8,192-block limit (now boundary tags with O(1) free); guest memory is 256 MB; `VirtualAlloc` reserve/commit.
  - **`0x527320` is `_aulldvrm`**, not `_aulldiv`: it returns the remainder in `ebx:ecx` as well. With the remainder missing every
    `sprintf("%d")` printed a wrong digit, and the game builds its shader source with `sprintf`, so every register read `v7`/`c7`.
    The host stand-in leaves the remainder at guest 0x38/0x3C, and `hostThunk` loads ecx/ebx from there for this one function.
  - **JVS:** the game shows "I/O ERROR" unless COM2 answers. `dxsup.c` has the same emulated board as the PC shim, driven by the pad
    (d-pad/left stick, A shot, B bomb, X/Y buttons 3/4, Start, Back = coin, LB service, RB test); `CreateFileA("COM2")` returns a
    handle flagged `com`, and `GetCommModemStatus` reports CTS once the board is addressed.
  - **`SuspendThread`:** the game's JVS thread suspends itself after every poll and the main thread resumes it. A no-op `SuspendThread`
    made that thread spin and starve the main thread (the guest lock is not fair).
  - **Vertex declarations:** a FLOAT3 position leaves `w` to Direct3D, which fills the floats a declaration doesn't give with
    `0, 0, 0, 1`; the game's `m4x4` has a translation in the fourth component. `d3dsh_info.ncomp` carries the float counts and the
    translator fills the rest. Inputs the declaration lacks entirely read as zero (`declared`); writes to `oT4`..`oT7` are ignored.
  - `CopyRects` copies rows between the guest's surfaces; reads look in `cache:\` first and remember a miss, so the game's own data
    files aren't probed there on every open.
- **Translator additions:** 16-bit `imul`; `fsin`, `fcos`, `fpatan` through host libm stand-ins at fake addresses 0xEFFF00..; the CRT's
  64-bit divide helpers as host stand-ins (the 64-bit result's high word comes back through guest 0x34). Adjacent code pointers in
  data count as vtables even without padding before them (a function after a jump table was missed).
- **Debugging aids (environment variables of `build_code.js`, off by default; xlate.js reads them through `ENV`, so it still loads in a
  browser):** `GWG_TRACE=1` keeps a ring of function entries (high bit = taken branch, 0x40.. = call return) at guest 0x4000 (8,192
  entries, index at 0x2C) that the missed-call report prints; `GWG_TRACE_RANGE=lo-hi`, `GWG_PROBE=addr,..`, `GWG_WATCH_AT/BEFORE`,
  `GWG_WATCHADDR/WATCHPC` and `GWG_CALLLOG` record registers or accesses at chosen addresses. A trace blob is about 13 MB; the code
  slot is 16 MB. Finding the `%d` bug took: read the generated shader text from the heap, watch which function wrote the digit, then
  call the game's own `sprintf` from the engine and compare its result.
- **Movies (`dshow.c`):** the game plays `demo.mpg` and the endings through DirectShow. It builds the graph itself
  (`CoCreateInstance(CLSID_FilterGraph)`, `AddFilter` of its own renderer filter, `AddSourceFilter`, `Render`) and polls `IMediaEvent`
  once per frame. The engine answers with a fake graph. pl_mpeg (`pl_mpeg.h`, MIT) decodes the MPEG-1 stream and every frame goes to
  the game's own renderer through its real `IMemInputPin::Receive`, as an RGB24 bottom-up sample on an `IMediaSample` stand-in. The
  game's filter turns it into its texture. There is no thread: frames are pumped from `GetEvent`. EC_COMPLETE comes from the renderer
  through `IMediaEventSink::Notify`. The movie is 480x640 (tate), 30 fps. Audio is not decoded yet.
  Guest COM methods are called from native code with `gwg_call_guest`, which keeps the call in progress intact.
  Two things that went wrong: the real graph keeps a reference on every filter added to it (the game drops its own right after
  `AddFilter`, so without that the renderer was freed under us), and `build_code.js` left out a function that an adjustor thunk
  (`sub ecx, N; jmp f`) jumps into, because the thunk's body already covered it. It now gives a candidate after int3 padding its own entry.
- **The game now runs its attract mode.** After the intro movie it shows the tutorial and a stage demo (rotated, tate) on Xenia. Four
  things stood between the movie and that:
  - **Guest `eax` must survive the x87 stand-ins.** `fsin`/`fcos`/`fpatan`/... are host calls, and the host-call thunk puts the call's
    return value in guest `eax`. A real x87 instruction leaves `eax` alone, and the game's matrix builder keeps the output pointer there,
    so every store went to guest address 0 and wrecked the engine's own cells at 0x20-0x3C. `hostMath` in `xlate.js` now saves and
    restores `eax` (guest 0x18) around the call.
  - **More x87.** `fptan`, `frndint` (the x87 rounding-control bits go in as a third argument), `f2xm1`, `fyl2x`, `fyl2xp1`, `fprem`,
    `fprem1`, `fscale`, `fucompp`, memory `fnstsw`, the `fld` constants (pi, log2 e, ...), and `stmxcsr`/`ldmxcsr` (always the power-on value).
  - **An instruction the translator can't do no longer drops the function.** The CRT's math functions carry an SSE2 path next to the
    x87 one and pick by a flag at 0x5C6C40, which is 0 because `cpuid` reports no SSE2. The SSE2 blocks are dead, but the translator
    refused the whole function. Now such an instruction becomes a stub that unwinds like a missed call and leaves its address at guest
    0x28 (the engine logs it). 7,851 functions translate, up from 7,616.
  - **Unwinding is per thread.** The entry stub keeps the host stack pointer to unwind to in one cell (guest 0x10). With two guest
    threads, one thread's entry overwrote the other's, and a missed call on the game thread restored the wrong stack and hung with
    the lock held and no log. `platform.c` now keeps the pointer per thread (`thread_sp`) and restores it whenever a thread takes the
    lock back, and `gwg_call_guest` saves and restores it around nested calls.
  How the last hang was found, in case it happens again: build the blob with `GWG_TRACE=1`, make a watchdog thread dump the ring, each
  thread's last host call, whether the lock is held and the low guest cells, and read the cells natively (`*(u32 *)(gm + 0x28)`; `get32`
  byte-swaps them). A thread that stops without any CPU use is a missed call or a trap, not a loop.
- **Sound comes from DirectSound; DirectMusic only has to exist.** Refusing the DirectMusic loader and performance made the game abandon
  its sound setup, so it never created a single sound buffer. Stand-ins for `IDirectMusicLoader8` and `IDirectMusicPerformance8`
  (`dxsup.c`, vtable layouts from the DX9 headers; `InitAudio` is slot 44 at +0xB0) now accept the setup and play nothing. Anything
  that would return an object fails with its out pointer cleared, and the first 300 calls are logged. With that the game creates its
  DirectSound buffers and the mixer plays them: the title screen music is heard on Xenia. The game calls `InitAudio` with no
  DirectSound, a shared stereo-plus-reverb path and 64 channels, and nothing else on either object so far. The 175 MB
  `YOKUSHIN.mbd` holds the audio as raw 8-bit PCM next to the models.
- **Heap fragmentation.** Loading a stage left 224,000 small blocks and 111 MB free, but the largest free block was 0.7 MB, so a
  1.4 MB request failed and the game died. The first fix (a separate next-fit rover for blocks of 32 KB or more) was not enough:
  the second stage load failed a 3.9 MB request with 107 MB free and a 2 MB largest block. Blocks of 32 KB or more are now
  best-fit over the whole heap (the smallest free block that holds them), small blocks stay next-fit, guest memory was raised to 384 MB
  and the heap to 0x17800000 for that experiment (back to 256 MB, see the memory measurement below). A failed allocation logs what the heap holds (`heap_report`). At 384 MB xsdk's first
  attempt to map the guest block failed on Xenia (`NtAllocateVirtualMemory(393220 KB) failed`, then it fell back to its own heap);
  at 256 MB the block maps first time and the line is gone.
- **Vertex shader address register.** The stage shaders index the constant file with `a0` (`mova a0.x, ...` then `c[a0.x + n]`).
  `d3dshader.c` keeps `a0` as a vec4 variable (floored on write) and a relative constant read becomes an `OpAccessChain` into
  the constant block with a signed index from `a0.x` (clamped to the array); the xsdk lowering turns that into its own `a0`
  loads. Before this the stage's shaders failed to compile and nothing in a stage was drawn.
- **Stage playing.** With a scripted coin, Start and shot/steer on the JVS board the game starts a stage on Xenia: ship, enemies,
  bullet patterns, score, bombs and the stage music are all there, rotated 90 degrees as a tate game. The first-frame clear-colour
  self-check no longer runs once the game is starting (it raced with the game's own clear on the shared eDRAM).
- **Memory use, measured on Xenia (2026-12-18).** The engine logs `memory[...]` lines every ~10 s from the game's Present (the first 60):
  the guest heap, the kernel's numbers for the title (`MmQueryStatistics`), the engine's malloc and the GPU textures. A scripted
  run through several stages (7+ minutes): the guest heap holds about 145 MB in steady state (about 240,000 blocks), peaks at 171 MB
  while one stage is replaced by the next, and its address span reached 208 MB of the 232 MB heap (small blocks march along the
  heap before they reuse holes, so the span says more about the allocator than about need). The GPU side: about 115 textures,
  31 MB, plus the 16 MB pool for vertices and indices. Guest memory is therefore **256 MB** again (heap 0x01000000..0x0F800000,
  best-fit for blocks of 32 KB or more); 384 MB was needless and would not fit on a console, where committed pages take real
  memory at once. Rough console budget: 256 (guest) + 31 + 16 (GPU) + 18 (engine image) + frame buffers and the engine's own
  heap, about 350 MB of the roughly 480 MB a title gets. Xenia's own `title free` numbers are not reliable for this. Still to check
  on the console: bosses and the later stages (the heap's peak will be higher there), and whether the first calloc of the guest
  block succeeds. If the heap runs short, raise `GUEST_BYTES`/`HEAP_HI` in `platform.c` (and the enum in `vectors.c`) in steps.
- To drive the game to its title screen without a pad, temporarily script the JVS board in `jv_pad` (a coin at about 45 s, Start at
  about 49 s since boot, then shots and steering), and add a level meter to the mixer to see whether audio is produced.
- **Render-target texture (the shadow map):** in a stage the game makes one 256x256 A8R8G8B8 texture with D3DUSAGE_RENDERTARGET and, every frame, draws about nine shadow silhouettes into it between two stretches of back-buffer drawing (back buffer, then the texture, then the back buffer again, then Present). Until this was done, `SetRenderTarget` was a stub, so the silhouettes landed on the screen as large gray polygons and the shadow texture stayed empty. Now `SetRenderTarget` opens the viewport to the new target (as D3D8 does) and, at the next draw, `draw_begin` switches eDRAM targets: the texture's tiles sit after the back buffer's colour and depth (2 x `xsdk_gpu_target_tiles` in), so the frame drawn so far stays in eDRAM. `Clear(TARGET)` on the texture is applied lazily with a resolve into the texture (a resolve clears eDRAM). When the game goes back to the back buffer, `xsdk_gpu_resolve_target` copies the tiles into the texture. Only A8R8G8B8 and X8R8G8B8 textures work as targets, and `GetBackBuffer` now returns the real back buffer, not the surface drawn to now.
- **How it was found:** dumping every draw's states showed nothing odd (no skipped draws, no stencil), and live-skipping draw groups showed the gray shapes were depth-writing 3D geometry, not an effect. Logging the texture formats then showed the one usage-1 texture, and logging `SetRenderTarget` gave the per-frame pattern. Xenia lists the files in a folder when it mounts `cache:\`, so a control file for such a live filter has to exist before the run starts.
- **The options menu (360 only):** `menu.c` and `settings.h`. Before the game starts the engine shows a main screen drawn with xsdk's text (`xsdk_text_open`, the 10x20 font): Start Game and Options. Options has a row for each control the PC shim's ini has (Shot, Bomb, Rapid fire, Start, Coin, Service, Test): highlight a row and press the pad button to give it, or step through the list with left/right (which also reaches "none"). Below them: autofire rate (1-30/s), master volume, Reset to defaults, Save and Back. Nothing is written until the Save row is used (it shows "not saved yet" while there are changes) or the game is started; Back returns without saving. The file is `cache:\\gwg_settings.ini` (same key names as the shim). The JVS board (`jv_pad` in `dxsup.c`) reads the mapping for both pads (the second pad is player 2 with the same map; coins count per pad) and does the rapid fire like the shim (holding it taps Shot, and a held Shot or Bomb takes priority); the mixer multiplies by the volume. Button 4 is not offered: the game never reads push3 or push4. The menu always shows when a pad is connected; without one it is skipped. On Xenia, `cache:\\` lists a folder's files when it mounts, so a settings file must exist before the run to be read; the menu's own save creates it for the next run. Not done: a screen rotation option (needs the render-to-texture picture rotated at Present).
- **Monitor rotation (360 only):** the game draws its tate picture turned on its side inside the 640x480 frame, which is right for a monitor turned on its side (option "off"). For a normal TV the Options screen has a `Monitor` row (off / 90 / 270, saved as `Rotation=` in `cache:\\gwg_settings.ini`): the engine then turns the picture a quarter turn so the portrait picture sits upright in the middle of the 16:9 frame with bars either side. It costs nothing at run time. Every vertex shader is also translated a second way (`d3dsh_translate` with alpha_func 1 or 2 for a vertex shader: the output position `(x, y)` becomes `(-y, x)` or `(y, -x)` in clip space, z and w unchanged; `vs_rot_variant` in `d3d8.c`, cached like the pixel shaders' alpha-test variants), used for draws to the back buffer only (a render-target texture, the shadow map, is not turned). `apply_states` turns the game's viewport and scissor rectangle the same way and fits the 480x640 frame to the display. On Xenia `90` gave the upright picture (the attract mode's tutorial screen upright); `270` is upside down relative to it.
- **Test menu in English (360 only):** the game's test/service menu text is Japanese Shift-JIS drawn with a font only a Japanese Windows can use (changing the code page that `GetACP`/`GetCPInfo` report did nothing: the glyphs stayed junk, so the text path does not use the C runtime's lead-byte table). The PC shim re-points each `push imm32` of a Japanese string to English; translated code cannot be patched like that, but the strings are plain data in the guest image, so `gwg_patch_game_text` (`platform.c`) overwrites each Japanese string in place with the English text from `menu_en.h` (97 strings, addresses and our own text only; the unshortened list is in `shim_src/shim.c`). A string must fit the room of the Japanese one, so the long ones are shortened in `menu_en.h`; all 97 fit. The full-width spaces in the "ACTION : Press BUTTON" line are made ASCII spaces too. Checked on Xenia with the test switch scripted: the test menu reads in English.
- **Not done yet:** a render-target texture of another format, a render target read back with `Lock`, and the shadow's final look against the PC build (checked by eye only).
  Rotation for a normal TV is not decided. `CheckDeviceType` still answers S_OK. Still not translated: a few functions using `bts`,
  `shld`, MMX and `fxsave`-style ops, and one `switch` at 0x401730. Gameplay with a real pad is untested (only the scripted board
  input has been run), and so are sound effects against the picture, bosses and the later stages.

## Open items

- Pick the game's name and art direction.
- Confirm WSL 2 and the toolchain build on this machine.
- Read `docs/PARITY.md` ("Building and packaging") to see whether xsdk can produce a GOD package. Unconfirmed; until then the target is a raw `.xex` on RGH/JTAG.

## Rules

- **No game data in the repo.** Never commit game files, or C code translated from `game.exe` (it is generated into `build/`, which is git-ignored). Only the translator, runtime and platform code are ours to share.
- **Never commit** console credentials, IPs, or built `.xex` files.
- **Paths:** repo files are referred to as `[repo]\...`; do not hardcode `D:\GitHub\...` in code or notes. Toolchain paths in WSL stay as written.
- **Commits:** one logical change each. The subject says what changed; the body says why and notes any gotchas.

## Keeping these notes updated

| Source | Holds |
|--------|-------|
| `README.md` | Short project description and changelog for people browsing the repo |
| `git log` | Engineering record: what changed, why, gotchas |
| This file | The project as it stands: setup, layout, workflow, findings |

Don't duplicate content between them.
