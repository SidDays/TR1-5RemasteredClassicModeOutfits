#include "core/config.h"
#include "core/log.h"
#include "core/version.h"
#include "hooks/file_hooks.h"
#include "proxy/hid_proxy.h"
#include "tr/level.h"
#include "tr/outfit_catalog.h"
#include "tr/outfit_splicer.h"

#include <Windows.h>
#include <algorithm>
#include <cctype>
#include <fstream>
#include <string>
#include <vector>

namespace {

HMODULE g_selfModule = nullptr;

std::wstring GetModuleDirectory(HMODULE mod) {
    wchar_t path[MAX_PATH] = {};
    const DWORD len = GetModuleFileNameW(mod, path, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        return L".";
    }
    std::wstring full(path, len);
    const auto pos = full.find_last_of(L"\\/");
    return pos != std::wstring::npos ? full.substr(0, pos) : L".";
}

DWORD WINAPI ModInitThread(LPVOID) {
    const std::wstring gameDir = GetModuleDirectory(g_selfModule);
    const cmo::Config cfg = cmo::LoadConfig(gameDir);

    const auto maxLevel = static_cast<cmo::log::Level>(
        cfg.logLevel < 0 ? 0 : (cfg.logLevel > 2 ? 2 : cfg.logLevel));
    cmo::log::Init(gameDir + L"\\ClassicModeOutfits.log", cfg.enableLogging, maxLevel);

    CMO_LOG_INFO("ClassicModeOutfits v0.1.0 initializing (hid.dll proxy active)");

    if (!cfg.enabled) {
        CMO_LOG_INFO("Mod disabled via ClassicModeOutfits.ini; running in pure pass-through proxy mode.");
        return 0;
    }

    const cmo::BinaryFingerprint fp = cmo::GetHostBinaryFingerprint();
    CMO_LOG_INFO("Host executable: %s | TimeDateStamp=0x%08X | SizeOfImage=0x%08X",
                 fp.exeName.c_str(), fp.timeDateStamp, fp.sizeOfImage);
    CMO_LOG_INFO("Host SHA-256: %s", fp.sha256.empty() ? "<unavailable>" : fp.sha256.c_str());

    const cmo::ResolvedOffsets offsets = cmo::ResolveGameOffsets(gameDir, fp);
    switch (offsets.source) {
        case cmo::ResolvedOffsets::Source::VersionsIniExact:
            CMO_LOG_INFO("Offsets resolved via versions.ini (SHA-256 match: %s)", offsets.matchedPatchName.c_str());
            break;
        case cmo::ResolvedOffsets::Source::VersionsIniPeHeader:
            CMO_LOG_INFO("Offsets resolved via versions.ini (PE header match: %s)", offsets.matchedPatchName.c_str());
            break;
        case cmo::ResolvedOffsets::Source::AobScan:
            CMO_LOG_INFO("Offsets resolved via AOB pattern scan.");
            break;
        case cmo::ResolvedOffsets::Source::None:
            CMO_LOG_INFO("No outfit-ID offset matched yet (graceful fallback active).");
            break;
    }

    if (!cfg.forceOutfit.empty()) {
        CMO_LOG_INFO("Manual ForceOutfit configured: %s", cfg.forceOutfit.c_str());
    }

    cmo::hooks::SetLevelInterceptCallback(
        [gameDir, cfg](const std::string& relPath,
                       const std::vector<std::uint8_t>& originalBytes,
                       std::vector<std::uint8_t>& outPatchedBuffer) -> bool {
            // Never patch title screens.
            std::string upper = relPath;
            std::transform(upper.begin(), upper.end(), upper.begin(),
                           [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
            if (upper.find("TITLE.PHD") != std::string::npos ||
                upper.find("TITLE.TR2") != std::string::npos) {
                return false;
            }

            const std::string requestedOutfit =
                !cfg.forceOutfit.empty() ? cfg.forceOutfit : cmo::hooks::GetLastObservedOutfitTrm();
            if (requestedOutfit.empty()) {
                return false;
            }

            cmo::tr::LevelFile targetLevel;
            std::string err;
            if (!cmo::tr::ParseLevel(originalBytes, targetLevel, err)) {
                CMO_LOG_ERROR("[Splice] Parse target %s failed: %s (falling back to default)",
                              relPath.c_str(), err.c_str());
                return false;
            }

            cmo::tr::OutfitResolution res;
            if (!cmo::tr::ResolveOutfitDonor(
                    gameDir, cfg.customAssetsDir, cfg.autoExtractFromGameFiles,
                    targetLevel.version, requestedOutfit, res)) {
                CMO_LOG_INFO("[Splice] No classic asset for '%s' in %s (falling back to level default)",
                             requestedOutfit.c_str(), cmo::tr::GameVersionName(targetLevel.version));
                return false;
            }

            std::ifstream donorStream(res.donorFilePath, std::ios::binary | std::ios::ate);
            if (!donorStream) {
                CMO_LOG_ERROR("[Splice] Failed to open donor for '%s' (falling back to default)",
                              res.outfitId.c_str());
                return false;
            }
            const auto donorSize = donorStream.tellg();
            if (donorSize <= 0) {
                return false;
            }
            std::vector<std::uint8_t> donorBytes(static_cast<std::size_t>(donorSize));
            donorStream.seekg(0, std::ios::beg);
            if (!donorStream.read(reinterpret_cast<char*>(donorBytes.data()), donorSize)) {
                return false;
            }

            cmo::tr::LevelFile donorLevel;
            if (!cmo::tr::ParseLevel(donorBytes, donorLevel, err)) {
                CMO_LOG_ERROR("[Splice] Parse donor for '%s' failed: %s (falling back to default)",
                              res.outfitId.c_str(), err.c_str());
                return false;
            }

            cmo::tr::SpliceStats stats;
            if (!cmo::tr::SpliceOutfitFromLevel(donorLevel, targetLevel, stats, err)) {
                CMO_LOG_INFO("[Splice] Skipped '%s' -> %s: %s",
                             res.outfitId.c_str(), relPath.c_str(), err.c_str());
                return false;
            }

            if (!cmo::tr::SerializeLevel(targetLevel, outPatchedBuffer, err)) {
                CMO_LOG_ERROR("[Splice] Serialize failed for %s: %s (falling back to default)",
                              relPath.c_str(), err.c_str());
                outPatchedBuffer.clear();
                return false;
            }

            CMO_LOG_INFO("[Splice] Applied '%s' (%s) to %s: moveables=%u meshes=%u +textiles=%u +objTex=%u",
                         res.outfitId.c_str(),
                         res.isCustomAsset ? "custom" : "built-in",
                         relPath.c_str(),
                         stats.moveablesReplaced, stats.meshesCopied,
                         stats.textilesAdded, stats.objectTexturesAdded);
            return true;
        });

    if (!cmo::hooks::InstallFileHooks(gameDir)) {
        CMO_LOG_ERROR("Failed to install Win32 file-I/O hooks.");
    }

    CMO_LOG_INFO("ClassicModeOutfits initialization complete (in-memory outfit splicing active).");
    return 0;
}

} // namespace

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID /*lpvReserved*/) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        g_selfModule = hinstDLL;
        DisableThreadLibraryCalls(hinstDLL);

        if (!cmo::proxy::InitHidProxy()) {
            return FALSE;
        }

        HANDLE thread = CreateThread(nullptr, 0, ModInitThread, nullptr, 0, nullptr);
        if (thread != nullptr) {
            CloseHandle(thread);
        }
    } else if (fdwReason == DLL_PROCESS_DETACH) {
        cmo::log::Shutdown();
        cmo::proxy::ShutdownHidProxy();
    }
    return TRUE;
}
