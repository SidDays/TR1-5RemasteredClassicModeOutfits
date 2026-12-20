#include "tr/outfit_catalog.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <unordered_map>

namespace fs = std::filesystem;

namespace cmo::tr {

namespace {

struct BuiltinDonor {
    GameVersion game;
    const wchar_t* relPath;
    std::uint32_t bodySlotOverride = 0xFFFFFFFFu;
};

// Built-in classic outfits sourced directly from the player's own untouched game files.
const std::unordered_map<std::string, BuiltinDonor>& GetBuiltinDonors() {
    static const std::unordered_map<std::string, BuiltinDonor> kMap = {
        // Tomb Raider I
        {"tr1_classic", {GameVersion::TR1, L"1\\DATA\\LEVEL1.PHD"}},
        {"tr1_gym",     {GameVersion::TR1, L"1\\DATA\\GYM.PHD", 5u}},      // LARA_EXTRA crop top + sweatpants in Croft Manor!
        {"tr1_bloody",  {GameVersion::TR1, L"1\\DATA\\LEVEL3A.PHD", 5u}},  // LARA_EXTRA torn/bloody Lara in Lost Valley!

        // Tomb Raider II (+ Golden Mask)
        {"tr2_classic", {GameVersion::TR2, L"2\\DATA\\WALL.TR2"}},
        {"tr2_gym",     {GameVersion::TR2, L"2\\DATA\\ASSAULT.TR2"}},
        {"tr2_home",    {GameVersion::TR2, L"2\\DATA\\HOUSE.TR2"}},
        {"tr2_swim",    {GameVersion::TR2, L"2\\DATA\\UNWATER.TR2"}},
        {"tr2_tibet",   {GameVersion::TR2, L"2\\DATA\\SKIDOO.TR2"}},
        {"tr2_vegas",   {GameVersion::TR2, L"2\\DATA\\GM\\LEVEL5.TR2"}},

        // Tomb Raider III
        {"tr3_classic", {GameVersion::TR3, L"3\\DATA\\JUNGLE.TR2"}},
        {"tr3_gym",     {GameVersion::TR3, L"3\\DATA\\HOUSE.TR2"}},
        {"tr3_nevada",  {GameVersion::TR3, L"3\\DATA\\NEVADA.TR2"}},
        {"tr3_coast",   {GameVersion::TR3, L"3\\DATA\\SHORE.TR2"}},
        {"tr3_catsuit", {GameVersion::TR3, L"3\\DATA\\ROOFS.TR2"}},
        {"tr3_antarc",  {GameVersion::TR3, L"3\\DATA\\ANTARC.TR2"}},

        // Tomb Raider IV & V
        {"classic",            {GameVersion::TR4, L"4\\DATA\\KARNAK1.TR4"}},
        {"tr4_classic",        {GameVersion::TR4, L"4\\DATA\\KARNAK1.TR4"}},
        {"tr5_classic",        {GameVersion::TR5, L"5\\DATA\\ANDREA1.TRC"}},
        {"young",              {GameVersion::TR5, L"5\\DATA\\ANDY1.TRC"}},
        {"tr5_young",          {GameVersion::TR5, L"5\\DATA\\ANDY1.TRC"}},
        {"tr4_young",          {GameVersion::TR4, L"4\\DATA\\ANGKOR1.TR4"}},
        {"young_backpack",     {GameVersion::TR4, L"4\\DATA\\ANG_RACE.TR4"}},
        {"tr4_young_backpack", {GameVersion::TR4, L"4\\DATA\\ANG_RACE.TR4"}},
        {"russia",             {GameVersion::TR5, L"5\\DATA\\JOBY2.TRC"}},
        {"tr5_russia",         {GameVersion::TR5, L"5\\DATA\\JOBY2.TRC"}},
        {"subsuit",            {GameVersion::TR5, L"5\\DATA\\JOBY4.TRC"}},
        {"tr5_subsuit",        {GameVersion::TR5, L"5\\DATA\\JOBY4.TRC"}},
        {"vci",                {GameVersion::TR5, L"5\\DATA\\RICH1.TRC"}},
        {"tr5_vci",            {GameVersion::TR5, L"5\\DATA\\RICH1.TRC"}},
        {"vci_fmv",            {GameVersion::TR5, L"5\\DATA\\RICH1.TRC"}}, // Fallback Catsuit 2 -> Catsuit 1 (unless custom vci_fmv exists)
        {"xray",               {GameVersion::TR5, L"5\\DATA\\RICH2.TRC", 25u}}, // X-Ray skeleton Lara in Escape With the Iris!
        {"tr5_xray",           {GameVersion::TR5, L"5\\DATA\\RICH2.TRC", 25u}},
    };
    return kMap;
}

bool TryBuiltinFallback(const std::wstring& gameDir, const std::string& id, OutfitResolution& outResolution) {
    const wchar_t* fallbacks[2] = {nullptr, nullptr};
    if (id == "classic") {
        fallbacks[0] = L"5\\DATA\\ANDREA1.TRC";
    } else if (id == "young") {
        fallbacks[0] = L"4\\DATA\\ANGKOR1.TR4";
    } else if (id == "young_backpack") {
        fallbacks[0] = L"4\\DATA\\ANGKOR1.TR4";
    }
    for (const wchar_t* rel : fallbacks) {
        if (rel == nullptr) continue;
        const fs::path p = fs::path(gameDir) / rel;
        if (fs::is_regular_file(p)) {
            outResolution.donorFilePath = p.wstring();
            outResolution.isCustomAsset = false;
            return true;
        }
    }
    return false;
}

std::wstring Utf8ToWide(const std::string& s) {
    return std::wstring(s.begin(), s.end());
}

} // namespace

std::string NormalizeOutfitId(const std::string& rawName) {
    std::string s = rawName;
    const auto slash = s.find_last_of("\\/");
    if (slash != std::string::npos) {
        s = s.substr(slash + 1);
    }

    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

    if (s.size() > 4 && s.substr(s.size() - 4) == ".trm") {
        s.resize(s.size() - 4);
    }
    if (s.rfind("outfit_", 0) == 0) {
        s = s.substr(7);
    }
    return s;
}

bool ResolveOutfitDonor(
    const std::wstring& gameDir,
    const std::wstring& customAssetsDir,
    bool autoExtractFromGameFiles,
    GameVersion targetGame,
    const std::string& outfitIdOrTrm,
    OutfitResolution& outResolution) {
    outResolution = OutfitResolution{};
    std::string id = NormalizeOutfitId(outfitIdOrTrm);
    if (targetGame == GameVersion::TR3 && id == "tr2_classic") {
        id = "tr3_classic";
    }
    if (id.empty()) {
        return false;
    }

    outResolution.outfitId = id;

    // 1. Check CustomAssetsDir first (supports user-provided donor .PHD / .TR2 files).
    if (!customAssetsDir.empty()) {
        fs::path customBase(customAssetsDir);
        if (customBase.is_relative()) {
            customBase = fs::path(gameDir) / customBase;
        }
        const std::wstring wideId = Utf8ToWide(id);
        const wchar_t* preferredExt = (targetGame == GameVersion::TR1) ? L".phd" : L".tr2";
        const fs::path candidate = customBase / (wideId + preferredExt);
        if (fs::is_regular_file(candidate)) {
            outResolution.donorFilePath = candidate.wstring();
            outResolution.isCustomAsset = true;
            return true;
        }
    }

    // 2. Auto-extract from the player's own game files.
    if (autoExtractFromGameFiles) {
        const auto& builtins = GetBuiltinDonors();
        auto it = builtins.find(id);
        if (it != builtins.end() && it->second.game == targetGame) {
            const fs::path donorPath = fs::path(gameDir) / it->second.relPath;
            if (fs::is_regular_file(donorPath)) {
                outResolution.donorFilePath = donorPath.wstring();
                outResolution.isCustomAsset = false;
                outResolution.donorBodySlotOverride = it->second.bodySlotOverride;
                return true;
            }
        }
    }

    // 3. No classic asset available -> caller falls back cleanly to level default.
    return false;
}

bool ResolveOutfitDonorAnyGame(
    const std::wstring& gameDir,
    const std::wstring& customAssetsDir,
    bool autoExtractFromGameFiles,
    GameVersion targetGame,
    const std::string& outfitIdOrTrm,
    OutfitResolution& outResolution,
    const std::wstring& extraGameDir) {
    outResolution = OutfitResolution{};
    std::string id = NormalizeOutfitId(outfitIdOrTrm);
    if (targetGame == GameVersion::TR3 && id == "tr2_classic") {
        id = "tr3_classic";
    }
    if (id.empty()) {
        return false;
    }

    outResolution.outfitId = id;

    // 1. Check CustomAssetsDir first (supports .phd, .tr2, .tr4, .trc regardless of target game).
    if (!customAssetsDir.empty()) {
        fs::path customBase(customAssetsDir);
        if (customBase.is_relative()) {
            customBase = fs::path(gameDir) / customBase;
        }
        const std::wstring wideId = Utf8ToWide(id);
        for (const wchar_t* ext : {L".tr4", L".trc", L".tr2", L".phd"}) {
            const fs::path candidate = customBase / (wideId + ext);
            if (fs::is_regular_file(candidate)) {
                outResolution.donorFilePath = candidate.wstring();
                outResolution.isCustomAsset = true;
                return true;
            }
        }
    }

    // 2. Auto-extract from ANY of the player's own game files (TR1-TR5).
    if (autoExtractFromGameFiles) {
        const auto& builtins = GetBuiltinDonors();
        auto it = builtins.find(id);
        if (it != builtins.end()) {
            // Try primary game directory first.
            const fs::path primaryPath = fs::path(gameDir) / it->second.relPath;
            if (fs::is_regular_file(primaryPath)) {
                outResolution.donorFilePath = primaryPath.wstring();
                outResolution.isCustomAsset = false;
                outResolution.donorBodySlotOverride = it->second.bodySlotOverride;
                return true;
            }

            // Try built-in fallback for TR4/TR5 shared outfits.
            if (TryBuiltinFallback(gameDir, id, outResolution)) {
                return true;
            }

            // Try optional extraGameDir (or auto-detected sibling Tomb Raider I-III Remastered folder)
            // when running inside TR4/TR5 and requesting a TR1-3 donor.
            if (it->second.game == GameVersion::TR1 ||
                it->second.game == GameVersion::TR2 ||
                it->second.game == GameVersion::TR3) {
                fs::path altDir(extraGameDir);
                if (altDir.empty()) {
                    const fs::path sibling = fs::path(gameDir).parent_path() / L"Tomb Raider I-III Remastered";
                    if (fs::is_directory(sibling)) {
                        altDir = sibling;
                    }
                }
                if (!altDir.empty()) {
                    const fs::path altPath = altDir / it->second.relPath;
                    if (fs::is_regular_file(altPath)) {
                        outResolution.donorFilePath = altPath.wstring();
                        outResolution.isCustomAsset = false;
                        outResolution.donorBodySlotOverride = it->second.bodySlotOverride;
                        return true;
                    }
                }
            }
        }
    }

    return false;
}

std::vector<OutfitResolution> GetAvailableOutfitsForGame(
    const std::wstring& gameDir,
    const std::wstring& customAssetsDir,
    bool autoExtractFromGameFiles,
    GameVersion targetGame) {
    std::vector<OutfitResolution> results;
    std::unordered_map<std::string, std::size_t> seen;

    // 1. Custom assets in CustomAssetsDir (takes precedence over built-ins with the same ID).
    if (!customAssetsDir.empty()) {
        fs::path customBase(customAssetsDir);
        if (customBase.is_relative()) {
            customBase = fs::path(gameDir) / customBase;
        }
        if (fs::is_directory(customBase)) {
            const std::wstring targetExt = (targetGame == GameVersion::TR1) ? L".phd" : L".tr2";
            for (const auto& entry : fs::directory_iterator(customBase)) {
                if (!entry.is_regular_file()) continue;
                std::wstring ext = entry.path().extension().wstring();
                for (auto& ch : ext) {
                    if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
                }
                if (ext != targetExt) continue;
                const std::string id = NormalizeOutfitId(entry.path().stem().string());
                if (id.empty() || seen.count(id) > 0) continue;
                seen[id] = results.size();
                results.push_back(OutfitResolution{id, entry.path().wstring(), true});
            }
        }
    }

    // 2. Built-in game donors.
    if (autoExtractFromGameFiles) {
        for (const auto& [id, info] : GetBuiltinDonors()) {
            if (info.game != targetGame || seen.count(id) > 0) {
                continue;
            }
            const fs::path donorPath = fs::path(gameDir) / info.relPath;
            if (fs::is_regular_file(donorPath)) {
                seen[id] = results.size();
                results.push_back(OutfitResolution{id, donorPath.wstring(), false});
            }
        }
    }

    return results;
}

} // namespace cmo::tr
