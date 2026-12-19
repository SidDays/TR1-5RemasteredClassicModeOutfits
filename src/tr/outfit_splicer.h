#pragma once

#include "tr/level.h"

#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace cmo::tr {

struct SpliceStats {
    std::uint32_t moveablesReplaced = 0;
    std::uint32_t meshesCopied = 0;
    std::uint32_t textilesAdded = 0;
    std::uint32_t objectTexturesAdded = 0;
};

struct PreloadedOutfit {
    std::string outfitId;
    // Maps Lara moveable objectId (0, 1, 2, ..., 315) -> startingMesh index in target.meshPointers
    std::unordered_map<std::uint32_t, std::uint16_t> slotStartingMesh;
};

struct PreloadManifest {
    GameVersion version = GameVersion::Unknown;
    std::vector<std::uint32_t> meshPointers;          // Final meshPointers table served to engine
    std::vector<Moveable> originalLaraMoveables;       // Lara moveables as served to engine
    std::vector<Moveable> sampleMoveables;             // First ~16 moveables in level (anchors for objects[] scan)
    std::unordered_map<std::string, PreloadedOutfit> outfits; // Includes "default" + every preloaded outfit
};

// Splices a single donor outfit into target (with UV sub-rect atlas packing).
bool SpliceOutfitFromLevel(
    const LevelFile& donor,
    LevelFile& target,
    SpliceStats& outStats,
    std::string& outError);

// Pre-splices multiple donor outfits into target using a shared UV sub-rect texture atlas,
// optionally setting `activeOutfitId` as the initial active outfit in target.moveables.
// Populates outManifest with meshPointer indices for "default" and every preloaded outfit
// so runtime live swapping can switch outfits instantaneously without reloading the level.
bool PreloadOutfitsIntoLevel(
    const std::vector<std::pair<std::string, const LevelFile*>>& donors,
    const std::string& activeOutfitId,
    LevelFile& target,
    PreloadManifest& outManifest,
    SpliceStats& outStats,
    std::string& outError);

// Returns the list of Lara moveable object IDs for a given game version.
std::vector<std::uint32_t> GetLaraMoveableIds(GameVersion ver);

} // namespace cmo::tr
