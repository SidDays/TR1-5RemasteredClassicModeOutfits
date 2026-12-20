#pragma once

#include <Windows.h>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace cmo::hooks {

// Optional callback invoked when a .PHD or .TR2 level file is opened for reading.
// Receives the sanitized relative path (e.g. "1\\DATA\\LEVEL1.PHD") and raw file bytes.
// Return true and populate outPatchedBuffer to serve a modified in-memory buffer to the game.
using LevelInterceptCallback = std::function<bool(
    const std::string& relativePath,
    const std::vector<std::uint8_t>& originalBytes,
    std::vector<std::uint8_t>& outPatchedBuffer)>;

// Installs Win32 file-I/O and LoadLibrary IAT hooks on tomb123.exe (and any loaded tomb1/2/3.dll).
bool InstallFileHooks(const std::wstring& gameDir);

// Registers a callback for in-memory level buffer interception (used in classic_splice mode).
void SetLevelInterceptCallback(LevelInterceptCallback cb);

// Registers a lightweight notification invoked whenever a classic .PHD/.TR2 level file is opened (zero disk I/O).
using LevelOpenedCallback = std::function<void(const std::string& relativePath)>;
void SetLevelOpenedCallback(LevelOpenedCallback cb);

// Registers a callback invoked immediately whenever tomb123.exe opens an OUTFIT_*.TRM file.
using OutfitObservedCallback = std::function<void(const std::string& outfitTrmName)>;
void SetOutfitObservedCallback(OutfitObservedCallback cb);

// Registers a callback invoked whenever tomb1.dll, tomb2.dll, or tomb3.dll is loaded (or already loaded).
using GameDllLoadedCallback = std::function<void(HMODULE mod, const std::string& dllName)>;
void SetGameDllLoadedCallback(GameDllLoadedCallback cb);

// Returns the last observed Remastered outfit TRM filename (e.g. "OUTFIT_TR2_SWIM.TRM"), if any.
std::string GetLastObservedOutfitTrm();

} // namespace cmo::hooks
