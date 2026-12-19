#include "runtime/hybrid_trm.h"

#include "core/log.h"

#include <cstdint>
#include <cstring>
#include <mutex>
#include <unordered_set>

namespace cmo::runtime {

namespace {

std::mutex g_patchMutex;
std::unordered_set<HMODULE> g_patchedDlls;

bool PatchBytes(std::uint8_t* addr, const std::uint8_t* bytes, std::size_t len) {
    DWORD oldProtect = 0;
    if (!VirtualProtect(addr, len, PAGE_EXECUTE_READWRITE, &oldProtect)) {
        return false;
    }
    std::memcpy(addr, bytes, len);
    FlushInstructionCache(GetCurrentProcess(), addr, len);
    DWORD dummy = 0;
    VirtualProtect(addr, len, oldProtect, &dummy);
    return true;
}

bool GetTextSection(HMODULE mod, std::uint8_t*& outStart, std::size_t& outSize) {
    auto* base = reinterpret_cast<std::uint8_t*>(mod);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;

    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
        if ((sec->Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0 && sec->Misc.VirtualSize >= 64) {
            outStart = base + sec->VirtualAddress;
            outSize = sec->Misc.VirtualSize;
            return true;
        }
    }
    return false;
}

} // namespace

void ApplyHybridPatchesToGameDll(HMODULE gameDll, const char* dllLabel, const HybridPatchOptions& opts) {
    if (gameDll == nullptr || (!opts.enableHybridTrmLara && !opts.enableOutfitMenuInClassic)) {
        return;
    }

    {
        std::lock_guard<std::mutex> lock(g_patchMutex);
        if (g_patchedDlls.count(gameDll) > 0) {
            return;
        }
        g_patchedDlls.insert(gameDll);
    }

    std::uint8_t* textStart = nullptr;
    std::size_t textSize = 0;
    if (!GetTextSection(gameDll, textStart, textSize)) {
        CMO_LOG_ERROR("[Hybrid] Could not locate .text section in %s", dllLabel);
        return;
    }

    const auto dllBase = reinterpret_cast<std::uintptr_t>(gameDll);

    // Patch 1: DrawLara & DrawHair Classic-mode branch
    // AOB: F6 [80..87] 54 08 00 00 01 0F 84 ?? ?? ?? ?? [48|49|4C|4D] 63 [80..BF] 48 03 00 00
    //      test byte ptr [reg+0x854], 1 ; je <classic> ; movsxd reg, dword ptr [reg+0x348]
    if (opts.enableHybridTrmLara && textSize >= 20) {
        int drawPatched = 0;
        const std::uint8_t nops6[6] = {0x90, 0x90, 0x90, 0x90, 0x90, 0x90};
        for (std::size_t i = 0; i + 20 <= textSize; ++i) {
            const std::uint8_t* p = textStart + i;
            if (p[0] == 0xF6 && (p[1] >= 0x80 && p[1] <= 0x87) &&
                p[2] == 0x54 && p[3] == 0x08 && p[4] == 0x00 && p[5] == 0x00 && p[6] == 0x01 &&
                p[7] == 0x0F && p[8] == 0x84 &&
                (p[13] == 0x48 || p[13] == 0x49 || p[13] == 0x4C || p[13] == 0x4D) &&
                p[14] == 0x63 && (p[15] >= 0x80 && p[15] <= 0xBF) &&
                p[16] == 0x48 && p[17] == 0x03 && p[18] == 0x00 && p[19] == 0x00) {
                std::uint8_t* jeAddr = textStart + i + 7;
                if (PatchBytes(jeAddr, nops6, sizeof(nops6))) {
                    ++drawPatched;
                    CMO_LOG_INFO("[Hybrid] Patched TRM DrawLara/DrawHair branch in %s at +0x%llX",
                                 dllLabel,
                                 static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(jeAddr) - dllBase));
                }
            }
        }
        if (drawPatched == 0) {
            CMO_LOG_ERROR("[Hybrid] DrawLara/DrawHair AOB not found in %s (safe fallback: untouched)", dllLabel);
        }
    }

    // Patch 2: Un-grey the Outfit menu option while in Classic graphics mode
    // AOB: 84 [80..BF] 54 08 00 00 75 03
    //      test byte ptr [reg+0x854], reg8 ; jne +3 (skip clearing enabled flag)
    if (opts.enableOutfitMenuInClassic && textSize >= 8) {
        int menuPatched = 0;
        const std::uint8_t jmpShort[2] = {0xEB, 0x03};
        for (std::size_t i = 0; i + 8 <= textSize; ++i) {
            const std::uint8_t* p = textStart + i;
            if (p[0] == 0x84 && (p[1] >= 0x80 && p[1] <= 0xBF) &&
                p[2] == 0x54 && p[3] == 0x08 && p[4] == 0x00 && p[5] == 0x00 &&
                p[6] == 0x75 && p[7] == 0x03) {
                std::uint8_t* jneAddr = textStart + i + 6;
                if (PatchBytes(jneAddr, jmpShort, sizeof(jmpShort))) {
                    ++menuPatched;
                    CMO_LOG_INFO("[Hybrid] Un-greyed Outfit menu in Classic mode in %s at +0x%llX",
                                 dllLabel,
                                 static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(jneAddr) - dllBase));
                }
            }
        }
        if (menuPatched == 0) {
            CMO_LOG_ERROR("[Hybrid] Outfit menu Classic-mode AOB not found in %s", dllLabel);
        }
    }
}

} // namespace cmo::runtime
