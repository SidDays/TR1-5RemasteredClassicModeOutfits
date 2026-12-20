#pragma once

#include <Windows.h>
#include <string>

namespace cmo::runtime {

struct ClassicDynamicOptions {
    std::wstring gameDir;
    std::wstring customAssetsDir;
    std::wstring tr123GameDir; // Optional TR1-3 install directory for cross-game donors in TR4/TR5
    bool autoExtractFromGameFiles = true;
    bool enableOutfitMenuInClassic = true;
    std::string forceOutfit;
};

// Attaches the dynamic on-demand Classic outfit loader to a loaded game DLL (tomb1/2/3.dll).
// Uses update-resilient AOBs to locate Classic texture pages, object_textures[], meshes[],
// objects[], and lara.mesh_ptrs[15], and hooks DrawLara on the render thread to swap a single
// Classic outfit on demand without pre-splicing or modifying .PHD/.TR2 level files.
void AttachClassicDynamicToGameDll(HMODULE gameDll, const char* dllLabel, const ClassicDynamicOptions& opts);

// Notifies the dynamic loader that a new classic level file was opened by the engine,
// ensuring per-level snapshots refresh even if the engine reuses the same heap address.
void NotifyClassicDynamicLevelLoaded();

// Optional notification when an OUTFIT_*.TRM file is opened (used for custom outfit names
// outside the built-in 1..14 IDs).
void NotifyClassicDynamicOutfitTrm(const std::string& outfitTrm);

// Attaches the dynamic on-demand Classic outfit loader to a TR4/TR5 game DLL (tomb4.dll / tomb5.dll).
void AttachClassicDynamicTr45ToGameDll(HMODULE gameDll, const char* dllLabel, const ClassicDynamicOptions& opts);

// Notifies the TR4/TR5 dynamic loader that a new .TR4 / .TRC level file was opened.
void NotifyClassicDynamicTr45LevelLoaded();

} // namespace cmo::runtime
