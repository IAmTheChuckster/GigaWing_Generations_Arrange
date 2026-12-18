# developer notes — Giga Wing Generations PC shim

Everything needed to build and keep working on this project. Update this file whenever the layout or workflow changes.

## Current State

- **What this repo is:** a PC shim (`dinput8.dll`) that runs your own copy of Giga Wing Generations (Taito Type X) on a normal Windows PC. Source is in `shim_src/`, the built DLL in `release/`.
- **Removed:** the Xbox 360 port (a static recompiler, engine and web patcher), the MiSTer / `.mra` workflow, and the shim's Direct3D and COM trace modules. All of it is in the git history if it is ever needed; do not reintroduce it.
- **In progress:** the ORIGINAL ARCADE / ARRANGE MODE select on the title, as a patch to `game.exe` applied in the browser (see the mode select section). The shim side draws and works; ARRANGE MODE itself and the web patcher page are not built.
- **Tested by the user:** rotation and scanlines work (2026-12-18). The input-lag options felt better to the user (2026-12-18), not measured; the user had `SyncFrames=1` on.

## PC shim for the Type X original (`shim_src/`)

Runs your own copy of Giga Wing Generations (Type X) on a normal Windows PC with a USB controller. No TeknoParrot and no JVS hardware are needed. `game.exe` is not modified.

- **What it is:** a proxy `dinput8.dll` placed next to `game.exe`. On load it patches the game's import table so that:
  - **`COM2` becomes an emulated JVS I/O board.** It handles reset/address/ID/features, switches `20`, coins `21`/`30`, and Type X node-0 commands `04`/`05`. The CTS line (JVS sense) goes high once the board is addressed. Input comes from XInput pads, generic USB pads (WinMM) and the keyboard.
  - **`d:\YOKUSHIN.*`** (config, ranking, coin log) are redirected to `<game dir>\save\`. Only files in the root of `d:\` are redirected.
  - **D3D8:** every display mode is also listed as 16-bit, and the device always uses the desktop's 32-bit format. Without this, Windows 10 hides 16-bit modes and the game asks for a 32767×32767 back buffer. Optional windowed mode.
- **Build:** `wsl -d Ubuntu-24.04 -- sh /mnt/d/.../shim_src/build.sh` (needs `i686-w64-mingw32-gcc`). Output: `release/dinput8.dll`.
- **Use:** copy `dinput8.dll` next to `game.exe` and run `game.exe`. `gwg_shim.ini` (button mapping, video, text and debug options) and `gwg_shim.log` are created beside it.
- **Default controls:** XInput: A shot, B bomb, X rapid fire (`RapidFire`, formerly `Button3`, an old ini keeps working; Shot and Bomb take priority, `AutofireRate` shots/s in `[Pad]`, default 15), Start, Back = coin, d-pad or left stick to move. Keyboard: arrows, Z shot, X bomb, C autofire, 1 start, 5 coin, F1 service, F2 test.
- **Monitor:** `[Video] Monitor=` in `gwg_shim.ini` picks the display (1 = primary, 2 = next, in Direct3D adapter order), fullscreen or windowed. The shim sends every adapter call (mode lists, caps, CreateDevice) to that adapter and logs the monitors it found to `gwg_shim.log`.
- **Scanlines (works, user-tested):** `[Video] Scanlines=1` hooks the device's `Present`. Before each Present the shim captures a full state block, draws thin black alpha-blended strips over the finished frame with the fixed-function pipeline (pre-transformed vertices, `-0.5` offset so each strip covers exactly one row), then applies the state block back so the game never sees a change. Options: `ScanlineStrength` 0-100 (default 40), `ScanlineSpacing` (every Nth pixel, 2 or more), `ScanlineThickness` (pixels per dark line, 1 up to spacing minus 1), `ScanlineDirection` (0 = along the frame's rows, 1 = along its columns; the game draws its picture on its side). The hook is only installed when the option is on. Without rotation the lines are drawn at the game's resolution, so a window scaled up by Windows softens them; with rotation they are drawn on the output at its own resolution.
- **Rotation (works, user-tested):** `[Video] Rotation=90/180/270` (0 = off; 90 is a quarter turn counter-clockwise, which stands the game's sideways picture upright). The shim hooks `GetBackBuffer`, `Present` and `Reset`. At `CreateDevice` it makes the real back buffer the turned picture's size (480x640 times `WindowScale`, or the monitor's size as a borderless window when `Windowed=0`), creates a 640x480 render-target texture, and hands the game that texture's surface whenever it asks for "the back buffer". Auto-depth is turned off for the real device and one depth surface big enough for both passes (`max` of each dimension) is created and shared. At `Present` it captures a state block, sets the real back buffer as the target, clears it black, draws the texture as one rotated quad (pre-transformed vertices, linear filter, `-0.5` offset, picture fitted and centred), draws the scanlines on that at output resolution, presents, then switches the target back, restores the state block and the game's viewport (`SetRenderTarget` resets the viewport). The game's own `D3DPRESENT_PARAMETERS` are restored after each `CreateDevice`/`Reset` so it never sees the changed sizes. The `Reset` path releases the default-pool surfaces first and rebuilds them. One extra GPU quad per frame, no extra buffering.
- **Input lag (felt better, unmeasured):** the shim reads the pad at the moment the game's JVS thread asks, so it adds no queue of its own; what is left is the game's own one-frame poll design and the video path. `[Video] BackBuffers=1` (default) clamps the game's back buffer count so no extra frame is queued; `SyncFrames=1` (default on since 2026-12-18, because it felt better to the user; `0` turns it off) does a 1x1 `CopyRects` out of the back buffer after every `Present`, which cannot finish until the GPU has run every earlier command, so the driver cannot render ahead. `timeBeginPeriod(1)` is called at `CreateDevice`. `CreateDevice` now logs the game's back buffer count, swap effect, flags and presentation interval to `gwg_shim.log`. Windowed mode adds the desktop compositor's queue on top; `Windowed=0` (exclusive fullscreen) avoids it but is unavailable with rotation, which uses a borderless window.
- **No Button 4:** the game never reads push 3 or push 4, so the ini no longer has `Button4` in any section (an old ini's key is ignored).
- **English test menu:** `[Text] English=1`. Each Japanese test-menu string the game pushes is re-pointed at an English one (the game's own English twin where it has one, otherwise a translation); the language byte at `[test object + 0x14C]` is also forced to 1.
- **Key addresses in game.exe:** JVS serial layer `0x520750–0x520a30`, JVS thread `0x51fc10`, reply callback `0x51f8c0`, per-frame poll `0x51fb10`, display-mode search `0x41d440–0x41d560`.
- **Tested:** boots to the title screen, keyboard coin/start/shot work and the tutorial plays (2026-12-17). Not yet tested with a real controller, or fullscreen. The game draws for a vertical (rotated) screen.
- **Game files** live in `[repo]\roms\Gigawing Generations\` (git-ignored, like all of `roms/`). Never commit them.

## Mode select and the game.exe patch (in progress)

- **Goal:** after a coin the title shows ORIGINAL ARCADE and ARRANGE MODE in place of "PRESS START BUTTON TO START". ORIGINAL ARCADE starts the game as it is; ARRANGE MODE is meant to start a new mode, and its rules are not defined yet.
- **Delivery:** the user zips their own game, drags it into the web patcher (`index.html`, still the unfilled template) and gets the updated files back: a patched `game.exe` plus our `dinput8.dll`. The web patcher is the main way to patch the game. `patcher/make_patch.py` is a Python prototype of that patch. Nothing from the game goes into the repo: the build is identified by the SHA-256 of `game.exe` (Ver.2.02J) and the patch holds only our own bytes and addresses.
- **The patch** (`patcher/make_patch.py`, code in `patcher/title_cave.s`): adds a new section `.gwg` at VA `0x5C8000` (SizeOfImage `0x1C8000` to `0x1C9000`, a fifth section header, 0x1000 bytes of raw data appended, RWX). The cave at `0x5C8040` sets the byte at `0x5C8000` to 1 and jumps to `0x51EA3D`. The first 5 bytes of the title scene's prompt block, `0x51E8FF` (`push 0x58895C`), are overwritten with a jump to the cave, so the game no longer draws the prompt. A second byte, `0x5C8010`, receives the choice.
- **Where the prompt is drawn:** the title scene's draw function at `0x51E2E0` (a virtual method, no direct callers). The block at `0x51E8FF` draws `PressStartButton` (string `0x58895C`) and then `ToStart` (`0x588988`). It is reached from `0x51E59E` and `0x51E5B4` when there is credit. The prompt blinks, so the flag blinks too.
- **The shim** (`menu_overlay` in `shim_src/shim.c`): checks once that the patched section is there (the dword at `0x5C8040` is `0x800005C6`), reads and clears the flag every `Present`, and keeps the overlay up for 700 ms after the last flag. It draws two lines of GDI text from a 512x128 texture into the game's own frame before rotation and scanlines, so the text turns with the picture. Up/Down (from the JVS poll's input mask) choose; the choice is written to `0x5C8010` (0 = ORIGINAL ARCADE, 1 = ARRANGE MODE), and reset to 0 each time the overlay appears. Start is not intercepted: the game starts as usual, and for now ARRANGE MODE also starts the normal game.
- **Checked** (2026-12-18, a real run): the overlay shows upright with `Rotation=90` and along the picture with `Rotation=0`; Down moved the highlight; Start began the game. Not checked: Up after a very short tap (a keypress shorter than one JVS poll is missed), a pad's D-pad, and player 2.
- **How the prompt was found** (so it need not be found again): the HUD routine `0x4B38E0` (sprite parts `Insert`, `COINS`, `ToStart`, `PressStartButton` through `0x4AB5F0`) draws the in-stage prompt only; patching its jump table (state 7) did nothing at the title. The title uses the part drawer `0x440C10` (4 stack arguments, `ret 0x10`, 116 callers); the extra calls seen only while the prompt is shown came from `0x51E994` and `0x51EA2C`. The render batches are flushed by `0x41F110` and their draw-info objects (vtable `0x5A56BC`) are created fresh every frame.
- **What did not work:** a hardware write-watch armed on every game thread left one thread suspended and froze the game. The draw-info records move every frame, so watching one address does not help anyway.
- **Testing tip:** the computer-use `key` action is a very short tap and the coin is often missed; hold the key for about 0.4 s. The title is ready about 28 s after launch.
- **Still to do:** define and implement ARRANGE MODE; write the web patcher page; decide whether Start should also be shown or hinted in the overlay.

## Rules

- **No game data in the repo.** Never commit game files (`roms/` is git-ignored) or anything derived from `game.exe`.
- **Paths:** repo files are referred to as `[repo]\...`; do not hardcode `D:\GitHub\...` in code or notes.
- **Commits:** one logical change each. The subject says what changed; the body says why and notes any gotchas.
- **Line endings:** shell scripts keep LF (`.gitattributes`); when editing them from Python on Windows, write with `newline='\n'`.

## Keeping these notes updated

| Source | Holds |
|--------|-------|
| `README.md` | Short project description for people browsing the repo |
| `git log` | Engineering record: what changed, why, gotchas |
| This file | The project as it stands: build, options, findings |

Don't duplicate content between them.
