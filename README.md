# GigaWing Generations Arrange

**TeknoParrot are a bunch of scammers so don't support them!**<br>
A small `dinput8.dll` that lets **Giga Wing Generations** (the Taito Type X version) run on a normal Windows PC with a gamepad or keyboard, plus an **Arrange Mode** that changes how the game plays. No TeknoParrot and no JVS hardware are needed. A web patcher adds Arrange Mode to your own `game.exe` in your browser.<br>

This repository holds only source and notes. **No game data is included**; you use your own legally owned copy.

## About

Why did I make this? Because it's fun and for my own personal research to see the capabilities of Claude.<br>
While Claude was used I put effort in making sure there are balanced gameplay.<br>
I did all the testing and planning.

## Arrange Mode

After you insert a coin, the title screen offers two choices (pick with Up/Down, then Start): **ORIGINAL ARCADE**, the game exactly as it was, and **ARRANGE MODE**, the game with these changes:

- **Reflect Force cooldown:** after you launch the Reflect Force, the cooldown before it is ready again runs twice as fast. The charge-up (hold and release Shot) is unchanged.
- **Bullet cancel:** when you destroy an enemy, enemy bullets close to it turn into gold. Enemy bullets over a living enemy turn into gold too (so an enemy's own shots are cancelled as they leave it), and bullets close to any cancelled bullet turn into gold as well.
- **Extra lives:** you get an extra life every 50,000,000,000,000,000 points, up to 4 spare ships on the HUD; at 4 a new extra life is lost, so the count never goes past 4.
- **Enemy shots repeat:** every enemy shot is fired a second time half a second later, from the same enemy if it is still alive, so enemies shoot about twice as often. The second shot keeps the first one's aim, so it can miss you if you have moved.
- **Medal magnet:** medals and other pickups that come within about 150 pixels of your ship's pickup circle are pulled in toward it, slowly at the edge and faster as they get close, and the game collects them as usual.

## Patching the game

Arrange Mode changes `game.exe`, so you patch your own copy with the **[Web Patcher](https://iamthechuckster.github.io/GigaWing_Generations_Arrange/)** . Everything runs in your browser; nothing is uploaded, and the page holds no game data.

1. Zip your game folder (the one that contains `game.exe`). Only `game.exe` Ver.2.02J is supported.
2. Open the Web Patcher and drop the zip onto it. It checks `game.exe`, then offers `giga-wing-pc-patched.zip` to download.
3. Unzip that and copy `game.exe` and `dinput8.dll` and `gwg_shim.ini` into your game folder, replacing the old `game.exe`. Keep a copy of the original `game.exe`.
4. Run `game.exe`. Edit `gwg_shim.ini` next to it to change the options below (if the file is missing, the first run creates it).

Only want the PC fixes below and not Arrange Mode? Copy `release/dinput8.dll` next to the original `game.exe` instead; nothing else is needed.

## PC shim options

`dinput8.dll` is the PC shim. It emulates the game's arcade I/O board and tweaks how the game is shown. These are the things it does, and most can be changed in `gwg_shim.ini`:

- **Controls:** coins, start and the buttons work. XInput pads (player 1 and 2), generic USB pads (off by default, `[Joystick] Enabled=1`) and the keyboard are supported. Buttons are remapped in the ini.
  - Pad: X shot, A bomb, Y rapid fire, Start, LT = coin, RS = service, LS = test, d-pad or left stick to move.
  - Keyboard: arrows, Z shot, X bomb, C rapid fire, 1 start, 5 coin, F1 service, F2 test.
  - Rapid fire taps Shot at `AutofireRate` shots a second; a held Shot or Bomb always wins over it.
- **Saves:** the game's `d:\YOKUSHIN.*` files (config, ranking, coin log) are kept in a `save` folder next to `game.exe`.
- **Display:** windowed mode (`Windowed`, `WindowScale`), a choice of monitor (`Monitor`), and a fix so Windows 10 and 11 no longer hide the 16-bit mode the game asks for.
- **Fullscreen keeps its shape:** with `Windowed=0` the game fills the monitor as a borderless window and the picture keeps its aspect ratio, with black bars at the sides (or top and bottom) instead of being stretched. `KeepAspect=0` brings back the old exclusive fullscreen, which stretches the picture.
- **Smoothing:** `Smoothing=1` smooths the picture when it is scaled up; `Smoothing=0` (the default) keeps hard-edged pixels, which look uneven at sizes that are not a whole multiple of 640x480. It has no effect on the exclusive fullscreen (`Windowed=0`, `KeepAspect=0`, `Rotation=0`).
- **Rotation:** `Rotation=90` stands the game's sideways (vertical-shooter) picture upright on a normal landscape screen; `270` and `180` are the other turns.
- **Scanlines:** `Scanlines=1`, with `ScanlineStrength`, `ScanlineSpacing`, `ScanlineThickness` and `ScanlineDirection`.
- **Input lag:** `BackBuffers` and `SyncFrames` (both on by default) limit how far the video path can queue frames; set `SyncFrames=0` if it stutters. These options felt better in testing but have not been measured.
- **English test menu:** `English=1` shows the test and service menu in English.
- **Log file:** `[Debug] Log=0` (the default) creates no `gwg_shim.log`; set it to 1 to write one. If something misbehaves, the log says what the shim did.
- **Crash log:** `[Debug] CrashLog=1` (on by default) writes the fault address, registers and call addresses of a crash to `gwg_shim.log` and a `gwg_crash.dmp` beside `game.exe`, even when `Log=0`; set it to 0 to turn it off.

### Building

On Windows with WSL (or any Linux) with `i686-w64-mingw32-gcc` installed:

```
sh shim_src/build.sh
```

The output is `release/dinput8.dll`. The Web Patcher carries a copy of that DLL, so after every rebuild run `python patcher/embed_dll.py`. Notes for developers are in `dev_notes/dev_notes.md`.

## Testing
Best result if the monitor is 120Hz or higher. It felt choppy at 60Hz

## Credits

- [IAmTheChuckster](https://github.com/IAmTheChuckster) — project, testing
- [Claude](https://claude.ai) (Anthropic) — reverse engineering and shim code

## AI Usage
Get a tissue

## Disclaimer

This repository contains a fan-made tool for research and technical analysis. The repository does not intentionally distribute the original game, its executable or its assets. Users must obtain their own copy of the original game. This project is unofficial and is not affiliated with, endorsed by, or authorized by the game's developer or publisher. All rights to the original game and its associated intellectual property remain with their respective rights holders. No license to third-party copyrighted material is granted by this repository.
