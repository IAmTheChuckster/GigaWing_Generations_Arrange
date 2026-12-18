# Giga Wing Generations 360

A gameplay patch for Giga Wing Generation for the Xbox 360.<br>
As a bonus I'm including a shim file in the release folder called dinput8.dll, copy it in the same directory as game.exe to run it on a PC, gwg_shim.ini will be created to let you do button mapping. <br>
This repository holds only source, tools and notes. **No ROM data is included**; you patch your own legally owned dump.

## About

Why did I make this? Because it's fun and for my own personal research to see the capabilities of Claude.<br>
While Claude was used I put effort in making sure there are balanced gameplay.<br>
I did all the testing and planning.

## Change Notes

- Initial template: web patcher (`index.html`) and an empty `patch.py` placeholder for the future CLI patcher
- All game-specific values are placeholders (`[game]`, `[romset]`, etc.) — replace them to start a new project
- The new-project checklist is in `dev_notes/dev_notes.md`; build history is in the commit log

## Patching the game

### Web Patcher

Open the **[Web Patcher](https://iamthechuckster.github.io/[game]/)** (`index.html`) and drop in your `rom.zip`. It checks the file names and CRCs, builds the patched files automatically, and lets you download just the patched files or a complete `rom.zip` romset. Everything runs in your browser; nothing is uploaded.

### With Python

Run `patch.py` for command-line patching. **This file is currently an empty placeholder** — it is intended to produce the same filenames and CRCs as the web patcher, but is not implemented yet. The web patcher above is the working path.

## Testing

This template was tested with Xenia and a modded Xbox 360<br>

## Credits

- [IAmTheChuckster](https://github.com/IAmTheChuckster) — project, testing
- [Claude](https://claude.ai) (Anthropic) — reverse engineering and web patcher code

### External files and tools

- [PL_MPEG](https://github.com/phoboslab/pl_mpeg) by Dominic Szablewski — MPEG-1 video, MP2 audio and MPEG-PS decoder for the Xbox 360 build's intro and ending movies. MIT licence. Included unchanged as `360_src/engine/pl_mpeg.h`.
- [xsdk](https://github.com/IAmTheChuckster/xsdk) by Mena — the Xbox 360 homebrew SDK the 360 engine is built with and linked against (not included in this repository). MIT licence. The built engine contains code from libxenon (free60.org) and Xenia, both 3-clause BSD, so a distributed 360 build must carry xsdk's `THIRD_PARTY_NOTICES.md`.
- [Xenia](https://xenia.jp) — the emulator used to test the 360 build (not included).

## Disclaimer

This repository contains a fan-made patch for research and technical analysis. The repository does not intentionally distribute the original game ROM, executable, or game assets. Users must obtain their own copy of the original game. This project is unofficial and is not affiliated with, endorsed by, or authorized by **[GAME DEVELOPER/PUBLISHER]**. All rights to the original game and its associated intellectual property remain with their respective rights holders. No license to third-party copyrighted material is granted by this repository.
