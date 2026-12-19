#include "runtime/live_swap.h"

#include "core/log.h"
#include "tr/outfit_catalog.h"

#include <Windows.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace cmo::runtime {

namespace {

struct WritableSpan {
    std::uint8_t* start = nullptr;
    std::size_t size = 0;
};

struct RuntimeBindings {
    bool scanAttempted = false;
    bool resolved = false;
    HMODULE gameDll = nullptr;
    std::uintptr_t* meshesArray = nullptr;            // int16_t** meshes
    std::vector<std::uintptr_t> origMeshesSnapshot;   // Original meshes[] pointers at level load
    std::uintptr_t* laraMeshPtrs64 = nullptr;         // int16_t* lara.mesh_ptrs[15] (if pointer array)
};

std::mutex g_liveMutex;
tr::PreloadManifest g_manifest;
std::string g_initialOutfitId = "default";
std::string g_currentOutfitId = "default";
RuntimeBindings g_bindings;
// Static global lara.mesh_ptrs[15] address per game DLL (never moves across level loads!).
std::unordered_map<HMODULE, std::uintptr_t*> g_cachedLaraPtrsByDll;

const wchar_t* GameDllNameForVersion(tr::GameVersion v) {
    switch (v) {
        case tr::GameVersion::TR1: return L"tomb1.dll";
        case tr::GameVersion::TR2: return L"tomb2.dll";
        case tr::GameVersion::TR3: return L"tomb3.dll";
        default:                   return nullptr;
    }
}

bool IsLikelyUserPtr(std::uintptr_t addr) {
    return addr >= 0x0000000000010000ULL && addr <= 0x00007FFFFFFFFFFFULL;
}

bool IsReadableMemory(const void* ptr, std::size_t bytes) {
    const auto addr = reinterpret_cast<std::uintptr_t>(ptr);
    if (!IsLikelyUserPtr(addr) || bytes == 0) {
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

bool CheckMeshesCandidateFast(const std::uintptr_t* cand, const std::vector<std::uint32_t>& meshPtrs) {
    if (meshPtrs.size() < 32) {
        return false;
    }
    // Anchor in the middle of the table (away from Lara/dummy meshes at 0..30 that the engine may patch).
    const std::size_t startIdx = meshPtrs.size() / 3;
    const std::size_t checkCount = (std::min)(meshPtrs.size() - startIdx, std::size_t{24});
    if (checkCount < 8) {
        return false;
    }
    const std::uintptr_t pBase = cand[startIdx];
    if (!IsLikelyUserPtr(pBase)) {
        return false;
    }
    const std::uint32_t offBase = meshPtrs[startIdx];
    int nonZeroDeltas = 0;
    for (std::size_t i = 1; i < checkCount; ++i) {
        const std::size_t idx = startIdx + i;
        const std::uintptr_t expected =
            pBase + static_cast<std::intptr_t>(static_cast<std::int64_t>(meshPtrs[idx]) - static_cast<std::int64_t>(offBase));
        if (cand[idx] != expected) {
            return false;
        }
        if (meshPtrs[idx] != offBase) {
            ++nonZeroDeltas;
        }
    }
    return nonZeroDeltas >= 4;
}

std::uintptr_t* FindMeshesArray(
    const std::vector<WritableSpan>& spans,
    const std::vector<std::uint32_t>& meshPtrs) {
    if (meshPtrs.size() < 32) {
        return nullptr;
    }

    const std::size_t neededBytes = meshPtrs.size() * sizeof(std::uintptr_t);
    const std::size_t startIdx = meshPtrs.size() / 3;
    const std::int64_t offBase = static_cast<std::int64_t>(meshPtrs[startIdx]);
    const std::intptr_t delta1 = static_cast<std::intptr_t>(static_cast<std::int64_t>(meshPtrs[startIdx + 1]) - offBase);
    const std::intptr_t delta2 = static_cast<std::intptr_t>(static_cast<std::int64_t>(meshPtrs[startIdx + 2]) - offBase);

    // 1. Inline global array in .data (zero VirtualQuery calls — takes < 1 ms!).
    for (const auto& span : spans) {
        if (span.size < neededBytes) continue;
        const std::size_t limit = span.size - neededBytes;
        for (std::size_t off = 0; off <= limit; off += 8) {
            auto* cand = reinterpret_cast<std::uintptr_t*>(span.start + off);
            const std::uintptr_t pBase = cand[startIdx];
            if (!IsLikelyUserPtr(pBase)) continue;
            if (cand[startIdx + 1] != pBase + delta1 || cand[startIdx + 2] != pBase + delta2) continue;
            if (CheckMeshesCandidateFast(cand, meshPtrs)) {
                return cand;
            }
        }
    }

    // 2. Global pointer in .data pointing to heap/malloc_buffer array.
    // Note: Core Design's game_malloc aligns to 4 bytes (not 8), so check 4-byte alignment!
    std::uintptr_t cachedBase = 0;
    std::uintptr_t cachedEnd = 0;
    bool cachedReadable = false;

    for (const auto& span : spans) {
        for (std::size_t off = 0; off + 8 <= span.size; off += 4) {
            std::uintptr_t ptrVal = 0;
            std::memcpy(&ptrVal, span.start + off, sizeof(ptrVal));
            if (!IsLikelyUserPtr(ptrVal) || (ptrVal & 3u) != 0) {
                continue;
            }

            bool ok = false;
            if (ptrVal >= cachedBase && ptrVal + neededBytes <= cachedEnd) {
                ok = cachedReadable;
            } else {
                MEMORY_BASIC_INFORMATION mbi{};
                if (VirtualQuery(reinterpret_cast<const void*>(ptrVal), &mbi, sizeof(mbi)) != 0) {
                    cachedBase = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress);
                    cachedEnd = cachedBase + mbi.RegionSize;
                    const DWORD prot = mbi.Protect & 0xFFu;
                    cachedReadable = (mbi.State == MEM_COMMIT) && ((mbi.Protect & PAGE_GUARD) == 0) &&
                                     (prot == PAGE_READONLY || prot == PAGE_READWRITE ||
                                      prot == PAGE_WRITECOPY || prot == PAGE_EXECUTE_READ ||
                                      prot == PAGE_EXECUTE_READWRITE || prot == PAGE_EXECUTE_WRITECOPY);
                    ok = cachedReadable && (ptrVal + neededBytes <= cachedEnd);
                }
            }

            if (ok) {
                auto* cand = reinterpret_cast<std::uintptr_t*>(ptrVal);
                if (CheckMeshesCandidateFast(cand, meshPtrs)) {
                    return cand;
                }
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

std::uintptr_t* FindLaraMeshPtrs64(
    const std::vector<WritableSpan>& spans,
    const std::uintptr_t* meshesArray,
    std::size_t totalMeshes,
    std::uint16_t activeBaseMesh,
    int& outBestMatchCount) {
    outBestMatchCount = 0;
    if (meshesArray == nullptr || static_cast<std::size_t>(activeBaseMesh) + 15 > totalMeshes) {
        return nullptr;
    }

    // Build the set of all valid mesh pointers in meshesArray for loose-match verification.
    std::uintptr_t minPtr = meshesArray[0];
    std::uintptr_t maxPtr = meshesArray[0];
    for (std::size_t i = 1; i < totalMeshes; ++i) {
        if (meshesArray[i] < minPtr) minPtr = meshesArray[i];
        if (meshesArray[i] > maxPtr) maxPtr = meshesArray[i];
    }

    const std::uintptr_t p0 = meshesArray[activeBaseMesh + 0];
    std::uintptr_t* bestCand = nullptr;

    // Step by 4 bytes in case LARA_INFO is 4-byte aligned.
    for (const auto& span : spans) {
        if (span.size < 15 * sizeof(std::uintptr_t)) continue;
        const std::size_t limit = span.size - 15 * sizeof(std::uintptr_t);
        for (std::size_t off = 0; off <= limit; off += 4) {
            auto* cand = reinterpret_cast<std::uintptr_t*>(span.start + off);
            if (cand == meshesArray + activeBaseMesh) continue;
            if (cand[0] != p0) continue;

            int exactMatches = 0;
            int validRangeCount = 0;
            for (std::size_t idx = 0; idx < 15; ++idx) {
                if (cand[idx] == meshesArray[activeBaseMesh + idx]) {
                    ++exactMatches;
                }
                if (cand[idx] >= minPtr && cand[idx] <= maxPtr) {
                    ++validRangeCount;
                }
            }
            if (exactMatches > outBestMatchCount && validRangeCount >= 12) {
                outBestMatchCount = exactMatches;
                bestCand = cand;
            }
        }
    }
    return (outBestMatchCount >= 5) ? bestCand : nullptr;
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

    if (g_bindings.meshesArray == nullptr) {
        std::uintptr_t* meshesArr = FindMeshesArray(spans, g_manifest.meshPointers);
        if (meshesArr == nullptr) {
            CMO_LOG_INFO("[LiveSwap] Could not locate meshes[] in %s.", tr::GameVersionName(g_manifest.version));
            return false;
        }
        g_bindings.gameDll = mod;
        g_bindings.meshesArray = meshesArr;
        g_bindings.origMeshesSnapshot.assign(meshesArr, meshesArr + g_manifest.meshPointers.size());
    }

    // Check per-DLL cache first: lara.mesh_ptrs[15] is a static global in tomb1/2/3.dll
    // whose address never changes across level transitions.
    if (auto cit = g_cachedLaraPtrsByDll.find(mod); cit != g_cachedLaraPtrsByDll.end()) {
        g_bindings.laraMeshPtrs64 = cit->second;
        g_bindings.resolved = true;
        CMO_LOG_INFO("[LiveSwap] Reused cached %s lara.mesh_ptrs (meshes=%p, %zu entries)",
                     tr::GameVersionName(g_manifest.version),
                     static_cast<void*>(g_bindings.meshesArray),
                     g_bindings.origMeshesSnapshot.size());
        return true;
    }

    // Build candidate base meshes that lara.mesh_ptrs[0..14] could have been initialized from
    // (initialOutfit, defaultOutfit, currentOutfit, and LARA=0 fallback for TR3 savegames).
    const std::uint32_t bodySlot = GetBodySlotForGame(g_manifest);
    std::vector<std::uint16_t> candidateBases;
    auto addCand = [&](const std::string& oid, std::uint32_t slot) {
        auto it = g_manifest.outfits.find(oid);
        if (it == g_manifest.outfits.end()) return;
        auto sit = it->second.slotStartingMesh.find(slot);
        if (sit == it->second.slotStartingMesh.end()) return;
        if (std::find(candidateBases.begin(), candidateBases.end(), sit->second) == candidateBases.end()) {
            candidateBases.push_back(sit->second);
        }
    };
    addCand(g_initialOutfitId, bodySlot);
    addCand("default", bodySlot);
    addCand(g_currentOutfitId, bodySlot);
    for (const auto& [oid, _] : g_manifest.outfits) {
        addCand(oid, bodySlot);
    }
    if (bodySlot != 0) {
        addCand(g_initialOutfitId, 0);
        addCand("default", 0);
    }

    int bestMatch = 0;
    std::uint16_t matchedBase = 0;
    for (std::uint16_t baseMesh : candidateBases) {
        int m = 0;
        if (auto* ptrs = FindLaraMeshPtrs64(
                spans, g_bindings.origMeshesSnapshot.data(), g_bindings.origMeshesSnapshot.size(), baseMesh, m);
            ptrs != nullptr && m > bestMatch) {
            bestMatch = m;
            matchedBase = baseMesh;
            g_bindings.laraMeshPtrs64 = ptrs;
        }
    }

    if (g_bindings.laraMeshPtrs64 != nullptr) {
        g_bindings.resolved = true;
        g_cachedLaraPtrsByDll[mod] = g_bindings.laraMeshPtrs64;
    }

    const auto dllBase = reinterpret_cast<std::uintptr_t>(mod);
    if (g_bindings.laraMeshPtrs64 != nullptr) {
        CMO_LOG_INFO("[LiveSwap] Bound %s: meshes=%p (%zu entries), lara.mesh_ptrs=+0x%llX (matched %d/15 limbs, base=%u!)",
                     tr::GameVersionName(g_manifest.version),
                     static_cast<void*>(g_bindings.meshesArray),
                     g_bindings.origMeshesSnapshot.size(),
                     static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(g_bindings.laraMeshPtrs64) - dllBase),
                     bestMatch, matchedBase);
    } else {
        CMO_LOG_INFO("[LiveSwap] Bound %s: meshes=%p (%zu entries), lara.mesh_ptrs=not-found (tried %zu bases)",
                     tr::GameVersionName(g_manifest.version),
                     static_cast<void*>(g_bindings.meshesArray),
                     g_bindings.origMeshesSnapshot.size(),
                     candidateBases.size());
    }
    return true;
}

} // namespace

void OnLevelPreloaded(tr::PreloadManifest manifest, const std::string& initialActiveOutfitId) {
    std::lock_guard<std::mutex> lock(g_liveMutex);
    g_manifest = std::move(manifest);
    g_initialOutfitId = (!initialActiveOutfitId.empty() && g_manifest.outfits.count(initialActiveOutfitId) > 0)
                            ? initialActiveOutfitId
                            : "default";
    g_currentOutfitId = g_initialOutfitId;
    g_bindings = RuntimeBindings{};
}

bool TryLiveSwapOutfit(const std::string& outfitIdOrTrm) {
    std::lock_guard<std::mutex> lock(g_liveMutex);
    if (g_manifest.version == tr::GameVersion::Unknown || g_manifest.outfits.empty()) {
        return false;
    }

    std::string targetId = tr::NormalizeOutfitId(outfitIdOrTrm);
    // Remastered reuses OUTFIT_TR2_CLASSIC.TRM for TR3's Classic (India) outfit.
    if (g_manifest.version == tr::GameVersion::TR3 && targetId == "tr2_classic") {
        targetId = "tr3_classic";
    }
    if (targetId.empty() || g_manifest.outfits.count(targetId) == 0) {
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

    const auto& initialOutfit = g_manifest.outfits.at(g_initialOutfitId);
    const auto& oldOutfit = g_manifest.outfits.at(g_currentOutfitId);
    const auto& newOutfit = g_manifest.outfits.at(targetId);
    const auto& defaultOutfit = g_manifest.outfits.at("default");
    const std::size_t totalMeshes = g_bindings.origMeshesSnapshot.size();

    // 1. In-place swap of meshes[] at the initial moveable slots so objects[] + weapon swaps + braid
    //    all automatically reference the new outfit's meshes without needing objects[] offsets!
    std::uint32_t meshesUpdated = 0;
    for (const auto& origMov : g_manifest.originalLaraMoveables) {
        const std::uint32_t objId = origMov.objectId;
        const auto initIt = initialOutfit.slotStartingMesh.find(objId);
        if (initIt == initialOutfit.slotStartingMesh.end()) continue;
        const std::uint16_t dstStart = initIt->second;

        std::uint16_t srcStart = dstStart;
        if (auto newIt = newOutfit.slotStartingMesh.find(objId); newIt != newOutfit.slotStartingMesh.end()) {
            srcStart = newIt->second;
        } else if (auto defIt = defaultOutfit.slotStartingMesh.find(objId); defIt != defaultOutfit.slotStartingMesh.end()) {
            srcStart = defIt->second;
        }

        for (std::uint16_t limb = 0; limb < origMov.numMeshes; ++limb) {
            if (static_cast<std::size_t>(dstStart) + limb < totalMeshes &&
                static_cast<std::size_t>(srcStart) + limb < totalMeshes) {
                g_bindings.meshesArray[dstStart + limb] = g_bindings.origMeshesSnapshot[srcStart + limb];
                ++meshesUpdated;
            }
        }
    }

    // 2. Also update lara.mesh_ptrs[0..14] directly if found (for engines that cache raw int16_t* per limb).
    if (g_bindings.laraMeshPtrs64 != nullptr) {
        const std::uint32_t bodySlot = GetBodySlotForGame(g_manifest);
        const auto newBodyIt = newOutfit.slotStartingMesh.find(bodySlot);
        const std::uint16_t newBodyStart =
            (newBodyIt != newOutfit.slotStartingMesh.end()) ? newBodyIt->second
                                                            : defaultOutfit.slotStartingMesh.at(bodySlot);

        // Also match against initialOutfit if this is the first time laraMeshPtrs64 was bound.
        for (std::size_t limb = 0; limb < 15; ++limb) {
            const std::uintptr_t curPtr = g_bindings.laraMeshPtrs64[limb];
            std::uint32_t matchedSlot = bodySlot;
            bool foundSlot = false;
            for (const auto& [objId, oldStart] : oldOutfit.slotStartingMesh) {
                if (static_cast<std::size_t>(oldStart) + limb < totalMeshes &&
                    g_bindings.origMeshesSnapshot[oldStart + limb] == curPtr) {
                    matchedSlot = objId;
                    foundSlot = true;
                    break;
                }
            }
            if (!foundSlot) {
                for (const auto& [objId, initStart] : initialOutfit.slotStartingMesh) {
                    if (static_cast<std::size_t>(initStart) + limb < totalMeshes &&
                        g_bindings.origMeshesSnapshot[initStart + limb] == curPtr) {
                        matchedSlot = objId;
                        break;
                    }
                }
            }
            std::uint16_t srcStart = newBodyStart;
            const bool isGymNoWeapons = (targetId == "tr1_gym" || targetId == "tr2_gym" || targetId == "tr3_gym");
            if (auto it = newOutfit.slotStartingMesh.find(matchedSlot); it != newOutfit.slotStartingMesh.end()) {
                srcStart = it->second;
            } else if (matchedSlot != bodySlot && !isGymNoWeapons) {
                if (auto defIt = defaultOutfit.slotStartingMesh.find(matchedSlot);
                    defIt != defaultOutfit.slotStartingMesh.end()) {
                    srcStart = defIt->second;
                }
            }
            if (static_cast<std::size_t>(srcStart) + limb < totalMeshes) {
                g_bindings.laraMeshPtrs64[limb] = g_bindings.origMeshesSnapshot[srcStart + limb];
            }
        }
    }

    if (g_bindings.laraMeshPtrs64 != nullptr) {
        g_currentOutfitId = targetId;
        CMO_LOG_INFO("[LiveSwap] Swapped live in-level Classic outfit -> '%s' (%u mesh pointers + 15 Lara limbs updated)!",
                     targetId.c_str(), meshesUpdated);
    } else {
        CMO_LOG_INFO("[LiveSwap] Updated meshes[] for '%s' (%u entries); lara.mesh_ptrs will bind on next switch.",
                     targetId.c_str(), meshesUpdated);
    }
    return true;
}

} // namespace cmo::runtime
