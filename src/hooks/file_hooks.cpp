#include "hooks/file_hooks.h"

#include "core/log.h"
#include "hooks/iat_hook.h"

#include <Windows.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>
#include <cwctype>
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

constexpr ULONG kLdrDllNotificationReasonLoaded = 1;

struct LdrUnicodeString {
    USHORT Length;
    USHORT MaximumLength;
    PWSTR Buffer;
};

struct LdrDllLoadedNotificationData {
    ULONG Flags;
    const LdrUnicodeString* FullDllName;
    const LdrUnicodeString* BaseDllName;
    PVOID DllBase;
    ULONG SizeOfImage;
};

union LdrDllNotificationData {
    LdrDllLoadedNotificationData Loaded;
};

using FnLdrDllNotification = VOID(CALLBACK*)(
    ULONG NotificationReason,
    const LdrDllNotificationData* NotificationData,
    PVOID Context);

using FnLdrRegisterDllNotification = LONG(NTAPI*)(
    ULONG Flags,
    FnLdrDllNotification NotificationFunction,
    PVOID Context,
    PVOID* Cookie);

using FnLdrUnregisterDllNotification = LONG(NTAPI*)(PVOID Cookie);

FnCreateFileW g_origCreateFileW = nullptr;
FnLoadLibraryA g_origLoadLibraryA = nullptr;
FnLoadLibraryW g_origLoadLibraryW = nullptr;
FnLoadLibraryExA g_origLoadLibraryExA = nullptr;
FnLoadLibraryExW g_origLoadLibraryExW = nullptr;

FnLdrUnregisterDllNotification g_ldrUnregister = nullptr;
PVOID g_ldrCookie = nullptr;
HANDLE g_dllCheckEvent = nullptr;
std::atomic<bool> g_stopWatcher{false};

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

bool EqualsUnicodeNameInsensitive(const LdrUnicodeString& ustr, const wchar_t* lit) {
    if (ustr.Buffer == nullptr || lit == nullptr) return false;
    const std::size_t len = ustr.Length / sizeof(wchar_t);
    const std::size_t litLen = std::wcslen(lit);
    if (len != litLen) return false;
    for (std::size_t i = 0; i < len; ++i) {
        if (std::towlower(ustr.Buffer[i]) != std::towlower(lit[i])) {
            return false;
        }
    }
    return true;
}

bool GetModulePeInfo(HMODULE mod, std::uint32_t& outTimeDateStamp, std::uint32_t& outSizeOfImage) {
    outTimeDateStamp = 0;
    outSizeOfImage = 0;
    if (mod == nullptr) return false;
    const auto* base = reinterpret_cast<const std::uint8_t*>(mod);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
    outTimeDateStamp = nt->FileHeader.TimeDateStamp;
    outSizeOfImage = nt->OptionalHeader.SizeOfImage;
    return true;
}

void HookGameModule(HMODULE mod, const char* label);

// Loader notification callback runs under the Windows loader lock:
// NEVER acquire mutexes, allocate memory, or perform file I/O here.
VOID CALLBACK LdrDllNotificationCallback(
    ULONG notificationReason,
    const LdrDllNotificationData* notificationData,
    PVOID /*context*/) {
    if (notificationReason != kLdrDllNotificationReasonLoaded || notificationData == nullptr) {
        return;
    }
    const LdrUnicodeString* baseName = notificationData->Loaded.BaseDllName;
    if (baseName == nullptr || baseName->Buffer == nullptr) {
        return;
    }
    if (EqualsUnicodeNameInsensitive(*baseName, L"tomb1.dll") ||
        EqualsUnicodeNameInsensitive(*baseName, L"tomb2.dll") ||
        EqualsUnicodeNameInsensitive(*baseName, L"tomb3.dll") ||
        EqualsUnicodeNameInsensitive(*baseName, L"tomb4.dll") ||
        EqualsUnicodeNameInsensitive(*baseName, L"tomb5.dll")) {
        if (g_dllCheckEvent != nullptr) {
            SetEvent(g_dllCheckEvent);
        }
    }
}

int ScanLoadedGameDlls(const char* source) {
    static constexpr const wchar_t* kGameDlls[5] = {
        L"tomb1.dll", L"tomb2.dll", L"tomb3.dll", L"tomb4.dll", L"tomb5.dll"
    };
    int loadedCount = 0;
    for (const wchar_t* dll : kGameDlls) {
        HMODULE mod = GetModuleHandleW(dll);
        if (mod == nullptr) continue;
        ++loadedCount;
        bool alreadyHooked = false;
        {
            std::lock_guard<std::mutex> lock(g_stateMutex);
            alreadyHooked = (g_hookedModules.count(mod) > 0);
        }
        if (!alreadyHooked) {
            const std::string name = WideToUtf8(dll);
            CMO_LOG_INFO("[Hooks] Detected loaded game DLL %s via %s", name.c_str(), source);
            HookGameModule(mod, name.c_str());
        }
    }
    return loadedCount;
}

std::atomic<int> g_expectedGameDlls{5};

DWORD WINAPI GameDllWatcherThread(LPVOID) {
    while (!g_stopWatcher.load(std::memory_order_acquire)) {
        const int hookedLoaded = ScanLoadedGameDlls("loader watcher");
        if (hookedLoaded >= g_expectedGameDlls.load(std::memory_order_relaxed)) {
            break;
        }
        if (g_dllCheckEvent != nullptr) {
            WaitForSingleObject(g_dllCheckEvent, 500);
        } else {
            Sleep(500);
        }
    }
    return 0;
}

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
        std::uint32_t ts = 0;
        std::uint32_t imgSize = 0;
        if (GetModulePeInfo(mod, ts, imgSize)) {
            CMO_LOG_INFO("[Hooks] Game DLL %s | TimeDateStamp=0x%08X | SizeOfImage=0x%08X",
                         label, ts, imgSize);
        }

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
    g_stopWatcher.store(false, std::memory_order_release);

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

    if (g_dllCheckEvent == nullptr) {
        g_dllCheckEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }

    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (ntdll != nullptr) {
        auto regFn = reinterpret_cast<FnLdrRegisterDllNotification>(
            GetProcAddress(ntdll, "LdrRegisterDllNotification"));
        g_ldrUnregister = reinterpret_cast<FnLdrUnregisterDllNotification>(
            GetProcAddress(ntdll, "LdrUnregisterDllNotification"));
        if (regFn != nullptr) {
            const LONG status = regFn(0, &LdrDllNotificationCallback, nullptr, &g_ldrCookie);
            if (status == 0) {
                CMO_LOG_INFO("[Hooks] Registered ntdll LdrRegisterDllNotification callback");
            } else {
                g_ldrCookie = nullptr;
                CMO_LOG_ERROR("[Hooks] LdrRegisterDllNotification failed (NTSTATUS=0x%08lX)", status);
            }
        } else {
            CMO_LOG_ERROR("[Hooks] LdrRegisterDllNotification export not found in ntdll.dll");
        }
    }

    wchar_t exePath[MAX_PATH] = {};
    std::string exeLabel = "host.exe";
    if (GetModuleFileNameW(exeMod, exePath, MAX_PATH) > 0) {
        exeLabel = SanitizePathForLog(exePath);
    }
    const std::string exeUpper = ToUpperAscii(exeLabel);
    if (exeUpper.find("TOMB123") != std::string::npos) {
        g_expectedGameDlls.store(3, std::memory_order_relaxed);
    } else if (exeUpper.find("TOMB456") != std::string::npos) {
        g_expectedGameDlls.store(2, std::memory_order_relaxed);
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

    const int alreadyLoaded = ScanLoadedGameDlls("startup scan");
    const int expected = g_expectedGameDlls.load(std::memory_order_relaxed);
    if (alreadyLoaded < expected) {
        HANDLE watcher = CreateThread(nullptr, 0, GameDllWatcherThread, nullptr, 0, nullptr);
        if (watcher != nullptr) {
            CloseHandle(watcher);
            CMO_LOG_INFO("[Hooks] Started game DLL watcher thread (%d/%d already loaded)", alreadyLoaded, expected);
        } else {
            CMO_LOG_ERROR("[Hooks] Failed to create game DLL watcher thread (err=%lu)", GetLastError());
        }
    }

    return true;
}

void ShutdownFileHooks(bool processTerminating) {
    g_stopWatcher.store(true, std::memory_order_release);
    if (g_dllCheckEvent != nullptr) {
        SetEvent(g_dllCheckEvent);
    }
    if (!processTerminating && g_ldrUnregister != nullptr && g_ldrCookie != nullptr) {
        g_ldrUnregister(g_ldrCookie);
        g_ldrCookie = nullptr;
    }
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
