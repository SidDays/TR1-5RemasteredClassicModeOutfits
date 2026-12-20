#pragma once

#include <Windows.h>
#include <functional>
#include <string>

namespace cmo::hooks {

// Installs lightweight Win32 LoadLibrary and CreateFileW IAT hooks on tomb123.exe and tomb1/2/3.dll
// to detect game DLL loads, level reloads, and OUTFIT_*.TRM opens without modifying any files on disk.
bool InstallFileHooks(const std::wstring& gameDir);

// Invoked whenever a classic .PHD or .TR2 level file is opened (zero extra disk I/O).
using LevelOpenedCallback = std::function<void(const std::string& relativePath)>;
void SetLevelOpenedCallback(LevelOpenedCallback cb);

// Invoked whenever tomb123.exe opens an OUTFIT_*.TRM file.
using OutfitObservedCallback = std::function<void(const std::string& outfitTrmName)>;
void SetOutfitObservedCallback(OutfitObservedCallback cb);

// Invoked whenever tomb1.dll, tomb2.dll, or tomb3.dll is loaded (or already loaded).
using GameDllLoadedCallback = std::function<void(HMODULE mod, const std::string& dllName)>;
void SetGameDllLoadedCallback(GameDllLoadedCallback cb);

} // namespace cmo::hooks
