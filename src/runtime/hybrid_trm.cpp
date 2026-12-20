#include "runtime/hybrid_trm.h"

#include "core/log.h"

#include <array>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <unordered_set>

namespace cmo::runtime {

namespace {

using FnCalcLighting = std::uint64_t (*)(
    std::uint64_t a1, std::uint64_t a2, std::uint64_t a3,
    std::uint64_t a4, std::uint64_t a5, std::uint64_t a6);

struct LightingHookSlot {
    std::uint8_t** contextPtr = nullptr; // Points to g_context global inside tombX.dll
    FnCalcLighting origFn = nullptr;
};

constexpr std::size_t kMaxSlots = 4;
std::array<LightingHookSlot, kMaxSlots> g_slots{};
std::size_t g_nextSlot = 0;

template <std::size_t SlotIdx>
std::uint64_t LightingWrapper(
    std::uint64_t a1, std::uint64_t a2, std::uint64_t a3,
    std::uint64_t a4, std::uint64_t a5, std::uint64_t a6) {
    const auto& slot = g_slots[SlotIdx];
    std::uint32_t* flagsPtr = nullptr;
    std::uint32_t savedFlags = 0;

    if (slot.contextPtr != nullptr && *slot.contextPtr != nullptr) {
        flagsPtr = reinterpret_cast<std::uint32_t*>(*slot.contextPtr + 0x854);
        savedFlags = *flagsPtr;
        *flagsPtr = savedFlags | 1u; // Temporarily enable Remastered lighting for Lara only
    }

    const std::uint64_t ret = slot.origFn(a1, a2, a3, a4, a5, a6);

    if (flagsPtr != nullptr) {
        *flagsPtr = savedFlags;
    }
    return ret;
}

constexpr std::array<FnCalcLighting, kMaxSlots> kWrappers = {
    &LightingWrapper<0>,
    &LightingWrapper<1>,
    &LightingWrapper<2>,
    &LightingWrapper<3>,
};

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

// Allocates a 16-byte RX relay stub within +/- 1.5 GB of `nearAddr` so a 5-byte E8 CALL can reach it.
std::uint8_t* AllocRelayNear(std::uintptr_t nearAddr, void* targetFn) {
    constexpr std::uintptr_t kStep = 0x10000; // 64 KB allocation granularity
    constexpr std::uintptr_t kMaxDist = 0x60000000; // 1.5 GB

    std::uint8_t* mem = nullptr;
    for (std::uintptr_t dist = kStep; dist < kMaxDist && mem == nullptr; dist += kStep) {
        const std::uintptr_t hi = (nearAddr + dist) & ~(kStep - 1);
        mem = static_cast<std::uint8_t*>(
            VirtualAlloc(reinterpret_cast<void*>(hi), 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        if (mem != nullptr) break;

        if (nearAddr > dist + kStep) {
            const std::uintptr_t lo = (nearAddr - dist) & ~(kStep - 1);
            mem = static_cast<std::uint8_t*>(
                VirtualAlloc(reinterpret_cast<void*>(lo), 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        }
    }

    if (mem == nullptr) {
        return nullptr;
    }

    // mov rax, imm64 ; jmp rax (12 bytes)
    mem[0] = 0x48;
    mem[1] = 0xB8;
    const auto fnAddr = reinterpret_cast<std::uintptr_t>(targetFn);
    std::memcpy(mem + 2, &fnAddr, sizeof(fnAddr));
    mem[10] = 0xFF;
    mem[11] = 0xE0;
    FlushInstructionCache(GetCurrentProcess(), mem, 16);
    return mem;
}

// Locates &g_context from a preceding `mov reg, qword ptr [rip+disp32]` (48/4C 8B xx disp32) before `aobAddr`.
std::uint8_t** FindContextPtrBefore(const std::uint8_t* aobAddr) {
    for (int back = 7; back <= 32; ++back) {
        const std::uint8_t* p = aobAddr - back;
        if ((p[0] == 0x48 || p[0] == 0x4C) && p[1] == 0x8B && ((p[2] & 0xC7) == 0x05)) {
            std::int32_t disp = 0;
            std::memcpy(&disp, p + 3, 4);
            const auto target = reinterpret_cast<std::uintptr_t>(p + 7) + static_cast<std::intptr_t>(disp);
            return reinterpret_cast<std::uint8_t**>(target);
        }
    }
    return nullptr;
}

// Walks backward to the function start (after 0xCC padding) before `aobAddr`.
const std::uint8_t* FindFunctionStartBefore(const std::uint8_t* textStart, const std::uint8_t* aobAddr) {
    const std::uint8_t* limit = (aobAddr - textStart > 0x80) ? (aobAddr - 0x80) : textStart;
    for (const std::uint8_t* p = aobAddr - 2; p >= limit; --p) {
        if (p[0] == 0xCC && p[1] == 0xCC) {
            const std::uint8_t* fn = p + 2;
            while (fn < aobAddr && *fn == 0xCC) ++fn;
            return fn;
        }
    }
    return nullptr;
}

void HookLaraLightingCall(
    HMODULE gameDll,
    const char* dllLabel,
    std::uint8_t* textStart,
    std::size_t textSize,
    const std::uint8_t* drawLaraTrmAob) {
    std::uint8_t** ctxPtr = FindContextPtrBefore(drawLaraTrmAob);
    const std::uint8_t* drawLaraTrmFn = FindFunctionStartBefore(textStart, drawLaraTrmAob);
    if (ctxPtr == nullptr || drawLaraTrmFn == nullptr) {
        CMO_LOG_ERROR("[Hybrid] Could not resolve g_context or DrawLaraTRM entry in %s", dllLabel);
        return;
    }

    // Find the unique E8 CALL to drawLaraTrmFn inside DrawLara.
    std::uint8_t* callToDrawLaraTrm = nullptr;
    for (std::size_t i = 0; i + 5 <= textSize; ++i) {
        if (textStart[i] == 0xE8) {
            std::int32_t disp = 0;
            std::memcpy(&disp, textStart + i + 1, 4);
            const std::uint8_t* target = textStart + i + 5 + static_cast<std::intptr_t>(disp);
            if (target == drawLaraTrmFn) {
                callToDrawLaraTrm = textStart + i;
                break;
            }
        }
    }
    if (callToDrawLaraTrm == nullptr) {
        CMO_LOG_ERROR("[Hybrid] Could not find CALL to DrawLaraTRM in %s", dllLabel);
        return;
    }

    // Locate CalculateLaraLighting CALL before callToDrawLaraTrm:
    // - In TR3, CalculateLaraLighting is at callToDrawLaraTrm - 0x08 (preceded by phd_RotYXZ CALL at -0x0D).
    // - In TR1/TR2, CalculateObjectLighting is at callToDrawLaraTrm - 0x3D (in range -0x35..-0x41).
    std::uint8_t* calcLightCall = nullptr;
    std::uint8_t* calcLightOrig = nullptr;

    if (callToDrawLaraTrm - 0x0D >= textStart &&
        callToDrawLaraTrm[-0x0D] == 0xE8 &&
        callToDrawLaraTrm[-0x08] == 0xE8) {
        std::uint8_t* cand = callToDrawLaraTrm - 0x08;
        std::int32_t disp = 0;
        std::memcpy(&disp, cand + 1, 4);
        std::uint8_t* target = cand + 5 + static_cast<std::intptr_t>(disp);
        if (target >= textStart && target < textStart + textSize) {
            calcLightCall = cand;
            calcLightOrig = target;
        }
    }

    if (calcLightCall == nullptr) {
        for (int back = 0x35; back <= 0x41; ++back) {
            if (callToDrawLaraTrm - back < textStart) break;
            std::uint8_t* cand = callToDrawLaraTrm - back;
            if (cand[0] == 0xE8) {
                std::int32_t disp = 0;
                std::memcpy(&disp, cand + 1, 4);
                std::uint8_t* target = cand + 5 + static_cast<std::intptr_t>(disp);
                if (target >= textStart && target < textStart + textSize) {
                    calcLightCall = cand;
                    calcLightOrig = target;
                    break;
                }
            }
        }
    }
    if (calcLightCall == nullptr || calcLightOrig == nullptr) {
        CMO_LOG_ERROR("[Hybrid] Could not find CalculateObjectLighting CALL before DrawLaraTRM in %s", dllLabel);
        return;
    }

    if (g_nextSlot >= kMaxSlots) {
        return;
    }
    const std::size_t slotIdx = g_nextSlot++;
    g_slots[slotIdx].contextPtr = ctxPtr;
    g_slots[slotIdx].origFn = reinterpret_cast<FnCalcLighting>(calcLightOrig);

    std::uint8_t* relay = AllocRelayNear(
        reinterpret_cast<std::uintptr_t>(calcLightCall),
        reinterpret_cast<void*>(kWrappers[slotIdx]));
    if (relay == nullptr) {
        CMO_LOG_ERROR("[Hybrid] Failed to allocate near relay for %s", dllLabel);
        return;
    }

    const std::intptr_t relDisp =
        reinterpret_cast<std::intptr_t>(relay) - reinterpret_cast<std::intptr_t>(calcLightCall + 5);
    if (relDisp < INT32_MIN || relDisp > INT32_MAX) {
        CMO_LOG_ERROR("[Hybrid] Relay out of rel32 range for %s", dllLabel);
        return;
    }

    std::uint8_t newCall[5];
    newCall[0] = 0xE8;
    const auto rel32 = static_cast<std::int32_t>(relDisp);
    std::memcpy(newCall + 1, &rel32, 4);

    if (PatchBytes(calcLightCall, newCall, sizeof(newCall))) {
        const auto dllBase = reinterpret_cast<std::uintptr_t>(gameDll);
        CMO_LOG_INFO("[Hybrid] Hooked DrawLara lighting CALL in %s at +0x%llX (orig=+0x%llX)",
                     dllLabel,
                     static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(calcLightCall) - dllBase),
                     static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(calcLightOrig) - dllBase));
    }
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
    if (opts.enableHybridTrmLara && textSize >= 20) {
        int drawPatched = 0;
        const std::uint8_t* lastHit = nullptr;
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
                    lastHit = p; // 2nd hit is always DrawLaraTRM across TR1, TR2, and TR3
                    CMO_LOG_INFO("[Hybrid] Patched TRM DrawLara/DrawHair branch in %s at +0x%llX",
                                 dllLabel,
                                 static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(jeAddr) - dllBase));
                }
            }
        }
        if (drawPatched == 0) {
            CMO_LOG_ERROR("[Hybrid] DrawLara/DrawHair AOB not found in %s (safe fallback: untouched)", dllLabel);
        } else if (lastHit != nullptr) {
            // Patch 1b: Wrap DrawLara's CalculateLaraLighting call to temporarily enable Remastered lighting for Lara only!
            HookLaraLightingCall(gameDll, dllLabel, textStart, textSize, lastHit);
        }

        // Patch 1c: DrawHairTRM Classic-mode branch
        // AOB: F6 [80..87] 54 08 00 00 01 0F 84 ?? ?? ?? ?? 48 89 6C 24 30 48 89 74 24 38
        for (std::size_t i = 0; i + 23 <= textSize; ++i) {
            const std::uint8_t* p = textStart + i;
            if (p[0] == 0xF6 && (p[1] >= 0x80 && p[1] <= 0x87) &&
                p[2] == 0x54 && p[3] == 0x08 && p[4] == 0x00 && p[5] == 0x00 && p[6] == 0x01 &&
                p[7] == 0x0F && p[8] == 0x84 &&
                p[13] == 0x48 && p[14] == 0x89 && p[15] == 0x6C && p[16] == 0x24 && p[17] == 0x30 &&
                p[18] == 0x48 && p[19] == 0x89 && p[20] == 0x74 && p[21] == 0x24 && p[22] == 0x38) {
                std::uint8_t* jeAddr = textStart + i + 7;
                if (PatchBytes(jeAddr, nops6, sizeof(nops6))) {
                    CMO_LOG_INFO("[Hybrid] Patched TRM DrawHair branch in %s at +0x%llX",
                                 dllLabel,
                                 static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(jeAddr) - dllBase));
                }
            }
        }

        // Patch 1d: Hair root position helper (short `je` before outfit ID check)
        // AOB: F6 [80..87] 54 08 00 00 01 74 ?? [48|49|4C|4D] 63 [80..BF] 48 03 00 00
        const std::uint8_t nops2[2] = {0x90, 0x90};
        for (std::size_t i = 0; i + 16 <= textSize; ++i) {
            const std::uint8_t* p = textStart + i;
            if (p[0] == 0xF6 && (p[1] >= 0x80 && p[1] <= 0x87) &&
                p[2] == 0x54 && p[3] == 0x08 && p[4] == 0x00 && p[5] == 0x00 && p[6] == 0x01 &&
                p[7] == 0x74 &&
                (p[9] == 0x48 || p[9] == 0x49 || p[9] == 0x4C || p[9] == 0x4D) &&
                p[10] == 0x63 && (p[11] >= 0x80 && p[11] <= 0xBF) &&
                p[12] == 0x48 && p[13] == 0x03 && p[14] == 0x00 && p[15] == 0x00) {
                std::uint8_t* jeAddr = textStart + i + 7;
                if (PatchBytes(jeAddr, nops2, sizeof(nops2))) {
                    CMO_LOG_INFO("[Hybrid] Patched TRM Hair root helper in %s at +0x%llX",
                                 dllLabel,
                                 static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(jeAddr) - dllBase));
                }
            }
        }
    }

    // Patch 2: Un-grey the Outfit menu option while in Classic graphics mode
    // AOB: 84 [80..BF] 54 08 00 00 75 03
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
