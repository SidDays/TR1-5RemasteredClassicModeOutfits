#include "hooks/file_hooks.h"

#include "core/log.h"
#include "hooks/iat_hook.h"

#include <Windows.h>
#include <algorithm>
#include <cctype>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_set>

namespace cmo::hooks {

namespace {

using FnCreateFileW = HANDLE(WINAPI*)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
using FnLoadLibraryA = HMODULE(WINAPI*)(LPCSTR);
using FnLoadLibraryW = HMODULE(WINAPI*)(LPCWSTR);
using FnLoadLibraryExA = HMODULE(WINAPI*)(LPCSTR, HANDLE, DWORD);
using FnLoadLibraryExW = HMODULE(WINAPI*)(LPCWSTR, HANDLE, DWORD);

FnCreateFileW g_origCreateFileW = nullptr;
FnLoadLibraryA g_origLoadLibraryA = nullptr;
FnLoadLibraryW g_origLoadLibraryW = nullptr;
FnLoadLibraryExA g_origLoadLibraryExA = nullptr;
FnLoadLibraryExW g_origLoadLibraryExW = nullptr;

std::wstring g_gameDirLower;
std::mutex g_stateMutex;
std::unordered_set<HMODULE> g_hookedModules;
LevelOpenedCallback g_levelOpenedCallback;
OutfitObservedCallback g_outfitCallback;
GameDllLoadedCallback g_gameDllCallback;

thread_local bool t_inHook = false;

std::string WideToUtf8(const std::wstring& ws) {
    if (ws.empty()) return {};
    const int size = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
    if (size <= 0) return {};
    std::string out(static_cast<std::size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), static_cast<int>(ws.size()), out.data(), size, nullptr, nullptr);
    return out;
}

std::wstring ToLowerWide(std::wstring s) {
    for (auto& ch : s) {
        if (ch >= L'A' && ch <= L'Z') {
            ch = static_cast<wchar_t>(ch - L'A' + L'a');
        } else if (ch == L'/') {
            ch = L'\\';
        }
    }
    return s;
}

std::string ToUpperAscii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    return s;
}

bool EndsWithInsensitive(const std::string& str, const char* suffix) {
    const std::size_t sufLen = std::strlen(suffix);
    if (str.size() < sufLen) return false;
    for (std::size_t i = 0; i < sufLen; ++i) {
        if (std::toupper(static_cast<unsigned char>(str[str.size() - sufLen + i])) !=
            std::toupper(static_cast<unsigned char>(suffix[i]))) {
            return false;
        }
    }
    return true;
}

// Converts an absolute path to a game-relative path (or basename only) to avoid ever logging PII.
std::string SanitizePathForLog(LPCWSTR rawPath) {
    if (rawPath == nullptr) return {};
    std::wstring path(rawPath);
    if (path.rfind(L"\\\\?\\", 0) == 0) {
        path = path.substr(4);
    }
    const std::wstring lower = ToLowerWide(path);
    if (!g_gameDirLower.empty() && lower.rfind(g_gameDirLower, 0) == 0) {
        std::size_t start = g_gameDirLower.size();
        while (start < path.size() && (path[start] == L'\\' || path[start] == L'/')) {
            ++start;
        }
        return WideToUtf8(path.substr(start));
    }
    const auto slash = path.find_last_of(L"\\/");
    return WideToUtf8(slash != std::wstring::npos ? path.substr(slash + 1) : path);
}

bool IsClassicLevelFile(const std::string& relPath) {
    return EndsWithInsensitive(relPath, ".PHD") ||
           EndsWithInsensitive(relPath, ".TR2") ||
           EndsWithInsensitive(relPath, ".TR4") ||
           EndsWithInsensitive(relPath, ".TRC");
}

bool IsOutfitTrmFile(const std::string& relPath, std::string& outFileName) {
    const std::string upper = ToUpperAscii(relPath);
    if (!EndsWithInsensitive(upper, ".TRM")) return false;
    const auto slash = upper.find_last_of("\\/");
    const std::string base = (slash != std::string::npos) ? upper.substr(slash + 1) : upper;
    if (base.rfind("OUTFIT_", 0) == 0 && base != "OUTFIT_HAIR.TRM") {
        outFileName = base;
        return true;
    }
    return false;
}

bool IsGameDllName(const std::string& name) {
    const std::string upper = ToUpperAscii(name);
    return EndsWithInsensitive(upper, "TOMB1.DLL") ||
           EndsWithInsensitive(upper, "TOMB2.DLL") ||
           EndsWithInsensitive(upper, "TOMB3.DLL") ||
           EndsWithInsensitive(upper, "TOMB4.DLL") ||
           EndsWithInsensitive(upper, "TOMB5.DLL");
}

void HookGameModule(HMODULE mod, const char* label);

HANDLE WINAPI Hook_CreateFileW(
    LPCWSTR lpFileName,
    DWORD dwDesiredAccess,
    DWORD dwShareMode,
    LPSECURITY_ATTRIBUTES lpSecurityAttributes,
    DWORD dwCreationDisposition,
    DWORD dwFlagsAndAttributes,
    HANDLE hTemplateFile) {
    const HANDLE handle = g_origCreateFileW(
        lpFileName, dwDesiredAccess, dwShareMode, lpSecurityAttributes,
        dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile);

    if (t_inHook || handle == INVALID_HANDLE_VALUE || lpFileName == nullptr) {
        return handle;
    }
    if ((dwDesiredAccess & GENERIC_READ) == 0) {
        return handle;
    }

    t_inHook = true;
    const std::string relPath = SanitizePathForLog(lpFileName);
    std::string outfitTrm;

    if (IsOutfitTrmFile(relPath, outfitTrm)) {
        OutfitObservedCallback outfitCbCopy;
        {
            std::lock_guard<std::mutex> lock(g_stateMutex);
            outfitCbCopy = g_outfitCallback;
        }
        CMO_LOG_DEBUG("[IO] Observed outfit TRM open: %s", relPath.c_str());
        if (outfitCbCopy) {
            outfitCbCopy(outfitTrm);
        }
    } else if (IsClassicLevelFile(relPath)) {
        LevelOpenedCallback openedCbCopy;
        {
            std::lock_guard<std::mutex> lock(g_stateMutex);
            openedCbCopy = g_levelOpenedCallback;
        }
        CMO_LOG_INFO("[IO] Opened classic level: %s", relPath.c_str());
        if (openedCbCopy) {
            openedCbCopy(relPath);
        }
    }

    t_inHook = false;
    return handle;
}

HMODULE WINAPI Hook_LoadLibraryA(LPCSTR lpLibFileName) {
    HMODULE mod = g_origLoadLibraryA(lpLibFileName);
    if (!t_inHook && mod != nullptr && lpLibFileName != nullptr && IsGameDllName(lpLibFileName)) {
        t_inHook = true;
        HookGameModule(mod, lpLibFileName);
        t_inHook = false;
    }
    return mod;
}

HMODULE WINAPI Hook_LoadLibraryW(LPCWSTR lpLibFileName) {
    HMODULE mod = g_origLoadLibraryW(lpLibFileName);
    if (!t_inHook && mod != nullptr && lpLibFileName != nullptr) {
        const std::string name = SanitizePathForLog(lpLibFileName);
        if (IsGameDllName(name)) {
            t_inHook = true;
            HookGameModule(mod, name.c_str());
            t_inHook = false;
        }
    }
    return mod;
}

HMODULE WINAPI Hook_LoadLibraryExA(LPCSTR lpLibFileName, HANDLE hFile, DWORD dwFlags) {
    HMODULE mod = g_origLoadLibraryExA(lpLibFileName, hFile, dwFlags);
    if (!t_inHook && mod != nullptr && lpLibFileName != nullptr && IsGameDllName(lpLibFileName)) {
        t_inHook = true;
        HookGameModule(mod, lpLibFileName);
        t_inHook = false;
    }
    return mod;
}

HMODULE WINAPI Hook_LoadLibraryExW(LPCWSTR lpLibFileName, HANDLE hFile, DWORD dwFlags) {
    HMODULE mod = g_origLoadLibraryExW(lpLibFileName, hFile, dwFlags);
    if (!t_inHook && mod != nullptr && lpLibFileName != nullptr) {
        const std::string name = SanitizePathForLog(lpLibFileName);
        if (IsGameDllName(name)) {
            t_inHook = true;
            HookGameModule(mod, name.c_str());
            t_inHook = false;
        }
    }
    return mod;
}

void HookGameModule(HMODULE mod, const char* label) {
    if (mod == nullptr) return;
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        if (g_hookedModules.count(mod) > 0) return;
        g_hookedModules.insert(mod);
    }

    const bool hooked = HookModuleImport(
        mod, "KERNEL32.dll", "CreateFileW",
        reinterpret_cast<void*>(&Hook_CreateFileW),
        reinterpret_cast<void**>(&g_origCreateFileW));
    CMO_LOG_INFO("[Hooks] Installed CreateFileW IAT hook in %s (%s)", label, hooked ? "ok" : "skipped");

    if (IsGameDllName(label)) {
        GameDllLoadedCallback dllCbCopy;
        {
            std::lock_guard<std::mutex> lock(g_stateMutex);
            dllCbCopy = g_gameDllCallback;
        }
        if (dllCbCopy) {
            dllCbCopy(mod, label);
        }
    }
}

} // namespace

bool InstallFileHooks(const std::wstring& gameDir) {
    g_gameDirLower = ToLowerWide(gameDir);

    HMODULE exeMod = GetModuleHandleW(nullptr);
    if (exeMod == nullptr) return false;

    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    if (k32 != nullptr) {
        g_origCreateFileW = reinterpret_cast<FnCreateFileW>(GetProcAddress(k32, "CreateFileW"));
        g_origLoadLibraryA = reinterpret_cast<FnLoadLibraryA>(GetProcAddress(k32, "LoadLibraryA"));
        g_origLoadLibraryW = reinterpret_cast<FnLoadLibraryW>(GetProcAddress(k32, "LoadLibraryW"));
        g_origLoadLibraryExA = reinterpret_cast<FnLoadLibraryExA>(GetProcAddress(k32, "LoadLibraryExA"));
        g_origLoadLibraryExW = reinterpret_cast<FnLoadLibraryExW>(GetProcAddress(k32, "LoadLibraryExW"));
    }

    wchar_t exePath[MAX_PATH] = {};
    std::string exeLabel = "host.exe";
    if (GetModuleFileNameW(exeMod, exePath, MAX_PATH) > 0) {
        exeLabel = SanitizePathForLog(exePath);
    }

    HookGameModule(exeMod, exeLabel.c_str());

    int libHooks = 0;
    libHooks += HookModuleImport(exeMod, "KERNEL32.dll", "LoadLibraryA", reinterpret_cast<void*>(&Hook_LoadLibraryA),
                                 reinterpret_cast<void**>(&g_origLoadLibraryA)) ? 1 : 0;
    libHooks += HookModuleImport(exeMod, "KERNEL32.dll", "LoadLibraryW", reinterpret_cast<void*>(&Hook_LoadLibraryW),
                                 reinterpret_cast<void**>(&g_origLoadLibraryW)) ? 1 : 0;
    libHooks += HookModuleImport(exeMod, "KERNEL32.dll", "LoadLibraryExA", reinterpret_cast<void*>(&Hook_LoadLibraryExA),
                                 reinterpret_cast<void**>(&g_origLoadLibraryExA)) ? 1 : 0;
    libHooks += HookModuleImport(exeMod, "KERNEL32.dll", "LoadLibraryExW", reinterpret_cast<void*>(&Hook_LoadLibraryExW),
                                 reinterpret_cast<void**>(&g_origLoadLibraryExW)) ? 1 : 0;
    CMO_LOG_INFO("[Hooks] Installed %d/4 LoadLibrary IAT hooks in %s", libHooks, exeLabel.c_str());

    for (const wchar_t* dll : {L"tomb1.dll", L"tomb2.dll", L"tomb3.dll", L"tomb4.dll", L"tomb5.dll"}) {
        if (HMODULE mod = GetModuleHandleW(dll); mod != nullptr) {
            HookGameModule(mod, WideToUtf8(dll).c_str());
        }
    }

    return true;
}

void SetLevelOpenedCallback(LevelOpenedCallback cb) {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    g_levelOpenedCallback = std::move(cb);
}

void SetOutfitObservedCallback(OutfitObservedCallback cb) {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    g_outfitCallback = std::move(cb);
}

void SetGameDllLoadedCallback(GameDllLoadedCallback cb) {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    g_gameDllCallback = std::move(cb);
}

} // namespace cmo::hooks
