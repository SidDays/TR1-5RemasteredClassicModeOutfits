#include "core/config.h"

#include <Windows.h>
#include <algorithm>
#include <cctype>

namespace cmo {

namespace {

std::string WideToUtf8(const std::wstring& ws) {
    if (ws.empty()) {
        return {};
    }
    const int size = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
    if (size <= 0) {
        return {};
    }
    std::string out(static_cast<std::size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), static_cast<int>(ws.size()), out.data(), size, nullptr, nullptr);
    return out;
}

std::wstring ReadIniString(const std::wstring& path, const wchar_t* section, const wchar_t* key, const wchar_t* defVal) {
    wchar_t buf[512] = {};
    GetPrivateProfileStringW(section, key, defVal, buf, static_cast<DWORD>(std::size(buf)), path.c_str());
    return std::wstring(buf);
}

} // namespace

Config LoadConfig(const std::wstring& gameDir) {
    Config cfg;
    const std::wstring iniPath = gameDir + L"\\ClassicModeOutfits.ini";

    cfg.enabled = GetPrivateProfileIntW(L"General", L"Enabled", 1, iniPath.c_str()) != 0;
    cfg.enableLogging = GetPrivateProfileIntW(L"General", L"EnableLogging", 1, iniPath.c_str()) != 0;
    cfg.logLevel = static_cast<int>(GetPrivateProfileIntW(L"General", L"LogLevel", 1, iniPath.c_str()));
    cfg.mode = WideToUtf8(ReadIniString(iniPath, L"General", L"Mode", L"hybrid_trm"));
    std::transform(cfg.mode.begin(), cfg.mode.end(), cfg.mode.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    cfg.lightingMode = WideToUtf8(ReadIniString(iniPath, L"General", L"LightingMode", L"classic"));
    std::transform(cfg.lightingMode.begin(), cfg.lightingMode.end(), cfg.lightingMode.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    cfg.enableOutfitMenuInClassic =
        GetPrivateProfileIntW(L"General", L"EnableOutfitMenuInClassic", 1, iniPath.c_str()) != 0;

    cfg.autoExtractFromGameFiles =
        GetPrivateProfileIntW(L"Outfits", L"AutoExtractFromGameFiles", 1, iniPath.c_str()) != 0;
    cfg.customAssetsDir = ReadIniString(iniPath, L"Outfits", L"CustomAssetsDir", L"ClassicOutfits");
    cfg.fallbackMode = WideToUtf8(ReadIniString(iniPath, L"Outfits", L"FallbackMode", L"default"));
    cfg.forceOutfit = WideToUtf8(ReadIniString(iniPath, L"Outfits", L"ForceOutfit", L""));

    std::transform(cfg.fallbackMode.begin(), cfg.fallbackMode.end(), cfg.fallbackMode.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

    return cfg;
}

} // namespace cmo
