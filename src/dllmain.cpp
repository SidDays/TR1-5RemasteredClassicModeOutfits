#include "core/config.h"
#include "core/log.h"
#include "core/version.h"
#include "hooks/file_hooks.h"
#include "proxy/hid_proxy.h"

#include <Windows.h>
#include <string>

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

    if (!cmo::hooks::InstallFileHooks(gameDir)) {
        CMO_LOG_ERROR("Failed to install Win32 file-I/O hooks.");
    }

    CMO_LOG_INFO("Phase 2 initialization complete (file-I/O discovery active).");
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
