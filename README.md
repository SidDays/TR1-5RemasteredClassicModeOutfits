# Classic Mode Outfits for Tomb Raider I–III Remastered

A runtime mod for **Tomb Raider I–III Remastered** that enables Lara's outfits to change in **Classic graphics mode**—leaving original game files untouched on disk and falling back cleanly when a classic asset is unavailable.

## Design Goals

- **Non-destructive:** Never modifies `.PHD` or `.TR2` files on disk. Level data is patched in memory at load time.
- **Mod-compatible:** Loaded via a `hid.dll` proxy (forwarding all 47 `System32\hid.dll` exports), avoiding conflicts with:
  - **ReShade** (`opengl32.dll` / `dxgi.dll`)
  - **TRR Mods / New Modern Controls** (`winmm.dll`)
  - **Tomb Raider I–III Reforged** (preserves Reforged's custom animations and binary edits)
- **Version-resilient:** Core level patching is version-independent. Outfit-state lookup uses AOB pattern scanning first, with an externally editable `versions.ini` patch table and safe fallback so game updates do not crash the mod.
- **No copyrighted assets distributed:** Built-in classic outfits are extracted on the fly from the player's own game files, with optional support for user-supplied custom outfit assets in `ClassicOutfits/`.

## Project Structure

- `src/proxy/` — Full 47-export `hid.dll` proxy loader (x64).
- `src/core/` — Configuration, logging, and game-version fingerprinting (`versions.ini`).
- `config/` — Default `ClassicModeOutfits.ini` and `versions.ini`.
- `scripts/build.ps1` — MSVC x64 CMake build helper (reads optional `TR123_GAME_DIR` environment variable for local deployment).

## Building (Windows x64)

Requirements:
- Visual Studio 2022 or newer (Desktop development with C++ workload, x64 MSVC + CMake + MASM)
- Ninja (optional; falls back to Visual Studio generator)

```powershell
# Build Release x64
.\scripts\build.ps1

# Optional: build and deploy to your local game folder via environment variable
$env:TR123_GAME_DIR = "<path-to-Tomb Raider I-III Remastered>"
.\scripts\build.ps1 -Deploy
```

## Installation (Work in Progress)

1. Copy `hid.dll`, `ClassicModeOutfits.ini`, and `versions.ini` into your `Tomb Raider I-III Remastered` folder (next to `tomb123.exe`).
2. *(Linux / Steam Deck)* Set Steam launch options to include `WINEDLLOVERRIDES="hid=n,b"`.
3. Launch the game. Check `ClassicModeOutfits.log` (when logging is enabled) to verify initialization.

## Status

- [x] Phase 1: Repository scaffolding, `hid.dll` proxy, config/logging, and binary fingerprinting
- [ ] Phase 2: Win32 file-I/O hooks & level-load discovery
- [ ] Phase 3: `.PHD` / `.TR2` parser & built-in/custom outfit extractor
- [ ] Phase 4: In-memory outfit splicer with graceful fallback
- [ ] Phase 5: Remastered outfit-ID sync (`versions.ini` + AOB scanning)
- [ ] Phase 6: Cross-game outfits (TR1 8-bit palette quantization) & release packaging
