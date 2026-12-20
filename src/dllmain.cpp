#include "core/config.h"
#include "core/log.h"
#include "core/version.h"
#include "hooks/file_hooks.h"
#include "proxy/hid_proxy.h"
#include "runtime/classic_dynamic.h"
#include "runtime/hybrid_trm.h"
#include "runtime/live_swap.h"
#include "tr/level.h"
#include "tr/outfit_catalog.h"
#include "tr/outfit_splicer.h"

#include <Windows.h>
#include <algorithm>
#include <cctype>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

HMODULE g_selfModule = nullptr;
std::mutex g_donorCacheMutex;
std::unordered_map<std::wstring, std::shared_ptr<cmo::tr::LevelFile>> g_donorCache;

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

std::shared_ptr<cmo::tr::LevelFile> LoadDonorCached(const std::wstring& path) {
    {
        std::lock_guard<std::mutex> lock(g_donorCacheMutex);
        auto it = g_donorCache.find(path);
        if (it != g_donorCache.end()) {
            return it->second;
        }
    }

    std::ifstream stream(path, std::ios::binary | std::ios::ate);
    if (!stream) {
        return nullptr;
    }
    const auto sz = stream.tellg();
    if (sz <= 0) {
        return nullptr;
    }
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(sz));
    stream.seekg(0, std::ios::beg);
    if (!stream.read(reinterpret_cast<char*>(bytes.data()), sz)) {
        return nullptr;
    }

    auto parsed = std::make_shared<cmo::tr::LevelFile>();
    std::string err;
    if (!cmo::tr::ParseLevel(bytes, *parsed, err)) {
        return nullptr;
    }

    std::lock_guard<std::mutex> lock(g_donorCacheMutex);
    g_donorCache[path] = parsed;
    return parsed;
}

DWORD WINAPI ModInitThread(LPVOID) {
    const std::wstring gameDir = GetModuleDirectory(g_selfModule);
    const cmo::Config cfg = cmo::LoadConfig(gameDir);

    const auto maxLevel = static_cast<cmo::log::Level>(
        cfg.logLevel < 0 ? 0 : (cfg.logLevel > 2 ? 2 : cfg.logLevel));
    cmo::log::Init(gameDir + L"\\ClassicModeOutfits.log", cfg.enableLogging, maxLevel);

    CMO_LOG_INFO("ClassicModeOutfits v0.3.1 initializing (mode=%s, lighting=%s, outfitMenuInClassic=%d)",
                 cfg.mode.c_str(), cfg.lightingMode.c_str(), cfg.enableOutfitMenuInClassic ? 1 : 0);

    if (!cfg.enabled) {
        CMO_LOG_INFO("Mod disabled via ClassicModeOutfits.ini; running in pure pass-through proxy mode.");
        return 0;
    }

    const cmo::BinaryFingerprint fp = cmo::GetHostBinaryFingerprint();
    CMO_LOG_INFO("Host executable: %s | TimeDateStamp=0x%08X | SizeOfImage=0x%08X",
                 fp.exeName.c_str(), fp.timeDateStamp, fp.sizeOfImage);
    CMO_LOG_INFO("Host SHA-256: %s", fp.sha256.empty() ? "<unavailable>" : fp.sha256.c_str());

    const bool useClassicDynamic = (cfg.mode == "classic_dynamic");
    const bool useHybridTrm = (!useClassicDynamic && cfg.mode != "classic_splice");

    cmo::hooks::SetGameDllLoadedCallback([gameDir, cfg, useClassicDynamic, useHybridTrm](HMODULE mod, const std::string& dllName) {
        if (useClassicDynamic) {
            cmo::runtime::ClassicDynamicOptions dynOpts;
            dynOpts.gameDir = gameDir;
            dynOpts.customAssetsDir = cfg.customAssetsDir;
            dynOpts.autoExtractFromGameFiles = cfg.autoExtractFromGameFiles;
            dynOpts.enableOutfitMenuInClassic = cfg.enableOutfitMenuInClassic;
            dynOpts.forceOutfit = cfg.forceOutfit;
            cmo::runtime::AttachClassicDynamicToGameDll(mod, dllName.c_str(), dynOpts);
        } else {
            cmo::runtime::HybridPatchOptions opts;
            opts.enableHybridTrmLara = useHybridTrm;
            opts.useClassicLighting = (cfg.lightingMode != "remastered");
            opts.enableOutfitMenuInClassic = cfg.enableOutfitMenuInClassic;
            cmo::runtime::ApplyHybridPatchesToGameDll(mod, dllName.c_str(), opts);
        }
    });

    if (useClassicDynamic) {
        cmo::hooks::SetLevelOpenedCallback([](const std::string& /*relPath*/) {
            cmo::runtime::NotifyClassicDynamicLevelLoaded();
        });
        cmo::hooks::SetOutfitObservedCallback([](const std::string& outfitTrm) {
            cmo::runtime::NotifyClassicDynamicOutfitTrm(outfitTrm);
        });
    } else if (!useHybridTrm) {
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

            cmo::tr::LevelFile targetLevel;
            std::string err;
            if (!cmo::tr::ParseLevel(originalBytes, targetLevel, err)) {
                CMO_LOG_ERROR("[Preload] Parse target %s failed: %s (falling back to default)",
                              relPath.c_str(), err.c_str());
                return false;
            }

            const auto available = cmo::tr::GetAvailableOutfitsForGame(
                gameDir, cfg.customAssetsDir, cfg.autoExtractFromGameFiles, targetLevel.version);
            if (available.empty()) {
                return false;
            }

            // Keep shared_ptrs alive for the duration of PreloadOutfitsIntoLevel.
            std::vector<std::shared_ptr<cmo::tr::LevelFile>> donorOwners;
            std::vector<std::pair<std::string, const cmo::tr::LevelFile*>> donorRefs;
            donorOwners.reserve(available.size());
            donorRefs.reserve(available.size());

            for (const auto& item : available) {
                auto parsed = LoadDonorCached(item.donorFilePath);
                if (parsed) {
                    donorOwners.push_back(parsed);
                    donorRefs.emplace_back(item.outfitId, parsed.get());
                }
            }

            if (donorRefs.empty()) {
                return false;
            }

            const std::string requestedRaw =
                !cfg.forceOutfit.empty() ? cfg.forceOutfit : cmo::hooks::GetLastObservedOutfitTrm();
            const std::string activeId = cmo::tr::NormalizeOutfitId(requestedRaw);

            cmo::tr::PreloadManifest manifest;
            cmo::tr::SpliceStats stats;
            if (!cmo::tr::PreloadOutfitsIntoLevel(donorRefs, activeId, targetLevel, manifest, stats, err)) {
                CMO_LOG_INFO("[Preload] Skipped %s: %s (falling back to default)",
                             relPath.c_str(), err.c_str());
                return false;
            }

            if (!cmo::tr::SerializeLevel(targetLevel, outPatchedBuffer, err)) {
                CMO_LOG_ERROR("[Preload] Serialize failed for %s: %s (falling back to default)",
                              relPath.c_str(), err.c_str());
                outPatchedBuffer.clear();
                return false;
            }

            const std::size_t outfitCount = manifest.outfits.size() > 0 ? manifest.outfits.size() - 1 : 0;
            cmo::runtime::OnLevelPreloaded(std::move(manifest), activeId);

            CMO_LOG_INFO("[Preload] Pre-spliced %zu outfits into %s (initial='%s'): +textiles=%u (total=%u) +objTex=%u",
                         outfitCount,
                         relPath.c_str(),
                         activeId.empty() ? "default" : activeId.c_str(),
                         stats.textilesAdded,
                         targetLevel.numTextiles,
                         stats.objectTexturesAdded);
            return true;
        });

    cmo::hooks::SetOutfitObservedCallback([cfg](const std::string& outfitTrm) {
        if (!cfg.forceOutfit.empty()) {
            return; // Respect manual INI override
        }
        cmo::runtime::TryLiveSwapOutfit(outfitTrm);
    });
    } // end if (!useHybridTrm)

    if (!cmo::hooks::InstallFileHooks(gameDir)) {
        CMO_LOG_ERROR("Failed to install Win32 file-I/O hooks.");
    }

    CMO_LOG_INFO("ClassicModeOutfits initialization complete (mode=%s).", cfg.mode.c_str());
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
