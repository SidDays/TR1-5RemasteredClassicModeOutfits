#include "runtime/live_swap.h"

#include "core/log.h"
#include "tr/outfit_catalog.h"

#include <Windows.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>

namespace cmo::runtime {

namespace {

struct WritableSpan {
    std::uint8_t* start = nullptr;
    std::size_t size = 0;
};

struct RuntimeBindings {
    bool resolved = false;
    HMODULE gameDll = nullptr;
    std::uint8_t* objectsBase = nullptr;
    std::size_t objectStride = 0;
    std::uintptr_t* meshesArray = nullptr; // int16_t** meshes
    std::uintptr_t* laraMeshPtrs = nullptr; // int16_t* lara.mesh_ptrs[15]
};

std::mutex g_liveMutex;
tr::PreloadManifest g_manifest;
std::string g_currentOutfitId = "default";
RuntimeBindings g_bindings;

const wchar_t* GameDllNameForVersion(tr::GameVersion v) {
    switch (v) {
        case tr::GameVersion::TR1: return L"tomb1.dll";
        case tr::GameVersion::TR2: return L"tomb2.dll";
        case tr::GameVersion::TR3: return L"tomb3.dll";
        default:                   return nullptr;
    }
}

bool IsReadableMemory(const void* ptr, std::size_t bytes) {
    if (ptr == nullptr || bytes == 0) {
        return false;
    }
    const auto addr = reinterpret_cast<std::uintptr_t>(ptr);
    if (addr < 0x10000u) {
        return false;
    }
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(ptr, &mbi, sizeof(mbi)) == 0) {
        return false;
    }
    if (mbi.State != MEM_COMMIT) {
        return false;
    }
    const DWORD prot = mbi.Protect & 0xFFu;
    const bool readable =
        prot == PAGE_READONLY || prot == PAGE_READWRITE ||
        prot == PAGE_WRITECOPY || prot == PAGE_EXECUTE_READ ||
        prot == PAGE_EXECUTE_READWRITE || prot == PAGE_EXECUTE_WRITECOPY;
    if (!readable || (mbi.Protect & PAGE_GUARD) != 0) {
        return false;
    }
    const auto regionEnd = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    return addr + bytes <= regionEnd;
}

std::vector<WritableSpan> GetWritableSections(HMODULE mod) {
    std::vector<WritableSpan> spans;
    if (mod == nullptr) {
        return spans;
    }
    auto* base = reinterpret_cast<std::uint8_t*>(mod);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
        return spans;
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) {
        return spans;
    }

    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
        if ((sec->Characteristics & IMAGE_SCN_MEM_WRITE) != 0 &&
            (sec->Characteristics & IMAGE_SCN_MEM_READ) != 0 &&
            sec->Misc.VirtualSize >= 64) {
            spans.push_back(WritableSpan{base + sec->VirtualAddress, sec->Misc.VirtualSize});
        }
    }
    return spans;
}

bool MatchesMoveableHeader(const std::uint8_t* ptr, const tr::Moveable& m) {
    std::int16_t nmeshes = 0;
    std::int16_t meshIdx = 0;
    std::int32_t boneIdx = 0;
    std::memcpy(&nmeshes, ptr + 0, 2);
    std::memcpy(&meshIdx, ptr + 2, 2);
    std::memcpy(&boneIdx, ptr + 4, 4);
    return nmeshes == static_cast<std::int16_t>(m.numMeshes) &&
           meshIdx == static_cast<std::int16_t>(m.startingMesh) &&
           boneIdx == static_cast<std::int32_t>(m.meshTree);
}

bool FindObjectsArray(
    const std::vector<WritableSpan>& spans,
    const std::vector<tr::Moveable>& laraMoveables,
    std::uint8_t*& outBase,
    std::size_t& outStride) {
    if (laraMoveables.size() < 2) {
        return false;
    }

    // Find moveable 0 (LARA) as anchor.
    const tr::Moveable* anchor = nullptr;
    for (const auto& m : laraMoveables) {
        if (m.objectId == 0) {
            anchor = &m;
            break;
        }
    }
    if (anchor == nullptr) {
        return false;
    }

    const std::size_t requiredMatches = (std::min)(laraMoveables.size(), std::size_t{4});

    for (const auto& span : spans) {
        if (span.size < 256) continue;
        for (std::size_t off = 0; off + 8 <= span.size; off += 4) {
            if (!MatchesMoveableHeader(span.start + off, *anchor)) {
                continue;
            }
            for (std::size_t stride = 32; stride <= 160; stride += 8) {
                std::size_t matched = 0;
                bool valid = true;
                for (const auto& m : laraMoveables) {
                    const std::size_t entryOff = off + static_cast<std::size_t>(m.objectId) * stride;
                    if (entryOff + 8 > span.size) {
                        valid = false;
                        break;
                    }
                    if (MatchesMoveableHeader(span.start + entryOff, m)) {
                        ++matched;
                    }
                }
                if (valid && matched >= requiredMatches) {
                    outBase = span.start + off;
                    outStride = stride;
                    return true;
                }
            }
        }
    }
    return false;
}

bool CheckMeshesCandidate(const std::uintptr_t* cand, const std::vector<std::uint32_t>& meshPtrs) {
    const std::size_t checkCount = (std::min)(meshPtrs.size(), std::size_t{32});
    if (checkCount < 8) {
        return false;
    }
    if (!IsReadableMemory(cand, meshPtrs.size() * sizeof(std::uintptr_t))) {
        return false;
    }
    const std::uintptr_t p0 = cand[0];
    if (p0 < 0x10000u) {
        return false;
    }
    const std::uint32_t off0 = meshPtrs[0];
    int nonZeroDeltas = 0;
    for (std::size_t i = 1; i < checkCount; ++i) {
        const std::uintptr_t expected = p0 + static_cast<std::uintptr_t>(meshPtrs[i] - off0);
        if (cand[i] != expected) {
            return false;
        }
        if (meshPtrs[i] != off0) {
            ++nonZeroDeltas;
        }
    }
    return nonZeroDeltas >= 4;
}

std::uintptr_t* FindMeshesArray(
    const std::vector<WritableSpan>& spans,
    const std::vector<std::uint32_t>& meshPtrs) {
    if (meshPtrs.size() < 16) {
        return nullptr;
    }

    // 1. Check inline global array in .data/.bss (int16_t* meshes[MAX_MESHES]).
    for (const auto& span : spans) {
        const std::size_t minBytes = meshPtrs.size() * sizeof(std::uintptr_t);
        if (span.size < minBytes) continue;
        for (std::size_t off = 0; off + minBytes <= span.size; off += 8) {
            auto* cand = reinterpret_cast<std::uintptr_t*>(span.start + off);
            if (CheckMeshesCandidate(cand, meshPtrs)) {
                return cand;
            }
        }
    }

    // 2. Check global pointer in .data/.bss (int16_t** meshes) pointing to heap array.
    for (const auto& span : spans) {
        for (std::size_t off = 0; off + 8 <= span.size; off += 8) {
            std::uintptr_t ptrVal = 0;
            std::memcpy(&ptrVal, span.start + off, sizeof(ptrVal));
            if (ptrVal < 0x10000u || (ptrVal & 7u) != 0) {
                continue;
            }
            auto* cand = reinterpret_cast<std::uintptr_t*>(ptrVal);
            if (CheckMeshesCandidate(cand, meshPtrs)) {
                return cand;
            }
        }
    }

    return nullptr;
}

std::uint32_t GetBodySlotForGame(const tr::PreloadManifest& manifest) {
    if (manifest.version == tr::GameVersion::TR3) {
        auto it = manifest.outfits.find("default");
        if (it != manifest.outfits.end() && it->second.slotStartingMesh.count(315) > 0) {
            return 315; // LARA_SKIN
        }
    }
    return 0; // LARA
}

std::uintptr_t* FindLaraMeshPtrs(
    const std::vector<WritableSpan>& spans,
    const std::uintptr_t* meshesArray,
    std::size_t totalMeshes,
    std::uint16_t activeBaseMesh) {
    if (meshesArray == nullptr || static_cast<std::size_t>(activeBaseMesh) + 15 > totalMeshes) {
        return nullptr;
    }

    // Body limb indices that are never replaced by weapons (hips, calves, feet, upper/lower arms).
    static constexpr std::array<std::size_t, 9> kStableLimbs = {0, 2, 3, 5, 6, 8, 9, 11, 12};

    for (const auto& span : spans) {
        if (span.size < 15 * sizeof(std::uintptr_t)) continue;
        for (std::size_t off = 0; off + 15 * sizeof(std::uintptr_t) <= span.size; off += 8) {
            auto* cand = reinterpret_cast<std::uintptr_t*>(span.start + off);
            // Don't accidentally match inside meshesArray itself!
            if (cand == meshesArray + activeBaseMesh) {
                continue;
            }
            bool allMatch = true;
            for (std::size_t idx : kStableLimbs) {
                if (cand[idx] != meshesArray[activeBaseMesh + idx]) {
                    allMatch = false;
                    break;
                }
            }
            if (allMatch) {
                return cand;
            }
        }
    }
    return nullptr;
}

bool EnsureBindingsLocked() {
    if (g_bindings.resolved) {
        return true;
    }
    if (g_manifest.version == tr::GameVersion::Unknown || g_manifest.meshPointers.empty()) {
        return false;
    }

    const wchar_t* dllName = GameDllNameForVersion(g_manifest.version);
    if (dllName == nullptr) {
        return false;
    }

    HMODULE mod = GetModuleHandleW(dllName);
    if (mod == nullptr) {
        return false;
    }

    const auto spans = GetWritableSections(mod);
    if (spans.empty()) {
        return false;
    }

    std::uint8_t* objBase = nullptr;
    std::size_t objStride = 0;
    if (!FindObjectsArray(spans, g_manifest.originalLaraMoveables, objBase, objStride)) {
        CMO_LOG_INFO("[LiveSwap] Could not locate objects[] in %s yet.", tr::GameVersionName(g_manifest.version));
        return false;
    }

    std::uintptr_t* meshesArr = FindMeshesArray(spans, g_manifest.meshPointers);
    if (meshesArr == nullptr) {
        CMO_LOG_INFO("[LiveSwap] Found objects[] (stride=%zu), but could not locate meshes[].", objStride);
        return false;
    }

    const std::uint32_t bodySlot = GetBodySlotForGame(g_manifest);
    std::uint16_t activeBaseMesh = 0;
    auto curIt = g_manifest.outfits.find(g_currentOutfitId);
    if (curIt != g_manifest.outfits.end() && curIt->second.slotStartingMesh.count(bodySlot) > 0) {
        activeBaseMesh = curIt->second.slotStartingMesh.at(bodySlot);
    } else if (auto defIt = g_manifest.outfits.find("default");
               defIt != g_manifest.outfits.end() && defIt->second.slotStartingMesh.count(bodySlot) > 0) {
        activeBaseMesh = defIt->second.slotStartingMesh.at(bodySlot);
    }

    std::uintptr_t* laraPtrs = FindLaraMeshPtrs(spans, meshesArr, g_manifest.meshPointers.size(), activeBaseMesh);
    if (laraPtrs == nullptr) {
        CMO_LOG_INFO("[LiveSwap] Found objects[] (stride=%zu) & meshes[], but could not locate lara.mesh_ptrs[15].",
                     objStride);
        return false;
    }

    g_bindings.resolved = true;
    g_bindings.gameDll = mod;
    g_bindings.objectsBase = objBase;
    g_bindings.objectStride = objStride;
    g_bindings.meshesArray = meshesArr;
    g_bindings.laraMeshPtrs = laraPtrs;

    const auto dllBase = reinterpret_cast<std::uintptr_t>(mod);
    CMO_LOG_INFO("[LiveSwap] Auto-bound %s structs: objects=+0x%llX (stride=%zu), lara.mesh_ptrs=+0x%llX",
                 tr::GameVersionName(g_manifest.version),
                 static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(objBase) - dllBase),
                 objStride,
                 static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(laraPtrs) - dllBase));
    return true;
}

} // namespace

void OnLevelPreloaded(tr::PreloadManifest manifest, const std::string& initialActiveOutfitId) {
    std::lock_guard<std::mutex> lock(g_liveMutex);
    g_manifest = std::move(manifest);
    g_currentOutfitId = (!initialActiveOutfitId.empty() && g_manifest.outfits.count(initialActiveOutfitId) > 0)
                            ? initialActiveOutfitId
                            : "default";
    g_bindings = RuntimeBindings{};
}

bool TryLiveSwapOutfit(const std::string& outfitIdOrTrm) {
    std::lock_guard<std::mutex> lock(g_liveMutex);
    if (g_manifest.version == tr::GameVersion::Unknown || g_manifest.outfits.empty()) {
        return false;
    }

    std::string targetId = tr::NormalizeOutfitId(outfitIdOrTrm);
    if (targetId.empty() || g_manifest.outfits.count(targetId) == 0) {
        // Fallback to level's original outfit when the selected outfit has no classic asset.
        CMO_LOG_INFO("[LiveSwap] No preloaded classic asset for '%s' in %s; falling back to level default.",
                     targetId.c_str(), tr::GameVersionName(g_manifest.version));
        targetId = "default";
    }

    if (targetId == g_currentOutfitId && g_bindings.resolved) {
        return true;
    }

    if (!EnsureBindingsLocked()) {
        return false;
    }

    const auto& oldOutfit = g_manifest.outfits.at(g_currentOutfitId);
    const auto& newOutfit = g_manifest.outfits.at(targetId);
    const auto& defaultOutfit = g_manifest.outfits.at("default");

    const std::uint32_t bodySlot = GetBodySlotForGame(g_manifest);
    const auto newBodyIt = newOutfit.slotStartingMesh.find(bodySlot);
    const std::uint16_t newBodyStart =
        (newBodyIt != newOutfit.slotStartingMesh.end()) ? newBodyIt->second
                                                        : defaultOutfit.slotStartingMesh.at(bodySlot);

    // 1. Update objects[objId].mesh_index for all Lara moveables so future weapon draws/holsters use the new outfit.
    for (const auto& [objId, defStart] : defaultOutfit.slotStartingMesh) {
        const auto newIt = newOutfit.slotStartingMesh.find(objId);
        const std::uint16_t targetStart = (newIt != newOutfit.slotStartingMesh.end()) ? newIt->second : defStart;
        std::uint8_t* objEntry = g_bindings.objectsBase + static_cast<std::size_t>(objId) * g_bindings.objectStride;
        const auto meshIdx16 = static_cast<std::int16_t>(targetStart);
        std::memcpy(objEntry + 2, &meshIdx16, sizeof(meshIdx16));
    }

    // 2. Update lara.mesh_ptrs[0..14] immediately, preserving any currently drawn weapon mesh slot!
    const std::size_t totalMeshes = g_manifest.meshPointers.size();
    for (std::size_t limb = 0; limb < 15; ++limb) {
        const std::uintptr_t curPtr = g_bindings.laraMeshPtrs[limb];

        // Identify which moveable slot (body, pistols, shotgun, uzis, etc.) currently owns this limb.
        std::uint32_t matchedSlot = bodySlot;
        for (const auto& [objId, oldStart] : oldOutfit.slotStartingMesh) {
            if (static_cast<std::size_t>(oldStart) + limb < totalMeshes &&
                g_bindings.meshesArray[oldStart + limb] == curPtr) {
                matchedSlot = objId;
                break;
            }
        }

        std::uint16_t targetSlotStart = newBodyStart;
        if (auto it = newOutfit.slotStartingMesh.find(matchedSlot); it != newOutfit.slotStartingMesh.end()) {
            targetSlotStart = it->second;
        } else if (matchedSlot != bodySlot) {
            // If donor lacks this weapon slot (e.g., Gym outfit while holding pistols), keep default weapon mesh.
            if (auto defIt = defaultOutfit.slotStartingMesh.find(matchedSlot);
                defIt != defaultOutfit.slotStartingMesh.end()) {
                targetSlotStart = defIt->second;
            }
        }

        if (static_cast<std::size_t>(targetSlotStart) + limb < totalMeshes) {
            g_bindings.laraMeshPtrs[limb] = g_bindings.meshesArray[targetSlotStart + limb];
        }
    }

    g_currentOutfitId = targetId;
    CMO_LOG_INFO("[LiveSwap] Swapped live in-level Classic outfit -> '%s'!", targetId.c_str());
    return true;
}

} // namespace cmo::runtime
