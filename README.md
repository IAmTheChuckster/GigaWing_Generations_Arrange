# Arcade Rom Template

A gameplay patch template for arcade games.<br>
This repository holds only source, tools and notes. **No ROM data is included**; you patch your own legally owned dump.

## About

Why did I make this? Because it's fun and for my own personal research to see the capabilities of Claude.<br>
While Claude was used I put effort in making sure there are balanced gameplay.<br>
I did all the testing and planning.

## Change Notes

- Initial template: web patcher (`index.html`), MiSTer core definition (`mister/`), and an empty `patch.py` placeholder for the future CLI patcher
- All game-specific values are placeholders (`[game]`, `[romset]`, etc.) — replace them to start a new project
- The new-project checklist is in `dev_notes/dev_notes.md`; build history is in the commit log

## Patching the game

### Web Patcher

Open the **[Web Patcher](https://iamthechuckster.github.io/[game]/)** (`index.html`) and drop in your `rom.zip`. It checks the file names and CRCs, builds the patched files automatically, and lets you download just the patched files or a complete `rom.zip` romset. Everything runs in your browser; nothing is uploaded.

### With Python

Run `patch.py` for command-line patching. **This file is currently an empty placeholder** — it is intended to produce the same filenames and CRCs as the web patcher, but is not implemented yet. The web patcher above is the working path.

## Testing

This template was tested with MAME 0.289 and Mister FPGA<br>
It may even work on a PCB but do so on your own risk.

## Credits

- [IAmTheChuckster](https://github.com/IAmTheChuckster) — project, testing
- [Claude](https://claude.ai) (Anthropic) — reverse engineering and web patcher code
- **[FPGA Core Developer]** — core used for testing (replace with actual developer)

## Disclaimer

This repository contains a fan-made patch for research and technical analysis. The repository does not intentionally distribute the original game ROM, executable, or game assets. Users must obtain their own copy of the original game. This project is unofficial and is not affiliated with, endorsed by, or authorized by **[GAME DEVELOPER/PUBLISHER]**. All rights to the original game and its associated intellectual property remain with their respective rights holders. No license to third-party copyrighted material is granted by this repository.
