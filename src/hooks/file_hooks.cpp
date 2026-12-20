#include "hooks/file_hooks.h"

#include "core/log.h"
#include "hooks/iat_hook.h"

#include <Windows.h>
#include <algorithm>
#include <cctype>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace cmo::hooks {

namespace {

struct VirtualFile {
    std::vector<std::uint8_t> data;
    std::size_t cursor = 0;
    std::string relPath;
};

struct TrackedHandle {
    std::string relPath;
    std::uint64_t totalReadBytes = 0;
    std::uint32_t readCalls = 0;
    bool isLevel = false;
};

using FnCreateFileW = HANDLE(WINAPI*)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
using FnReadFile = BOOL(WINAPI*)(HANDLE, LPVOID, DWORD, LPDWORD, LPOVERLAPPED);
using FnGetFileSizeEx = BOOL(WINAPI*)(HANDLE, PLARGE_INTEGER);
using FnSetFilePointerEx = BOOL(WINAPI*)(HANDLE, LARGE_INTEGER, PLARGE_INTEGER, DWORD);
using FnCloseHandle = BOOL(WINAPI*)(HANDLE);
using FnLoadLibraryA = HMODULE(WINAPI*)(LPCSTR);
using FnLoadLibraryExA = HMODULE(WINAPI*)(LPCSTR, HANDLE, DWORD);
using FnLoadLibraryExW = HMODULE(WINAPI*)(LPCWSTR, HANDLE, DWORD);

FnCreateFileW g_origCreateFileW = nullptr;
FnReadFile g_origReadFile = nullptr;
FnGetFileSizeEx g_origGetFileSizeEx = nullptr;
FnSetFilePointerEx g_origSetFilePointerEx = nullptr;
FnCloseHandle g_origCloseHandle = nullptr;
FnLoadLibraryA g_origLoadLibraryA = nullptr;
FnLoadLibraryExA g_origLoadLibraryExA = nullptr;
FnLoadLibraryExW g_origLoadLibraryExW = nullptr;

std::wstring g_gameDirLower;
std::mutex g_stateMutex;
std::unordered_map<HANDLE, VirtualFile> g_virtualFiles;
std::unordered_map<HANDLE, TrackedHandle> g_trackedHandles;
std::unordered_set<HMODULE> g_hookedModules;
LevelInterceptCallback g_levelCallback;
LevelOpenedCallback g_levelOpenedCallback;
OutfitObservedCallback g_outfitCallback;
GameDllLoadedCallback g_gameDllCallback;
std::string g_lastObservedOutfitTrm;

// Guard against recursive hook re-entry while our own code reads files.
thread_local bool t_inHook = false;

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
    if (str.size() < sufLen) {
        return false;
    }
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
    if (rawPath == nullptr) {
        return {};
    }
    std::wstring path(rawPath);
    if (path.rfind(L"\\\\?\\", 0) == 0) {
        path = path.substr(4);
    }
    std::wstring lower = ToLowerWide(path);
    if (!g_gameDirLower.empty() && lower.rfind(g_gameDirLower, 0) == 0) {
        std::size_t start = g_gameDirLower.size();
        while (start < path.size() && (path[start] == L'\\' || path[start] == L'/')) {
            ++start;
        }
        return WideToUtf8(path.substr(start));
    }
    // Outside game directory: return basename only so no user profile or drive paths leak into logs.
    const auto pos = path.find_last_of(L"\\/");
    return WideToUtf8(pos != std::wstring::npos ? path.substr(pos + 1) : path);
}

bool IsClassicLevelFile(const std::string& relPath) {
    return EndsWithInsensitive(relPath, ".PHD") || EndsWithInsensitive(relPath, ".TR2");
}

bool IsOutfitTrmFile(const std::string& relPath, std::string& outFileName) {
    if (!EndsWithInsensitive(relPath, ".TRM")) {
        return false;
    }
    const auto pos = relPath.find_last_of("\\/");
    const std::string base = pos != std::wstring::npos ? relPath.substr(pos + 1) : relPath;
    const std::string upper = ToUpperAscii(base);
    if (upper.rfind("OUTFIT_", 0) != 0) {
        return false;
    }
    if (upper == "OUTFIT_HAIR.TRM" || upper.rfind("OUTFIT_HANDS_", 0) == 0) {
        return false;
    }
    outFileName = base;
    return true;
}

bool IsGameDllName(const std::string& name) {
    const auto pos = name.find_last_of("\\/");
    const std::string base = ToUpperAscii(pos != std::string::npos ? name.substr(pos + 1) : name);
    return base == "TOMB1.DLL" || base == "TOMB2.DLL" || base == "TOMB3.DLL";
}

void HookGameModuleFileIo(HMODULE mod, const char* label);

HANDLE WINAPI Hook_CreateFileW(
    LPCWSTR lpFileName,
    DWORD dwDesiredAccess,
    DWORD dwShareMode,
    LPSECURITY_ATTRIBUTES lpSecurityAttributes,
    DWORD dwCreationDisposition,
    DWORD dwFlagsAndAttributes,
    HANDLE hTemplateFile) {
    HANDLE handle = g_origCreateFileW(
        lpFileName, dwDesiredAccess, dwShareMode, lpSecurityAttributes,
        dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile);

    if (t_inHook || handle == INVALID_HANDLE_VALUE || lpFileName == nullptr) {
        return handle;
    }

    const bool isReadOnly = (dwDesiredAccess & GENERIC_READ) != 0 && (dwDesiredAccess & GENERIC_WRITE) == 0;
    if (!isReadOnly) {
        return handle;
    }

    t_inHook = true;
    const std::string relPath = SanitizePathForLog(lpFileName);

    std::string outfitTrm;
    if (IsOutfitTrmFile(relPath, outfitTrm)) {
        OutfitObservedCallback outfitCbCopy;
        {
            std::lock_guard<std::mutex> lock(g_stateMutex);
            g_lastObservedOutfitTrm = outfitTrm;
            outfitCbCopy = g_outfitCallback;
        }
        CMO_LOG_INFO("[IO] Observed outfit TRM open: %s", relPath.c_str());
        if (outfitCbCopy) {
            outfitCbCopy(outfitTrm);
        }
    } else if (IsClassicLevelFile(relPath)) {
        LARGE_INTEGER fileSize = {};
        const BOOL gotSize = g_origGetFileSizeEx(handle, &fileSize);
        CMO_LOG_INFO("[IO] Opened classic level: %s (size=%lld bytes)",
                     relPath.c_str(), gotSize ? fileSize.QuadPart : -1LL);

        LevelInterceptCallback cbCopy;
        LevelOpenedCallback openedCbCopy;
        {
            std::lock_guard<std::mutex> lock(g_stateMutex);
            cbCopy = g_levelCallback;
            openedCbCopy = g_levelOpenedCallback;
        }
        if (openedCbCopy) {
            openedCbCopy(relPath);
        }

        bool servedVirtual = false;
        if (cbCopy && gotSize && fileSize.QuadPart > 0 && fileSize.QuadPart < 64LL * 1024 * 1024) {
            std::vector<std::uint8_t> raw(static_cast<std::size_t>(fileSize.QuadPart));
            DWORD totalRead = 0;
            bool readOk = true;
            while (totalRead < raw.size()) {
                DWORD chunkRead = 0;
                const DWORD toRead = static_cast<DWORD>(raw.size() - totalRead);
                if (!g_origReadFile(handle, raw.data() + totalRead, toRead, &chunkRead, nullptr) || chunkRead == 0) {
                    readOk = false;
                    break;
                }
                totalRead += chunkRead;
            }
            // Reset real file pointer in case callback declines to patch.
            LARGE_INTEGER zero = {};
            g_origSetFilePointerEx(handle, zero, nullptr, FILE_BEGIN);

            if (readOk) {
                std::vector<std::uint8_t> patched;
                if (cbCopy(relPath, raw, patched) && !patched.empty()) {
                    std::lock_guard<std::mutex> lock(g_stateMutex);
                    g_virtualFiles[handle] = VirtualFile{std::move(patched), 0, relPath};
                    servedVirtual = true;
                    CMO_LOG_INFO("[IO] Serving patched in-memory buffer for %s (%zu bytes)",
                                 relPath.c_str(), g_virtualFiles[handle].data.size());
                }
            }
        }

        if (!servedVirtual) {
            std::lock_guard<std::mutex> lock(g_stateMutex);
            g_trackedHandles[handle] = TrackedHandle{relPath, 0, 0, true};
        }
    }

    t_inHook = false;
    return handle;
}

BOOL WINAPI Hook_ReadFile(
    HANDLE hFile,
    LPVOID lpBuffer,
    DWORD nNumberOfBytesToRead,
    LPDWORD lpNumberOfBytesRead,
    LPOVERLAPPED lpOverlapped) {
    if (!t_inHook && lpOverlapped == nullptr) {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        auto vit = g_virtualFiles.find(hFile);
        if (vit != g_virtualFiles.end()) {
            VirtualFile& vf = vit->second;
            const std::size_t remaining = vf.cursor < vf.data.size() ? (vf.data.size() - vf.cursor) : 0;
            const std::size_t toCopy = (std::min)(remaining, static_cast<std::size_t>(nNumberOfBytesToRead));
            if (toCopy > 0 && lpBuffer != nullptr) {
                std::memcpy(lpBuffer, vf.data.data() + vf.cursor, toCopy);
                vf.cursor += toCopy;
            }
            if (lpNumberOfBytesRead != nullptr) {
                *lpNumberOfBytesRead = static_cast<DWORD>(toCopy);
            }
            return TRUE;
        }
    }

    const BOOL ok = g_origReadFile(hFile, lpBuffer, nNumberOfBytesToRead, lpNumberOfBytesRead, lpOverlapped);
    if (!t_inHook && ok && lpNumberOfBytesRead != nullptr) {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        auto tit = g_trackedHandles.find(hFile);
        if (tit != g_trackedHandles.end()) {
            tit->second.totalReadBytes += *lpNumberOfBytesRead;
            tit->second.readCalls += 1;
        }
    }
    return ok;
}

BOOL WINAPI Hook_GetFileSizeEx(HANDLE hFile, PLARGE_INTEGER lpFileSize) {
    if (!t_inHook && lpFileSize != nullptr) {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        auto vit = g_virtualFiles.find(hFile);
        if (vit != g_virtualFiles.end()) {
            lpFileSize->QuadPart = static_cast<LONGLONG>(vit->second.data.size());
            return TRUE;
        }
    }
    return g_origGetFileSizeEx(hFile, lpFileSize);
}

BOOL WINAPI Hook_SetFilePointerEx(
    HANDLE hFile,
    LARGE_INTEGER liDistanceToMove,
    PLARGE_INTEGER lpNewFilePointer,
    DWORD dwMoveMethod) {
    if (!t_inHook) {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        auto vit = g_virtualFiles.find(hFile);
        if (vit != g_virtualFiles.end()) {
            VirtualFile& vf = vit->second;
            LONGLONG basePos = 0;
            if (dwMoveMethod == FILE_BEGIN) {
                basePos = 0;
            } else if (dwMoveMethod == FILE_CURRENT) {
                basePos = static_cast<LONGLONG>(vf.cursor);
            } else if (dwMoveMethod == FILE_END) {
                basePos = static_cast<LONGLONG>(vf.data.size());
            } else {
                SetLastError(ERROR_INVALID_PARAMETER);
                return FALSE;
            }
            const LONGLONG nextPos = basePos + liDistanceToMove.QuadPart;
            if (nextPos < 0) {
                SetLastError(ERROR_NEGATIVE_SEEK);
                return FALSE;
            }
            vf.cursor = static_cast<std::size_t>(nextPos);
            if (lpNewFilePointer != nullptr) {
                lpNewFilePointer->QuadPart = nextPos;
            }
            return TRUE;
        }
    }
    return g_origSetFilePointerEx(hFile, liDistanceToMove, lpNewFilePointer, dwMoveMethod);
}

BOOL WINAPI Hook_CloseHandle(HANDLE hObject) {
    if (!t_inHook) {
        TrackedHandle closedInfo;
        bool logClosed = false;
        {
            std::lock_guard<std::mutex> lock(g_stateMutex);
            g_virtualFiles.erase(hObject);
            auto tit = g_trackedHandles.find(hObject);
            if (tit != g_trackedHandles.end()) {
                closedInfo = std::move(tit->second);
                g_trackedHandles.erase(tit);
                logClosed = true;
            }
        }
        if (logClosed) {
            t_inHook = true;
            CMO_LOG_INFO("[IO] Closed classic level: %s (read %llu bytes across %u ReadFile calls)",
                         closedInfo.relPath.c_str(),
                         static_cast<unsigned long long>(closedInfo.totalReadBytes),
                         closedInfo.readCalls);
            t_inHook = false;
        }
    }
    return g_origCloseHandle(hObject);
}

HMODULE WINAPI Hook_LoadLibraryA(LPCSTR lpLibFileName) {
    HMODULE mod = g_origLoadLibraryA(lpLibFileName);
    if (!t_inHook && mod != nullptr && lpLibFileName != nullptr && IsGameDllName(lpLibFileName)) {
        t_inHook = true;
        HookGameModuleFileIo(mod, lpLibFileName);
        t_inHook = false;
    }
    return mod;
}

HMODULE WINAPI Hook_LoadLibraryExA(LPCSTR lpLibFileName, HANDLE hFile, DWORD dwFlags) {
    HMODULE mod = g_origLoadLibraryExA(lpLibFileName, hFile, dwFlags);
    if (!t_inHook && mod != nullptr && lpLibFileName != nullptr && IsGameDllName(lpLibFileName)) {
        t_inHook = true;
        HookGameModuleFileIo(mod, lpLibFileName);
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
            HookGameModuleFileIo(mod, name.c_str());
            t_inHook = false;
        }
    }
    return mod;
}

void HookGameModuleFileIo(HMODULE mod, const char* label) {
    if (mod == nullptr) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        if (g_hookedModules.count(mod) > 0) {
            return;
        }
        g_hookedModules.insert(mod);
    }

    int count = 0;
    count += HookModuleImport(mod, "KERNEL32.dll", "CreateFileW", reinterpret_cast<void*>(&Hook_CreateFileW),
                              reinterpret_cast<void**>(&g_origCreateFileW)) ? 1 : 0;
    count += HookModuleImport(mod, "KERNEL32.dll", "ReadFile", reinterpret_cast<void*>(&Hook_ReadFile),
                              reinterpret_cast<void**>(&g_origReadFile)) ? 1 : 0;
    count += HookModuleImport(mod, "KERNEL32.dll", "GetFileSizeEx", reinterpret_cast<void*>(&Hook_GetFileSizeEx),
                              reinterpret_cast<void**>(&g_origGetFileSizeEx)) ? 1 : 0;
    count += HookModuleImport(mod, "KERNEL32.dll", "SetFilePointerEx", reinterpret_cast<void*>(&Hook_SetFilePointerEx),
                              reinterpret_cast<void**>(&g_origSetFilePointerEx)) ? 1 : 0;
    count += HookModuleImport(mod, "KERNEL32.dll", "CloseHandle", reinterpret_cast<void*>(&Hook_CloseHandle),
                              reinterpret_cast<void**>(&g_origCloseHandle)) ? 1 : 0;

    CMO_LOG_INFO("[Hooks] Installed %d/5 file-I/O IAT hooks in %s", count, label);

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
    if (exeMod == nullptr) {
        return false;
    }

    // Seed originals directly from kernel32.dll so hooks are always callable even before every module is patched.
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    if (k32 != nullptr) {
        g_origCreateFileW = reinterpret_cast<FnCreateFileW>(GetProcAddress(k32, "CreateFileW"));
        g_origReadFile = reinterpret_cast<FnReadFile>(GetProcAddress(k32, "ReadFile"));
        g_origGetFileSizeEx = reinterpret_cast<FnGetFileSizeEx>(GetProcAddress(k32, "GetFileSizeEx"));
        g_origSetFilePointerEx = reinterpret_cast<FnSetFilePointerEx>(GetProcAddress(k32, "SetFilePointerEx"));
        g_origCloseHandle = reinterpret_cast<FnCloseHandle>(GetProcAddress(k32, "CloseHandle"));
        g_origLoadLibraryA = reinterpret_cast<FnLoadLibraryA>(GetProcAddress(k32, "LoadLibraryA"));
        g_origLoadLibraryExA = reinterpret_cast<FnLoadLibraryExA>(GetProcAddress(k32, "LoadLibraryExA"));
        g_origLoadLibraryExW = reinterpret_cast<FnLoadLibraryExW>(GetProcAddress(k32, "LoadLibraryExW"));
    }

    HookGameModuleFileIo(exeMod, "tomb123.exe");

    int libHooks = 0;
    libHooks += HookModuleImport(exeMod, "KERNEL32.dll", "LoadLibraryA", reinterpret_cast<void*>(&Hook_LoadLibraryA),
                                 reinterpret_cast<void**>(&g_origLoadLibraryA)) ? 1 : 0;
    libHooks += HookModuleImport(exeMod, "KERNEL32.dll", "LoadLibraryExA", reinterpret_cast<void*>(&Hook_LoadLibraryExA),
                                 reinterpret_cast<void**>(&g_origLoadLibraryExA)) ? 1 : 0;
    libHooks += HookModuleImport(exeMod, "KERNEL32.dll", "LoadLibraryExW", reinterpret_cast<void*>(&Hook_LoadLibraryExW),
                                 reinterpret_cast<void**>(&g_origLoadLibraryExW)) ? 1 : 0;
    CMO_LOG_INFO("[Hooks] Installed %d/3 LoadLibrary IAT hooks in tomb123.exe", libHooks);

    // Also hook tomb1/2/3.dll if any of them were already loaded before our worker thread ran.
    for (const wchar_t* dll : {L"tomb1.dll", L"tomb2.dll", L"tomb3.dll"}) {
        if (HMODULE mod = GetModuleHandleW(dll); mod != nullptr) {
            HookGameModuleFileIo(mod, WideToUtf8(dll).c_str());
        }
    }

    return true;
}

void SetLevelInterceptCallback(LevelInterceptCallback cb) {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    g_levelCallback = std::move(cb);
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

std::string GetLastObservedOutfitTrm() {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    return g_lastObservedOutfitTrm;
}

} // namespace cmo::hooks
