# developer notes — [game]

Everything needed to rebuild this project, understand why it is built this way, and keep it updated. Add to this file whenever a patch, tool or finding changes (see [Keeping these notes updated](#keeping-these-notes-updated)).

## Current State (Build 0)

**Build 0 = Template State.** On GitHub the repository is a generic template with placeholder values (`[game]`, `[romset]`, etc.). `index.html` and `mister/example.mra` do not match each other and describe no real project.

**Provenance:** the template's architecture was distilled from a working CAVE `cv1k` implementation, which proved out the hard parts — program ROM interleaving, EEPROM patching, checksum fill, and MRA embedding.

### File Locations & Responsibilities

| File | Location | Role |
|------|----------|------|
| `index.html` | `[repo]\index.html` | **Primary patcher (web)** — browser-based UI + patching logic. Starts as a reference copy from another project. |
| `patch.py` | `[repo]\patch.py` | **Python CLI patcher** — **required for every project**, from Build 1. Implemented in `src/patch.py` and deployed to repo root. Must mirror `index.html` exactly (same constants, patch table, interleave/checksum logic) and produce an output ZIP with the same filenames and CRCs; any divergence is a bug. The ZIPs themselves do not need to be identical. Supports `--write-web` to regenerate `index.html`'s CONFIGURATION block from the `.mra` and patch data. Ships as an empty file. |
| `mister/[game].mra` | `[repo]\mister\` | **MiSTer core definition** — the real file is placed here before the project starts (see [MRA as Source of Truth](#mra-as-source-of-truth)). `example.mra` is only there for GitHub; do not use it as a source for the game. |
| `dev_notes/dev_notes.md` | `[repo]\dev_notes\` | **These notes.** |
| `src/` | `[repo]\src\` | **Patch scripts you create** (CLI patcher, helpers, patch generators). Tracked in git. Not for ROM files. |
| `roms/` | `[repo]\roms\` | **Source romset.** Git-ignored. |
| `.claude/` | `[repo]\.claude\` | Claude temp/work files. Git-ignored. |
| `work/` | `[repo]\work\` | Your scratch folder. Git-ignored. |

## Starting a New Project

Start with the game's real `.mra` in `[repo]\mister\` and a reference web patcher from another project as `index.html`. Every game-specific value in that patcher belongs to the other game until you replace it, so work through this whole list. The constants named below live in the CONFIGURATION section at the top of `<script id="core">`.

1. **Check the `.mra`** — confirm the real core definition is in place and read the game name, ROM list, CRCs and `<rom zip="...">` from it. Also review the reference patcher's logic (interleave, footer, checksums, EEPROM handling), not just its constants, since it was written for a different game.
2. **Set the identity constants** — `GAME_NAME`, `GAME_SHORT`, `ROMSET_NAME`, `PATCHED_ZIP_NAME` (must equal the `.mra` `<rom zip="...">` value), `MRA_NAME` (must equal the `.mra` filename).
3. **Set `BUILD = 1`** — the template ships at `0`.
4. **Fill `FILES`** — name, size and CRC32 for each file in the original romset.
5. **Fill `PATCHED`** — the files that get patched, and `OUT_NAMES` — their renamed output names.
6. **Fill `PATCHES`** — byte-level patches as `[address, old hex, new hex, description]`. Add `FOOTER` and `CHECKSUM_FILL` if the game needs them.
7. **Set `MRA_TEMPLATE`** — a direct copy of the `.mra` file content.
8. **Implement `patch.py`** — see the file table above.
9. **Update the `.mra` `<name>`** — date and build number (see [MRA Date Field](#mra-date-field)).
10. **Add the source romset** to `[repo]\roms\` and run [Testing](#testing).
11. **Update `README.md`** — project details (game, patch description, MAME version tested), and replace the template bullets in Change Notes with a **Build 1** entry.
12. **Update this file's** current-state sections.

## Patcher Notes

- **File matching is by CRC32 + size, not by name.** The `.mra`'s part names generally differ from the source romset's file names — for example, a `cv1k` `.mra` may name its parts `cv01-u34fever.bin` while the MAME source ships `cv01-u34.bin`. `index.html`'s `pickEntries()` already falls back to a CRC match for exactly this case; `patch.py` must match that behaviour.
- **Names inside the output ZIP come from the `.mra`**, not from the source romset. That is what makes MiSTer able to find the parts. In the current design this is the `OUT_NAMES` map (source name → `.mra` part name).

### Gotchas in the template `index.html`

A patcher copied from another project may differ; check these against the one in use.

1. **The footer patch always fires.** `applyPatches()` appends `footerPatch()` unconditionally. With `FOOTER = [0x000000, ""]` it throws `footer text too long`.
2. **The build path requires two program ROMs.** `build()` throws `Need two program ROMs to patch` unless `PATCHED` has at least two entries.
3. **The interleave code is game-specific.** `applyPatches()` hardcodes a two-file even/odd interleave, while a `cv1k` `.mra` such as `example.mra` declares `<interleave output="16">`.
4. **`mraText()` cannot rewrite a part name that already carries the output name.** It builds its regex from the *source* name — `<part name="cv01-u34(?:patched)?\.bin"`. A `.mra` that already holds the output names is not matched, so its CRC is not refreshed and a stale value ships silently.

## Testing

Run this on every project once `index.html` and `patch.py` are updated for the game.

**Phase 1: source ROM (before any patching)**

1. **Place the source romset** (`<romset>.zip`) in `[repo]\roms\`.
2. **Copy it** to `\\wsl$\Ubuntu-24.04\home\mame_dev\mame\roms\`.
3. **Run headless MAME** as `mame_dev`, using a build suited to the target hardware (PowerShell equivalent available):
   ```bash
   wsl -d Ubuntu-24.04 -u mame_dev /home/mame_dev/mame/bin/<mame_binary> <romset_name> -rompath /home/mame_dev/mame/roms -skip_gameinfo -str 10 -video none -sound none
   ```
4. **Confirm it boots and runs** — this proves the romset and MAME setup are good.

**Phase 2: patched ROM**

5. **Open `index.html`** in a browser, load the romset, check all files pass CRC/SHA-1, and download the complete romset.
6. **Run `python patch.py`** on the same source; its output ZIP must hold the same filenames and CRCs as the web patcher's.
7. **Rename for MAME** — see [Output Naming](#output-naming--build-number).
8. **Copy the renamed ZIP** to the WSL MAME roms folder and run it with the MAME setname, not the `.mra` `<setname>`.
9. **Compare to the `.mra`** — CRCs, ROM names and interleave structure match, and the gameplay patches work.
10. **Regression test** — compare source and patched behaviour (scores, mechanics, etc.), and check that MiSTer loads the `.mra` against the output ZIP.

## Patch Update Workflow

When a new patch or patcher change is made:

1. **Update `index.html`** — `FILES`, `PATCHES`, `PATCHED`, `OUT_NAMES`, `MRA_TEMPLATE`, `BUILD`, `FOOTER`, `CHECKSUM_FILL`
2. **Update `patch.py`** — apply identical changes
3. **Update `mister/[game].mra`** — keep in sync with `MRA_TEMPLATE` (CRCs, `<name>` date/build)
4. **Increment `BUILD`** — both patchers get the new build number
5. **Verify** — run [Testing](#testing)
6. **Commit** — see [Commit discipline](#commit-discipline)
7. **Update `README.md` Change Notes** — add a Build entry
8. **Update this file's** current-state sections

## Output Naming & Build Number

- **Output ZIP:** named **exactly** from the `.mra` `<rom zip="...">` attribute (e.g. `dfeveronfever.zip`), with no suffixes, prefixes or build numbers. `PATCHED_ZIP_NAME` must match it, or MiSTer will not pick up the file.
- **Internal ROM names:** renamed to match the `.mra` `<part name="...">` entries (e.g. `cv01-u34.bin` → `cv01-u34fever.bin`).
- **Compression:** Deflate. The browser's default level, as used by the template's `zipItems()`, is acceptable; it does not need to be maximum or match the source ZIP.
- **MAME renaming:** MAME expects the original romset ZIP name and internal file names. Before testing in MAME, rename the output ZIP back to the MAME romset name, and its internal files too (e.g. `cv01-u34fever.bin` → `cv01-u34.bin`).
- **Output MRA:** `[game].mra`, updated each build.
- **`BUILD` constant:** starts at `0` (template) and goes up by 1 each patcher update. Used only in the MRA `<name>` field and patcher UI.

## Rules

### Path Conventions (Repo-Relative Paths Only)

**All temporary and work folders live inside the repo, and repo files are referred to with repo-relative paths.** `[repo]` means the root of this repository, wherever it lives on the current machine; it is not a literal folder name.

| Rule | Correct | Wrong |
|------|---------|-------|
| Write temp/work output inside the repo | `[repo]\work\` | `d:\repo name\work\` |
| Reference a repo file in notes, docs, code or prompts | `[repo]\index.html` | `D:\GitHub\Arcade_Template\index.html` |
| Reference a repo folder | `[repo]\mister\` | `C:\Users\<you>\...\mister\` |

- **Reason:** the template is cloned into different folders on different machines, and a hardcoded path breaks it.
- **Temp/work files** go under `[repo]\.claude\` or `[repo]\work\` and are never committed.
- **In code,** resolve paths relative to the script's own location (e.g. `Path(__file__).parent / "roms"`), never the current working directory.
- **Exception:** external toolchain paths, such as the WSL MAME install, stay as written.

### MRA Date Field

All projects use the **current system date**, updated on every build. The **date format is decided during the project**; once chosen, use it consistently (e.g. `[game] (<date> Build N)`). If the patcher reads the date back from the `<name>` (the template's `mraDate()` expects `YY/MM/DD`), update that code to match.

### CRC Synchronization

When patchers produce files with new CRCs, update the `.mra` `<part>` entries to the same values. They describe the post-patch ROM files.

### MRA as Source of Truth

The `.mra` is the authoritative source for:

- Game name, manufacturer, year, category, rotation, MAME version
- Button mappings, DIP switch definitions
- ROM interleave structure, memory maps, part names and CRCs
- NVRAM/high-score configuration
- Output ZIP filename

Take patcher constants (`PATCHED_ZIP_NAME`, `MRA_NAME`, `MRA_TEMPLATE`) from the `.mra`; don't invent them separately.

## Keeping These Notes Updated

| Source | Holds | Audience |
|------|-------|----------|
| `README.md` → **Change Notes** | Concise changelog | Someone browsing the repo on GitHub |
| Commit history (`git log`) | Engineering record: what changed, why, gotchas | Someone taking over, or you returning months later |
| This file | The project *as it stands*: structure, paths, workflow, findings | Anyone working on it today |

Don't duplicate content between them.

**Ignore the template's own commits.** Commits made to the Arcade Template repo are not part of any game project's history; don't read them as build records. A project's history starts with its own first commit.

**README Change Notes entry format:**

```
### Build <N> — <date>

- What changed
- Why it changed
```

### Commit discipline

- **One build = one logical commit** where practical. If a build needs several, name the build number in each.
- **Commit messages** state *what* changed in the subject and *why* in the body, including gotchas.
- **Never commit ROM data.** Only `roms/keep` is tracked, so the folder survives a clone.
