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
    std::string forceOutfit;
};

// Loads ClassicModeOutfits.ini from the specified directory (falling back to defaults if absent).
Config LoadConfig(const std::wstring& gameDir);

} // namespace cmo
