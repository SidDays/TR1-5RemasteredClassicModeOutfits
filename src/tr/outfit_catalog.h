#pragma once

#include "tr/level.h"

#include <string>

namespace cmo::tr {

struct OutfitResolution {
    std::string outfitId;       // Normalized ID, e.g. "tr2_swim"
    std::wstring donorFilePath; // Full path to donor .PHD/.TR2 file
    bool isCustomAsset = false; // True if loaded from CustomAssetsDir
    std::uint32_t donorBodySlotOverride = 0xFFFFFFFFu; // Optional override (e.g. slot 5 in LEVEL3A.PHD for tr1_bloody)
};

// Normalizes a Remastered outfit TRM filename (e.g. "OUTFIT_TR2_SWIM.TRM") or user string ("tr2_swim")
// into a canonical lowercase outfit ID (e.g. "tr2_swim").
std::string NormalizeOutfitId(const std::string& rawName);

// Resolves a donor classic level file for the requested outfit ID and target game version.
// Checks CustomAssetsDir first, then built-in game level files (when autoExtract is enabled).
// Returns false if no classic asset is available (caller should fall back to level default).
bool ResolveOutfitDonor(
    const std::wstring& gameDir,
    const std::wstring& customAssetsDir,
    bool autoExtractFromGameFiles,
    GameVersion targetGame,
    const std::string& outfitIdOrTrm,
    OutfitResolution& outResolution);

// Resolves a donor classic level file for the requested outfit ID across ANY game (TR1-TR5),
// enabling cross-game classic outfits in classic_dynamic mode.
// Optional extraGameDir allows TR4/TR5 to locate TR1-3 built-in donors (auto-detecting sibling
// "..\Tomb Raider I-III Remastered" when empty).
bool ResolveOutfitDonorAnyGame(
    const std::wstring& gameDir,
    const std::wstring& customAssetsDir,
    bool autoExtractFromGameFiles,
    GameVersion targetGame,
    const std::string& outfitIdOrTrm,
    OutfitResolution& outResolution,
    const std::wstring& extraGameDir = L"");

// Returns all available classic outfits (custom + built-in) for the specified game version,
// used to pre-splice outfits into a level for instant live mid-level swapping.
std::vector<OutfitResolution> GetAvailableOutfitsForGame(
    const std::wstring& gameDir,
    const std::wstring& customAssetsDir,
    bool autoExtractFromGameFiles,
    GameVersion targetGame);

} // namespace cmo::tr
