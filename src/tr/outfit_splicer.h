#pragma once

#include "tr/level.h"

#include <string>

namespace cmo::tr {

struct SpliceStats {
    std::uint32_t moveablesReplaced = 0;
    std::uint32_t meshesCopied = 0;
    std::uint32_t textilesAdded = 0;
    std::uint32_t objectTexturesAdded = 0;
};

// Splices Lara's classic outfit meshes and referenced textures from a donor level
// into a target level in memory, preserving all target animations, rooms, and sounds.
// Currently supports same-game splicing (TR1->TR1, TR2->TR2, TR3->TR3).
// Returns false (leaving target unmodified) if incompatible or if limits would be exceeded.
bool SpliceOutfitFromLevel(
    const LevelFile& donor,
    LevelFile& target,
    SpliceStats& outStats,
    std::string& outError);

} // namespace cmo::tr
