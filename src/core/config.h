#pragma once

#include <string>

namespace cmo {

struct Config {
    bool enabled = true;
    bool enableLogging = true;
    int logLevel = 1;

    // Mode: "hybrid_trm" (render .TRM Lara/Hair in Classic mode — unlimited cross-game & custom outfits)
    //    or "classic_splice" (native Classic .PHD/.TR2 pre-splicing)
    std::string mode = "hybrid_trm";
    // LightingMode: "classic" (match Classic mode lighting) or "remastered"
    std::string lightingMode = "classic";
    bool enableOutfitMenuInClassic = true;

    bool autoExtractFromGameFiles = true;
    std::wstring customAssetsDir = L"ClassicOutfits";
    std::string fallbackMode = "default";
    std::string forceOutfit;
};

// Loads ClassicModeOutfits.ini from the specified directory (falling back to defaults if absent).
Config LoadConfig(const std::wstring& gameDir);

} // namespace cmo
