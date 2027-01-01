#pragma once

#include <Windows.h>
#include <functional>
#include <string>

namespace cmo::hooks {

// Installs lightweight Win32 LoadLibrary/CreateFileW IAT hooks on the host exe and tomb1..5.dll,
// plus ntdll LdrRegisterDllNotification + a lightweight fallback watcher so game DLL loads are
// always detected even when overlays (e.g. Epic Online Services) rewrite the host IAT.
bool InstallFileHooks(const std::wstring& gameDir);

// Signals the background watcher thread to stop and unregisters loader notifications when safe.
void ShutdownFileHooks(bool processTerminating);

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
