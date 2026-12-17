# developer notes — Xbox 360 shmup (xsdk)

Everything needed to build, deploy and keep working on this project. Update this file whenever the toolchain, layout or workflow changes.

## Current State

- **Target:** Xbox 360, as an unsigned `.xex` built with [xsdk](https://github.com/IAmTheChuckster/xsdk) (a fork of xenosworks/xsdk, MIT).
- **Game:** a port of Giga Wing Generations (Taito Type X) to the 360 by static recompilation of `game.exe` (direction changed 2026-12-17; earlier plans were an original shmup). Players supply their own game files; the repo holds only the translator, runtime and platform code. Study and progress: `dev_notes/port_360.md`; sources in `360/`.
- **Status:** translator prototype working on PC (350 leaf functions verified against the original); no 360 build yet, xsdk not installed. The repo still holds the old ROM-patch template files (`index.html`, `patch.py`), which are unused.
- **Removed:** the MiSTer / `.mra` workflow and `mister/` folder. Do not reintroduce it.

## PC shim for the Type X original (`PC/`)

Runs your own copy of Giga Wing Generations (Type X) on a normal Windows PC with a USB controller. No TeknoParrot and no JVS hardware are needed. `game.exe` is not modified.

- **What it is:** a proxy `dinput8.dll` placed next to `game.exe`. On load it patches the game's import table so that:
  - **`COM2` becomes an emulated JVS I/O board.** It handles reset/address/ID/features, switches `20`, coins `21`/`30`, and Type X node-0 commands `04`/`05`. The CTS line (JVS sense) goes high once the board is addressed. Input comes from XInput pads, generic USB pads (WinMM) and the keyboard.
  - **`d:\YOKUSHIN.*`** (config, ranking, coin log) are redirected to `<game dir>\save\`. Only files in the root of `d:\` are redirected.
  - **D3D8:** every display mode is also listed as 16-bit, and the device always uses the desktop's 32-bit format. Without this, Windows 10 hides 16-bit modes and the game asks for a 32767×32767 back buffer. Optional windowed mode.
- **Build:** `wsl -d Ubuntu-24.04 -- sh /mnt/d/.../PC/build.sh` (needs `i686-w64-mingw32-gcc`). Output: `build/dinput8.dll`.
- **Use:** copy `dinput8.dll` next to `game.exe` and run `game.exe`. `gwg_shim.ini` (button mapping, windowed mode, debug logging) and `gwg_shim.log` are created beside it.
- **Default controls:** XInput: A shot, B bomb, X autofire (Button3; Shot and Bomb take priority, `AutofireRate` shots/s in `[Pad]`, default 15), Y button 4, Start, Back = coin, d-pad or left stick to move. Keyboard: arrows, Z shot, X bomb, C autofire, V button 4, 1 start, 5 coin, F1 service, F2 test.
- **Monitor:** `[Video] Monitor=` in `gwg_shim.ini` picks the display (1 = primary, 2 = next, in Direct3D adapter order), fullscreen or windowed. The shim sends every adapter call (mode lists, caps, CreateDevice) to that adapter and logs the monitors it found to `gwg_shim.log`.
- **Key addresses in game.exe:** JVS serial layer `0x520750–0x520a30`, JVS thread `0x51fc10`, reply callback `0x51f8c0`, per-frame poll `0x51fb10`, display-mode search `0x41d440–0x41d560`.
- **Tested:** boots to the title screen, keyboard coin/start/shot work and the tutorial plays (2026-12-17). Not yet tested with a real controller, or fullscreen. The game draws for a vertical (rotated) screen.
- **Game files** live in `[repo]\work\Gigawing Generations\` (git-ignored). Never commit them.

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
| `build/`, `work/`, `.claude/` | Scratch and build output. Git-ignored. |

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
