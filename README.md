# GigaWing Generations Arrange

**TeknoParrot are a bunch of scammers so don't support them!**<br>
A small `dinput8.dll` that lets **Giga Wing Generations** (the Taito Type X version) run on a normal Windows PC with a gamepad or keyboard. No TeknoParrot and no JVS hardware are needed, and the shim itself does not modify `game.exe`. An optional patcher page adds a mode choice to the title screen.<br>

This repository holds only source and notes. **No game data is included**; you use your own legally owned copy.

## Arrange Mode

- **Reflect Force cooldown:** after you launch the Reflect Force, the cooldown before it is ready again runs twice as fast. The charge-up (hold and release Shot) is unchanged.
- **Bullet cancel:** when you destroy an enemy, enemy bullets close to it turn into gold. Enemy bullets over a living enemy turn into gold too (so an enemy's own shots are cancelled as they leave it), and bullets close to any cancelled bullet turn into gold as well.
- **Extra lives:** you get an extra life every 50,000,000,000,000,000 points, up to 4 spare ships on the HUD; at 4 a new extra life is lost, so the count never goes past 4.
- **Enemy shots repeat:** every enemy shot is fired a second time half a second later, from the same enemy if it is still alive, so enemies shoot about twice as often. The second shot keeps the first one's aim, so it can miss you if you have moved.
- **Medal magnet:** medals and other pickups that come within about 150 pixels of your ship's pickup circle are pulled in toward it, slowly at the edge and faster as they get close, and the game collects them as usual.

## Using it

1. Copy `release/dinput8.dll` into the folder that contains your `game.exe`.
2. Run `game.exe`. On first run `gwg_shim.ini` and `gwg_shim.log` are created beside it. Edit the ini to change anything below.

### Optional: the patcher page (mode select on the title screen)

Open `index.html` in a browser, zip your game folder (the one with `game.exe`) and drop the zip on the page. It checks that `game.exe` is Ver.2.02J, patches a copy of it in your browser and hands back a zip with the patched `game.exe` and `dinput8.dll`. Unzip that over your game folder. After a coin, the title then offers **ORIGINAL ARCADE** (the game as it is) and **ARRANGE MODE** (a work in progress; so far the Reflect Force cool down after launching is twice as fast). Nothing is uploaded, and the page holds no game data. Keep your original `game.exe`.
### What it does

- **Controls:** the game's arcade I/O board is emulated, so coins, start and the buttons work. XInput pads (player 1 and 2), generic USB pads and the keyboard are supported. Buttons are remapped in the ini.
  - Pad: A shot, B bomb, X rapid fire, Start, Back = coin, d-pad or left stick to move.
  - Keyboard: arrows, Z shot, X bomb, C rapid fire, 1 start, 5 coin, F1 service, F2 test.
  - Rapid fire taps Shot at `AutofireRate` shots a second; a held Shot or Bomb always wins over it.
- **Saves:** the game's `d:\YOKUSHIN.*` files (config, ranking, coin log) are kept in a `save` folder next to `game.exe`.
- **Display:** windowed mode (`Windowed`, `WindowScale`), a choice of monitor (`Monitor`), and a fix so Windows 10 and 11 no longer hide the 16-bit mode the game asks for.
- **Rotation:** `Rotation=90` stands the game's sideways (vertical-shooter) picture upright on a normal landscape screen; `270` and `180` are the other turns.
- **Scanlines:** `Scanlines=1`, with `ScanlineStrength`, `ScanlineSpacing`, `ScanlineThickness` and `ScanlineDirection`.
- **Input lag:** `BackBuffers` and `SyncFrames` (both on by default) limit how far the video path can queue frames; set `SyncFrames=0` if it stutters.
- **English test menu:** `English=1` shows the test and service menu in English.
- **Log file:** `[Debug] Log=0` (the default) creates no `gwg_shim.log`; set it to 1 to write the log (a real crash still writes the log and the dump either way).
- **Crash log:** `[Debug] CrashLog=1` (on by default) writes the fault address, registers and call addresses of a crash to `gwg_shim.log` and a `gwg_crash.dmp` beside `game.exe`; set it to 0 to turn it off.

The input-lag options are new; they felt better in testing but have not been measured. If something misbehaves, `gwg_shim.log` says what the shim did.

### Building

On Windows with WSL (or any Linux) with `i686-w64-mingw32-gcc` installed:

```
sh shim_src/build.sh
```

The output is `release/dinput8.dll`. The patcher page carries a copy of that DLL, so after every rebuild run `python patcher/embed_dll.py`. Notes for developers are in `dev_notes/dev_notes.md`.

## About

Why did I make this? Because it's fun and for my own personal research to see the capabilities of Claude.<br>
While Claude was used I put effort in making sure there are balanced gameplay.<br>
I did all the testing and planning.

## Credits

- [IAmTheChuckster](https://github.com/IAmTheChuckster) — project, testing
- [Claude](https://claude.ai) (Anthropic) — reverse engineering and shim code

## Disclaimer

This repository contains a fan-made tool for research and technical analysis. The repository does not intentionally distribute the original game, its executable or its assets. Users must obtain their own copy of the original game. This project is unofficial and is not affiliated with, endorsed by, or authorized by the game's developer or publisher. All rights to the original game and its associated intellectual property remain with their respective rights holders. No license to third-party copyrighted material is granted by this repository.
