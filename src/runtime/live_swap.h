#pragma once

#include "tr/outfit_splicer.h"

#include <string>

namespace cmo::runtime {

// Registers the PreloadManifest for the level that was just served to the engine.
// Clears any stale runtime struct bindings from the previous level.
void OnLevelPreloaded(tr::PreloadManifest manifest, const std::string& initialActiveOutfitId);

// Attempts to live-swap Lara's classic outfit in-memory inside tomb1/2/3.dll
// without reloading the level. If the requested outfit is unavailable in the current
// level's manifest, falls back cleanly to "default" (the level's original outfit).
// Returns true if the live swap succeeded.
bool TryLiveSwapOutfit(const std::string& outfitIdOrTrm);

} // namespace cmo::runtime
