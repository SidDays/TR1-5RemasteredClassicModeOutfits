#include "core/config.h"
#include "core/log.h"
#include "core/version.h"
#include "hooks/file_hooks.h"
#include "proxy/hid_proxy.h"
#include "runtime/classic_dynamic.h"

#include <Windows.h>
#include <algorithm>
#include <cctype>
#include <string>

namespace {

HMODULE g_selfModule = nullptr;

bool IsTr45DllName(const std::string& name) {
    std::string upper = name;
    std::transform(upper.begin(), upper.end(), upper.begin(),
                   [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    return (upper.size() >= 9 && upper.substr(upper.size() - 9) == "TOMB4.DLL") ||
           (upper.size() >= 9 && upper.substr(upper.size() - 9) == "TOMB5.DLL");
}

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

    CMO_LOG_INFO("ClassicModeOutfits v2.0.1 initializing (outfitMenuInClassic=%d)",
                 cfg.enableOutfitMenuInClassic ? 1 : 0);

    if (!cfg.enabled) {
        CMO_LOG_INFO("Mod disabled via ClassicModeOutfits.ini; running in pure pass-through proxy mode.");
        return 0;
    }

    if (!cfg.forceOutfit.empty()) {
        CMO_LOG_INFO("Manual ForceOutfit configured: %s", cfg.forceOutfit.c_str());
    }

    cmo::hooks::SetGameDllLoadedCallback([gameDir, cfg](HMODULE mod, const std::string& dllName) {
        cmo::runtime::ClassicDynamicOptions dynOpts;
        dynOpts.gameDir = gameDir;
        dynOpts.customAssetsDir = cfg.customAssetsDir;
        dynOpts.tr123GameDir = cfg.tr123GameDir;
        dynOpts.autoExtractFromGameFiles = cfg.autoExtractFromGameFiles;
        dynOpts.enableOutfitMenuInClassic = cfg.enableOutfitMenuInClassic;
        dynOpts.forceOutfit = cfg.forceOutfit;
        if (IsTr45DllName(dllName)) {
            cmo::runtime::AttachClassicDynamicTr45ToGameDll(mod, dllName.c_str(), dynOpts);
        } else {
            cmo::runtime::AttachClassicDynamicToGameDll(mod, dllName.c_str(), dynOpts);
        }
    });

    cmo::hooks::SetLevelOpenedCallback([](const std::string& /*relPath*/) {
        cmo::runtime::NotifyClassicDynamicLevelLoaded();
        cmo::runtime::NotifyClassicDynamicTr45LevelLoaded();
    });

    cmo::hooks::SetOutfitObservedCallback([](const std::string& outfitTrm) {
        cmo::runtime::NotifyClassicDynamicOutfitTrm(outfitTrm);
    });

    // Install hooks & loader notification BEFORE hashing host exe so we never lose a startup race.
    if (!cmo::hooks::InstallFileHooks(gameDir)) {
        CMO_LOG_ERROR("Failed to install Win32 hooks.");
    }

    const cmo::BinaryFingerprint fp = cmo::GetHostBinaryFingerprint();
    CMO_LOG_INFO("Host executable: %s | TimeDateStamp=0x%08X | SizeOfImage=0x%08X",
                 fp.exeName.c_str(), fp.timeDateStamp, fp.sizeOfImage);
    CMO_LOG_INFO("Host SHA-256: %s", fp.sha256.empty() ? "<unavailable>" : fp.sha256.c_str());

    CMO_LOG_INFO("ClassicModeOutfits initialization complete.");
    return 0;
}

} // namespace

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpvReserved) {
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
        cmo::hooks::ShutdownFileHooks(lpvReserved != nullptr);
        cmo::log::Shutdown();
        cmo::proxy::ShutdownHidProxy();
    }
    return TRUE;
}
