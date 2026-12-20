# Classic Mode Outfits for Tomb Raider I–V Remastered

A unified runtime mod for **Tomb Raider I–III Remastered** (`tomb123.exe`) and **Tomb Raider IV–VI Remastered** (`tomb456.exe` — TR4 & TR5) that lets you swap Lara's **authentic 1996–2000 Classic low-poly outfits** live in **Classic graphics mode** across **TR1, TR2 (+ Golden Mask), TR3, TR4, and TR5**—from both the in-game **Pause Menu** and **Photo Mode**—with native Classic lighting, cross-game support, and automatic fallback.

> Looking to use the **Remastered HD `.TRM` outfits** inside Classic mode for TR1–3 instead? See the companion standalone mod [**RemasteredLaraInClassic**](https://github.com/SidDays/TR123RemasteredLaraInClassic)!

---

## Features

- **Single unified `hid.dll` for TR1–5:** Works in both **Tomb Raider I–III Remastered** (`tomb1.dll`, `tomb2.dll`, `tomb3.dll`) and **Tomb Raider IV–VI Remastered** (`tomb4.dll`, `tomb5.dll`).
- **Live in-level swapping:** Change outfits anytime in the Pause Menu or Photo Mode without reloading the level.
- **22 official Classic outfits built in:** Automatically extracted on the fly from your own game files—no copyrighted assets redistributed:
  - **TR1:** Classic (`tr1_classic`), Training 1 (`tr1_gym`), Bloody Classic (`tr1_bloody`)
  - **TR2 (+ Golden Mask):** Classic 2 (`tr2_classic`), Training 2 (`tr2_gym`), Bathrobe (`tr2_home`), Wetsuit (`tr2_swim`), Bomber Jacket (`tr2_tibet`), Vegas (`tr2_vegas`)
  - **TR3:** Classic 3 (`tr3_classic`), Training 3 (`tr3_gym`), Nevada (`tr3_nevada`), South Pacific (`tr3_coast`), Catsuit (`tr3_catsuit`), Antarctica (`tr3_antarc`)
  - **TR4 & TR5:** Classic (`classic`), Young Lara (`young`), Young Lara w/ Backpack (`young_backpack`), Camouflage (`russia`), Deepsea Dive Suit (`subsuit`), Catsuit 1 (`vci`, with Catsuit 2 `vci_fmv` fallback), X-Ray Lara (`xray`, with all 15 skeleton limbs locked)
- **Cross-game outfits:**
  - **TR1 ↔ TR2 ↔ TR3:** Wear any TR1, TR2, or TR3 Classic outfit in any of the three games, with 16-bit texture atlas packing, TR1 8-bit palette matching, cross-game braids, and TR1 back-holstered shotgun compositing.
  - **TR1–3 → TR4 & TR5:** Automatically detects a sibling `Tomb Raider I-III Remastered` install (or configure `TR123GameDir` in `ClassicModeOutfits.ini`) so all 14 TR1–3 Classic outfits also work inside TR4 and TR5 (**22/24** outfits supported in TR4/TR5!).
- **Authentic Classic lighting & hair physics:**
  - Native Classic room lighting, dynamic shadows, flares, torches, muzzle flash, and colored lights.
  - **TR4 & TR5 outfit-driven braids:** Young Lara outfits always display 2 pigtails, adult outfits display 1 braid (with accurate donor-specific hair-root stitching for Camouflage beanie, adult heads, and TR2/TR3 buns), and bun-haired TR1 outfits, Subsuit, and X-Ray hide the braid—regardless of source level.
- **Selective menu un-greying:** Supported Classic outfits appear white in both the Pause Menu and Photo Mode across TR1–5; unsupported Remastered-only outfits remain greyed out and cleanly fall back to the level's default Classic outfit.
- **Custom Classic outfits:** Drop custom `.PHD`, `.TR2`, `.TR4`, or `.TRC` donor level files into `ClassicOutfits/` (named by outfit key, e.g. `ClassicOutfits/tr1_classic.phd` or `ClassicOutfits/classic_fmv.tr4`) to override built-in outfits or supply custom Classic models for bonus slots.
- **Non-destructive & mod-compatible:** Never modifies game files on disk. Loads via a full 47-export `hid.dll` proxy, avoiding conflicts with:
  - **ReShade** (`opengl32.dll` / `dxgi.dll`)
  - **TRR Mods / New Modern Controls** (`winmm.dll`)
  - **Tomb Raider I–III Reforged**
- **Update-resilient:** Uses AOB pattern scanning inside `tomb1.dll`–`tomb5.dll` with safe fallbacks rather than hardcoded binary offsets.

---

## Installation

1. Download the release archive (`ClassicModeOutfits-v2.0.0.zip`).
2. Copy `hid.dll` and `ClassicModeOutfits.ini` into your **Tomb Raider I–III Remastered** folder (next to `tomb123.exe`) and/or your **Tomb Raider IV–VI Remastered** folder (next to `tomb456.exe`).
3. *(Optional, for TR1–3 outfits inside TR4 & TR5)* If your TR I–III Remastered folder is not in the same parent folder as TR IV–VI Remastered, set `TR123GameDir` in `ClassicModeOutfits.ini`.
4. *(Linux / Steam Deck)* Set your Steam launch options to:
   ```
   WINEDLLOVERRIDES="hid=n,b" %command%
   ```
5. Launch the game, switch to Classic graphics mode, and change outfits via the Pause Menu (**Options → Outfit**) or **Photo Mode**.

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
| `[Outfits]` | `AutoExtractFromGameFiles` | `1` | Automatically extracts the official Classic outfits from your own game files. |
| `[Outfits]` | `CustomAssetsDir` | `ClassicOutfits` | Optional folder (relative to game directory) for custom `.PHD`/`.TR2`/`.TR4`/`.TRC` donor files. |
| `[Outfits]` | `TR123GameDir` | *(empty)* | Optional path to your Tomb Raider I–III Remastered folder for TR1–3 outfits in TR4/TR5. Auto-detects a sibling `Tomb Raider I-III Remastered` folder when blank. |
| `[Outfits]` | `ForceOutfit` | *(empty)* | Optional manual override (e.g. `tr3_catsuit`, `russia`, `xray`, `tr1_bloody`). Leave blank to follow the in-game menu. |

---

## Known Limitations

- **TR6 (The Angel of Darkness):** Not applicable; TR4 & TR5 are supported in Tomb Raider IV–VI Remastered.
- **Photo Mode Weapon swaps (TR4/TR5):** Vanilla Classic mode only swaps Remastered `.TRM` weapon models in Photo Mode.
- **Photo Mode Pose/Face changes (TR1–3):** Changing Lara's Pose or Face in Photo Mode while wearing certain swapped outfits in TR1–3 can occasionally glitch textures or temporarily hide limbs; cycling the Outfit selector once in Photo Mode immediately restores it.
- **Unsupported Remastered-only outfits:** Outfits that have no Classic counterpart (such as FMV / AOD / DLC bonus outfits) remain greyed out and fall back to the level's default Classic outfit unless you provide a custom donor in `ClassicOutfits/`.

---

## Building from Source (Windows x64)

Requirements:
- Visual Studio 2022 or newer (Desktop development with C++, x64 MSVC, CMake, MASM)
- Ninja (optional; automatically falls back to Visual Studio generator)

```powershell
# Build Release x64
.\scripts\build.ps1

# Build and create a distributable zip under dist\ClassicModeOutfits-v2.0.0.zip
.\scripts\package.ps1

# Optional: build and deploy to your local game folder via environment variable
$env:TR123_GAME_DIR = "<path-to-Tomb Raider I-III Remastered>"
.\scripts\build.ps1 -Deploy
```

### Project Structure

- `src/proxy/` — Full 47-export x64 `hid.dll` proxy loader.
- `src/core/` — Configuration (`ClassicModeOutfits.ini`), logging, and host PE fingerprinting.
- `src/hooks/` — Lightweight IAT hooks (`CreateFileW`, `LoadLibrary*`) for level/outfit observation.
- `src/tr/` — `.PHD` / `.TR2` / `.TR4` / `.TRC` level parser and built-in/custom Classic outfit catalog.
- `src/runtime/` — Dynamic on-demand Classic outfit engines for TR1–3 (`classic_dynamic.cpp`) and TR4–5 (`classic_dynamic_tr45.cpp`), multi-page texture atlas packers, cross-game hair/holster/weapon handling, and selective menu un-greying.
- `src/tools/` — `cmo_tool.exe` CLI utility for verifying `.PHD`/`.TR2`/`.TR4`/`.TRC` level parsing.
- `config/` — Default `ClassicModeOutfits.ini`.
- `scripts/` — Build (`build.ps1`) and release packaging (`package.ps1`) scripts.
