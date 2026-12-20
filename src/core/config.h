#pragma once

#include <string>

namespace cmo {

struct Config {
    bool enabled = true;
    bool enableLogging = true;
    int logLevel = 1;
    bool enableOutfitMenuInClassic = true;

    bool autoExtractFromGameFiles = true;
    std::wstring customAssetsDir = L"ClassicOutfits";
    std::wstring tr123GameDir; // Optional path to Tomb Raider I-III Remastered (for TR1-3 donors in TR4/TR5)
    std::string forceOutfit;
};

// Loads ClassicModeOutfits.ini from the specified directory (falling back to defaults if absent).
Config LoadConfig(const std::wstring& gameDir);

} // namespace cmo
