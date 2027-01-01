#include "runtime/classic_dynamic.h"

#include "core/log.h"
#include "tr/level.h"
#include "tr/outfit_catalog.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace cmo::runtime {

namespace {

constexpr std::uint32_t kObjectInfoStride = 0x900;
constexpr std::uint32_t kMaxObjectTextures = 4096;
constexpr std::uint32_t kReservedObjTexBase = 3072; // Top 1024 entries reserved for the active dynamic outfit
constexpr std::uint32_t kReservedObjTexCount = kMaxObjectTextures - kReservedObjTexBase;
constexpr std::int32_t kMaxTexPages = 128;
constexpr std::int32_t kMaxOutfitPages = 4; // Up to 4x 256x256 pages (262,144 px) — never overflows!

#pragma pack(push, 1)
struct PhdObjectTexture {
    std::uint16_t drawtype;
    std::uint16_t tpage;
    std::uint16_t u0, v0;
    std::uint16_t u1, v1;
    std::uint16_t u2, v2;
    std::uint16_t u3, v3;
};
#pragma pack(pop)
static_assert(sizeof(PhdObjectTexture) == 20, "PhdObjectTexture must be 20 bytes");

using FnDrawLaraTrm = std::uint64_t (*)(std::uint64_t a1, std::uint64_t a2, std::uint64_t a3, std::uint64_t a4);
using FnUploadClassicTextures = void (*)(void** pagePtrs, std::int32_t numPages, void* palette256, std::int32_t bpp, void* isNonHdCb);

struct SavedMoveableSlot {
    std::uint32_t objectId = 0;
    std::uint16_t numMeshes = 0;
    std::uint16_t startMesh = 0;
    std::vector<std::uintptr_t> origPtrs;
};

struct DynamicDllSlot {
    bool active = false;
    tr::GameVersion targetGame = tr::GameVersion::Unknown;
    std::string dllLabel;
    ClassicDynamicOptions opts;

    // Auto-extracted engine globals
    std::uint8_t** contextPtr = nullptr;          // &g_context
    std::uintptr_t** meshesPtrPtr = nullptr;      // &g_meshes (int16_t***)
    std::uint8_t* objectsBase = nullptr;          // OBJECT_INFO objects[] (stride 0x900)
    std::uintptr_t* laraMeshPtrs = nullptr;       // int16_t* lara.mesh_ptrs[15]
    PhdObjectTexture* objectTextures = nullptr;   // PhdObjectTexture[4096]
    void** texPagePtrs = nullptr;                 // void*[128]
    std::int32_t* numTexPagesPtr = nullptr;       // int32_t*
    std::uint8_t* palette256 = nullptr;           // uint8_t[768]
    void* isNonHdCb = nullptr;                    // IsNonHDPageCallback
    FnDrawLaraTrm origDrawLaraTrm = nullptr;

    // Per-level dynamic state (accessed strictly on the render thread!)
    std::uintptr_t* lastMeshesBase = nullptr;
    std::uint64_t lastLevelGen = 0;
    std::int32_t origNumTexPages = 0;
    std::int32_t outfitPageIdx = -1;
    std::vector<SavedMoveableSlot> origLaraSlots;
    std::vector<std::uint16_t> tr1LevelPages16;             // Pre-converted 16-bit ARGB1555 copies of TR1 level pages
    std::vector<std::vector<std::uint16_t>> outfitPages16;  // 1..4 256x256 16-bit ARGB1555 atlas pages for active outfit
    std::vector<std::uint8_t> outfitMeshHeap;               // Single active outfit's runtime classic meshes
    std::vector<std::vector<std::uint8_t>> retiredHeaps;    // Kept alive per level so Photo Mode saved ptrs never dangle!
    std::unordered_map<std::uint32_t, std::vector<std::uintptr_t>> activeSlotPtrs;
    std::string appliedOutfitId = "default";
    std::int32_t lastSeenContextOutfitId = -1;
    bool texturesUploadedForOutfit = false;

    // TR1-only Classic braid support (shows TR2/TR3 donor's 6-segment braid when wearing TR2/TR3 outfits in TR1!)
    std::uint32_t tr1HasClassicBraid = 0;         // Read directly by 15-byte relay at tomb1.dll +0x55D5E
    std::array<std::uintptr_t, 6> tr1HairPtrs{};  // Returned directly by 11-byte relay at tomb1.dll +0x55D78
    std::int16_t* tr1HairMeshIdxPtr = nullptr;    // &objects[0xBD].mesh_index in tomb1.dll
    bool tr1BraidHookInstalled = false;
};

constexpr std::size_t kMaxSlots = 4;
std::array<DynamicDllSlot, kMaxSlots> g_slots{};
std::size_t g_nextSlot = 0;

std::mutex g_initMutex;
std::unordered_set<HMODULE> g_attachedDlls;
std::atomic<std::uint64_t> g_levelGen{1};

std::mutex g_trmMutex;
std::string g_lastObservedTrmOutfit;

std::mutex g_donorCacheMutex;
std::unordered_map<std::wstring, std::shared_ptr<tr::LevelFile>> g_donorCache;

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

// Allocates a small RX code stub within +/- 1.5 GB of `nearAddr` so a 5-byte E8 CALL can reach it.
std::uint8_t* AllocCodeStubNear(std::uintptr_t nearAddr, const std::uint8_t* code, std::size_t codeLen) {
    constexpr std::uintptr_t kStep = 0x10000;
    constexpr std::uintptr_t kMaxDist = 0x60000000;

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
    if (mem == nullptr) return nullptr;

    std::memcpy(mem, code, codeLen);
    FlushInstructionCache(GetCurrentProcess(), mem, codeLen);
    return mem;
}

std::uint8_t* AllocRelayNear(std::uintptr_t nearAddr, void* targetFn) {
    std::uint8_t stub[12];
    stub[0] = 0x48;
    stub[1] = 0xB8;
    const auto fnAddr = reinterpret_cast<std::uintptr_t>(targetFn);
    std::memcpy(stub + 2, &fnAddr, sizeof(fnAddr));
    stub[10] = 0xFF;
    stub[11] = 0xE0;
    return AllocCodeStubNear(nearAddr, stub, sizeof(stub));
}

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

std::string OutfitIdFromContextEnum(std::int32_t id, tr::GameVersion targetGame) {
    switch (id) {
        case 1:  return "tr1_classic";
        case 2:  return "tr1_gym";
        case 3:  return (targetGame == tr::GameVersion::TR3) ? "tr3_classic" : "tr2_classic";
        case 4:  return "tr2_gym";
        case 5:  return "tr2_swim";
        case 6:  return "tr2_tibet";
        case 7:  return "tr2_home";
        case 8:  return "tr3_gym";
        case 9:  return "tr3_nevada";
        case 10: return "tr3_coast";
        case 11: return "tr3_catsuit";
        case 12: return "tr3_antarc";
        case 13: return "tr1_bloody";
        case 14: return "tr2_vegas";
        default: return {};
    }
}

std::shared_ptr<tr::LevelFile> LoadDonorCached(const std::wstring& path) {
    {
        std::lock_guard<std::mutex> lock(g_donorCacheMutex);
        auto it = g_donorCache.find(path);
        if (it != g_donorCache.end()) {
            return it->second;
        }
    }

    std::ifstream stream(path, std::ios::binary | std::ios::ate);
    if (!stream) return nullptr;
    const auto sz = stream.tellg();
    if (sz <= 0) return nullptr;

    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(sz));
    stream.seekg(0, std::ios::beg);
    if (!stream.read(reinterpret_cast<char*>(bytes.data()), sz)) return nullptr;

    auto parsed = std::make_shared<tr::LevelFile>();
    std::string err;
    if (!tr::ParseLevel(bytes, *parsed, err)) {
        CMO_LOG_ERROR("[Dynamic] Failed to parse donor level: %s", err.c_str());
        return nullptr;
    }

    std::lock_guard<std::mutex> lock(g_donorCacheMutex);
    g_donorCache[path] = parsed;
    return parsed;
}

std::uint16_t Rgb8ToArgb1555(std::uint8_t r, std::uint8_t g, std::uint8_t b, bool opaque) {
    if (!opaque) return 0x0000;
    return static_cast<std::uint16_t>(
        0x8000u |
        ((static_cast<std::uint16_t>(r) >> 3) << 10) |
        ((static_cast<std::uint16_t>(g) >> 3) << 5) |
        (static_cast<std::uint16_t>(b) >> 3));
}

// Reads a single pixel (x, y) from donor textile `tile` and returns 16-bit ARGB1555.
std::uint16_t SampleDonorPixel16(const tr::LevelFile& donor, std::uint32_t tile, int x, int y) {
    x = std::clamp(x, 0, 255);
    y = std::clamp(y, 0, 255);
    const std::size_t pixIdx = static_cast<std::size_t>(tile) * 65536u + static_cast<std::size_t>(y) * 256u + static_cast<std::size_t>(x);

    if (donor.version != tr::GameVersion::TR1 && (pixIdx + 1) * 2 <= donor.textiles16.size()) {
        std::uint16_t px = 0;
        std::memcpy(&px, donor.textiles16.data() + pixIdx * 2, 2);
        return px;
    }
    if (pixIdx < donor.textiles8.size()) {
        const std::uint8_t idx = donor.textiles8[pixIdx];
        if (idx == 0) return 0x0000;
        if (donor.tr1Palette.size() >= 768) {
            const std::uint8_t r = static_cast<std::uint8_t>(donor.tr1Palette[idx * 3 + 0] << 2);
            const std::uint8_t g = static_cast<std::uint8_t>(donor.tr1Palette[idx * 3 + 1] << 2);
            const std::uint8_t b = static_cast<std::uint8_t>(donor.tr1Palette[idx * 3 + 2] << 2);
            return Rgb8ToArgb1555(r, g, b, true);
        }
        if (donor.preTextilesBlock.size() >= 768) {
            const std::uint8_t r = static_cast<std::uint8_t>(donor.preTextilesBlock[idx * 3 + 0] << 2);
            const std::uint8_t g = static_cast<std::uint8_t>(donor.preTextilesBlock[idx * 3 + 1] << 2);
            const std::uint8_t b = static_cast<std::uint8_t>(donor.preTextilesBlock[idx * 3 + 2] << 2);
            return Rgb8ToArgb1555(r, g, b, true);
        }
    }
    return 0x8000;
}

std::uint16_t SampleDonorColoredPoly16(const tr::LevelFile& donor, std::uint16_t colWord) {
    if (donor.version == tr::GameVersion::TR1) {
        const std::uint8_t idx = static_cast<std::uint8_t>(colWord & 0xFFu);
        if (donor.tr1Palette.size() >= 768) {
            const std::uint8_t r = static_cast<std::uint8_t>(donor.tr1Palette[idx * 3 + 0] << 2);
            const std::uint8_t g = static_cast<std::uint8_t>(donor.tr1Palette[idx * 3 + 1] << 2);
            const std::uint8_t b = static_cast<std::uint8_t>(donor.tr1Palette[idx * 3 + 2] << 2);
            return Rgb8ToArgb1555(r, g, b, true);
        }
    } else {
        // TR2 & TR3: high byte indexes 16-bit RGBA palette at preTextilesBlock + 768 (256 x 4 bytes).
        const std::uint8_t idx16 = static_cast<std::uint8_t>((colWord >> 8) & 0xFFu);
        if (donor.preTextilesBlock.size() >= 768 + 1024) {
            const std::size_t off = 768u + static_cast<std::size_t>(idx16) * 4u;
            const std::uint8_t r = donor.preTextilesBlock[off + 0];
            const std::uint8_t g = donor.preTextilesBlock[off + 1];
            const std::uint8_t b = donor.preTextilesBlock[off + 2];
            return Rgb8ToArgb1555(r, g, b, true);
        }
        const std::uint8_t idx8 = static_cast<std::uint8_t>(colWord & 0xFFu);
        if (donor.preTextilesBlock.size() >= 768) {
            const std::uint8_t r = static_cast<std::uint8_t>(donor.preTextilesBlock[idx8 * 3 + 0] << 2);
            const std::uint8_t g = static_cast<std::uint8_t>(donor.preTextilesBlock[idx8 * 3 + 1] << 2);
            const std::uint8_t b = static_cast<std::uint8_t>(donor.preTextilesBlock[idx8 * 3 + 2] << 2);
            return Rgb8ToArgb1555(r, g, b, true);
        }
    }
    return 0xFFFF;
}

struct MultiPageAtlas16 {
    struct Page {
        std::vector<std::uint16_t> pixels; // 256 x 256
        int curX = 0;
        int curY = 0;
        int rowH = 0;
        Page() : pixels(65536, 0x0000) {}
    };

    std::vector<Page> pages;
    int maxPages = kMaxOutfitPages;
    int overflowCount = 0;

    explicit MultiPageAtlas16(int maxP = kMaxOutfitPages) : maxPages(maxP) {
        pages.emplace_back();
    }

    bool AllocRect(int w, int h, int& outPage, int& outX, int& outY) {
        if (w <= 0 || h <= 0 || w > 256 || h > 256) return false;
        // Try placing on existing pages first (better packing density!).
        for (int p = 0; p < static_cast<int>(pages.size()); ++p) {
            auto& pg = pages[p];
            int nx = pg.curX;
            int ny = pg.curY;
            int nrh = pg.rowH;
            if (nx + w > 256) {
                nx = 0;
                ny += nrh;
                nrh = 0;
            }
            if (ny + h <= 256) {
                outPage = p;
                outX = nx;
                outY = ny;
                pg.curX = nx + w;
                pg.curY = ny;
                pg.rowH = (h > nrh) ? h : nrh;
                return true;
            }
        }
        // Start a new 256x256 page if within budget.
        if (static_cast<int>(pages.size()) < maxPages) {
            pages.emplace_back();
            auto& pg = pages.back();
            outPage = static_cast<int>(pages.size()) - 1;
            outX = 0;
            outY = 0;
            pg.curX = w;
            pg.curY = 0;
            pg.rowH = h;
            return true;
        }
        ++overflowCount;
        return false;
    }

    // Packs a donor sub-rect [minU..maxU, minV..maxV] with 1px edge-clamped border padding.
    // For opaque polygons (attribute == 0), force bit 15 (alpha=1) so dark/black texels never turn transparent!
    bool PackDonorRect(
        const tr::LevelFile& donor,
        std::uint32_t tile,
        std::uint16_t attribute,
        int minU, int minV, int maxU, int maxV,
        int& outPage, int& outInnerX, int& outInnerY) {
        const int innerW = maxU - minU + 1;
        const int innerH = maxV - minV + 1;
        const int pad = (innerW <= 254 && innerH <= 254) ? 1 : 0;
        int ax = 0, ay = 0;
        if (!AllocRect(innerW + pad * 2, innerH + pad * 2, outPage, ax, ay)) {
            return false;
        }
        auto& dstPixels = pages[static_cast<std::size_t>(outPage)].pixels;
        outInnerX = ax + pad;
        outInnerY = ay + pad;
        const bool forceOpaque = (attribute == 0);
        for (int dy = -pad; dy < innerH + pad; ++dy) {
            const int srcY = std::clamp(minV + dy, minV, maxV);
            const int dstY = ay + pad + dy;
            for (int dx = -pad; dx < innerW + pad; ++dx) {
                const int srcX = std::clamp(minU + dx, minU, maxU);
                const int dstX = ax + pad + dx;
                std::uint16_t px = SampleDonorPixel16(donor, tile, srcX, srcY);
                if (forceOpaque) {
                    px = static_cast<std::uint16_t>(px | 0x8000u);
                }
                dstPixels[static_cast<std::size_t>(dstY) * 256u + static_cast<std::size_t>(dstX)] = px;
            }
        }
        return true;
    }

    // Packs a 2x2 solid color swatch (padded to 4x4) for promoted colored polygons.
    bool PackSolidColor(std::uint16_t color16, int& outPage, int& outInnerX, int& outInnerY) {
        int ax = 0, ay = 0;
        if (!AllocRect(4, 4, outPage, ax, ay)) return false;
        auto& dstPixels = pages[static_cast<std::size_t>(outPage)].pixels;
        const auto opaqueColor = static_cast<std::uint16_t>(color16 | 0x8000u);
        for (int dy = 0; dy < 4; ++dy) {
            for (int dx = 0; dx < 4; ++dx) {
                dstPixels[static_cast<std::size_t>(ay + dy) * 256u + static_cast<std::size_t>(ax + dx)] = opaqueColor;
            }
        }
        outInnerX = ax + 1;
        outInnerY = ay + 1;
        return true;
    }
};

std::uint32_t GetBodySlotForVersion(tr::GameVersion v, const tr::LevelFile* lvl = nullptr) {
    if (v == tr::GameVersion::TR3) {
        if (lvl == nullptr || tr::FindMoveable(*lvl, 315) != nullptr) {
            return 315;
        }
    }
    return 0;
}

std::vector<std::uint32_t> GetTargetLaraSlotIds(tr::GameVersion v) {
    switch (v) {
        case tr::GameVersion::TR1:
            return {0, 1, 2, 3, 4};
        case tr::GameVersion::TR2:
            return {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
        case tr::GameVersion::TR3:
            // Include BOTH slot 0 (LARA — used by tomb3.dll when drawing pistols for empty-holster thighs!)
            // and slot 315 (LARA_SKIN) so pistol holsters always match the active outfit!
            return {0, 315, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
        default:
            return {};
    }
}

// Returns true if a donor moveable's limb is a dummy placeholder mesh (sharing meshPointers[0]).
// Note: in TR3, PISTOLS (slot 1) limb 1 genuinely resides at byte offset 0 (left thigh w/ pistol holster!).
bool IsDonorLimbDummy(
    const tr::LevelFile& donor,
    std::uint32_t donorSlot,
    std::uint16_t limb,
    std::uint32_t donorMeshPtrIdx) {
    if (donor.meshPointers.empty() || donorMeshPtrIdx >= donor.meshPointers.size()) {
        return true;
    }
    const std::uint32_t dummyOff = donor.meshPointers[0];
    const std::uint32_t byteOff = donor.meshPointers[donorMeshPtrIdx];
    if (byteOff != dummyOff) {
        return false;
    }
    if (donor.version == tr::GameVersion::TR3) {
        // In TR3, slot 1 limb 1 IS the real left pistol holster thigh (stored at offset 0).
        return !(donorSlot == 1 && limb == 1);
    }
    // In TR1 & TR2, slot 0 limb 0 IS Lara's real hips mesh (stored at offset 0).
    return !(donorSlot == 0 && limb == 0);
}

// Maps a target game's weapon/hair slot ID to the closest equivalent slot ID in the donor game.
std::uint32_t MapTargetSlotToDonorSlot(std::uint32_t targetSlot, tr::GameVersion targetGame, tr::GameVersion donorGame) {
    if (targetGame == donorGame) {
        return targetSlot;
    }
    const std::uint32_t targetBody = (targetGame == tr::GameVersion::TR3) ? 315u : 0u;
    const std::uint32_t donorBody = (donorGame == tr::GameVersion::TR3) ? 315u : 0u;
    if (targetSlot == targetBody) return donorBody;
    if (targetSlot == 1) return 1; // PISTOLS is slot 1 in all 3 games
    if (targetSlot == 2 && targetGame != tr::GameVersion::TR1 && donorGame != tr::GameVersion::TR1) return 2; // HAIR

    // Map Shotgun / Magnums / Uzis across TR1 vs TR2/TR3
    if (targetGame == tr::GameVersion::TR1) {
        if (targetSlot == 2) return 3; // TR1 Shotgun -> TR2/3 Shotgun
        if (targetSlot == 3) return 4; // TR1 Magnums -> TR2/3 Auto/Deagle
        if (targetSlot == 4) return 5; // TR1 Uzis    -> TR2/3 Uzis
    } else if (donorGame == tr::GameVersion::TR1) {
        if (targetSlot == 3) return 2; // TR2/3 Shotgun -> TR1 Shotgun
        if (targetSlot == 4) return 3; // TR2/3 Auto/Deagle -> TR1 Magnums
        if (targetSlot == 5) return 4; // TR2/3 Uzis -> TR1 Uzis
    } else {
        // TR2 <-> TR3
        if (targetSlot == 3 || targetSlot == 4 || targetSlot == 5) return targetSlot;
    }
    return 0xFFFFFFFFu;
}

void SnapshotLevelOriginalState(DynamicDllSlot& slot) {
    slot.origLaraSlots.clear();
    slot.activeSlotPtrs.clear();
    slot.retiredHeaps.clear();
    slot.appliedOutfitId = "default";
    slot.texturesUploadedForOutfit = false;
    slot.tr1HasClassicBraid = 0;

    std::uintptr_t* meshesArr = (slot.meshesPtrPtr != nullptr) ? *slot.meshesPtrPtr : nullptr;
    slot.lastMeshesBase = meshesArr;
    slot.lastLevelGen = g_levelGen.load(std::memory_order_acquire);

    slot.origNumTexPages = (slot.numTexPagesPtr != nullptr) ? *slot.numTexPagesPtr : 0;
    slot.outfitPageIdx = (slot.origNumTexPages > 0 && slot.origNumTexPages + 1 < kMaxTexPages)
                             ? slot.origNumTexPages
                             : -1;

    // Pre-convert TR1's 8-bit paletted level pages into 16-bit ARGB1555 once per level so
    // uploading our 16-bit outfit page gives TR1 full 15-bit true color with zero palette clash!
    slot.tr1LevelPages16.clear();
    if (slot.targetGame == tr::GameVersion::TR1 && slot.origNumTexPages > 0 &&
        slot.texPagePtrs != nullptr && slot.palette256 != nullptr) {
        slot.tr1LevelPages16.resize(static_cast<std::size_t>(slot.origNumTexPages) * 65536u);
        std::array<std::uint16_t, 256> pal16{};
        pal16[0] = 0x0000;
        for (int i = 1; i < 256; ++i) {
            pal16[i] = Rgb8ToArgb1555(
                slot.palette256[i * 3 + 0],
                slot.palette256[i * 3 + 1],
                slot.palette256[i * 3 + 2],
                true);
        }
        for (std::int32_t p = 0; p < slot.origNumTexPages; ++p) {
            const auto* src8 = static_cast<const std::uint8_t*>(slot.texPagePtrs[p]);
            auto* dst16 = slot.tr1LevelPages16.data() + static_cast<std::size_t>(p) * 65536u;
            if (src8 == nullptr) {
                std::memset(dst16, 0, 65536u * sizeof(std::uint16_t));
                continue;
            }
            for (std::size_t k = 0; k < 65536u; ++k) {
                dst16[k] = pal16[src8[k]];
            }
        }
    }

    if (meshesArr == nullptr || slot.objectsBase == nullptr) {
        return;
    }

    for (std::uint32_t objId : GetTargetLaraSlotIds(slot.targetGame)) {
        const std::uint8_t* objPtr = slot.objectsBase + static_cast<std::size_t>(objId) * kObjectInfoStride;
        std::int16_t nmeshes = 0;
        std::int16_t startMesh = 0;
        std::memcpy(&nmeshes, objPtr + 0, 2);
        std::memcpy(&startMesh, objPtr + 2, 2);
        if (nmeshes <= 0 || nmeshes > 32 || startMesh < 0) continue;

        SavedMoveableSlot saved;
        saved.objectId = objId;
        saved.numMeshes = static_cast<std::uint16_t>(nmeshes);
        saved.startMesh = static_cast<std::uint16_t>(startMesh);
        saved.origPtrs.resize(saved.numMeshes);
        for (std::uint16_t m = 0; m < saved.numMeshes; ++m) {
            saved.origPtrs[m] = meshesArr[saved.startMesh + m];
        }
        slot.origLaraSlots.push_back(std::move(saved));
    }

    CMO_LOG_INFO("[Dynamic] Snapshotted %s level: %zu Lara slots, %d texPages (reserved page=%d, objTex=%u..4095)",
                 slot.dllLabel.c_str(), slot.origLaraSlots.size(), slot.origNumTexPages,
                 slot.outfitPageIdx, kReservedObjTexBase);
}

const SavedMoveableSlot* FindSavedSlot(const DynamicDllSlot& slot, std::uint32_t objId) {
    for (const auto& s : slot.origLaraSlots) {
        if (s.objectId == objId) return &s;
    }
    return nullptr;
}

void RestoreDefaultOutfit(DynamicDllSlot& slot) {
    std::uintptr_t* meshesArr = (slot.meshesPtrPtr != nullptr) ? *slot.meshesPtrPtr : nullptr;
    if (meshesArr == nullptr || slot.origLaraSlots.empty()) {
        slot.appliedOutfitId = "default";
        return;
    }

    // 1. Restore meshes[] for every snapshotted Lara slot.
    for (const auto& saved : slot.origLaraSlots) {
        for (std::uint16_t m = 0; m < saved.numMeshes; ++m) {
            meshesArr[saved.startMesh + m] = saved.origPtrs[m];
        }
    }

    // 2. Remap lara.mesh_ptrs[0..14] back to the level's original pointers cleanly.
    //    Always check body slot FIRST so weapon slots that reused a body limb (e.g. torso limb 7)
    //    never accidentally restore a weapon slot's dummy placeholder onto Lara!
    if (slot.laraMeshPtrs != nullptr) {
        const std::uint32_t bodyId = GetBodySlotForVersion(slot.targetGame);
        const SavedMoveableSlot* bodySaved = FindSavedSlot(slot, bodyId);
        const auto bodyActiveIt = slot.activeSlotPtrs.find(bodyId);

        auto isPtrInAnyOutfitHeap = [&](std::uintptr_t ptr) -> bool {
            const auto lo = reinterpret_cast<std::uintptr_t>(slot.outfitMeshHeap.data());
            if (ptr >= lo && ptr < lo + slot.outfitMeshHeap.size()) return true;
            for (const auto& h : slot.retiredHeaps) {
                const auto hlo = reinterpret_cast<std::uintptr_t>(h.data());
                if (ptr >= hlo && ptr < hlo + h.size()) return true;
            }
            return false;
        };

        for (std::size_t limb = 0; limb < 15; ++limb) {
            const std::uintptr_t cur = slot.laraMeshPtrs[limb];
            if (bodyActiveIt != slot.activeSlotPtrs.end() && limb < bodyActiveIt->second.size() &&
                bodyActiveIt->second[limb] == cur) {
                if (bodySaved != nullptr && limb < bodySaved->origPtrs.size()) {
                    slot.laraMeshPtrs[limb] = bodySaved->origPtrs[limb];
                }
                continue;
            }

            bool remapped = false;
            const bool canBeWeaponLimb =
                (limb == 1 || limb == 4 || limb == 10 || limb == 13 || limb == 14 ||
                 (slot.targetGame == tr::GameVersion::TR1 && limb == 7));
            if (canBeWeaponLimb) {
                for (const auto& [objId, activePtrs] : slot.activeSlotPtrs) {
                    if (objId == bodyId || (slot.targetGame == tr::GameVersion::TR3 && objId == 0)) continue;
                    if (limb < activePtrs.size() && activePtrs[limb] == cur) {
                        if (const SavedMoveableSlot* orig = FindSavedSlot(slot, objId);
                            orig != nullptr && limb < orig->origPtrs.size()) {
                            slot.laraMeshPtrs[limb] = orig->origPtrs[limb];
                            remapped = true;
                            break;
                        }
                    }
                }
            }
            if (!remapped && bodySaved != nullptr && limb < bodySaved->origPtrs.size() && isPtrInAnyOutfitHeap(cur)) {
                slot.laraMeshPtrs[limb] = bodySaved->origPtrs[limb];
            }
        }
    }

    slot.activeSlotPtrs.clear();
    slot.tr1HasClassicBraid = 0;
    slot.appliedOutfitId = "default";
    CMO_LOG_INFO("[Dynamic] Restored level default Classic outfit in %s", slot.dllLabel.c_str());
}

struct PackedRectLoc {
    int page = 0;
    int x = 0;
    int y = 0;
};

struct ConvertedMeshParts {
    std::array<std::uint16_t, 5> header{};
    std::vector<std::array<std::uint16_t, 3>> verts;
    bool hasNormals = true;
    std::vector<std::array<std::uint16_t, 3>> normals;
    std::vector<std::uint16_t> lights;
    std::vector<std::array<std::uint16_t, 5>> tquads;
    std::vector<std::array<std::uint16_t, 4>> ttris;
};

bool ParseAndConvertDonorMesh(
    const tr::LevelFile& donor,
    std::uint32_t meshByteOffset,
    tr::GameVersion targetGame,
    std::int32_t outfitPageBase,
    MultiPageAtlas16& atlas,
    std::vector<PhdObjectTexture>& outObjTex,
    std::unordered_map<std::uint64_t, PackedRectLoc>& packedRectCache,
    std::unordered_map<std::uint16_t, std::uint16_t>& solidColorTexCache,
    std::unordered_map<std::uint16_t, std::uint16_t>& donorTexToRuntimeTex,
    ConvertedMeshParts& outParts) {
    outParts = ConvertedMeshParts{};
    const std::size_t wordOff = meshByteOffset / 2;
    const auto& words = donor.meshData;
    if (wordOff + 6 > words.size()) return false;

    auto readU16 = [&](std::size_t& w) -> std::uint16_t { return words[w++]; };
    auto readI16 = [&](std::size_t& w) -> std::int16_t { return static_cast<std::int16_t>(words[w++]); };

    std::size_t w = wordOff;
    for (int i = 0; i < 5; ++i) outParts.header[i] = readU16(w);

    if (w >= words.size()) return false;
    const std::int16_t numVerts = readI16(w);
    if (numVerts < 0 || w + static_cast<std::size_t>(numVerts) * 3 > words.size()) return false;
    outParts.verts.resize(static_cast<std::size_t>(numVerts));
    for (int i = 0; i < numVerts; ++i) {
        outParts.verts[static_cast<std::size_t>(i)] = {readU16(w), readU16(w), readU16(w)};
    }

    if (w >= words.size()) return false;
    const std::int16_t numNorms = readI16(w);
    if (numNorms >= 0) {
        outParts.hasNormals = true;
        if (w + static_cast<std::size_t>(numNorms) * 3 > words.size()) return false;
        outParts.normals.resize(static_cast<std::size_t>(numNorms));
        for (int i = 0; i < numNorms; ++i) {
            outParts.normals[static_cast<std::size_t>(i)] = {readU16(w), readU16(w), readU16(w)};
        }
    } else {
        outParts.hasNormals = false;
        const std::size_t count = static_cast<std::size_t>(-numNorms);
        if (w + count > words.size()) return false;
        outParts.lights.resize(count);
        for (std::size_t i = 0; i < count; ++i) {
            outParts.lights[i] = readU16(w);
        }
    }

    auto getOrPackDonorTex = [&](std::uint16_t rawTexWord, bool isTri) -> std::uint16_t {
        const std::uint16_t dblFlag = (targetGame == tr::GameVersion::TR3) ? (rawTexWord & 0x8000u) : 0u;
        const std::uint16_t donorTexId = rawTexWord & 0x7FFFu;
        if (auto it = donorTexToRuntimeTex.find(donorTexId); it != donorTexToRuntimeTex.end()) {
            return static_cast<std::uint16_t>(it->second | dblFlag);
        }
        if (donorTexId >= donor.objectTextures.size() || outObjTex.size() >= kReservedObjTexCount) {
            return static_cast<std::uint16_t>(kReservedObjTexBase | dblFlag);
        }

        const auto& src = donor.objectTextures[donorTexId];
        const std::uint32_t tile = src.tileAndFlag & 0x7FFFu;
        const int vCount = isTri ? 3 : 4;
        int minU = 255, minV = 255, maxU = 0, maxV = 0;
        for (int vi = 0; vi < vCount; ++vi) {
            const int u = src.vertices[vi * 4 + 1];
            const int v = src.vertices[vi * 4 + 3];
            if (u < minU) minU = u;
            if (u > maxU) maxU = u;
            if (v < minV) minV = v;
            if (v > maxV) maxV = v;
        }
        if (minU > maxU || minV > maxV) {
            minU = minV = maxU = maxV = 0;
        }

        const std::uint64_t rectKey =
            (static_cast<std::uint64_t>(src.attribute & 0x3u) << 48) |
            (static_cast<std::uint64_t>(tile) << 32) |
            (static_cast<std::uint64_t>(minU) << 24) |
            (static_cast<std::uint64_t>(minV) << 16) |
            (static_cast<std::uint64_t>(maxU) << 8) |
            static_cast<std::uint64_t>(maxV);

        PackedRectLoc loc{};
        if (auto rit = packedRectCache.find(rectKey); rit != packedRectCache.end()) {
            loc = rit->second;
        } else {
            if (!atlas.PackDonorRect(donor, tile, src.attribute, minU, minV, maxU, maxV, loc.page, loc.x, loc.y)) {
                loc = PackedRectLoc{0, 0, 0};
            }
            packedRectCache[rectKey] = loc;
        }

        PhdObjectTexture dst{};
        dst.drawtype = src.attribute;
        dst.tpage = static_cast<std::uint16_t>(outfitPageBase + loc.page);
        auto mapU = [&](int vi) -> std::uint16_t {
            if (vi >= vCount) return 0;
            return static_cast<std::uint16_t>(std::clamp(loc.x + (static_cast<int>(src.vertices[vi * 4 + 1]) - minU), 0, 255));
        };
        auto mapV = [&](int vi) -> std::uint16_t {
            if (vi >= vCount) return 0;
            return static_cast<std::uint16_t>(std::clamp(loc.y + (static_cast<int>(src.vertices[vi * 4 + 3]) - minV), 0, 255));
        };
        dst.u0 = mapU(0); dst.v0 = mapV(0);
        dst.u1 = mapU(1); dst.v1 = mapV(1);
        dst.u2 = mapU(2); dst.v2 = mapV(2);
        dst.u3 = mapU(3); dst.v3 = mapV(3);

        const auto runtimeTexId = static_cast<std::uint16_t>(kReservedObjTexBase + outObjTex.size());
        outObjTex.push_back(dst);
        donorTexToRuntimeTex[donorTexId] = runtimeTexId;
        return static_cast<std::uint16_t>(runtimeTexId | dblFlag);
    };

    auto getOrPackSolidTex = [&](std::uint16_t colWord) -> std::uint16_t {
        const std::uint16_t c16 = SampleDonorColoredPoly16(donor, colWord);
        if (auto it = solidColorTexCache.find(c16); it != solidColorTexCache.end()) {
            return it->second;
        }
        if (outObjTex.size() >= kReservedObjTexCount) {
            return static_cast<std::uint16_t>(kReservedObjTexBase);
        }
        int pg = 0, ix = 0, iy = 0;
        atlas.PackSolidColor(c16, pg, ix, iy);
        PhdObjectTexture dst{};
        dst.drawtype = 0; // Opaque
        dst.tpage = static_cast<std::uint16_t>(outfitPageBase + pg);
        dst.u0 = static_cast<std::uint16_t>(ix);     dst.v0 = static_cast<std::uint16_t>(iy);
        dst.u1 = static_cast<std::uint16_t>(ix + 1); dst.v1 = static_cast<std::uint16_t>(iy);
        dst.u2 = static_cast<std::uint16_t>(ix + 1); dst.v2 = static_cast<std::uint16_t>(iy + 1);
        dst.u3 = static_cast<std::uint16_t>(ix);     dst.v3 = static_cast<std::uint16_t>(iy + 1);

        const auto runtimeTexId = static_cast<std::uint16_t>(kReservedObjTexBase + outObjTex.size());
        outObjTex.push_back(dst);
        solidColorTexCache[c16] = runtimeTexId;
        return runtimeTexId;
    };

    if (w >= words.size()) return false;
    const std::int16_t numTQuads = readI16(w);
    if (numTQuads < 0 || w + static_cast<std::size_t>(numTQuads) * 5 > words.size()) return false;
    outParts.tquads.reserve(static_cast<std::size_t>(numTQuads) + 8);
    for (int i = 0; i < numTQuads; ++i) {
        std::array<std::uint16_t, 5> q{};
        for (int k = 0; k < 4; ++k) q[k] = readU16(w);
        q[4] = getOrPackDonorTex(readU16(w), false);
        outParts.tquads.push_back(q);
    }

    if (w >= words.size()) return false;
    const std::int16_t numTTris = readI16(w);
    if (numTTris < 0 || w + static_cast<std::size_t>(numTTris) * 4 > words.size()) return false;
    outParts.ttris.reserve(static_cast<std::size_t>(numTTris) + 8);
    for (int i = 0; i < numTTris; ++i) {
        std::array<std::uint16_t, 4> t{};
        for (int k = 0; k < 3; ++k) t[k] = readU16(w);
        t[3] = getOrPackDonorTex(readU16(w), true);
        outParts.ttris.push_back(t);
    }

    // Promote colored quads -> textured quads
    if (w >= words.size()) return false;
    const std::int16_t numCQuads = readI16(w);
    if (numCQuads < 0 || w + static_cast<std::size_t>(numCQuads) * 5 > words.size()) return false;
    for (int i = 0; i < numCQuads; ++i) {
        std::array<std::uint16_t, 5> q{};
        for (int k = 0; k < 4; ++k) q[k] = readU16(w);
        q[4] = getOrPackSolidTex(readU16(w));
        outParts.tquads.push_back(q);
    }

    // Promote colored tris -> textured tris
    if (w >= words.size()) return false;
    const std::int16_t numCTris = readI16(w);
    if (numCTris < 0 || w + static_cast<std::size_t>(numCTris) * 4 > words.size()) return false;
    for (int i = 0; i < numCTris; ++i) {
        std::array<std::uint16_t, 4> t{};
        for (int k = 0; k < 3; ++k) t[k] = readU16(w);
        t[3] = getOrPackSolidTex(readU16(w));
        outParts.ttris.push_back(t);
    }

    return true;
}

void EmitConvertedMeshBytes(const ConvertedMeshParts& p, std::vector<std::uint8_t>& outMeshBytes) {
    std::vector<std::uint16_t> outWords;
    outWords.reserve(256);
    for (std::uint16_t h : p.header) outWords.push_back(h);

    outWords.push_back(static_cast<std::uint16_t>(p.verts.size()));
    for (const auto& v : p.verts) {
        outWords.push_back(v[0]);
        outWords.push_back(v[1]);
        outWords.push_back(v[2]);
    }

    if (p.hasNormals) {
        outWords.push_back(static_cast<std::uint16_t>(p.normals.size()));
        for (const auto& n : p.normals) {
            outWords.push_back(n[0]);
            outWords.push_back(n[1]);
            outWords.push_back(n[2]);
        }
    } else {
        outWords.push_back(static_cast<std::uint16_t>(-static_cast<std::int16_t>(p.lights.size())));
        for (std::uint16_t l : p.lights) outWords.push_back(l);
    }

    outWords.push_back(static_cast<std::uint16_t>(p.tquads.size()));
    for (const auto& q : p.tquads) {
        for (std::uint16_t v : q) outWords.push_back(v);
    }
    outWords.push_back(static_cast<std::uint16_t>(p.ttris.size()));
    for (const auto& t : p.ttris) {
        for (std::uint16_t v : t) outWords.push_back(v);
    }
    outWords.push_back(0); // numColoredQuads = 0
    outWords.push_back(0); // numColoredTris  = 0
    if ((outWords.size() & 1u) != 0) {
        outWords.push_back(0); // 4-byte alignment
    }

    outMeshBytes.resize(outWords.size() * 2);
    std::memcpy(outMeshBytes.data(), outWords.data(), outMeshBytes.size());
}

bool ConvertDonorMesh(
    const tr::LevelFile& donor,
    std::uint32_t meshByteOffset,
    tr::GameVersion targetGame,
    std::int32_t outfitPageBase,
    MultiPageAtlas16& atlas,
    std::vector<PhdObjectTexture>& outObjTex,
    std::unordered_map<std::uint64_t, PackedRectLoc>& packedRectCache,
    std::unordered_map<std::uint16_t, std::uint16_t>& solidColorTexCache,
    std::unordered_map<std::uint16_t, std::uint16_t>& donorTexToRuntimeTex,
    std::vector<std::uint8_t>& outMeshBytes) {
    ConvertedMeshParts parts;
    if (!ParseAndConvertDonorMesh(
            donor, meshByteOffset, targetGame, outfitPageBase,
            atlas, outObjTex, packedRectCache, solidColorTexCache, donorTexToRuntimeTex, parts)) {
        return false;
    }
    EmitConvertedMeshBytes(parts, outMeshBytes);
    return true;
}

// Composites two donor meshes (used to overlay TR2/TR3's standalone back-holstered shotgun
// mesh onto the donor's torso mesh for TR1, translating from head-joint space into torso space!).
bool ConvertAndMergeTwoDonorMeshes(
    const tr::LevelFile& donor,
    std::uint32_t baseMeshByteOffset,
    std::uint32_t overlayMeshByteOffset,
    std::int16_t overlayDx,
    std::int16_t overlayDy,
    std::int16_t overlayDz,
    tr::GameVersion targetGame,
    std::int32_t outfitPageBase,
    MultiPageAtlas16& atlas,
    std::vector<PhdObjectTexture>& outObjTex,
    std::unordered_map<std::uint64_t, PackedRectLoc>& packedRectCache,
    std::unordered_map<std::uint16_t, std::uint16_t>& solidColorTexCache,
    std::unordered_map<std::uint16_t, std::uint16_t>& donorTexToRuntimeTex,
    std::vector<std::uint8_t>& outMeshBytes) {
    ConvertedMeshParts a, b;
    if (!ParseAndConvertDonorMesh(
            donor, baseMeshByteOffset, targetGame, outfitPageBase,
            atlas, outObjTex, packedRectCache, solidColorTexCache, donorTexToRuntimeTex, a)) {
        return false;
    }
    if (!ParseAndConvertDonorMesh(
            donor, overlayMeshByteOffset, targetGame, outfitPageBase,
            atlas, outObjTex, packedRectCache, solidColorTexCache, donorTexToRuntimeTex, b)) {
        EmitConvertedMeshBytes(a, outMeshBytes);
        return true;
    }

    const auto baseVert = static_cast<std::uint16_t>(a.verts.size());
    for (const auto& v : b.verts) {
        const auto vx = static_cast<std::int16_t>(static_cast<std::int16_t>(v[0]) + overlayDx);
        const auto vy = static_cast<std::int16_t>(static_cast<std::int16_t>(v[1]) + overlayDy);
        const auto vz = static_cast<std::int16_t>(static_cast<std::int16_t>(v[2]) + overlayDz);
        a.verts.push_back({static_cast<std::uint16_t>(vx), static_cast<std::uint16_t>(vy), static_cast<std::uint16_t>(vz)});
    }

    if (a.hasNormals) {
        if (b.hasNormals) {
            a.normals.insert(a.normals.end(), b.normals.begin(), b.normals.end());
        } else {
            for (std::size_t i = 0; i < b.verts.size(); ++i) {
                a.normals.push_back({0, static_cast<std::uint16_t>(-16384), 0});
            }
        }
    } else {
        if (!b.hasNormals) {
            a.lights.insert(a.lights.end(), b.lights.begin(), b.lights.end());
        } else {
            for (std::size_t i = 0; i < b.verts.size(); ++i) {
                a.lights.push_back(4096);
            }
        }
    }

    for (auto q : b.tquads) {
        for (int k = 0; k < 4; ++k) q[k] = static_cast<std::uint16_t>(q[k] + baseVert);
        a.tquads.push_back(q);
    }
    for (auto t : b.ttris) {
        for (int k = 0; k < 3; ++k) t[k] = static_cast<std::uint16_t>(t[k] + baseVert);
        a.ttris.push_back(t);
    }

    EmitConvertedMeshBytes(a, outMeshBytes);
    return true;
}

bool ApplyDonorOutfitOnRenderThread(DynamicDllSlot& slot, const std::string& requestedOutfitId) {
    if (slot.outfitPageIdx < 0 || slot.objectTextures == nullptr || slot.meshesPtrPtr == nullptr || *slot.meshesPtrPtr == nullptr) {
        return false;
    }

    tr::OutfitResolution res;
    if (!tr::ResolveOutfitDonorAnyGame(
            slot.opts.gameDir,
            slot.opts.customAssetsDir,
            slot.opts.autoExtractFromGameFiles,
            slot.targetGame,
            requestedOutfitId,
            res)) {
        CMO_LOG_INFO("[Dynamic] No classic donor for '%s' in %s; falling back to level default.",
                     requestedOutfitId.c_str(), slot.dllLabel.c_str());
        RestoreDefaultOutfit(slot);
        slot.appliedOutfitId = requestedOutfitId; // Avoid re-trying every frame
        return false;
    }

    auto donor = LoadDonorCached(res.donorFilePath);
    if (!donor) {
        RestoreDefaultOutfit(slot);
        slot.appliedOutfitId = requestedOutfitId;
        return false;
    }

    const std::uint32_t defaultDonorBodySlot = GetBodySlotForVersion(donor->version, donor.get());
    const std::uint32_t donorBodySlot =
        (res.donorBodySlotOverride != 0xFFFFFFFFu) ? res.donorBodySlotOverride : defaultDonorBodySlot;
    const tr::Moveable* donorBodyMov = tr::FindMoveable(*donor, donorBodySlot);
    const tr::Moveable* donorDefaultBodyMov = tr::FindMoveable(*donor, defaultDonorBodySlot);
    if (donorBodyMov == nullptr || donorBodyMov->numMeshes < 15) {
        CMO_LOG_ERROR("[Dynamic] Donor '%s' missing body slot %u", res.outfitId.c_str(), donorBodySlot);
        RestoreDefaultOutfit(slot);
        slot.appliedOutfitId = requestedOutfitId;
        return false;
    }

    // 1. Pack ONLY this single donor outfit into our multi-page 256x256 16-bit ARGB1555 atlas & mesh heap.
    const int availPages = (std::min)(kMaxOutfitPages, kMaxTexPages - slot.outfitPageIdx);
    MultiPageAtlas16 atlas(availPages > 0 ? availPages : 1);
    std::vector<PhdObjectTexture> newObjTex;
    newObjTex.reserve(512);
    std::unordered_map<std::uint64_t, PackedRectLoc> packedRectCache;
    std::unordered_map<std::uint16_t, std::uint16_t> solidColorTexCache;
    std::unordered_map<std::uint16_t, std::uint16_t> donorTexToRuntimeTex;

    std::vector<std::uint8_t> newMeshHeap;
    newMeshHeap.reserve(65536);
    // Deduplicate converted donor meshes by their donor meshByteOffset!
    std::unordered_map<std::uint32_t, std::size_t> donorMeshOffToHeapOff;

    auto convertAndStoreMesh = [&](std::uint32_t donorMeshPtrIdx) -> std::size_t {
        if (donorMeshPtrIdx >= donor->meshPointers.size()) return SIZE_MAX;
        const std::uint32_t byteOff = donor->meshPointers[donorMeshPtrIdx];
        if (auto it = donorMeshOffToHeapOff.find(byteOff); it != donorMeshOffToHeapOff.end()) {
            return it->second;
        }
        std::vector<std::uint8_t> meshBytes;
        if (!ConvertDonorMesh(
                *donor, byteOff, slot.targetGame, slot.outfitPageIdx,
                atlas, newObjTex, packedRectCache, solidColorTexCache, donorTexToRuntimeTex,
                meshBytes)) {
            return SIZE_MAX;
        }
        const std::size_t heapOff = newMeshHeap.size();
        newMeshHeap.insert(newMeshHeap.end(), meshBytes.begin(), meshBytes.end());
        donorMeshOffToHeapOff[byteOff] = heapOff;
        return heapOff;
    };

    // Convert donor's body slot (15 limbs) first (falling back to default body slot if an override like
    // TR1 LARA_EXTRA slot 5 has a dummy limb such as head).
    std::array<std::size_t, 15> donorBodyHeapOffs{};
    std::array<std::uint32_t, 15> donorBodyByteOffs{};
    donorBodyHeapOffs.fill(SIZE_MAX);
    donorBodyByteOffs.fill(0xFFFFFFFFu);
    for (std::uint16_t limb = 0; limb < 15; ++limb) {
        std::uint32_t ptrIdx = donorBodyMov->startingMesh + limb;
        if (donorBodySlot != defaultDonorBodySlot && donorDefaultBodyMov != nullptr &&
            IsDonorLimbDummy(*donor, donorBodySlot, limb, ptrIdx)) {
            ptrIdx = donorDefaultBodyMov->startingMesh + limb;
        }
        if (ptrIdx < donor->meshPointers.size()) {
            donorBodyByteOffs[limb] = donor->meshPointers[ptrIdx];
        }
        donorBodyHeapOffs[limb] = convertAndStoreMesh(ptrIdx);
    }

    // Pre-convert donor's PISTOLS (slot 1) thigh holsters (limbs 1 & 4) for clean cross-game holster fallback.
    const tr::Moveable* donorPistolsMov = tr::FindMoveable(*donor, 1);
    std::size_t donorPistolThighL = donorBodyHeapOffs[1];
    std::size_t donorPistolThighR = donorBodyHeapOffs[4];
    if (donorPistolsMov != nullptr && donorPistolsMov->numMeshes >= 5) {
        if (!IsDonorLimbDummy(*donor, 1, 1, donorPistolsMov->startingMesh + 1)) {
            donorPistolThighL = convertAndStoreMesh(donorPistolsMov->startingMesh + 1);
        }
        if (!IsDonorLimbDummy(*donor, 1, 4, donorPistolsMov->startingMesh + 4)) {
            donorPistolThighR = convertAndStoreMesh(donorPistolsMov->startingMesh + 4);
        }
    }

    // For TR1 targets with TR2/TR3 donors: composite donor's torso (limb 7) + TR2/TR3's standalone
    // back-holstered shotgun mesh (SHOTGUN slot 3, limb 14) into one combined mesh!
    std::size_t tr1BackShotgunTorsoOff = donorBodyHeapOffs[7];
    if (slot.targetGame == tr::GameVersion::TR1 && donor->version != tr::GameVersion::TR1 &&
        donorBodyByteOffs[7] != 0xFFFFFFFFu) {
        const tr::Moveable* donorShotgunMov = tr::FindMoveable(*donor, 3);
        if (donorShotgunMov != nullptr && donorShotgunMov->numMeshes >= 15 &&
            !IsDonorLimbDummy(*donor, 3, 14, donorShotgunMov->startingMesh + 14)) {
            const std::uint32_t backGunByteOff = donor->meshPointers[donorShotgunMov->startingMesh + 14];
            std::vector<std::uint8_t> mergedBytes;
            // In TR2/TR3, SHOTGUN[14] is positioned in neck/head-joint space (Y=0 at neck),
            // whereas TR1's SHOTGUN[7] is in torso space (neck at Y=-185, back offset Z=-22, X=-6).
            if (ConvertAndMergeTwoDonorMeshes(
                    *donor, donorBodyByteOffs[7], backGunByteOff,
                    -6, -185, -22,
                    slot.targetGame, slot.outfitPageIdx,
                    atlas, newObjTex, packedRectCache, solidColorTexCache, donorTexToRuntimeTex,
                    mergedBytes)) {
                tr1BackShotgunTorsoOff = newMeshHeap.size();
                newMeshHeap.insert(newMeshHeap.end(), mergedBytes.begin(), mergedBytes.end());
            }
        }
    }

    // Build per-target-slot mesh offset plans.
    struct SlotPlan {
        const SavedMoveableSlot* saved = nullptr;
        std::vector<std::size_t> heapOffs; // SIZE_MAX means keep target level's original mesh pointer
    };
    std::vector<SlotPlan> plans;
    const std::uint32_t targetBodySlot = GetBodySlotForVersion(slot.targetGame);
    const bool sameGame = (slot.targetGame == donor->version);
    const bool isGymNoWeapons = (res.outfitId == "tr1_gym" || res.outfitId == "tr2_gym" || res.outfitId == "tr3_gym");

    for (const auto& saved : slot.origLaraSlots) {
        SlotPlan plan;
        plan.saved = &saved;
        plan.heapOffs.assign(saved.numMeshes, SIZE_MAX);

        const std::uint32_t mappedDonorSlot = MapTargetSlotToDonorSlot(saved.objectId, slot.targetGame, donor->version);
        const tr::Moveable* donorMov =
            (mappedDonorSlot != 0xFFFFFFFFu) ? tr::FindMoveable(*donor, mappedDonorSlot) : nullptr;

        // Body slots: in TR3, BOTH slot 0 (LARA) and slot 315 (LARA_SKIN) hold Lara's active body skin!
        const bool isTargetBodySlot =
            (saved.objectId == targetBodySlot) ||
            (slot.targetGame == tr::GameVersion::TR3 && saved.objectId == 0);

        if (isTargetBodySlot) {
            for (std::uint16_t limb = 0; limb < saved.numMeshes && limb < 15; ++limb) {
                plan.heapOffs[limb] = donorBodyHeapOffs[limb];
            }
        } else if (saved.objectId == 2 && slot.targetGame != tr::GameVersion::TR1) {
            // HAIR (braid) in TR2/TR3:
            // - For TR1 donors (which already have Lara's 1996 hair bun sculpted onto her head!),
            //   hide the extra braid cleanly by pointing all 6 braid segments to an empty classic mesh!
            // - For TR2/TR3 donors, use the donor's 6 braid meshes.
            if (donor->version == tr::GameVersion::TR1) {
                const std::size_t emptyOff = newMeshHeap.size();
                // Valid 24-byte empty classic mesh: center[3]+radius(5w), 0 verts, 0 norms, 0 tquads, 0 ttris, 0 cquads, 0 ctris, pad
                constexpr std::uint16_t kEmptyMesh[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
                const auto* raw = reinterpret_cast<const std::uint8_t*>(kEmptyMesh);
                newMeshHeap.insert(newMeshHeap.end(), raw, raw + sizeof(kEmptyMesh));
                for (std::uint16_t m = 0; m < saved.numMeshes; ++m) {
                    plan.heapOffs[m] = emptyOff;
                }
            } else if (donorMov != nullptr && donorMov->numMeshes >= saved.numMeshes) {
                for (std::uint16_t m = 0; m < saved.numMeshes; ++m) {
                    plan.heapOffs[m] = convertAndStoreMesh(donorMov->startingMesh + m);
                }
            }
        } else {
            // Weapon slots (pistols, shotgun, magnums/auto/deagle, uzis, harpoon, mp5/m16, grenade, rocket, flare)
            for (std::uint16_t limb = 0; limb < saved.numMeshes && limb < 15; ++limb) {
                // Special case: TR1 back-holstered shotgun torso (slot 2, limb 7) with TR2/TR3 donor!
                if (slot.targetGame == tr::GameVersion::TR1 && saved.objectId == 2 && limb == 7 && !sameGame) {
                    plan.heapOffs[limb] = tr1BackShotgunTorsoOff;
                    continue;
                }

                if (sameGame && donorMov != nullptr && limb < donorMov->numMeshes && !isGymNoWeapons) {
                    if (!IsDonorLimbDummy(*donor, mappedDonorSlot, limb, donorMov->startingMesh + limb)) {
                        plan.heapOffs[limb] = convertAndStoreMesh(donorMov->startingMesh + limb);
                    }
                    // If donor limb is dummy (unused by that weapon), keep target's original dummy untouched.
                } else if (!sameGame && !isGymNoWeapons) {
                    // Cross-game weapon slot:
                    // - Keep target game's NATIVE weapon hands (10, 13) for non-pistol weapons so TR2 Auto Pistols
                    //   always show dual Auto Pistols, TR3 Deagle shows Deagle, etc. (never a dummy thigh in hand!).
                    // - For PISTOLS (slot 1), donor's non-dummy pistols hands (10, 13) match nicely across all 3 games.
                    // - For thigh holsters (1, 4), use donor's PISTOLS holster thighs (symmetric & matching outfit!).
                    // - For TR2/TR3 back-gun mesh (limb 14 on shotgun/m16/mp5/harpoon/grenade/rocket), keep target's native gun!
                    // - For other non-dummy limbs (e.g. Uzi firing head at limb 14), use donor if non-dummy.
                    if (limb == 1) {
                        plan.heapOffs[limb] = donorPistolThighL;
                    } else if (limb == 4) {
                        plan.heapOffs[limb] = donorPistolThighR;
                    } else if (limb == 10 || limb == 13) {
                        if (saved.objectId == 1 && donorMov != nullptr && limb < donorMov->numMeshes &&
                            !IsDonorLimbDummy(*donor, mappedDonorSlot, limb, donorMov->startingMesh + limb)) {
                            plan.heapOffs[limb] = convertAndStoreMesh(donorMov->startingMesh + limb);
                        }
                        // Else SIZE_MAX -> keep target level's native weapon-hand mesh!
                    } else if (limb == 14) {
                        // In TR2/TR3, limb 14 on shotgun/m16/mp5/harpoon/grenade/rocket is the back-weapon mesh,
                        // whereas on UZIS (slot 5) it's Lara's Uzi-firing head!
                        const bool isUziSlot =
                            (slot.targetGame == tr::GameVersion::TR1 && saved.objectId == 4) ||
                            (slot.targetGame != tr::GameVersion::TR1 && saved.objectId == 5);
                        if (isUziSlot && donorMov != nullptr && limb < donorMov->numMeshes &&
                            !IsDonorLimbDummy(*donor, mappedDonorSlot, limb, donorMov->startingMesh + limb)) {
                            plan.heapOffs[limb] = convertAndStoreMesh(donorMov->startingMesh + limb);
                        } else if (isUziSlot) {
                            plan.heapOffs[limb] = donorBodyHeapOffs[14];
                        }
                        // Else SIZE_MAX -> keep target's native back-weapon mesh (M16, MP5, Harpoon, etc.)!
                    } else if (limb == 7 && slot.targetGame == tr::GameVersion::TR1) {
                        plan.heapOffs[limb] = donorBodyHeapOffs[7];
                    }
                    // Remaining unused dummy limbs stay SIZE_MAX (target's original).
                } else {
                    // Gym outfits (no weapon holsters): keep weapon hands (10, 13) & TR2/3 back weapons (14),
                    // use donor's body limbs for thighs/torso/etc.
                    const bool isNativeWeaponPart =
                        (limb == 10 || limb == 13 ||
                         (slot.targetGame != tr::GameVersion::TR1 && saved.objectId >= 3 && limb == 14));
                    if (!isNativeWeaponPart) {
                        plan.heapOffs[limb] = donorBodyHeapOffs[limb];
                    }
                }
            }
        }
        plans.push_back(std::move(plan));
    }

    // For TR1 targets with TR2/TR3 donors: convert the donor's 6-segment HAIR (slot 2) braid
    // so tomb1.dll's built-in Classic braid renderer draws it with full physics & Classic lighting!
    std::array<std::size_t, 6> tr1HairHeapOffs{};
    tr1HairHeapOffs.fill(SIZE_MAX);
    bool tr1BraidReady = false;
    if (slot.targetGame == tr::GameVersion::TR1 && donor->version != tr::GameVersion::TR1 &&
        slot.tr1BraidHookInstalled) {
        const tr::Moveable* donorHairMov = tr::FindMoveable(*donor, 2);
        if (donorHairMov != nullptr && donorHairMov->numMeshes >= 6) {
            bool allOk = true;
            for (std::uint16_t m = 0; m < 6; ++m) {
                tr1HairHeapOffs[m] = convertAndStoreMesh(donorHairMov->startingMesh + m);
                if (tr1HairHeapOffs[m] == SIZE_MAX) {
                    allOk = false;
                    break;
                }
            }
            tr1BraidReady = allOk;
        }
    }

    // 2. Write the outfit's ObjectTextures into the reserved top 1024 slots [3072..4095].
    if (!newObjTex.empty()) {
        std::memcpy(
            slot.objectTextures + kReservedObjTexBase,
            newObjTex.data(),
            newObjTex.size() * sizeof(PhdObjectTexture));
    }

    // 3. Upload the updated 256x256 16-bit outfit pages (typically 2 pages) to GPU via [g_context + 0x238]!
    slot.outfitPages16.clear();
    slot.outfitPages16.reserve(atlas.pages.size());
    for (auto& pg : atlas.pages) {
        slot.outfitPages16.push_back(std::move(pg.pixels));
    }
    const auto numOutfitPages = static_cast<std::int32_t>(slot.outfitPages16.size());
    if (slot.contextPtr != nullptr && *slot.contextPtr != nullptr && slot.texPagePtrs != nullptr) {
        FnUploadClassicTextures uploadFn = nullptr;
        std::memcpy(&uploadFn, *slot.contextPtr + 0x238, sizeof(uploadFn));
        if (uploadFn != nullptr) {
            const std::int32_t totalPages = slot.outfitPageIdx + numOutfitPages;
            if (slot.targetGame == tr::GameVersion::TR1 && !slot.tr1LevelPages16.empty()) {
                std::array<void*, kMaxTexPages> ptrs16{};
                for (std::int32_t p = 0; p < slot.origNumTexPages && p < kMaxTexPages; ++p) {
                    ptrs16[p] = slot.tr1LevelPages16.data() + static_cast<std::size_t>(p) * 65536u;
                }
                for (std::int32_t op = 0; op < numOutfitPages && (slot.outfitPageIdx + op) < kMaxTexPages; ++op) {
                    ptrs16[slot.outfitPageIdx + op] = slot.outfitPages16[static_cast<std::size_t>(op)].data();
                }
                uploadFn(ptrs16.data(), totalPages, slot.palette256, 16, slot.isNonHdCb);
            } else {
                for (std::int32_t op = 0; op < numOutfitPages && (slot.outfitPageIdx + op) < kMaxTexPages; ++op) {
                    slot.texPagePtrs[slot.outfitPageIdx + op] = slot.outfitPages16[static_cast<std::size_t>(op)].data();
                }
                if (slot.numTexPagesPtr != nullptr && *slot.numTexPagesPtr < totalPages) {
                    *slot.numTexPagesPtr = totalPages;
                }
                uploadFn(slot.texPagePtrs, totalPages, slot.palette256, 16, slot.isNonHdCb);
            }
            slot.texturesUploadedForOutfit = true;
        }
    }

    // 4. Commit the new mesh heap. Retire the old heap instead of freeing it mid-level so
    //    any saved pointers (e.g. Photo Mode's backup of lara.mesh_ptrs) can NEVER dangle!
    slot.tr1HasClassicBraid = 0; // Pause TR1 braid draw while swapping heap
    const auto oldHeapLo = reinterpret_cast<std::uintptr_t>(slot.outfitMeshHeap.data());
    const auto oldHeapHi = oldHeapLo + slot.outfitMeshHeap.size();
    if (!slot.outfitMeshHeap.empty()) {
        slot.retiredHeaps.push_back(std::move(slot.outfitMeshHeap));
    }
    slot.outfitMeshHeap = std::move(newMeshHeap);
    const auto heapBase = reinterpret_cast<std::uintptr_t>(slot.outfitMeshHeap.data());

    if (tr1BraidReady) {
        for (std::size_t m = 0; m < 6; ++m) {
            slot.tr1HairPtrs[m] = heapBase + tr1HairHeapOffs[m];
        }
        if (slot.tr1HairMeshIdxPtr != nullptr) {
            *slot.tr1HairMeshIdxPtr = 0;
        }
        slot.tr1HasClassicBraid = 1;
    }

    std::unordered_map<std::uint32_t, std::vector<std::uintptr_t>> oldActivePtrs = std::move(slot.activeSlotPtrs);
    slot.activeSlotPtrs.clear();

    std::uintptr_t* meshesArr = *slot.meshesPtrPtr;
    for (const auto& plan : plans) {
        const auto* saved = plan.saved;
        std::vector<std::uintptr_t> newPtrs(saved->numMeshes);
        for (std::uint16_t m = 0; m < saved->numMeshes; ++m) {
            const std::uintptr_t ptr =
                (plan.heapOffs[m] != SIZE_MAX) ? (heapBase + plan.heapOffs[m]) : saved->origPtrs[m];
            newPtrs[m] = ptr;
            meshesArr[saved->startMesh + m] = ptr;
        }
        slot.activeSlotPtrs[saved->objectId] = std::move(newPtrs);
    }

    // 5. Update lara.mesh_ptrs[0..14] directly so Lara swaps live on this exact frame!
    //    Check body slot FIRST so shared body limbs never mis-identify as weapon slots.
    if (slot.laraMeshPtrs != nullptr) {
        const auto bodyIt = slot.activeSlotPtrs.find(targetBodySlot);
        const auto oldBodyIt = oldActivePtrs.find(targetBodySlot);
        const SavedMoveableSlot* origBody = FindSavedSlot(slot, targetBodySlot);

        for (std::size_t limb = 0; limb < 15; ++limb) {
            const std::uintptr_t cur = slot.laraMeshPtrs[limb];
            std::uint32_t matchedObjId = targetBodySlot;
            bool matched = false;

            // Check body slot first (previously active, then level original).
            if (oldBodyIt != oldActivePtrs.end() && limb < oldBodyIt->second.size() && oldBodyIt->second[limb] == cur) {
                matchedObjId = targetBodySlot;
                matched = true;
            } else if (origBody != nullptr && limb < origBody->origPtrs.size() && origBody->origPtrs[limb] == cur) {
                matchedObjId = targetBodySlot;
                matched = true;
            }

            // Otherwise check weapon slots (previously active, then level original).
            if (!matched) {
                for (const auto& [objId, ptrs] : oldActivePtrs) {
                    if (objId == targetBodySlot || (slot.targetGame == tr::GameVersion::TR3 && objId == 0)) continue;
                    if (limb < ptrs.size() && ptrs[limb] == cur) {
                        matchedObjId = objId;
                        matched = true;
                        break;
                    }
                }
            }
            if (!matched) {
                for (const auto& saved : slot.origLaraSlots) {
                    if (saved.objectId == targetBodySlot || (slot.targetGame == tr::GameVersion::TR3 && saved.objectId == 0)) continue;
                    if (limb < saved.origPtrs.size() && saved.origPtrs[limb] == cur) {
                        matchedObjId = saved.objectId;
                        matched = true;
                        break;
                    }
                }
            }

            if (auto nit = slot.activeSlotPtrs.find(matchedObjId); nit != slot.activeSlotPtrs.end() && limb < nit->second.size()) {
                slot.laraMeshPtrs[limb] = nit->second[limb];
            } else if (bodyIt != slot.activeSlotPtrs.end() && limb < bodyIt->second.size()) {
                if (matched || (cur >= oldHeapLo && cur < oldHeapHi)) {
                    slot.laraMeshPtrs[limb] = bodyIt->second[limb];
                }
            }
        }
    }

    slot.appliedOutfitId = requestedOutfitId;
    CMO_LOG_INFO("[Dynamic] Loaded Classic outfit '%s' (donor=%s) in %s: %zu objTex, %zu KB meshes, pages=%d..%d (overflow=%d)",
                 requestedOutfitId.c_str(),
                 tr::GameVersionName(donor->version),
                 slot.dllLabel.c_str(),
                 newObjTex.size(),
                 slot.outfitMeshHeap.size() / 1024u,
                 slot.outfitPageIdx,
                 slot.outfitPageIdx + numOutfitPages - 1,
                 atlas.overflowCount);
    return true;
}

template <std::size_t SlotIdx>
std::uint64_t DrawLaraTrmHook(std::uint64_t a1, std::uint64_t a2, std::uint64_t a3, std::uint64_t a4) {
    auto& slot = g_slots[SlotIdx];

    if (slot.active && slot.contextPtr != nullptr && *slot.contextPtr != nullptr) {
        std::uint8_t* ctx = *slot.contextPtr;
        const std::uint32_t flags = *reinterpret_cast<const std::uint32_t*>(ctx + 0x854);

        // Only run dynamic Classic outfit swapping when in Classic graphics mode!
        if ((flags & 1u) == 0) {
            std::uintptr_t* curMeshes = (slot.meshesPtrPtr != nullptr) ? *slot.meshesPtrPtr : nullptr;
            const std::uint64_t curGen = g_levelGen.load(std::memory_order_acquire);

            if (curMeshes != nullptr && (curMeshes != slot.lastMeshesBase || curGen != slot.lastLevelGen)) {
                SnapshotLevelOriginalState(slot);
                slot.lastSeenContextOutfitId = -1; // Re-apply active outfit on new level
            }

            // Determine desired outfit ID:
            // 1. INI ForceOutfit override
            // 2. Live [g_context + 0x348] enum (instant when changed right inside Classic mode menu!)
            // 3. Fallback to observed OUTFIT_*.TRM filename (for custom TRX_* outfits)
            std::string desiredId;
            if (!slot.opts.forceOutfit.empty()) {
                desiredId = tr::NormalizeOutfitId(slot.opts.forceOutfit);
            } else {
                const std::int32_t ctxOutfitId = *reinterpret_cast<const std::int32_t*>(ctx + 0x348);
                if (ctxOutfitId > 0) {
                    desiredId = OutfitIdFromContextEnum(ctxOutfitId, slot.targetGame);
                    if (desiredId.empty()) {
                        // Remastered-only TRX_* ID (> 14): only use observed TRM if it is itself a trx_* ID,
                        // preventing stale built-in TRM names from bleeding in!
                        std::lock_guard<std::mutex> lock(g_trmMutex);
                        if (g_lastObservedTrmOutfit.rfind("trx_", 0) == 0) {
                            desiredId = g_lastObservedTrmOutfit;
                        } else {
                            desiredId = "unsupported_" + std::to_string(ctxOutfitId);
                        }
                    }
                } else {
                    desiredId = "default";
                }
            }

            if (desiredId.empty()) {
                desiredId = "default";
            }

            if (desiredId != slot.appliedOutfitId) {
                if (desiredId == "default") {
                    RestoreDefaultOutfit(slot);
                } else {
                    ApplyDonorOutfitOnRenderThread(slot, desiredId);
                }
            }
        }
    }

    return slot.origDrawLaraTrm(a1, a2, a3, a4);
}

constexpr std::array<FnDrawLaraTrm, kMaxSlots> kHooks = {
    &DrawLaraTrmHook<0>,
    &DrawLaraTrmHook<1>,
    &DrawLaraTrmHook<2>,
    &DrawLaraTrmHook<3>,
};

tr::GameVersion DetectGameVersionFromLabel(const char* dllLabel) {
    if (dllLabel == nullptr) return tr::GameVersion::Unknown;
    std::string s(dllLabel);
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (s.find("tomb1") != std::string::npos) return tr::GameVersion::TR1;
    if (s.find("tomb2") != std::string::npos) return tr::GameVersion::TR2;
    if (s.find("tomb3") != std::string::npos) return tr::GameVersion::TR3;
    return tr::GameVersion::Unknown;
}

} // namespace

void NotifyClassicDynamicLevelLoaded() {
    g_levelGen.fetch_add(1, std::memory_order_release);
}

void NotifyClassicDynamicOutfitTrm(const std::string& outfitTrm) {
    const std::string norm = tr::NormalizeOutfitId(outfitTrm);
    if (norm.empty()) return;
    std::lock_guard<std::mutex> lock(g_trmMutex);
    g_lastObservedTrmOutfit = norm;
}

void AttachClassicDynamicToGameDll(HMODULE gameDll, const char* dllLabel, const ClassicDynamicOptions& opts) {
    if (gameDll == nullptr) return;

    {
        std::lock_guard<std::mutex> lock(g_initMutex);
        if (g_attachedDlls.count(gameDll) > 0) return;
        g_attachedDlls.insert(gameDll);
    }

    std::uint8_t* textStart = nullptr;
    std::size_t textSize = 0;
    if (!GetTextSection(gameDll, textStart, textSize)) {
        CMO_LOG_ERROR("[Dynamic] Could not locate .text in %s", dllLabel);
        return;
    }
    const auto dllBase = reinterpret_cast<std::uintptr_t>(gameDll);

    // 1. Un-grey the Outfit menu & Photo Mode Outfit row in Classic mode:
    //    - Unlock clicking/selecting the Outfit row in Classic mode (84 ?? 54 08 00 00 75 03)
    //    - Pause/Extras menu text color: WHITE for supported Classic outfits (1..14), GREY for fallback (15..41)
    //    - Photo Mode Outfit row text color: WHITE for supported Classic outfits (1..14), GREY for fallback (15..41)
    if (opts.enableOutfitMenuInClassic && textSize >= 30) {
        const std::uint8_t jmpShort[2] = {0xEB, 0x03};
        for (std::size_t i = 0; i + 8 <= textSize; ++i) {
            const std::uint8_t* p = textStart + i;
            if (p[0] == 0x84 && (p[1] >= 0x80 && p[1] <= 0xBF) &&
                p[2] == 0x54 && p[3] == 0x08 && p[4] == 0x00 && p[5] == 0x00 &&
                p[6] == 0x75 && p[7] == 0x03) {
                if (PatchBytes(textStart + i + 6, jmpShort, sizeof(jmpShort))) {
                    CMO_LOG_INFO("[Dynamic] Unlocked Outfit menu in Classic mode in %s at +0x%llX",
                                 dllLabel,
                                 static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(textStart + i + 6) - dllBase));
                }
            }
        }

        // 1b. Pause/Extras menu Outfit row selective un-grey:
        // Steam AOB (6-byte `and [reg], ~0x4000`):
        //   F6 [80..87] 54 08 00 00 01 74 14 81 [20..27] FF BF FF FF 8B 05 <disp32> 89 [80..87] 48 03 00 00
        // Epic AOB (7-byte REX.B `and [r8..r15], ~0x4000`):
        //   F6 [80..87] 54 08 00 00 01 74 15 41 81 [20..27] FF BF FF FF 8B 05 <disp32> 89 [80..87] 48 03 00 00
        for (std::size_t i = 0; i + 28 <= textSize; ++i) {
            std::uint8_t* p = textStart + i;
            if (p[0] != 0xF6 || p[1] < 0x80 || p[1] > 0x87 ||
                p[2] != 0x54 || p[3] != 0x08 || p[4] != 0x00 || p[5] != 0x00 || p[6] != 0x01 ||
                p[7] != 0x74) {
                continue;
            }
            std::size_t movOff = 0;
            if (p[8] == 0x14 && p[9] == 0x81 && (p[10] >= 0x20 && p[10] <= 0x27) &&
                p[11] == 0xFF && p[12] == 0xBF && p[13] == 0xFF && p[14] == 0xFF) {
                movOff = 15;
            } else if (p[8] == 0x15 && p[9] == 0x41 && p[10] == 0x81 && (p[11] >= 0x20 && p[11] <= 0x27) &&
                       p[12] == 0xFF && p[13] == 0xBF && p[14] == 0xFF && p[15] == 0xFF) {
                movOff = 16;
            } else {
                continue;
            }
            if (p[movOff] != 0x8B || p[movOff + 1] != 0x05 ||
                p[movOff + 6] != 0x89 || p[movOff + 7] < 0x80 || p[movOff + 7] > 0x87 ||
                p[movOff + 8] != 0x48 || p[movOff + 9] != 0x03 || p[movOff + 10] != 0x00 || p[movOff + 11] != 0x00) {
                continue;
            }

            std::int32_t dSel = 0;
            std::memcpy(&dSel, p + movOff + 2, 4);
            const auto selOutfitPtr = reinterpret_cast<std::uintptr_t>(p + movOff + 6) + static_cast<std::intptr_t>(dSel);

            // 43-byte stub:
            //   test byte ptr [reg+854h], 1 ; jne ret_white (+0x1E)
            //   mov rax, selOutfitPtr ; mov eax, [rax] ; mov [reg+348h], eax
            //   cmp eax, 1 ; jl ret_grey (+8) ; cmp eax, 14 ; jg ret_grey (+3)
            //   or al, 1 (ZF=0 -> WHITE) ; ret
            // ret_grey:
            //   cmp eax, eax (ZF=1 -> GREY) ; ret
            std::uint8_t menuStub[43] = {
                p[0], p[1], 0x54, 0x08, 0x00, 0x00, 0x01,
                0x75, 0x1E,
                0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,
                0x8B, 0x00,
                0x89, p[movOff + 7], 0x48, 0x03, 0x00, 0x00,
                0x83, 0xF8, 0x01,
                0x7C, 0x08,
                0x83, 0xF8, 0x0E,
                0x7F, 0x03,
                0x0C, 0x01,
                0xC3,
                0x39, 0xC0,
                0xC3
            };
            std::memcpy(menuStub + 11, &selOutfitPtr, sizeof(selOutfitPtr));
            if (std::uint8_t* relay = AllocCodeStubNear(reinterpret_cast<std::uintptr_t>(p), menuStub, sizeof(menuStub))) {
                const std::intptr_t disp =
                    reinterpret_cast<std::intptr_t>(relay) - reinterpret_cast<std::intptr_t>(p + 5);
                if (disp >= INT32_MIN && disp <= INT32_MAX) {
                    std::uint8_t patch[7] = {0xE8, 0, 0, 0, 0, 0x90, 0x90};
                    const auto r32 = static_cast<std::int32_t>(disp);
                    std::memcpy(patch + 1, &r32, 4);
                    if (PatchBytes(p, patch, sizeof(patch))) {
                        CMO_LOG_INFO("[Dynamic] Selectively un-greyed Pause Menu Outfit row in %s at +0x%llX",
                                     dllLabel,
                                     static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(p) - dllBase));
                    }
                }
            }
            break;
        }

        // 1c. Photo Mode Outfit row selective un-grey:
        // AOB: F6 [80..87] 54 08 00 00 01 75 1D ... FF C0 3B 05 <disp32> 74 0B
        for (std::size_t i = 0; i + 30 <= textSize; ++i) {
            std::uint8_t* p = textStart + i;
            if (p[0] == 0xF6 && (p[1] >= 0x80 && p[1] <= 0x87) &&
                p[2] == 0x54 && p[3] == 0x08 && p[4] == 0x00 && p[5] == 0x00 && p[6] == 0x01 &&
                p[7] == 0x75 && p[8] == 0x1D &&
                p[17] == 0xFF && p[18] == 0xC0 && p[19] == 0x3B && p[20] == 0x05 &&
                p[25] == 0x74 && p[26] == 0x0B) {
                std::uint8_t* cmpAddr = p + 19; // 6-byte `cmp eax, [saved_outfit_id]`
                // 16-byte stub: ZF=1 (WHITE) for 1..14, ZF=0 (GREY) otherwise!
                const std::uint8_t pmStub[16] = {
                    0x83, 0xF8, 0x01, // cmp eax, 1
                    0x7C, 0x08,       // jl  +8 -> [13]
                    0x83, 0xF8, 0x0E, // cmp eax, 14
                    0x7F, 0x03,       // jg  +3 -> [13]
                    0x39, 0xC0,       // cmp eax, eax (ZF=1 -> WHITE!)
                    0xC3,             // ret
                    0x0C, 0x01,       // or al, 1     (ZF=0 -> GREY!)
                    0xC3              // ret
                };
                if (std::uint8_t* relay = AllocCodeStubNear(reinterpret_cast<std::uintptr_t>(cmpAddr), pmStub, sizeof(pmStub))) {
                    const std::intptr_t disp =
                        reinterpret_cast<std::intptr_t>(relay) - reinterpret_cast<std::intptr_t>(cmpAddr + 5);
                    if (disp >= INT32_MIN && disp <= INT32_MAX) {
                        std::uint8_t patch[6] = {0xE8, 0, 0, 0, 0, 0x90};
                        const auto r32 = static_cast<std::int32_t>(disp);
                        std::memcpy(patch + 1, &r32, 4);
                        if (PatchBytes(cmpAddr, patch, sizeof(patch))) {
                            CMO_LOG_INFO("[Dynamic] Selectively un-greyed Photo Mode Outfit row in %s at +0x%llX",
                                         dllLabel,
                                         static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(cmpAddr) - dllBase));
                        }
                    }
                }
                break;
            }
        }
    }

    // 2. Locate DrawLaraTRM entry & g_context (2nd hit of AOB).
    const std::uint8_t* drawLaraTrmAob = nullptr;
    for (std::size_t i = 0; i + 20 <= textSize; ++i) {
        const std::uint8_t* p = textStart + i;
        if (p[0] == 0xF6 && (p[1] >= 0x80 && p[1] <= 0x87) &&
            p[2] == 0x54 && p[3] == 0x08 && p[4] == 0x00 && p[5] == 0x00 && p[6] == 0x01 &&
            p[7] == 0x0F && p[8] == 0x84 &&
            (p[13] == 0x48 || p[13] == 0x49 || p[13] == 0x4C || p[13] == 0x4D) &&
            p[14] == 0x63 && (p[15] >= 0x80 && p[15] <= 0xBF) &&
            p[16] == 0x48 && p[17] == 0x03 && p[18] == 0x00 && p[19] == 0x00) {
            drawLaraTrmAob = p;
        }
    }
    if (drawLaraTrmAob == nullptr) {
        CMO_LOG_ERROR("[Dynamic] DrawLaraTRM AOB not found in %s", dllLabel);
        return;
    }

    std::uint8_t** ctxPtr = FindContextPtrBefore(drawLaraTrmAob);
    const std::uint8_t* drawLaraTrmFn = FindFunctionStartBefore(textStart, drawLaraTrmAob);
    if (ctxPtr == nullptr || drawLaraTrmFn == nullptr) {
        CMO_LOG_ERROR("[Dynamic] Could not resolve g_context or DrawLaraTRM in %s", dllLabel);
        return;
    }

    // Find unique CALL to DrawLaraTRM inside DrawLara.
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
        CMO_LOG_ERROR("[Dynamic] Could not find CALL DrawLaraTRM in %s", dllLabel);
        return;
    }

    // Extract g_lara.mesh_ptrs[15] directly from DrawLara's 15-limb Classic loop right after callToDrawLaraTrm!
    // TR1/TR2: callToDrawLaraTrm + 0x12 is `lea rsi/r14, [g_lara.mesh_ptrs]`
    // TR3:     callToDrawLaraTrm + 0x12 is `lea r14, [lara_mesh_effects]`, + 0x19 is `lea rsi, [g_lara.mesh_ptrs]`
    std::uintptr_t* laraMeshPtrs = nullptr;
    const auto gameVer = DetectGameVersionFromLabel(dllLabel);
    {
        const std::size_t scanStart = 0x10;
        const std::size_t scanEnd = 0x24;
        std::vector<std::uintptr_t*> leaTargets;
        for (std::size_t off = scanStart; off + 7 <= scanEnd; ++off) {
            const std::uint8_t* p = callToDrawLaraTrm + off;
            if ((p[0] == 0x48 || p[0] == 0x4C) && p[1] == 0x8D && ((p[2] & 0xC7) == 0x05)) {
                std::int32_t disp = 0;
                std::memcpy(&disp, p + 3, 4);
                const auto target = reinterpret_cast<std::uintptr_t>(p + 7) + static_cast<std::intptr_t>(disp);
                leaTargets.push_back(reinterpret_cast<std::uintptr_t*>(target));
                off += 6;
            }
        }
        if (gameVer == tr::GameVersion::TR3 && leaTargets.size() >= 2) {
            laraMeshPtrs = leaTargets[1];
        } else if (!leaTargets.empty()) {
            laraMeshPtrs = leaTargets[0];
        }
    }

    // 3. Extract g_meshes (AOB: 8B 07 85 C0 79 02 FF C0 D1 F8)
    std::uintptr_t** meshesPtrPtr = nullptr;
    for (std::size_t i = 32; i + 10 <= textSize; ++i) {
        const std::uint8_t* p = textStart + i;
        if (p[0] == 0x8B && p[1] == 0x07 && p[2] == 0x85 && p[3] == 0xC0 &&
            p[4] == 0x79 && p[5] == 0x02 && p[6] == 0xFF && p[7] == 0xC0 &&
            p[8] == 0xD1 && p[9] == 0xF8) {
            for (int b = 7; b <= 32; ++b) {
                const std::uint8_t* q = p - b;
                if ((q[0] == 0x48 || q[0] == 0x4C) && q[1] == 0x89 && ((q[2] & 0xC7) == 0x05)) {
                    std::int32_t disp = 0;
                    std::memcpy(&disp, q + 3, 4);
                    meshesPtrPtr = reinterpret_cast<std::uintptr_t**>(
                        reinterpret_cast<std::uintptr_t>(q + 7) + static_cast<std::intptr_t>(disp));
                    break;
                }
            }
            if (meshesPtrPtr != nullptr) break;
        }
    }

    // 4. Extract g_objects (AOB: 4C 8D 25 ?? ?? ?? ?? 41 BD 14 00 00 00 48 8D 3D)
    std::uint8_t* objectsBase = nullptr;
    for (std::size_t i = 0; i + 20 <= textSize; ++i) {
        const std::uint8_t* p = textStart + i;
        if (p[0] == 0x4C && p[1] == 0x8D && p[2] == 0x25 &&
            p[7] == 0x41 && p[8] == 0xBD && p[9] == 0x14 && p[10] == 0x00 &&
            p[11] == 0x00 && p[12] == 0x00 && p[13] == 0x48 && p[14] == 0x8D && p[15] == 0x3D) {
            std::int32_t disp = 0;
            std::memcpy(&disp, p + 3, 4);
            objectsBase = reinterpret_cast<std::uint8_t*>(
                reinterpret_cast<std::uintptr_t>(p + 7) + static_cast<std::intptr_t>(disp));
            break;
        }
    }

    // 5. Extract g_object_textures (AOB: 3D 00 10 00 00 7F 1B 4C 8B C0 48 8D 0D ?? ?? ?? ?? 4C 8B CB BA 14 00 00 00)
    PhdObjectTexture* objectTextures = nullptr;
    for (std::size_t i = 0; i + 25 <= textSize; ++i) {
        const std::uint8_t* p = textStart + i;
        if (p[0] == 0x3D && p[1] == 0x00 && p[2] == 0x10 && p[3] == 0x00 && p[4] == 0x00 &&
            p[5] == 0x7F && p[6] == 0x1B && p[7] == 0x4C && p[8] == 0x8B && p[9] == 0xC0 &&
            p[10] == 0x48 && p[11] == 0x8D && p[12] == 0x0D &&
            p[17] == 0x4C && p[18] == 0x8B && p[19] == 0xCB &&
            p[20] == 0xBA && p[21] == 0x14 && p[22] == 0x00 && p[23] == 0x00 && p[24] == 0x00) {
            std::int32_t disp = 0;
            std::memcpy(&disp, p + 13, 4);
            objectTextures = reinterpret_cast<PhdObjectTexture*>(
                reinterpret_cast<std::uintptr_t>(p + 17) + static_cast<std::intptr_t>(disp));
            break;
        }
    }

    // 6. Extract texture page globals (AOB: BA 08 00 00 00 4C 8D 05 ?? ?? ?? ?? 85 C0 48 8D 0D ?? ?? ?? ?? 41 B9 10 00 00 00)
    std::uint8_t* palette256 = nullptr;
    void** texPagePtrs = nullptr;
    std::int32_t* numTexPagesPtr = nullptr;
    void* isNonHdCb = nullptr;
    for (std::size_t i = 0; i + 56 <= textSize; ++i) {
        const std::uint8_t* p = textStart + i;
        if (p[0] == 0xBA && p[1] == 0x08 && p[2] == 0x00 && p[3] == 0x00 && p[4] == 0x00 &&
            p[5] == 0x4C && p[6] == 0x8D && p[7] == 0x05 &&
            p[12] == 0x85 && p[13] == 0xC0 && p[14] == 0x48 && p[15] == 0x8D && p[16] == 0x0D &&
            p[21] == 0x41 && p[22] == 0xB9 && p[23] == 0x10 && p[24] == 0x00 && p[25] == 0x00 && p[26] == 0x00) {
            std::int32_t dPal = 0, dPtrs = 0, dCb = 0, dNum = 0;
            std::memcpy(&dPal, p + 8, 4);
            std::memcpy(&dPtrs, p + 17, 4);
            std::memcpy(&dCb, p + 30, 4);
            std::memcpy(&dNum, p + 45, 4);
            palette256 = reinterpret_cast<std::uint8_t*>(
                reinterpret_cast<std::uintptr_t>(p + 12) + static_cast<std::intptr_t>(dPal));
            texPagePtrs = reinterpret_cast<void**>(
                reinterpret_cast<std::uintptr_t>(p + 21) + static_cast<std::intptr_t>(dPtrs));
            isNonHdCb = reinterpret_cast<void*>(
                reinterpret_cast<std::uintptr_t>(p + 34) + static_cast<std::intptr_t>(dCb));
            numTexPagesPtr = reinterpret_cast<std::int32_t*>(
                reinterpret_cast<std::uintptr_t>(p + 49) + static_cast<std::intptr_t>(dNum));
            break;
        }
    }

    if (meshesPtrPtr == nullptr || objectsBase == nullptr || laraMeshPtrs == nullptr ||
        objectTextures == nullptr || texPagePtrs == nullptr || numTexPagesPtr == nullptr) {
        CMO_LOG_ERROR("[Dynamic] Missing Classic runtime globals in %s (meshes=%p obj=%p lara=%p otex=%p tpages=%p num=%p)",
                      dllLabel,
                      static_cast<void*>(meshesPtrPtr),
                      static_cast<void*>(objectsBase),
                      static_cast<void*>(laraMeshPtrs),
                      static_cast<void*>(objectTextures),
                      static_cast<void*>(texPagePtrs),
                      static_cast<void*>(numTexPagesPtr));
        return;
    }

    std::size_t slotIdx = 0;
    {
        std::lock_guard<std::mutex> lock(g_initMutex);
        if (g_nextSlot >= kMaxSlots) return;
        slotIdx = g_nextSlot++;
    }

    auto& slot = g_slots[slotIdx];
    slot.targetGame = gameVer;
    slot.dllLabel = dllLabel;
    slot.opts = opts;
    slot.contextPtr = ctxPtr;
    slot.meshesPtrPtr = meshesPtrPtr;
    slot.objectsBase = objectsBase;
    slot.laraMeshPtrs = laraMeshPtrs;
    slot.objectTextures = objectTextures;
    slot.texPagePtrs = texPagePtrs;
    slot.numTexPagesPtr = numTexPagesPtr;
    slot.palette256 = palette256;
    slot.isNonHdCb = isNonHdCb;
    slot.origDrawLaraTrm = reinterpret_cast<FnDrawLaraTrm>(const_cast<std::uint8_t*>(drawLaraTrmFn));

    std::uint8_t* relay = AllocRelayNear(
        reinterpret_cast<std::uintptr_t>(callToDrawLaraTrm),
        reinterpret_cast<void*>(kHooks[slotIdx]));
    if (relay == nullptr) {
        CMO_LOG_ERROR("[Dynamic] Failed to allocate near relay in %s", dllLabel);
        return;
    }

    const std::intptr_t relDisp =
        reinterpret_cast<std::intptr_t>(relay) - reinterpret_cast<std::intptr_t>(callToDrawLaraTrm + 5);
    if (relDisp < INT32_MIN || relDisp > INT32_MAX) {
        CMO_LOG_ERROR("[Dynamic] Relay out of rel32 range in %s", dllLabel);
        return;
    }

    std::uint8_t newCall[5];
    newCall[0] = 0xE8;
    const auto rel32 = static_cast<std::int32_t>(relDisp);
    std::memcpy(newCall + 1, &rel32, 4);

    if (PatchBytes(callToDrawLaraTrm, newCall, sizeof(newCall))) {
        slot.active = true;
        CMO_LOG_INFO("[Dynamic] Attached to %s (meshes=+0x%llX obj=+0x%llX lara=+0x%llX otex=+0x%llX tpages=+0x%llX)",
                     dllLabel,
                     static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(meshesPtrPtr) - dllBase),
                     static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(objectsBase) - dllBase),
                     static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(laraMeshPtrs) - dllBase),
                     static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(objectTextures) - dllBase),
                     static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(texPagePtrs) - dllBase));

        // For TR1: hook DrawHair's Classic braid gate (+0x55D5E) and mesh base load (+0x55D78)
        // so TR2/TR3 outfits worn in TR1 display their full physics-driven Classic 6-segment braid!
        // AOB: FF 51 18 85 C0 0F 84 ?? ?? ?? ?? 48 0F BF 0D ?? ?? ?? ?? 48 8D 15 ?? ?? ?? ?? 48 8B 05
        if (gameVer == tr::GameVersion::TR1 && textSize >= 33) {
            for (std::size_t i = 0; i + 33 <= textSize; ++i) {
                std::uint8_t* p = textStart + i;
                if (p[0] == 0xFF && p[1] == 0x51 && p[2] == 0x18 && p[3] == 0x85 && p[4] == 0xC0 &&
                    p[5] == 0x0F && p[6] == 0x84 &&
                    p[11] == 0x48 && p[12] == 0x0F && p[13] == 0xBF && p[14] == 0x0D &&
                    p[19] == 0x48 && p[20] == 0x8D && p[21] == 0x15 &&
                    p[26] == 0x48 && p[27] == 0x8B && p[28] == 0x05) {
                    std::int32_t dIdx = 0;
                    std::memcpy(&dIdx, p + 15, 4);
                    slot.tr1HairMeshIdxPtr = reinterpret_cast<std::int16_t*>(
                        reinterpret_cast<std::uintptr_t>(p + 19) + static_cast<std::intptr_t>(dIdx));

                    // Stub 1 (15 bytes): mov rax, &slot.tr1HasClassicBraid ; mov eax, [rax] ; test eax, eax ; ret
                    std::uint8_t gateStub[15];
                    gateStub[0] = 0x48;
                    gateStub[1] = 0xB8;
                    const auto flagAddr = reinterpret_cast<std::uintptr_t>(&slot.tr1HasClassicBraid);
                    std::memcpy(gateStub + 2, &flagAddr, sizeof(flagAddr));
                    gateStub[10] = 0x8B;
                    gateStub[11] = 0x00;
                    gateStub[12] = 0x85;
                    gateStub[13] = 0xC0;
                    gateStub[14] = 0xC3;

                    // Stub 2 (11 bytes): mov rax, &slot.tr1HairPtrs[0] ; ret
                    std::uint8_t ptrsStub[11];
                    ptrsStub[0] = 0x48;
                    ptrsStub[1] = 0xB8;
                    const auto ptrsAddr = reinterpret_cast<std::uintptr_t>(slot.tr1HairPtrs.data());
                    std::memcpy(ptrsStub + 2, &ptrsAddr, sizeof(ptrsAddr));
                    ptrsStub[10] = 0xC3;

                    std::uint8_t* gateRelay = AllocCodeStubNear(reinterpret_cast<std::uintptr_t>(p), gateStub, sizeof(gateStub));
                    std::uint8_t* ptrsRelay = AllocCodeStubNear(reinterpret_cast<std::uintptr_t>(p + 26), ptrsStub, sizeof(ptrsStub));
                    if (gateRelay != nullptr && ptrsRelay != nullptr) {
                        const std::intptr_t disp1 =
                            reinterpret_cast<std::intptr_t>(gateRelay) - reinterpret_cast<std::intptr_t>(p + 5);
                        const std::intptr_t disp2 =
                            reinterpret_cast<std::intptr_t>(ptrsRelay) - reinterpret_cast<std::intptr_t>(p + 26 + 5);
                        if (disp1 >= INT32_MIN && disp1 <= INT32_MAX && disp2 >= INT32_MIN && disp2 <= INT32_MAX) {
                            std::uint8_t patchGate[5];
                            patchGate[0] = 0xE8;
                            const auto r1 = static_cast<std::int32_t>(disp1);
                            std::memcpy(patchGate + 1, &r1, 4);

                            std::uint8_t patchPtrs[7];
                            patchPtrs[0] = 0xE8;
                            const auto r2 = static_cast<std::int32_t>(disp2);
                            std::memcpy(patchPtrs + 1, &r2, 4);
                            patchPtrs[5] = 0x90;
                            patchPtrs[6] = 0x90;

                            if (PatchBytes(p, patchGate, sizeof(patchGate)) &&
                                PatchBytes(p + 26, patchPtrs, sizeof(patchPtrs))) {
                                // Also un-gate DrawLara's call to DrawHair in TR1 Classic mode
                                // (located ~0x170..0x1A0 bytes after callToDrawLaraTrm: F6 80 54 08 00 00 01 74 37).
                                bool ungatedCall = false;
                                const std::uint8_t nops2[2] = {0x90, 0x90};
                                for (std::size_t fwd = 0x100; fwd + 9 <= 0x220; ++fwd) {
                                    std::uint8_t* q = callToDrawLaraTrm + fwd;
                                    if (q + 9 > textStart + textSize) break;
                                    if (q[0] == 0xF6 && (q[1] >= 0x80 && q[1] <= 0x87) &&
                                        q[2] == 0x54 && q[3] == 0x08 && q[4] == 0x00 && q[5] == 0x00 && q[6] == 0x01 &&
                                        q[7] == 0x74) {
                                        if (PatchBytes(q + 7, nops2, sizeof(nops2))) {
                                            ungatedCall = true;
                                            CMO_LOG_INFO("[Dynamic] Un-gated TR1 DrawLara->DrawHair branch at +0x%llX",
                                                         static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(q + 7) - dllBase));
                                        }
                                        break;
                                    }
                                }
                                slot.tr1BraidHookInstalled = ungatedCall;
                                CMO_LOG_INFO("[Dynamic] Enabled on-demand Classic TR2/TR3 braid renderer in %s at +0x%llX (callUngated=%d)",
                                             dllLabel,
                                             static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(p) - dllBase),
                                             ungatedCall ? 1 : 0);
                            }
                        }
                    }
                    break;
                }
            }
        }
    }
}

} // namespace cmo::runtime
