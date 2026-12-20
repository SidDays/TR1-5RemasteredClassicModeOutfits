# Classic Mode Outfits for Tomb Raider I–III Remastered

A runtime mod for **Tomb Raider I–III Remastered** that lets you swap Lara's **authentic 1996–1998 Classic low-poly outfits** live in **Classic graphics mode** across **TR1, TR2 (+ Golden Mask), and TR3**—from both the in-game **Pause Menu** and **Photo Mode**—with native Classic lighting, cross-game support, and automatic fallback.

> Looking to use the **Remastered HD `.TRM` outfits** inside Classic mode instead? See the companion standalone mod [**RemasteredLaraInClassic**](https://github.com/SidDays/TR123RemasteredLaraInClassic)!

---

## Features

- **Live in-level swapping:** Change outfits anytime in the Pause Menu or Photo Mode without reloading the level.
- **All 15 official Classic outfits built in:** Automatically extracted on the fly from your own game files—no copyrighted assets redistributed:
  - **TR1:** Classic (`tr1_classic`), Training 1 (`tr1_gym`), Bloody Classic (`tr1_bloody`)
  - **TR2 (+ Golden Mask):** Classic 2 (`tr2_classic`), Training 2 (`tr2_gym`), Bathrobe (`tr2_home`), Wetsuit (`tr2_swim`), Bomber Jacket (`tr2_tibet`), Vegas (`tr2_vegas`)
  - **TR3:** Classic 3 (`tr3_classic`), Training 3 (`tr3_gym`), Nevada (`tr3_nevada`), South Pacific (`tr3_coast`), Catsuit (`tr3_catsuit`), Antarctica (`tr3_antarc`)
- **Cross-game outfits (TR1 ↔ TR2 ↔ TR3):** Wear any TR1, TR2, or TR3 Classic outfit in any of the three games:
  - Automatic 16-bit texture atlas packing & TR1 8-bit palette matching.
  - Native Classic lighting (room lighting, dynamic shadows, flares, torches, muzzle flash, TR3 colored RGB lights).
  - Cross-game braids: hides the TR2/TR3 braid on bun-haired TR1 outfits, and displays a physics-driven Classic braid in TR1 when wearing TR2/TR3 outfits.
  - TR1 back-holstered shotgun compositing when wearing TR2/TR3 outfits in TR1.
- **Selective menu un-greying:** Supported Classic outfits appear selectable and white in both the Pause Menu and Photo Mode; unsupported outfits (e.g. Remastered-only bonus outfits) remain greyed out and cleanly fall back to the level's default Classic outfit.
- **Custom Classic outfits:** Drop custom `.PHD` or `.TR2` donor level files into `ClassicOutfits/` (named by outfit key, e.g. `ClassicOutfits/tr1_classic.phd` or `ClassicOutfits/trx_greek_1.tr2`) to override built-in outfits or supply custom Classic models for bonus slots.
- **Non-destructive & mod-compatible:** Never modifies game files on disk. Loads via a full 47-export `hid.dll` proxy, avoiding conflicts with:
  - **ReShade** (`opengl32.dll` / `dxgi.dll`)
  - **TRR Mods / New Modern Controls** (`winmm.dll`)
  - **Tomb Raider I–III Reforged**
- **Update-resilient:** Uses AOB pattern scanning inside `tomb1.dll`, `tomb2.dll`, and `tomb3.dll` with safe fallbacks rather than hardcoded binary offsets.

---

## Installation

1. Download the release archive (`ClassicModeOutfits.zip`).
2. Copy `hid.dll` and `ClassicModeOutfits.ini` into your **Tomb Raider I–III Remastered** installation folder (next to `tomb123.exe`).
3. *(Linux / Steam Deck)* Set your Steam launch options to:
   ```
   WINEDLLOVERRIDES="hid=n,b" %command%
   ```
4. Launch the game, switch to Classic graphics mode, and change outfits via the Pause Menu (**Options → Outfit**) or **Photo Mode**.

### Uninstall

Delete `hid.dll`, `ClassicModeOutfits.ini`, and (optionally) `ClassicModeOutfits.log` from your game folder.

---

## Configuration (`ClassicModeOutfits.ini`)

| Section | Key | Default | Description |
| --- | --- | --- | --- |
| `[General]` | `Enabled` | `1` | Master switch (`0` runs as a pure `hid.dll` pass-through proxy). |
| `[General]` | `EnableOutfitMenuInClassic` | `1` | Un-greys supported Classic outfits in the Pause Menu and Photo Mode. |
| `[General]` | `EnableLogging` | `1` | Writes diagnostic logs to `ClassicModeOutfits.log`. |
| `[General]` | `LogLevel` | `1` | `0` = Errors, `1` = Info, `2` = Debug. |
| `[Outfits]` | `AutoExtractFromGameFiles` | `1` | Automatically extracts the 15 official Classic outfits from your own game files. |
| `[Outfits]` | `CustomAssetsDir` | `ClassicOutfits` | Optional folder (relative to game directory) for custom `.PHD`/`.TR2` donor files. |
| `[Outfits]` | `ForceOutfit` | *(empty)* | Optional manual override (e.g. `tr3_catsuit`, `tr1_bloody`, `tr2_vegas`). Leave blank to follow the in-game menu. |

---

## Known Limitations

- **Photo Mode Pose/Face changes:** Changing Lara's Pose or Face in Photo Mode while wearing certain swapped outfits can occasionally glitch textures or temporarily hide limbs; cycling the Outfit selector once in Photo Mode immediately restores it.
- **Unsupported Remastered-only outfits:** Outfits that have no 1996–1998 Classic counterpart (such as FMV / AOD / DLC bonus outfits) remain greyed out and fall back to the level's default Classic outfit unless you provide a custom `.PHD`/`.TR2` donor in `ClassicOutfits/`.

---

## Building from Source (Windows x64)

Requirements:
- Visual Studio 2022 or newer (Desktop development with C++, x64 MSVC, CMake, MASM)
- Ninja (optional; automatically falls back to Visual Studio generator)

```powershell
# Build Release x64
.\scripts\build.ps1

# Build and create a distributable zip under dist\ClassicModeOutfits.zip
.\scripts\package.ps1

# Optional: build and deploy to your local game folder via environment variable
$env:TR123_GAME_DIR = "<path-to-Tomb Raider I-III Remastered>"
.\scripts\build.ps1 -Deploy
```

### Project Structure

- `src/proxy/` — Full 47-export x64 `hid.dll` proxy loader.
- `src/core/` — Configuration (`ClassicModeOutfits.ini`), logging, and host PE fingerprinting.
- `src/hooks/` — Lightweight IAT hooks (`CreateFileW`, `LoadLibrary*`) for level/outfit observation.
- `src/tr/` — `.PHD` / `.TR2` level parser and built-in/custom Classic outfit catalog.
- `src/runtime/` — Dynamic on-demand single-outfit loader, multi-page 16-bit texture atlas packer, cross-game weapon/braid/shotgun compositor, and selective menu un-grey patches.
- `src/tools/` — `cmo_tool.exe` CLI utility for verifying `.PHD`/`.TR2` level parsing.
- `config/` — Default `ClassicModeOutfits.ini`.
- `scripts/` — Build (`build.ps1`) and release packaging (`package.ps1`) scripts.
