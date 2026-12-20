#include "runtime/classic_dynamic.h"

#include "core/log.h"
#include "tr/level.h"
#include "tr/outfit_catalog.h"

#include <Windows.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace cmo::runtime {

namespace {

constexpr std::uint32_t kTr4ObjectInfoStride = 0xED0;
constexpr std::int32_t kTr4MaxTexPages = 32;
constexpr std::int32_t kTr4MaxOutfitPages = 8; // Up to 8x 256x256 BGRA32 pages (clamped to 32 - origNumTexPages)
constexpr std::size_t kSkinJointTable1Bytes = 0xA8;  // 14 joints * 12 bytes
constexpr std::size_t kSkinJointTable2Bytes = 0x1E0; // 14 joints * 24 bytes (0x150) + hair root table (0x90)
constexpr std::size_t kSkinJointTable3Bytes = 0x1E0; // 14 joints * 24 bytes (0x150) + hair root table (0x90)

// Target moveable slots in TR4/TR5:
constexpr std::uint32_t kSlotLara = 0;
constexpr std::uint32_t kSlotLaraSkin = 8;
constexpr std::uint32_t kSlotLaraSkinJoints = 9;
constexpr std::uint32_t kSlotLaraScream = 10;
constexpr std::uint32_t kSlotLaraHolsters = 13;
constexpr std::uint32_t kSlotLaraHolstersPistols = 14;
constexpr std::uint32_t kSlotLaraHolstersUzis = 15;
constexpr std::uint32_t kSlotLaraHolstersSixshooter = 16;
constexpr std::uint32_t kSlotHair = 30;

#pragma pack(push, 1)
struct Tr4ObjectTexture {
    std::uint16_t attribute;
    std::uint16_t tileAndFlags;
    std::uint16_t newFlags;
    std::uint8_t uv[8];      // u0,v0,u1,v1,u2,v2,u3,v3 (high byte from disk word)
    std::uint8_t uvFrac[8];  // 0x7F default
};
static_assert(sizeof(Tr4ObjectTexture) == 22, "Tr4ObjectTexture must be 22 bytes");

struct Tr4Quad {
    std::uint16_t v[4];
    std::uint16_t texIdx;
    std::uint16_t effects;
};
static_assert(sizeof(Tr4Quad) == 12, "Tr4Quad must be 12 bytes");

struct Tr4Tri {
    std::uint16_t v[3];
    std::uint16_t texIdx;
    std::uint16_t effects;
};
static_assert(sizeof(Tr4Tri) == 10, "Tr4Tri must be 10 bytes");

struct Tr4MeshVertex {
    std::int16_t x;
    std::int16_t y;
    std::int16_t z;
    std::int16_t pad;
    float nx;
    float ny;
    float nz;
    std::uint32_t prelight;
};
static_assert(sizeof(Tr4MeshVertex) == 24, "Tr4MeshVertex must be 24 bytes");

struct Tr4MeshData {
    std::int16_t centerX;
    std::int16_t centerY;
    std::int16_t centerZ;
    std::int16_t radiusLo;
    std::int16_t radiusHi;
    std::uint16_t nVerts;
    std::uint16_t nNorms;
    std::uint16_t nQuads;
    Tr4Quad* quads;
    std::uint16_t nTris;
    std::uint16_t pad1A[3];
    Tr4Tri* tris;
    std::uint32_t flags;
    std::uint32_t pad2C;
    Tr4MeshVertex* verts;
    float minX, minY, minZ;
    float maxX, maxY, maxZ;
};
static_assert(sizeof(Tr4MeshData) == 0x50, "Tr4MeshData must be 80 bytes");
#pragma pack(pop)

using FnDrawLaraHookTarget = std::uint64_t (*)(std::uint64_t a1, std::uint64_t a2, std::uint64_t a3, std::uint64_t a4);
using FnUploadClassicTextures = void (*)(void** pagePtrs, std::int32_t numPages, void* paletteNull, std::int32_t bpp);
using FnAdjustObjectTextureUVs = void (*)(std::int32_t count);
using FnInitSkinJoints = void (*)();

struct SavedTr4Slot {
    std::uint32_t objectId = 0;
    std::uint16_t numMeshes = 0;
    std::uint16_t startMesh = 0;
    std::vector<std::uintptr_t> origMeshes;
    std::vector<std::uintptr_t> origMeshPtrs;
};

struct OutfitMeshBundle {
    std::vector<std::unique_ptr<Tr4MeshData>> meshes;
    std::vector<std::vector<Tr4MeshVertex>> vertArrays;
    std::vector<std::vector<Tr4Quad>> quadArrays;
    std::vector<std::vector<Tr4Tri>> triArrays;
    std::vector<std::vector<std::uint8_t>> texPages; // Up to 4x 256x256x4 RGBA32 pages
    std::vector<Tr4ObjectTexture> extendedObjTextures;
};

struct Tr45DllSlot {
    bool active = false;
    tr::GameVersion targetGame = tr::GameVersion::Unknown;
    std::string dllLabel;
    ClassicDynamicOptions opts;

    // Auto-extracted engine globals
    std::uint8_t** contextPtr = nullptr;          // &g_context
    void** texPagePtrs = nullptr;                 // void*[32]
    std::int32_t* numTexPagesPtr = nullptr;       // int32_t*
    Tr4ObjectTexture** objectTexturesPtr = nullptr; // &g_object_textures
    std::uintptr_t** meshesPtrPtr = nullptr;      // &g_meshes
    std::uint8_t** meshBasePtr = nullptr;         // &g_mesh_base
    std::uintptr_t** meshPtrsPtrPtr = nullptr;    // &g_mesh_ptrs
    std::uintptr_t* laraMeshPtrs = nullptr;       // g_lara.mesh_ptrs[15]
    std::uint8_t* objectsBase = nullptr;          // g_objects (stride 0xED0)

    FnDrawLaraHookTarget origDrawLaraHookTarget = nullptr;
    FnAdjustObjectTextureUVs origAdjustUVs = nullptr;
    FnInitSkinJoints initSkinJointsFn = nullptr;
    std::uint8_t* skinJointTable1 = nullptr;
    std::uint8_t* skinJointTable2 = nullptr;
    std::uint8_t* skinJointTable3 = nullptr;
    std::vector<std::uint8_t> origSkinJointTable1;
    std::vector<std::uint8_t> origSkinJointTable2;
    std::vector<std::uint8_t> origSkinJointTable3;
    std::vector<Tr4ObjectTexture**> waterfallTexPtrs;
    std::vector<std::ptrdiff_t> origWaterfallTexIndices;

    // Updated by AdjustObjectTextureUVs hook on every level load
    std::atomic<bool> uvHookFired{false};
    std::atomic<std::int32_t> hookObjTexCount{0};
    std::atomic<std::uintptr_t> hookObjTexAddr{0};

    // Per-level runtime state (strictly render thread)
    std::uintptr_t* lastMeshesBase = nullptr;
    std::uint64_t lastLevelGen = 0;
    bool levelInitialized = false;
    std::int32_t origNumTexPages = 0;
    std::int32_t origObjTexCount = 0;
    Tr4ObjectTexture* origObjTexPtr = nullptr;
    std::vector<void*> origTexPagePtrs;
    std::vector<SavedTr4Slot> origSlots;
    std::int32_t initialOutfitId = -1;
    std::int32_t lastSeenContextOutfitId = -1;
    std::string appliedOutfitId = "default";

    std::unique_ptr<OutfitMeshBundle> activeBundle;
    std::vector<std::unique_ptr<OutfitMeshBundle>> retiredBundles;
    std::unordered_map<std::uint32_t, std::vector<std::uintptr_t>> activeSlotPtrs;
    // Maps every mod-allocated Tr4MeshData* ever installed this level -> {objectId, slotIdx}
    // so stale pointers restored by Photo Mode / blinking / Sunglasses never dangle past origObjTexPtr.
    std::unordered_map<std::uintptr_t, std::pair<std::uint32_t, std::uint16_t>> allModMeshToSlot;
};

constexpr std::size_t kMaxSlots = 4;
std::array<Tr45DllSlot, kMaxSlots> g_slots{};
std::size_t g_nextSlot = 0;

std::mutex g_initMutex;
std::unordered_set<HMODULE> g_attachedDlls;
std::atomic<std::uint64_t> g_tr45LevelGen{1};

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
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
    auto* sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
        if (std::memcmp(sec->Name, ".text", 5) == 0) {
            outStart = base + sec->VirtualAddress;
            outSize = sec->Misc.VirtualSize;
            return true;
        }
    }
    return false;
}

std::uint8_t* AllocCodeStubNear(std::uintptr_t sourceAddr, const std::uint8_t* code, std::size_t codeSize) {
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    const std::uintptr_t gran = si.dwAllocationGranularity;
    const std::uintptr_t start = (sourceAddr > 0x40000000ull) ? (sourceAddr - 0x40000000ull) : gran;
    const std::uintptr_t end = sourceAddr + 0x40000000ull;

    for (std::uintptr_t addr = (start & ~(gran - 1)); addr < end; addr += gran) {
        auto* p = static_cast<std::uint8_t*>(
            VirtualAlloc(reinterpret_cast<void*>(addr), std::max<std::size_t>(64, codeSize),
                         MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        if (p != nullptr) {
            const std::intptr_t diff =
                reinterpret_cast<std::intptr_t>(p) - static_cast<std::intptr_t>(sourceAddr + 5);
            if (diff >= INT32_MIN && diff <= INT32_MAX) {
                std::memcpy(p, code, codeSize);
                FlushInstructionCache(GetCurrentProcess(), p, codeSize);
                return p;
            }
            VirtualFree(p, 0, MEM_RELEASE);
        }
    }
    return nullptr;
}

std::uint8_t* AllocNearRelay(std::uintptr_t sourceAddr, void* targetFn) {
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    const std::uintptr_t gran = si.dwAllocationGranularity;
    const std::uintptr_t start = (sourceAddr > 0x40000000ull) ? (sourceAddr - 0x40000000ull) : gran;
    const std::uintptr_t end = sourceAddr + 0x40000000ull;

    for (std::uintptr_t addr = (start & ~(gran - 1)); addr < end; addr += gran) {
        auto* p = static_cast<std::uint8_t*>(
            VirtualAlloc(reinterpret_cast<void*>(addr), 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        if (p != nullptr) {
            const std::intptr_t diff =
                reinterpret_cast<std::intptr_t>(p) - static_cast<std::intptr_t>(sourceAddr + 5);
            if (diff >= INT32_MIN && diff <= INT32_MAX) {
                p[0] = 0xFF;
                p[1] = 0x25;
                p[2] = p[3] = p[4] = p[5] = 0x00;
                const auto tgt = reinterpret_cast<std::uint64_t>(targetFn);
                std::memcpy(p + 6, &tgt, 8);
                FlushInstructionCache(GetCurrentProcess(), p, 14);
                return p;
            }
            VirtualFree(p, 0, MEM_RELEASE);
        }
    }
    return nullptr;
}

bool PatchCallRel32(std::uint8_t* callSite, void* targetFn) {
    std::uint8_t* relay = AllocNearRelay(reinterpret_cast<std::uintptr_t>(callSite), targetFn);
    if (relay == nullptr) return false;
    const std::intptr_t relDisp =
        reinterpret_cast<std::intptr_t>(relay) - reinterpret_cast<std::intptr_t>(callSite + 5);
    if (relDisp < INT32_MIN || relDisp > INT32_MAX) return false;
    std::uint8_t patch[5];
    patch[0] = 0xE8;
    const auto rel32 = static_cast<std::int32_t>(relDisp);
    std::memcpy(patch + 1, &rel32, 4);
    return PatchBytes(callSite, patch, sizeof(patch));
}

template <typename T>
T ResolveRipTarget(const std::uint8_t* nextInst, const std::uint8_t* dispPtr) {
    std::int32_t disp = 0;
    std::memcpy(&disp, dispPtr, 4);
    return reinterpret_cast<T>(const_cast<std::uint8_t*>(nextInst) + disp);
}

std::shared_ptr<tr::LevelFile> LoadDonorCached(const std::wstring& path) {
    {
        std::lock_guard<std::mutex> lock(g_donorCacheMutex);
        if (auto it = g_donorCache.find(path); it != g_donorCache.end()) {
            return it->second;
        }
    }

    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) {
        return nullptr;
    }
    const auto sz = f.tellg();
    if (sz <= 0) {
        return nullptr;
    }
    std::vector<std::uint8_t> raw(static_cast<std::size_t>(sz));
    f.seekg(0, std::ios::beg);
    if (!f.read(reinterpret_cast<char*>(raw.data()), sz)) {
        return nullptr;
    }

    auto lvl = std::make_shared<tr::LevelFile>();
    std::string err;
    if (!tr::ParseLevel(raw, *lvl, err)) {
        CMO_LOG_ERROR("[TR45] Failed to parse donor level: %s", err.c_str());
        return nullptr;
    }

    std::lock_guard<std::mutex> lock(g_donorCacheMutex);
    g_donorCache[path] = lvl;
    return lvl;
}

const char* MapTr45OutfitId(std::int32_t outfitId) {
    switch (outfitId) {
        case 0:  return "classic";
        case 1:  return "classic_fmv";
        case 2:  return "young";
        case 3:  return "young_backpack";
        case 4:  return "russia";
        case 5:  return "subsuit";
        case 6:  return "vci";
        case 7:  return "vci_fmv";
        case 8:  return "xray";
        case 9:  return "russia_extra";
        case 10: return "tr1_classic";
        case 11: return "tr1_gym";
        case 12: return "tr1_bloody";
        case 13: return "tr2_classic";
        case 14: return "tr2_gym";
        case 15: return "tr2_swim";
        case 16: return "tr2_tibet";
        case 17: return "tr2_home";
        case 18: return "tr2_vegas";
        case 19: return "tr3_gym";
        case 20: return "tr3_nevada";
        case 21: return "tr3_coast";
        case 22: return "tr3_catsuit";
        case 23: return "tr3_antarc";
        default: return nullptr;
    }
}

void ReadObjectInfo(const std::uint8_t* objectsBase, std::uint32_t objectId,
                    std::int16_t& outNMeshes, std::int16_t& outMeshIdx, bool& outLoaded) {
    const std::uint8_t* obj = objectsBase + static_cast<std::size_t>(objectId) * kTr4ObjectInfoStride;
    std::memcpy(&outNMeshes, obj + 0x00, 2);
    std::memcpy(&outMeshIdx, obj + 0x02, 2);
    outLoaded = (obj[0x50] & 1u) != 0;
}

std::uint32_t SampleDonorPixelRgba(const tr::LevelFile& donor, std::uint16_t tile, int x, int y, bool forceOpaque) {
    x = std::clamp(x, 0, 255);
    y = std::clamp(y, 0, 255);
    if (tile >= donor.numTextiles) {
        return 0xFF000000u;
    }

    if (donor.version == tr::GameVersion::TR4 || donor.version == tr::GameVersion::TR5) {
        const std::size_t off = (static_cast<std::size_t>(tile) * 256u * 256u + static_cast<std::size_t>(y) * 256u + x) * 4u;
        if (off + 4 <= donor.textiles32.size()) {
            std::uint32_t px = 0;
            std::memcpy(&px, donor.textiles32.data() + off, 4);
            if (forceOpaque) {
                px |= 0xFF000000u;
            }
            return px;
        }
        return 0xFF000000u;
    }

    if (donor.version == tr::GameVersion::TR2 || donor.version == tr::GameVersion::TR3) {
        const std::size_t off = (static_cast<std::size_t>(tile) * 256u * 256u + static_cast<std::size_t>(y) * 256u + x) * 2u;
        if (off + 2 <= donor.textiles16.size()) {
            std::uint16_t c = 0;
            std::memcpy(&c, donor.textiles16.data() + off, 2);
            const std::uint8_t r = static_cast<std::uint8_t>(((c >> 10) & 0x1Fu) * 255u / 31u);
            const std::uint8_t g = static_cast<std::uint8_t>(((c >> 5) & 0x1Fu) * 255u / 31u);
            const std::uint8_t b = static_cast<std::uint8_t>((c & 0x1Fu) * 255u / 31u);
            const bool opaque = forceOpaque || ((c & 0x8000u) != 0);
            const std::uint8_t a = opaque ? 0xFFu : 0x00u;
            // TR4/TR5 32-bit texture pages are BGRA (D3DFMT_A8R8G8B8: B, G, R, A in memory).
            return static_cast<std::uint32_t>(b) |
                   (static_cast<std::uint32_t>(g) << 8) |
                   (static_cast<std::uint32_t>(r) << 16) |
                   (static_cast<std::uint32_t>(a) << 24);
        }
        return 0xFF000000u;
    }

    // TR1 8-bit paletted
    const std::size_t idxOff = static_cast<std::size_t>(tile) * 65536u + static_cast<std::size_t>(y) * 256u + x;
    if (idxOff < donor.textiles8.size() && donor.tr1Palette.size() >= 768) {
        const std::uint8_t palIdx = donor.textiles8[idxOff];
        if (!forceOpaque && palIdx == 0) {
            return 0x00000000u;
        }
        const std::uint8_t r = static_cast<std::uint8_t>(std::min<int>(donor.tr1Palette[palIdx * 3 + 0] * 4, 255));
        const std::uint8_t g = static_cast<std::uint8_t>(std::min<int>(donor.tr1Palette[palIdx * 3 + 1] * 4, 255));
        const std::uint8_t b = static_cast<std::uint8_t>(std::min<int>(donor.tr1Palette[palIdx * 3 + 2] * 4, 255));
        return static_cast<std::uint32_t>(b) |
               (static_cast<std::uint32_t>(g) << 8) |
               (static_cast<std::uint32_t>(r) << 16) |
               0xFF000000u;
    }
    return 0xFF000000u;
}

class MultiPageAtlas32 {
public:
    explicit MultiPageAtlas32(std::int32_t maxPages)
        : maxPages_(std::max<std::int32_t>(1, maxPages)) {
        AddPage();
    }

    bool PackRect(int w, int h, int& outPage, int& outX, int& outY) {
        const int pw = w + 2; // 1px clamp border on each side
        const int ph = h + 2;
        if (pw > 256 || ph > 256) return false;

        for (std::size_t pi = 0; pi < states_.size(); ++pi) {
            auto& st = states_[pi];
            if (st.curX + pw <= 256 && st.curY + ph <= 256) {
                outPage = static_cast<int>(pi);
                outX = st.curX + 1;
                outY = st.curY + 1;
                st.curX += pw;
                st.rowH = std::max(st.rowH, ph);
                return true;
            }
            if (pw <= 256 && st.curY + st.rowH + ph <= 256) {
                st.curY += st.rowH;
                st.curX = pw;
                st.rowH = ph;
                outPage = static_cast<int>(pi);
                outX = 1;
                outY = st.curY + 1;
                return true;
            }
        }

        if (static_cast<std::int32_t>(pages_.size()) >= maxPages_) {
            return false;
        }
        const int newIdx = AddPage();
        auto& st = states_[newIdx];
        st.curX = pw;
        st.rowH = ph;
        outPage = newIdx;
        outX = 1;
        outY = 1;
        return true;
    }

    void SetPixel(int page, int x, int y, std::uint32_t rgba) {
        if (page < 0 || page >= static_cast<int>(pages_.size())) return;
        x = std::clamp(x, 0, 255);
        y = std::clamp(y, 0, 255);
        const std::size_t off = (static_cast<std::size_t>(y) * 256u + x) * 4u;
        std::memcpy(pages_[page].data() + off, &rgba, 4);
    }

    void CopyDonorRect(const tr::LevelFile& donor, std::uint16_t srcTile, int srcX, int srcY,
                       int w, int h, bool forceOpaque, int dstPage, int dstX, int dstY) {
        for (int dy = -1; dy <= h; ++dy) {
            const int sy = srcY + std::clamp(dy, 0, h - 1);
            const int ty = dstY + dy;
            if (ty < 0 || ty >= 256) continue;
            for (int dx = -1; dx <= w; ++dx) {
                const int sx = srcX + std::clamp(dx, 0, w - 1);
                const int tx = dstX + dx;
                if (tx < 0 || tx >= 256) continue;
                SetPixel(dstPage, tx, ty, SampleDonorPixelRgba(donor, srcTile, sx, sy, forceOpaque));
            }
        }
    }

    std::uint16_t AddSolidSwatch(std::uint8_t r, std::uint8_t g, std::uint8_t b,
                                 std::int32_t basePageIdx,
                                 std::vector<Tr4ObjectTexture>& outObjTextures) {
        const std::uint32_t bgra =
            static_cast<std::uint32_t>(b) |
            (static_cast<std::uint32_t>(g) << 8) |
            (static_cast<std::uint32_t>(r) << 16) |
            0xFF000000u;
        if (auto it = solidCache_.find(bgra); it != solidCache_.end()) {
            return it->second;
        }
        int pg = 0, dx = 0, dy = 0;
        if (!PackRect(2, 2, pg, dx, dy)) {
            return 0;
        }
        for (int yy = -1; yy <= 2; ++yy) {
            for (int xx = -1; xx <= 2; ++xx) {
                SetPixel(pg, dx + xx, dy + yy, bgra);
            }
        }
        Tr4ObjectTexture ot{};
        ot.attribute = 0;
        ot.tileAndFlags = static_cast<std::uint16_t>((basePageIdx + pg) & 0x7FFFu);
        ot.newFlags = 0;
        ot.uv[0] = static_cast<std::uint8_t>(dx);     ot.uv[1] = static_cast<std::uint8_t>(dy);
        ot.uv[2] = static_cast<std::uint8_t>(dx + 1); ot.uv[3] = static_cast<std::uint8_t>(dy);
        ot.uv[4] = static_cast<std::uint8_t>(dx + 1); ot.uv[5] = static_cast<std::uint8_t>(dy + 1);
        ot.uv[6] = static_cast<std::uint8_t>(dx);     ot.uv[7] = static_cast<std::uint8_t>(dy + 1);
        std::memset(ot.uvFrac, 0x7F, 8);
        const auto idx = static_cast<std::uint16_t>(outObjTextures.size());
        outObjTextures.push_back(ot);
        solidCache_[bgra] = idx;
        return idx;
    }

    std::vector<std::vector<std::uint8_t>> TakePages() { return std::move(pages_); }

private:
    struct PageState {
        int curX = 0;
        int curY = 0;
        int rowH = 0;
    };

    int AddPage() {
        pages_.emplace_back(256u * 256u * 4u, static_cast<std::uint8_t>(0));
        states_.push_back(PageState{});
        return static_cast<int>(pages_.size() - 1);
    }

    std::int32_t maxPages_;
    std::vector<std::vector<std::uint8_t>> pages_;
    std::vector<PageState> states_;
    std::unordered_map<std::uint32_t, std::uint16_t> solidCache_;
};

std::uint16_t RemapDonorObjectTexture(
    const tr::LevelFile& donor,
    std::uint16_t donorTexIdx,
    bool isTriangle,
    MultiPageAtlas32& atlas,
    std::int32_t basePageIdx,
    std::vector<Tr4ObjectTexture>& outObjTextures,
    std::unordered_map<std::uint32_t, std::uint16_t>& cache,
    int& outDropped) {
    const std::uint32_t cacheKey = (static_cast<std::uint32_t>(donorTexIdx) << 1) | (isTriangle ? 1u : 0u);
    if (auto it = cache.find(cacheKey); it != cache.end()) {
        return it->second;
    }
    if (donorTexIdx >= donor.objectTextures.size()) {
        return 0;
    }

    const tr::ObjectTexture& src = donor.objectTextures[donorTexIdx];
    const std::uint16_t srcTile = static_cast<std::uint16_t>(src.tileAndFlag & 0x7FFFu);
    const bool triFlag = isTriangle || ((src.tileAndFlag & 0x8000u) != 0) ||
                         (src.vertices[12] == 0 && src.vertices[13] == 0 && src.vertices[14] == 0 && src.vertices[15] == 0);
    const std::uint16_t triBit = triFlag ? 0x8000u : 0u;
    const bool forceOpaque = (src.attribute == 0);

    int minX = 255, minY = 255, maxX = 0, maxY = 0;
    const int nVerts = triFlag ? 3 : 4;
    int ux[4] = {}, uy[4] = {};
    for (int i = 0; i < 4; ++i) {
        ux[i] = src.vertices[i * 4 + 1];
        uy[i] = src.vertices[i * 4 + 3];
    }
    for (int i = 0; i < nVerts; ++i) {
        minX = std::min(minX, ux[i]);
        minY = std::min(minY, uy[i]);
        maxX = std::max(maxX, ux[i]);
        maxY = std::max(maxY, uy[i]);
    }
    const int w = maxX - minX + 1;
    const int h = maxY - minY + 1;
    if (w <= 0 || h <= 0 || w > 254 || h > 254) {
        ++outDropped;
        return 0;
    }

    int pg = 0, dstX = 0, dstY = 0;
    if (!atlas.PackRect(w, h, pg, dstX, dstY)) {
        ++outDropped;
        return 0;
    }

    atlas.CopyDonorRect(donor, srcTile, minX, minY, w, h, forceOpaque, pg, dstX, dstY);

    Tr4ObjectTexture dst{};
    dst.attribute = src.attribute;
    dst.tileAndFlags = static_cast<std::uint16_t>(((basePageIdx + pg) & 0x7FFFu) | triBit);
    dst.newFlags = (donorTexIdx < donor.objectTextureNewFlags.size()) ? donor.objectTextureNewFlags[donorTexIdx] : 0u;
    for (int i = 0; i < nVerts; ++i) {
        dst.uv[i * 2 + 0] = static_cast<std::uint8_t>(std::clamp(dstX + (ux[i] - minX), 0, 255));
        dst.uv[i * 2 + 1] = static_cast<std::uint8_t>(std::clamp(dstY + (uy[i] - minY), 0, 255));
    }
    if (nVerts == 3) {
        dst.uv[6] = 0;
        dst.uv[7] = 0;
    }
    std::memset(dst.uvFrac, 0x7F, 8);

    const auto newIdx = static_cast<std::uint16_t>(outObjTextures.size());
    outObjTextures.push_back(dst);
    cache[cacheKey] = newIdx;
    return newIdx;
}

std::uint16_t RemapLegacyColorSwatch(
    const tr::LevelFile& donor,
    std::uint16_t colAttr,
    MultiPageAtlas32& atlas,
    std::int32_t basePageIdx,
    std::vector<Tr4ObjectTexture>& outObjTextures) {
    std::uint8_t r = 128, g = 128, b = 128;
    if (donor.version == tr::GameVersion::TR1) {
        const std::uint8_t idx = static_cast<std::uint8_t>(colAttr & 0xFFu);
        if (donor.tr1Palette.size() >= 768) {
            r = static_cast<std::uint8_t>(std::min<int>(donor.tr1Palette[idx * 3 + 0] * 4, 255));
            g = static_cast<std::uint8_t>(std::min<int>(donor.tr1Palette[idx * 3 + 1] * 4, 255));
            b = static_cast<std::uint8_t>(std::min<int>(donor.tr1Palette[idx * 3 + 2] * 4, 255));
        }
    } else if (donor.preTextilesBlock.size() >= 768 + 1024) {
        const std::uint8_t idx16 = static_cast<std::uint8_t>((colAttr >> 8) & 0xFFu);
        const std::uint8_t* p16 = donor.preTextilesBlock.data() + 768 + static_cast<std::size_t>(idx16) * 4;
        r = p16[0];
        g = p16[1];
        b = p16[2];
    }
    return atlas.AddSolidSwatch(r, g, b, basePageIdx, outObjTextures);
}

Tr4MeshData* MakeEmptyMesh(OutfitMeshBundle& bundle) {
    auto m = std::make_unique<Tr4MeshData>();
    std::memset(m.get(), 0, sizeof(Tr4MeshData));
    Tr4MeshData* raw = m.get();
    bundle.meshes.push_back(std::move(m));
    return raw;
}

Tr4MeshData* ConvertDonorMesh(
    const tr::LevelFile& donor,
    std::uint32_t byteOffset,
    MultiPageAtlas32& atlas,
    std::int32_t basePageIdx,
    std::vector<Tr4ObjectTexture>& extObjTex,
    std::unordered_map<std::uint32_t, std::uint16_t>& texCache,
    OutfitMeshBundle& bundle,
    int& outDropped) {
    std::uint32_t meshBytes = 0;
    if (!tr::GetMeshByteSize(donor, byteOffset, meshBytes) || meshBytes < 14) {
        return nullptr;
    }

    const bool isTr45 = (donor.version == tr::GameVersion::TR4 || donor.version == tr::GameVersion::TR5);
    const auto* raw = reinterpret_cast<const std::uint8_t*>(donor.meshData.data()) + byteOffset;
    std::size_t off = 0;
    auto readI16 = [&]() -> std::int16_t {
        std::int16_t v = 0;
        std::memcpy(&v, raw + off, 2);
        off += 2;
        return v;
    };
    auto readU16 = [&]() -> std::uint16_t {
        std::uint16_t v = 0;
        std::memcpy(&v, raw + off, 2);
        off += 2;
        return v;
    };

    auto m = std::make_unique<Tr4MeshData>();
    std::memset(m.get(), 0, sizeof(Tr4MeshData));

    m->centerX = readI16();
    m->centerY = readI16();
    m->centerZ = readI16();
    m->radiusLo = readI16();
    m->radiusHi = readI16();

    const std::int16_t nVertsRaw = readI16();
    const std::uint16_t nVerts = isTr45
        ? static_cast<std::uint16_t>(nVertsRaw & 0x00FF)
        : static_cast<std::uint16_t>(std::max<int>(0, nVertsRaw));
    m->nVerts = nVerts;

    std::vector<Tr4MeshVertex> verts(nVerts);
    float minX = 1e9f, minY = 1e9f, minZ = 1e9f;
    float maxX = -1e9f, maxY = -1e9f, maxZ = -1e9f;
    for (std::uint16_t i = 0; i < nVerts; ++i) {
        const std::int16_t x = readI16();
        const std::int16_t y = readI16();
        const std::int16_t z = readI16();
        verts[i].x = x;
        verts[i].y = y;
        verts[i].z = z;
        verts[i].pad = 0;
        verts[i].nx = 0.0f;
        verts[i].ny = 0.0f;
        verts[i].nz = 0.0f;
        verts[i].prelight = 0xFFFFFFFFu;
        minX = std::min(minX, static_cast<float>(x));
        minY = std::min(minY, static_cast<float>(y));
        minZ = std::min(minZ, static_cast<float>(z));
        maxX = std::max(maxX, static_cast<float>(x));
        maxY = std::max(maxY, static_cast<float>(y));
        maxZ = std::max(maxZ, static_cast<float>(z));
    }
    if (nVerts == 0) {
        minX = minY = minZ = maxX = maxY = maxZ = 0.0f;
    }
    m->minX = minX; m->minY = minY; m->minZ = minZ;
    m->maxX = maxX; m->maxY = maxY; m->maxZ = maxZ;

    const std::int16_t nNormsRaw = readI16();
    if (nNormsRaw > 0) {
        m->nNorms = static_cast<std::uint16_t>(nNormsRaw);
        for (std::int16_t i = 0; i < nNormsRaw; ++i) {
            const float nx = static_cast<float>(readI16());
            const float ny = static_cast<float>(readI16());
            const float nz = static_cast<float>(readI16());
            if (i < nVerts) {
                const float len = std::sqrt(nx * nx + ny * ny + nz * nz);
                if (len > 1e-4f) {
                    verts[i].nx = nx / len;
                    verts[i].ny = ny / len;
                    verts[i].nz = nz / len;
                } else {
                    // Some legacy meshes (e.g. TR1 GYM.PHD neck base vertices) have (0,0,0) normals,
                    // which TR4/TR5 dynamic lighting shades pitch-black. Approximate an outward normal.
                    const float dx = static_cast<float>(verts[i].x) - static_cast<float>(m->centerX);
                    const float dy = static_cast<float>(verts[i].y) - static_cast<float>(m->centerY);
                    const float dz = static_cast<float>(verts[i].z) - static_cast<float>(m->centerZ);
                    const float dlen = std::sqrt(dx * dx + dy * dy + dz * dz);
                    if (dlen > 1e-4f) {
                        verts[i].nx = dx / dlen;
                        verts[i].ny = dy / dlen;
                        verts[i].nz = dz / dlen;
                    } else {
                        verts[i].ny = -1.0f;
                    }
                }
            }
        }
    } else {
        m->nNorms = nVerts;
        m->flags |= 2u; // Pre-lit vertex colors
        const std::int16_t count = static_cast<std::int16_t>(-nNormsRaw);
        for (std::int16_t i = 0; i < count; ++i) {
            const std::int16_t lv = readI16();
            if (i < nVerts) {
                const int shade = std::clamp(0xFF - (static_cast<int>(lv) >> 5), 0, 255);
                const auto c = static_cast<std::uint32_t>(shade);
                verts[i].prelight = (c << 24) | (c << 16) | (c << 8) | c;
            }
        }
    }

    std::vector<Tr4Quad> quads;
    std::vector<Tr4Tri> tris;

    const std::int16_t nTexQuads = readI16();
    quads.reserve(static_cast<std::size_t>(std::max<int>(0, nTexQuads)));
    for (std::int16_t i = 0; i < nTexQuads; ++i) {
        Tr4Quad q{};
        q.v[0] = readU16();
        q.v[1] = readU16();
        q.v[2] = readU16();
        q.v[3] = readU16();
        const std::uint16_t srcTexRaw = readU16();
        q.effects = isTr45 ? readU16() : 0u;
        const std::uint16_t srcTex = static_cast<std::uint16_t>(srcTexRaw & 0x7FFFu);
        const std::uint16_t dblSide = static_cast<std::uint16_t>(srcTexRaw & 0x8000u);
        q.texIdx = static_cast<std::uint16_t>(
            RemapDonorObjectTexture(donor, srcTex, false, atlas, basePageIdx, extObjTex, texCache, outDropped) | dblSide);
        if ((q.effects & 2u) != 0) m->flags |= 1u;
        quads.push_back(q);
    }

    const std::int16_t nTexTris = readI16();
    tris.reserve(static_cast<std::size_t>(std::max<int>(0, nTexTris)));
    for (std::int16_t i = 0; i < nTexTris; ++i) {
        Tr4Tri t{};
        t.v[0] = readU16();
        t.v[1] = readU16();
        t.v[2] = readU16();
        const std::uint16_t srcTexRaw = readU16();
        t.effects = isTr45 ? readU16() : 0u;
        const std::uint16_t srcTex = static_cast<std::uint16_t>(srcTexRaw & 0x7FFFu);
        const std::uint16_t dblSide = static_cast<std::uint16_t>(srcTexRaw & 0x8000u);
        t.texIdx = static_cast<std::uint16_t>(
            RemapDonorObjectTexture(donor, srcTex, true, atlas, basePageIdx, extObjTex, texCache, outDropped) | dblSide);
        if ((t.effects & 2u) != 0) m->flags |= 1u;
        tris.push_back(t);
    }

    if (!isTr45) {
        const std::int16_t nColQuads = readI16();
        for (std::int16_t i = 0; i < nColQuads; ++i) {
            Tr4Quad q{};
            q.v[0] = readU16();
            q.v[1] = readU16();
            q.v[2] = readU16();
            q.v[3] = readU16();
            const std::uint16_t colAttr = readU16();
            q.effects = 0;
            q.texIdx = RemapLegacyColorSwatch(donor, colAttr, atlas, basePageIdx, extObjTex);
            quads.push_back(q);
        }
        const std::int16_t nColTris = readI16();
        for (std::int16_t i = 0; i < nColTris; ++i) {
            Tr4Tri t{};
            t.v[0] = readU16();
            t.v[1] = readU16();
            t.v[2] = readU16();
            const std::uint16_t colAttr = readU16();
            t.effects = 0;
            t.texIdx = RemapLegacyColorSwatch(donor, colAttr, atlas, basePageIdx, extObjTex);
            tris.push_back(t);
        }
    }

    m->nQuads = static_cast<std::uint16_t>(quads.size());
    m->nTris = static_cast<std::uint16_t>(tris.size());

    bundle.vertArrays.push_back(std::move(verts));
    m->verts = bundle.vertArrays.back().empty() ? nullptr : bundle.vertArrays.back().data();

    if (!quads.empty()) {
        bundle.quadArrays.push_back(std::move(quads));
        m->quads = bundle.quadArrays.back().data();
    }
    if (!tris.empty()) {
        bundle.triArrays.push_back(std::move(tris));
        m->tris = bundle.triArrays.back().data();
    }

    Tr4MeshData* rawPtr = m.get();
    bundle.meshes.push_back(std::move(m));
    return rawPtr;
}

void SnapshotLevelIfNeeded(Tr45DllSlot& slot) {
    if (slot.meshesPtrPtr == nullptr || *slot.meshesPtrPtr == nullptr ||
        slot.meshPtrsPtrPtr == nullptr || *slot.meshPtrsPtrPtr == nullptr ||
        slot.objectTexturesPtr == nullptr || *slot.objectTexturesPtr == nullptr) {
        return;
    }

    std::uintptr_t* curMeshes = *slot.meshesPtrPtr;
    const std::uint64_t curGen = g_tr45LevelGen.load(std::memory_order_acquire);
    const bool uvFired = slot.uvHookFired.exchange(false, std::memory_order_acq_rel);

    if (!uvFired && curMeshes == slot.lastMeshesBase && curGen == slot.lastLevelGen && slot.levelInitialized) {
        return;
    }

    // New level loaded: drop retired heaps safely now that the engine reset all level pointers.
    slot.lastMeshesBase = curMeshes;
    slot.lastLevelGen = curGen;
    slot.levelInitialized = true;
    slot.activeBundle.reset();
    slot.retiredBundles.clear();
    slot.activeSlotPtrs.clear();
    slot.allModMeshToSlot.clear();
    slot.origSlots.clear();
    slot.appliedOutfitId = "default";
    slot.lastSeenContextOutfitId = -1;
    slot.initialOutfitId = -1;

    slot.origNumTexPages = (slot.numTexPagesPtr != nullptr) ? *slot.numTexPagesPtr : 0;
    slot.origTexPagePtrs.assign(slot.texPagePtrs, slot.texPagePtrs + kTr4MaxTexPages);

    if (uvFired && slot.hookObjTexAddr.load(std::memory_order_acquire) != 0) {
        slot.origObjTexPtr = reinterpret_cast<Tr4ObjectTexture*>(slot.hookObjTexAddr.load(std::memory_order_acquire));
        slot.origObjTexCount = slot.hookObjTexCount.load(std::memory_order_acquire);
    } else {
        slot.origObjTexPtr = *slot.objectTexturesPtr;
        slot.origObjTexCount = slot.hookObjTexCount.load(std::memory_order_acquire);
    }

    std::uintptr_t* curMeshPtrs = *slot.meshPtrsPtrPtr;
    // Order matters: kSlotLaraSkin MUST come before kSlotLara so RemapLaraMeshPtrs
    // always restores Lara's real skin meshes instead of slot 0 dummy meshes!
    const std::uint32_t kSlotsToSnapshot[] = {
        kSlotLaraSkin, kSlotLaraSkinJoints, kSlotLaraScream,
        kSlotLaraHolsters, kSlotLaraHolstersPistols, kSlotLaraHolstersUzis, kSlotLaraHolstersSixshooter,
        kSlotHair, kSlotLara,
    };
    for (std::uint32_t oid : kSlotsToSnapshot) {
        std::int16_t nMeshes = 0, meshIdx = 0;
        bool loaded = false;
        ReadObjectInfo(slot.objectsBase, oid, nMeshes, meshIdx, loaded);
        if (!loaded || nMeshes <= 0 || meshIdx < 0) continue;

        SavedTr4Slot saved{};
        saved.objectId = oid;
        saved.numMeshes = static_cast<std::uint16_t>(nMeshes);
        saved.startMesh = static_cast<std::uint16_t>(meshIdx);
        saved.origMeshes.resize(saved.numMeshes);
        saved.origMeshPtrs.resize(saved.numMeshes);
        for (std::uint16_t i = 0; i < saved.numMeshes; ++i) {
            // TR4/TR5 g_meshes[] and g_mesh_ptrs[] store mesh pairs with stride 2 per limb.
            const std::size_t idx = static_cast<std::size_t>(saved.startMesh) + static_cast<std::size_t>(i) * 2u;
            saved.origMeshes[i] = curMeshes[idx];
            saved.origMeshPtrs[i] = curMeshPtrs[idx];
        }
        slot.origSlots.push_back(std::move(saved));
    }

    if (slot.skinJointTable1 != nullptr) {
        slot.origSkinJointTable1.assign(slot.skinJointTable1, slot.skinJointTable1 + kSkinJointTable1Bytes);
    }
    if (slot.skinJointTable2 != nullptr) {
        slot.origSkinJointTable2.assign(slot.skinJointTable2, slot.skinJointTable2 + kSkinJointTable2Bytes);
    }
    if (slot.skinJointTable3 != nullptr) {
        slot.origSkinJointTable3.assign(slot.skinJointTable3, slot.skinJointTable3 + kSkinJointTable3Bytes);
    }

    slot.origWaterfallTexIndices.assign(slot.waterfallTexPtrs.size(), -1);
    if (slot.origObjTexPtr != nullptr && slot.origObjTexCount > 0) {
        for (std::size_t wi = 0; wi < slot.waterfallTexPtrs.size(); ++wi) {
            Tr4ObjectTexture* wf = *slot.waterfallTexPtrs[wi];
            if (wf != nullptr) {
                const std::ptrdiff_t idx = wf - slot.origObjTexPtr;
                if (idx >= 0 && idx < slot.origObjTexCount) {
                    slot.origWaterfallTexIndices[wi] = idx;
                }
            }
        }
    }

    if (slot.contextPtr != nullptr && *slot.contextPtr != nullptr) {
        const std::uint8_t* sub = *reinterpret_cast<const std::uint8_t* const*>(*slot.contextPtr + 0x4F8);
        if (sub != nullptr) {
            std::int32_t oid = 0;
            std::memcpy(&oid, sub + 0x34, 4);
            slot.initialOutfitId = oid;
            slot.lastSeenContextOutfitId = oid;
        }
    }

    CMO_LOG_INFO("[TR45] Level snapshot ready in %s: pages=%d objTex=%d slots=%zu initialOutfit=%d",
                 slot.dllLabel.c_str(), slot.origNumTexPages, slot.origObjTexCount,
                 slot.origSlots.size(), slot.initialOutfitId);
}

const SavedTr4Slot* FindSavedSlot(const Tr45DllSlot& slot, std::uint32_t objectId) {
    for (const auto& s : slot.origSlots) {
        if (s.objectId == objectId) return &s;
    }
    return nullptr;
}

void WriteSlotMesh(Tr45DllSlot& slot, std::uint32_t objectId, std::uint16_t limbIdx, std::uintptr_t newPtr) {
    const SavedTr4Slot* saved = FindSavedSlot(slot, objectId);
    if (saved == nullptr || limbIdx >= saved->numMeshes) return;
    std::uintptr_t* curMeshes = *slot.meshesPtrPtr;
    std::uintptr_t* curMeshPtrs = *slot.meshPtrsPtrPtr;
    const std::size_t idx = static_cast<std::size_t>(saved->startMesh) + static_cast<std::size_t>(limbIdx) * 2u;
    curMeshes[idx] = newPtr;
    curMeshPtrs[idx] = newPtr;
    auto& activeVec = slot.activeSlotPtrs[objectId];
    if (activeVec.size() != saved->numMeshes) {
        activeVec = saved->origMeshes;
    }
    activeVec[limbIdx] = newPtr;
    if (objectId != kSlotHair) {
        // Record every mod-allocated pointer so stale pointers from retired bundles
        // (e.g. restored by Photo Mode / Sunglasses / blinking) can always be remapped.
        // Prefer kSlotLaraSkin over kSlotLara when both share the same body mesh pointer.
        auto it = slot.allModMeshToSlot.find(newPtr);
        if (it == slot.allModMeshToSlot.end() || it->second.first == kSlotLara) {
            slot.allModMeshToSlot[newPtr] = {objectId, limbIdx};
        }
    }
}

void RemapLaraMeshPtrs(Tr45DllSlot& slot, bool toActive) {
    if (slot.laraMeshPtrs == nullptr) return;
    for (int limb = 0; limb < 15; ++limb) {
        const std::uintptr_t cur = slot.laraMeshPtrs[limb];

        // First: if cur is ANY mod-allocated mesh pointer (from current OR a retired bundle),
        // map it cleanly to either the native slot mesh (toActive=false) or the active outfit's mesh (toActive=true).
        if (auto itMod = slot.allModMeshToSlot.find(cur); itMod != slot.allModMeshToSlot.end()) {
            const std::uint32_t oid = itMod->second.first;
            const std::uint16_t slotIdx = itMod->second.second;
            if (!toActive) {
                if (const SavedTr4Slot* saved = FindSavedSlot(slot, oid)) {
                    if (slotIdx < saved->origMeshes.size()) {
                        slot.laraMeshPtrs[limb] = saved->origMeshes[slotIdx];
                        continue;
                    }
                }
            } else {
                if (auto itActive = slot.activeSlotPtrs.find(oid);
                    itActive != slot.activeSlotPtrs.end() && slotIdx < itActive->second.size()) {
                    slot.laraMeshPtrs[limb] = itActive->second[slotIdx];
                    continue;
                }
            }
        }

        for (const auto& saved : slot.origSlots) {
            if (saved.objectId == kSlotHair) continue;
            auto itActive = slot.activeSlotPtrs.find(saved.objectId);
            if (itActive == slot.activeSlotPtrs.end()) continue;

            // TR4/TR5 LARA_HOLSTERS* (slots 13..16, nm=17) store left/right holster thighs at indices 4 and 8,
            // while g_lara.mesh_ptrs[] stores left/right thighs at limbs 1 and 4!
            std::uint16_t slotIdx = static_cast<std::uint16_t>(limb);
            if (saved.objectId >= kSlotLaraHolsters && saved.objectId <= kSlotLaraHolstersSixshooter && saved.numMeshes >= 9) {
                if (limb == 1) slotIdx = 4;
                else if (limb == 4) slotIdx = 8;
                else continue;
            }
            if (slotIdx >= saved.numMeshes || slotIdx >= itActive->second.size()) continue;

            if (toActive) {
                if (cur == saved.origMeshes[slotIdx] || cur == saved.origMeshPtrs[slotIdx]) {
                    slot.laraMeshPtrs[limb] = itActive->second[slotIdx];
                    break;
                }
            } else {
                if (cur == itActive->second[slotIdx]) {
                    slot.laraMeshPtrs[limb] = saved.origMeshes[slotIdx];
                    break;
                }
            }
        }
    }
}

// Per-frame safety guard: if Photo Mode / Sunglasses / Face / blinking restores a cached
// g_lara.mesh_ptrs[] pointer from a retired bundle (or native slot), immediately snap it
// to the currently active bundle (or back to native when on "default").
void EnforceLaraMeshPtrs(Tr45DllSlot& slot) {
    if (!slot.levelInitialized || slot.laraMeshPtrs == nullptr || slot.allModMeshToSlot.empty()) {
        return;
    }
    const bool isDefault = (slot.appliedOutfitId == "default");
    const bool isXray = (slot.appliedOutfitId == "xray" || slot.appliedOutfitId == "tr5_xray");
    if (isXray) {
        // X-Ray skeleton Lara is a special case: none of her 15 limb meshes may ever be swapped
        // (no gun hands, no screaming face, no holstered pistol thighs). Lock all 15 limbs every frame.
        if (auto itSkin = slot.activeSlotPtrs.find(kSlotLaraSkin);
            itSkin != slot.activeSlotPtrs.end() && itSkin->second.size() >= 15) {
            for (int limb = 0; limb < 15; ++limb) {
                slot.laraMeshPtrs[limb] = itSkin->second[limb];
            }
        }
        return;
    }
    for (int limb = 0; limb < 15; ++limb) {
        const std::uintptr_t cur = slot.laraMeshPtrs[limb];
        auto itMod = slot.allModMeshToSlot.find(cur);
        if (itMod != slot.allModMeshToSlot.end()) {
            const std::uint32_t oid = itMod->second.first;
            const std::uint16_t slotIdx = itMod->second.second;
            if (isDefault) {
                if (const SavedTr4Slot* saved = FindSavedSlot(slot, oid)) {
                    if (slotIdx < saved->origMeshes.size()) {
                        slot.laraMeshPtrs[limb] = saved->origMeshes[slotIdx];
                    }
                }
            } else {
                if (auto itActive = slot.activeSlotPtrs.find(oid);
                    itActive != slot.activeSlotPtrs.end() && slotIdx < itActive->second.size() &&
                    cur != itActive->second[slotIdx]) {
                    slot.laraMeshPtrs[limb] = itActive->second[slotIdx];
                }
            }
        }
    }
}

void UploadPages(Tr45DllSlot& slot, std::int32_t totalPages) {
    if (slot.contextPtr == nullptr || *slot.contextPtr == nullptr) return;
    void* uploadRaw = *reinterpret_cast<void* const*>(*slot.contextPtr + 0x390);
    if (uploadRaw == nullptr) return;
    auto uploadFn = reinterpret_cast<FnUploadClassicTextures>(uploadRaw);
    uploadFn(slot.texPagePtrs, totalPages, nullptr, 32);
}

void RebaseWaterfallTexPtrs(Tr45DllSlot& slot, Tr4ObjectTexture* newBase) {
    if (newBase == nullptr) return;
    for (std::size_t wi = 0; wi < slot.waterfallTexPtrs.size() && wi < slot.origWaterfallTexIndices.size(); ++wi) {
        const std::ptrdiff_t idx = slot.origWaterfallTexIndices[wi];
        if (idx >= 0) {
            *slot.waterfallTexPtrs[wi] = newBase + idx;
        }
    }
}

void RestoreDefaultOutfit(Tr45DllSlot& slot) {
    if (slot.appliedOutfitId == "default") return;

    RemapLaraMeshPtrs(slot, false);

    std::uintptr_t* curMeshes = *slot.meshesPtrPtr;
    std::uintptr_t* curMeshPtrs = *slot.meshPtrsPtrPtr;
    for (const auto& saved : slot.origSlots) {
        for (std::uint16_t i = 0; i < saved.numMeshes; ++i) {
            const std::size_t idx = static_cast<std::size_t>(saved.startMesh) + static_cast<std::size_t>(i) * 2u;
            curMeshes[idx] = saved.origMeshes[i];
            curMeshPtrs[idx] = saved.origMeshPtrs[i];
        }
    }

    if (slot.skinJointTable1 != nullptr && slot.origSkinJointTable1.size() == kSkinJointTable1Bytes) {
        std::memcpy(slot.skinJointTable1, slot.origSkinJointTable1.data(), kSkinJointTable1Bytes);
    }
    if (slot.skinJointTable2 != nullptr && slot.origSkinJointTable2.size() == kSkinJointTable2Bytes) {
        std::memcpy(slot.skinJointTable2, slot.origSkinJointTable2.data(), kSkinJointTable2Bytes);
    }
    if (slot.skinJointTable3 != nullptr && slot.origSkinJointTable3.size() == kSkinJointTable3Bytes) {
        std::memcpy(slot.skinJointTable3, slot.origSkinJointTable3.data(), kSkinJointTable3Bytes);
    }

    if (slot.origObjTexPtr != nullptr) {
        *slot.objectTexturesPtr = slot.origObjTexPtr;
        RebaseWaterfallTexPtrs(slot, slot.origObjTexPtr);
    }
    for (std::int32_t i = 0; i < kTr4MaxTexPages && i < static_cast<std::int32_t>(slot.origTexPagePtrs.size()); ++i) {
        slot.texPagePtrs[i] = slot.origTexPagePtrs[i];
    }
    if (slot.numTexPagesPtr != nullptr) {
        *slot.numTexPagesPtr = slot.origNumTexPages;
    }
    UploadPages(slot, slot.origNumTexPages);

    if (slot.activeBundle) {
        slot.retiredBundles.push_back(std::move(slot.activeBundle));
    }
    slot.activeSlotPtrs.clear();
    slot.appliedOutfitId = "default";
    CMO_LOG_INFO("[TR45] Restored native level default outfit in %s", slot.dllLabel.c_str());
}

void ApplyDonorOutfit(Tr45DllSlot& slot, const tr::OutfitResolution& res, const tr::LevelFile& donor) {
    if (slot.origObjTexPtr == nullptr || slot.origObjTexCount <= 0) {
        CMO_LOG_ERROR("[TR45] Cannot apply outfit %s: original ObjectTextures not captured yet", res.outfitId.c_str());
        return;
    }

    // GL_TEXTURE_2D_ARRAY depth is 32 with 1-indexed layers [1..31], so cap total pages at 31.
    const std::int32_t maxExtraPages = std::min<std::int32_t>(kTr4MaxOutfitPages, (kTr4MaxTexPages - 1) - slot.origNumTexPages);
    if (maxExtraPages <= 0) {
        CMO_LOG_ERROR("[TR45] No free Classic texture page slots (origNumTexPages=%d)", slot.origNumTexPages);
        return;
    }

    const bool donorIsTr45 = (donor.version == tr::GameVersion::TR4 || donor.version == tr::GameVersion::TR5);
    const std::uint32_t donorBodySlot =
        (res.donorBodySlotOverride != 0xFFFFFFFFu)
            ? res.donorBodySlotOverride
            : (donorIsTr45 ? kSlotLaraSkin : (donor.version == tr::GameVersion::TR3 ? 315u : 0u));
    const tr::Moveable* donorSkin = tr::FindMoveable(donor, donorBodySlot);
    if (donorSkin == nullptr || donorSkin->numMeshes < 15) {
        CMO_LOG_ERROR("[TR45] Donor %s missing body slot %u", res.outfitId.c_str(), donorBodySlot);
        return;
    }

    auto bundle = std::make_unique<OutfitMeshBundle>();
    bundle->extendedObjTextures.assign(slot.origObjTexPtr, slot.origObjTexPtr + slot.origObjTexCount);

    MultiPageAtlas32 atlas(maxExtraPages);
    std::unordered_map<std::uint32_t, std::uint16_t> texCache;
    int droppedTex = 0;

    auto convertSlotMeshes = [&](std::uint32_t oid) -> std::vector<Tr4MeshData*> {
        std::vector<Tr4MeshData*> out;
        const tr::Moveable* mv = tr::FindMoveable(donor, oid);
        if (mv == nullptr) return out;
        out.reserve(mv->numMeshes);
        for (std::uint16_t i = 0; i < mv->numMeshes; ++i) {
            const std::uint32_t pIdx = mv->startingMesh + i;
            if (pIdx >= donor.meshPointers.size()) {
                out.push_back(nullptr);
                continue;
            }
            out.push_back(ConvertDonorMesh(
                donor, donor.meshPointers[pIdx], atlas, slot.origNumTexPages,
                bundle->extendedObjTextures, texCache, *bundle, droppedTex));
        }
        return out;
    };

    auto convertSingleLimb = [&](std::uint32_t oid, std::uint16_t limbIdx) -> Tr4MeshData* {
        const tr::Moveable* mv = tr::FindMoveable(donor, oid);
        if (mv == nullptr || limbIdx >= mv->numMeshes) return nullptr;
        const std::uint32_t pIdx = mv->startingMesh + limbIdx;
        if (pIdx >= donor.meshPointers.size()) return nullptr;
        return ConvertDonorMesh(
            donor, donor.meshPointers[pIdx], atlas, slot.origNumTexPages,
            bundle->extendedObjTextures, texCache, *bundle, droppedTex);
    };

    auto bodyMeshes = convertSlotMeshes(donorBodySlot);
    if (bodyMeshes.size() < 15) {
        CMO_LOG_ERROR("[TR45] Donor %s body conversion incomplete", res.outfitId.c_str());
        return;
    }
    // TR1 GYM.PHD slot 5 (LARA_EXTRA) has the gym body [0..13], while slot 0 (LARA) has Lara's real head [14].
    if (res.outfitId == "tr1_gym") {
        if (Tr4MeshData* realHead = convertSingleLimb(0u, 14)) {
            bodyMeshes[14] = realHead;
        }
    }
    // TR4 Young Lara w/ Backpack (ANG_RACE.TR4): slot 0 limb [7] is the 84-vert backpack torso!
    if (res.outfitId == "young_backpack" && donorIsTr45) {
        if (Tr4MeshData* backpackTorso = convertSingleLimb(0u, 7)) {
            bodyMeshes[7] = backpackTorso;
        }
    }

    std::vector<Tr4MeshData*> jointMeshes;
    std::vector<Tr4MeshData*> hairMeshes;
    Tr4MeshData* screamHead = nullptr;
    Tr4MeshData* holsterThighL[4] = {};
    Tr4MeshData* holsterThighR[4] = {};
    const bool isXray = (res.outfitId == "xray" || res.outfitId == "tr5_xray");

    if (isXray) {
        // X-Ray skeleton Lara (RICH2.TRC slot 405) has no skin joints, no ponytail, no screaming head,
        // and no holster/weapon swaps — keep all secondary slots locked to the X-Ray base meshes.
        screamHead = bodyMeshes[14];
        for (int hi = 0; hi < 4; ++hi) {
            holsterThighL[hi] = bodyMeshes[1];
            holsterThighR[hi] = bodyMeshes[4];
        }
    } else if (donorIsTr45) {
        jointMeshes = convertSlotMeshes(kSlotLaraSkinJoints);
        hairMeshes = convertSlotMeshes(kSlotHair);
        screamHead = convertSingleLimb(kSlotLaraScream, 14);
        const std::uint32_t kDonorHolsters[4] = {
            kSlotLaraHolsters, kSlotLaraHolstersPistols, kSlotLaraHolstersUzis, kSlotLaraHolstersSixshooter
        };
        for (int hi = 0; hi < 4; ++hi) {
            // TR4/TR5 LARA_HOLSTERS* (nm=17) store left thigh at index 4 and right thigh at index 8!
            holsterThighL[hi] = convertSingleLimb(kDonorHolsters[hi], 4);
            holsterThighR[hi] = convertSingleLimb(kDonorHolsters[hi], 8);
        }
    } else {
        // Cross-game TR1/TR2/TR3 donor: only convert the exact limbs used (head [14] + holster thighs [1, 4]).
        // Slot IDs: PISTOLS_ANIM = 1 (TR1/TR3), 4 (TR2); UZI_ANIM = 3 (TR1), 5 (TR2/TR3).
        const std::uint32_t pistolSlot = (donor.version == tr::GameVersion::TR2) ? 4u : 1u;
        const std::uint32_t uziSlot = (donor.version == tr::GameVersion::TR1) ? 3u : 5u;
        screamHead = convertSingleLimb(uziSlot, 14);
        // Empty holsters (LARA_HOLSTERS) -> donor base thighs [1, 4]
        holsterThighL[0] = bodyMeshes[1];
        holsterThighR[0] = bodyMeshes[4];
        if (res.outfitId == "tr1_gym") {
            // TR1 GYM.PHD has no sweatpants holster meshes (slot 1 contains Classic shorts thighs);
            // keep all holster slots on the sweatpants base thighs so they never clip/duplicate.
            for (int hi = 1; hi < 4; ++hi) {
                holsterThighL[hi] = bodyMeshes[1];
                holsterThighR[hi] = bodyMeshes[4];
            }
        } else {
            // Holstered pistols (LARA_HOLSTERS_PISTOLS) -> donor PISTOLS_ANIM thighs [1, 4]
            holsterThighL[1] = convertSingleLimb(pistolSlot, 1);
            holsterThighR[1] = convertSingleLimb(pistolSlot, 4);
            // Holstered uzis (LARA_HOLSTERS_UZIS) -> donor UZI_ANIM thighs [1, 4] (fallback to pistol holsters)
            holsterThighL[2] = convertSingleLimb(uziSlot, 1);
            holsterThighR[2] = convertSingleLimb(uziSlot, 4);
            if (holsterThighL[2] == nullptr) holsterThighL[2] = holsterThighL[1];
            if (holsterThighR[2] == nullptr) holsterThighR[2] = holsterThighR[1];
        }
    }

    // Finalize texture pages and upload.
    // CRITICAL: Do NOT bump *slot.numTexPagesPtr! TR4/TR5 renders the sky from
    // g_texture_page_ptrs[g_num_texture_pages - 1]. Keeping *numTexPagesPtr == origNumTexPages
    // preserves the real sky page while UploadPages(origNumTexPages + addedPages) uploads our
    // outfit pages to GPU slots [origNumTexPages .. origNumTexPages + addedPages - 1].
    bundle->texPages = atlas.TakePages();
    const std::int32_t addedPages = static_cast<std::int32_t>(bundle->texPages.size());
    for (std::int32_t i = 0; i < addedPages; ++i) {
        slot.texPagePtrs[slot.origNumTexPages + i] = bundle->texPages[i].data();
    }
    *slot.objectTexturesPtr = bundle->extendedObjTextures.data();
    RebaseWaterfallTexPtrs(slot, bundle->extendedObjTextures.data());
    UploadPages(slot, slot.origNumTexPages + addedPages);

    // First reset g_lara.mesh_ptrs back to original pointers so RemapLaraMeshPtrs matches cleanly
    RemapLaraMeshPtrs(slot, false);
    slot.activeSlotPtrs.clear();

    Tr4MeshData* emptyMesh = MakeEmptyMesh(*bundle);
    const auto emptyAddr = reinterpret_cast<std::uintptr_t>(emptyMesh);

    // 1. LARA_SKIN (8) and LARA (0)
    for (std::uint16_t i = 0; i < 15; ++i) {
        if (bodyMeshes[i] != nullptr) {
            const auto p = reinterpret_cast<std::uintptr_t>(bodyMeshes[i]);
            WriteSlotMesh(slot, kSlotLaraSkin, i, p);
            WriteSlotMesh(slot, kSlotLara, i, p);
        }
    }

    // 2. LARA_SKIN_JOINTS (9): donor joints if present, else empty 0-poly meshes
    if (const SavedTr4Slot* jSaved = FindSavedSlot(slot, kSlotLaraSkinJoints)) {
        for (std::uint16_t i = 0; i < jSaved->numMeshes; ++i) {
            if (i < jointMeshes.size() && jointMeshes[i] != nullptr) {
                WriteSlotMesh(slot, kSlotLaraSkinJoints, i, reinterpret_cast<std::uintptr_t>(jointMeshes[i]));
            } else {
                WriteSlotMesh(slot, kSlotLaraSkinJoints, i, emptyAddr);
            }
        }
    }

    // 3. LARA_SCREAM (10): head mesh [14]
    if (const SavedTr4Slot* sSaved = FindSavedSlot(slot, kSlotLaraScream)) {
        Tr4MeshData* headPtr = (screamHead != nullptr) ? screamHead : bodyMeshes[14];
        if (headPtr != nullptr && sSaved->numMeshes > 14) {
            WriteSlotMesh(slot, kSlotLaraScream, 14, reinterpret_cast<std::uintptr_t>(headPtr));
        }
    }

    // 4. Holsters (13..16): TR4/TR5 LARA_HOLSTERS* (nm=17) store left thigh at [4] and right thigh at [8]!
    const std::uint32_t kHolsterIds[4] = {
        kSlotLaraHolsters, kSlotLaraHolstersPistols, kSlotLaraHolstersUzis, kSlotLaraHolstersSixshooter
    };
    for (int hi = 0; hi < 4; ++hi) {
        const SavedTr4Slot* hSaved = FindSavedSlot(slot, kHolsterIds[hi]);
        if (hSaved == nullptr || hSaved->numMeshes < 9) continue;
        Tr4MeshData* chosenL = (holsterThighL[hi] != nullptr) ? holsterThighL[hi] : bodyMeshes[1];
        Tr4MeshData* chosenR = (holsterThighR[hi] != nullptr) ? holsterThighR[hi] : bodyMeshes[4];
        if (chosenL != nullptr) {
            WriteSlotMesh(slot, kHolsterIds[hi], 4, reinterpret_cast<std::uintptr_t>(chosenL));
        }
        if (chosenR != nullptr) {
            WriteSlotMesh(slot, kHolsterIds[hi], 8, reinterpret_cast<std::uintptr_t>(chosenR));
        }
    }

    // 5. HAIR (30):
    // - Hide braid for bun-haired TR1 outfits and helmeted Subsuit.
    // - For TR4/TR5 donors with HAIR (slot 30), use the donor's own HAIR meshes so InitSkinJoints()
    //   stitches HAIR[0] onto the donor head's exact ponytail hole (e.g. Camouflage beanie!).
    // - For TR2/TR3 donors, keep the level's native TR4/TR5 braid meshes.
    if (const SavedTr4Slot* hSaved = FindSavedSlot(slot, kSlotHair)) {
        const bool hideHair = (donor.version == tr::GameVersion::TR1) || (res.outfitId == "subsuit") || isXray;
        for (std::uint16_t i = 0; i < hSaved->numMeshes; ++i) {
            std::uintptr_t targetPtr = hSaved->origMeshes[i];
            if (hideHair) {
                targetPtr = emptyAddr;
            } else if (donorIsTr45 && i < hairMeshes.size() && hairMeshes[i] != nullptr) {
                targetPtr = reinterpret_cast<std::uintptr_t>(hairMeshes[i]);
            }
            WriteSlotMesh(slot, kSlotHair, i, targetPtr);
        }
    }

    // Recompute TR4/TR5 skin-joint + hair vertex stitching tables when using a TR4/TR5 donor with joints!
    if (donorIsTr45 && !jointMeshes.empty() && slot.initSkinJointsFn != nullptr) {
        slot.initSkinJointsFn();
        // InitSkinJoints() copies hardcoded hair-root head vertex indices into tbl3+0x150 and tbl3+0x198
        // based on the *current level* (Russia levels 4..7 vs Young Lara vs normal adult), not the donor outfit!
        // Override those 5-byte hair-root rings to match the donor outfit's actual head geometry.
        if (slot.skinJointTable3 != nullptr) {
            static constexpr std::uint8_t kAdultHair[5]  = {37, 38, 39, 40, 0xFF};
            static constexpr std::uint8_t kRussiaHair[5] = {25, 26, 27, 28, 0xFF};
            static constexpr std::uint8_t kYoungHairL[5] = {79, 77, 78, 76, 0xFF};
            static constexpr std::uint8_t kYoungHairR[5] = {68, 71, 69, 70, 0xFF};
            if (res.outfitId == "russia") {
                std::memcpy(slot.skinJointTable3 + 0x150, kRussiaHair, 5);
                std::memcpy(slot.skinJointTable3 + 0x198, kRussiaHair, 5);
            } else if (res.outfitId == "young" || res.outfitId == "young_backpack") {
                std::memcpy(slot.skinJointTable3 + 0x150, kYoungHairL, 5);
                std::memcpy(slot.skinJointTable3 + 0x198, kYoungHairR, 5);
            } else {
                std::memcpy(slot.skinJointTable3 + 0x150, kAdultHair, 5);
                std::memcpy(slot.skinJointTable3 + 0x198, kAdultHair, 5);
            }
        }
    } else if (!donorIsTr45 && bodyMeshes[14] != nullptr && bodyMeshes[14]->nVerts > 0 && bodyMeshes[14]->verts != nullptr) {
        // For TR2/TR3 donors (which have a bun rather than a TR4/5 hair hole, and fewer head vertices),
        // restore the original hair-root tables first, attach the hair root to the rearmost vertex on
        // the back of Lara's head (her bun!), and clamp any remaining hair-root indices in-bounds.
        if (slot.skinJointTable2 != nullptr && slot.origSkinJointTable2.size() == kSkinJointTable2Bytes) {
            std::memcpy(slot.skinJointTable2, slot.origSkinJointTable2.data(), kSkinJointTable2Bytes);
        }
        if (slot.skinJointTable3 != nullptr && slot.origSkinJointTable3.size() == kSkinJointTable3Bytes) {
            std::memcpy(slot.skinJointTable3, slot.origSkinJointTable3.data(), kSkinJointTable3Bytes);
        }
        std::uint8_t backVert = 0;
        std::int16_t minZ = 32767;
        for (std::uint16_t vi = 0; vi < bodyMeshes[14]->nVerts && vi < 254; ++vi) {
            if (bodyMeshes[14]->verts[vi].z < minZ) {
                minZ = bodyMeshes[14]->verts[vi].z;
                backVert = static_cast<std::uint8_t>(vi);
            }
        }
        if (slot.skinJointTable3 != nullptr) {
            const std::uint8_t bunHair[5] = {backVert, backVert, backVert, backVert, 0xFF};
            std::memcpy(slot.skinJointTable3 + 0x150, bunHair, 5);
            std::memcpy(slot.skinJointTable3 + 0x198, bunHair, 5);
        }
        const auto maxValid = static_cast<std::uint8_t>(std::min<std::uint16_t>(bodyMeshes[14]->nVerts, 254));
        for (std::uint8_t* tbl : {slot.skinJointTable2, slot.skinJointTable3}) {
            if (tbl == nullptr) continue;
            for (std::size_t off = 0x150; off < kSkinJointTable2Bytes; ++off) {
                if (tbl[off] != 0xFFu && tbl[off] >= maxValid) {
                    tbl[off] = backVert;
                }
            }
        }
    }

    // Remap Lara's currently active limb pointers to the new outfit meshes
    RemapLaraMeshPtrs(slot, true);

    if (slot.activeBundle) {
        slot.retiredBundles.push_back(std::move(slot.activeBundle));
    }
    slot.activeBundle = std::move(bundle);
    slot.appliedOutfitId = res.outfitId;

    CMO_LOG_INFO("[TR45] Applied Classic outfit '%s' (%s) in %s: +%d pages, %d/%zu extObjTex, dropped=%d",
                 res.outfitId.c_str(), tr::GameVersionName(donor.version), slot.dllLabel.c_str(),
                 addedPages, slot.origObjTexCount, slot.activeBundle->extendedObjTextures.size(), droppedTex);
}

void PollAndApplyOutfit(Tr45DllSlot& slot) {
    SnapshotLevelIfNeeded(slot);
    if (!slot.levelInitialized || slot.contextPtr == nullptr || *slot.contextPtr == nullptr) {
        return;
    }

    std::string targetId;
    if (!slot.opts.forceOutfit.empty()) {
        targetId = tr::NormalizeOutfitId(slot.opts.forceOutfit);
    } else {
        const std::uint8_t* sub = *reinterpret_cast<const std::uint8_t* const*>(*slot.contextPtr + 0x4F8);
        if (sub == nullptr) return;
        std::int32_t outfitId = 0;
        std::memcpy(&outfitId, sub + 0x34, 4);
        if (outfitId == slot.lastSeenContextOutfitId) {
            return;
        }
        slot.lastSeenContextOutfitId = outfitId;
        if (outfitId == slot.initialOutfitId) {
            RestoreDefaultOutfit(slot);
            return;
        }
        const char* mapped = MapTr45OutfitId(outfitId);
        if (mapped == nullptr) {
            RestoreDefaultOutfit(slot);
            return;
        }
        targetId = mapped;
    }

    if (targetId.empty() || targetId == slot.appliedOutfitId) {
        return;
    }

    tr::OutfitResolution res;
    if (!tr::ResolveOutfitDonorAnyGame(
            slot.opts.gameDir, slot.opts.customAssetsDir, slot.opts.autoExtractFromGameFiles,
            slot.targetGame, targetId, res, slot.opts.tr123GameDir)) {
        CMO_LOG_INFO("[TR45] No Classic donor for '%s'; restoring level default.", targetId.c_str());
        RestoreDefaultOutfit(slot);
        return;
    }

    auto donor = LoadDonorCached(res.donorFilePath);
    if (!donor) {
        RestoreDefaultOutfit(slot);
        return;
    }

    ApplyDonorOutfit(slot, res, *donor);
}

template <std::size_t SlotIdx>
std::uint64_t DrawLaraWrapper(std::uint64_t a1, std::uint64_t a2, std::uint64_t a3, std::uint64_t a4) {
    auto& slot = g_slots[SlotIdx];
    if (slot.active && slot.contextPtr != nullptr && *slot.contextPtr != nullptr) {
        const std::uint8_t* ctx = *slot.contextPtr;
        if ((ctx[0x9E4] & 1u) == 0) {
            PollAndApplyOutfit(slot);
            EnforceLaraMeshPtrs(slot);
        }
    }
    return slot.origDrawLaraHookTarget(a1, a2, a3, a4);
}

template <std::size_t SlotIdx>
void AdjustUVsWrapper(std::int32_t count) {
    auto& slot = g_slots[SlotIdx];
    if (slot.origAdjustUVs != nullptr) {
        slot.origAdjustUVs(count);
    }
    slot.hookObjTexCount.store(count, std::memory_order_release);
    if (slot.objectTexturesPtr != nullptr) {
        slot.hookObjTexAddr.store(reinterpret_cast<std::uintptr_t>(*slot.objectTexturesPtr), std::memory_order_release);
    }
    slot.uvHookFired.store(true, std::memory_order_release);
}

using FnDrawLaraPtr = std::uint64_t (*)(std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t);
using FnAdjustUVsPtr = void (*)(std::int32_t);

constexpr std::array<FnDrawLaraPtr, kMaxSlots> kDrawWrappers = {
    &DrawLaraWrapper<0>, &DrawLaraWrapper<1>, &DrawLaraWrapper<2>, &DrawLaraWrapper<3>
};
constexpr std::array<FnAdjustUVsPtr, kMaxSlots> kAdjustWrappers = {
    &AdjustUVsWrapper<0>, &AdjustUVsWrapper<1>, &AdjustUVsWrapper<2>, &AdjustUVsWrapper<3>
};

} // namespace

void AttachClassicDynamicTr45ToGameDll(HMODULE gameDll, const char* dllLabel, const ClassicDynamicOptions& opts) {
    if (gameDll == nullptr) return;

    std::size_t slotIdx = 0;
    {
        std::lock_guard<std::mutex> lock(g_initMutex);
        if (g_attachedDlls.count(gameDll) > 0) return;
        if (g_nextSlot >= kMaxSlots) {
            CMO_LOG_ERROR("[TR45] Max game DLL slots reached; skipping %s", dllLabel);
            return;
        }
        g_attachedDlls.insert(gameDll);
        slotIdx = g_nextSlot++;
    }

    auto& slot = g_slots[slotIdx];
    slot.dllLabel = dllLabel;
    slot.opts = opts;

    std::string upper = dllLabel;
    std::transform(upper.begin(), upper.end(), upper.begin(),
                   [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    slot.targetGame = (upper.find("TOMB5.DLL") != std::string::npos) ? tr::GameVersion::TR5 : tr::GameVersion::TR4;

    std::uint8_t* textStart = nullptr;
    std::size_t textSize = 0;
    if (!GetTextSection(gameDll, textStart, textSize)) {
        CMO_LOG_ERROR("[TR45] Failed to locate .text section in %s", dllLabel);
        return;
    }

    // 1. UploadClassicTexturePages: 48 8B 05 ?? 48 8D 0D ?? 8B 15 ?? 41 B9 20 00 00 00 45 33 C0 FF 90 90 03 00 00
    for (std::size_t i = 0; i + 35 <= textSize; ++i) {
        const std::uint8_t* p = textStart + i;
        if (p[0] == 0x48 && p[1] == 0x8B && p[2] == 0x05 &&
            p[7] == 0x48 && p[8] == 0x8D && p[9] == 0x0D &&
            p[14] == 0x8B && p[15] == 0x15 &&
            p[20] == 0x41 && p[21] == 0xB9 && p[22] == 0x20 && p[23] == 0x00 && p[24] == 0x00 && p[25] == 0x00 &&
            p[26] == 0x45 && p[27] == 0x33 && p[28] == 0xC0 &&
            p[29] == 0xFF && p[30] == 0x90 && p[31] == 0x90 && p[32] == 0x03 && p[33] == 0x00 && p[34] == 0x00) {
            slot.contextPtr = ResolveRipTarget<std::uint8_t**>(p + 7, p + 3);
            slot.texPagePtrs = ResolveRipTarget<void**>(p + 14, p + 10);
            slot.numTexPagesPtr = ResolveRipTarget<std::int32_t*>(p + 20, p + 16);
            break;
        }
    }

    // 2. g_object_textures + AdjustObjectTextureUVs call hook
    std::uint8_t* adjustCallSite = nullptr;
    for (std::size_t i = 0; i + 64 <= textSize; ++i) {
        std::uint8_t* p = textStart + i;
        if (p[0] == 0x41 && p[1] == 0x6B && p[2] == 0xC8 && p[3] == 0x16) {
            for (std::size_t j = 4; j + 7 <= 64; ++j) {
                if (p[j] == 0x48 && p[j + 1] == 0x89 && p[j + 2] == 0x05) {
                    slot.objectTexturesPtr = ResolveRipTarget<Tr4ObjectTexture**>(p + j + 7, p + j + 3);
                    break;
                }
            }
            if (slot.objectTexturesPtr != nullptr) {
                for (std::size_t j = 4; j + 8 <= 600 && i + j + 8 <= textSize; ++j) {
                    if (p[j] == 0x41 && p[j + 1] == 0x8B && p[j + 2] == 0xC8 && p[j + 3] == 0xE8) {
                        adjustCallSite = p + j + 3;
                        break;
                    }
                }
                break;
            }
        }
    }

    // 3. CreateMeshData: g_meshes, g_mesh_base, g_mesh_ptrs
    for (std::size_t i = 0; i + 64 <= textSize; ++i) {
        const std::uint8_t* p = textStart + i;
        if (p[0] == 0x48 && p[1] == 0x89 && p[2] == 0x15 &&
            p[7] == 0x48 && p[8] == 0x89 && p[9] == 0x2D &&
            p[14] == 0x85 && p[15] == 0xC9 && p[16] == 0x0F && p[17] == 0x8E) {
            slot.meshesPtrPtr = ResolveRipTarget<std::uintptr_t**>(p + 7, p + 3);
            slot.meshBasePtr = ResolveRipTarget<std::uint8_t**>(p + 14, p + 10);
            for (std::size_t j = 22; j + 7 <= 60; ++j) {
                if (p[j] == 0x4C && p[j + 1] == 0x8B && p[j + 2] == 0x2D) {
                    slot.meshPtrsPtrPtr = ResolveRipTarget<std::uintptr_t**>(p + j + 7, p + j + 3);
                    break;
                }
            }
            break;
        }
    }

    // 4. g_lara.mesh_ptrs[15]
    for (std::size_t i = 0; i + 24 <= textSize; ++i) {
        const std::uint8_t* p = textStart + i;
        if (p[0] == 0xF3 && p[1] == 0x0F && p[2] == 0x6F && p[3] == 0x05 &&
            p[8] == 0x4C && p[9] == 0x8B && p[10] == 0x05 &&
            p[15] == 0xF3 && p[16] == 0x0F && p[17] == 0x6F && p[18] == 0x0D) {
            slot.laraMeshPtrs = ResolveRipTarget<std::uintptr_t*>(p + 8, p + 4);
            break;
        }
    }

    // 5. g_objects (stride 0xED0)
    for (std::size_t i = 0; i + 14 <= textSize; ++i) {
        const std::uint8_t* p = textStart + i;
        if (p[0] == 0x48 && p[1] == 0x8D && p[2] == 0x35 &&
            p[7] == 0x4C && p[8] == 0x8D && p[9] == 0x3D) {
            std::uint8_t* a = ResolveRipTarget<std::uint8_t*>(p + 7, p + 3);
            std::uint8_t* b = ResolveRipTarget<std::uint8_t*>(p + 14, p + 10);
            if (b - a == 2) {
                slot.objectsBase = a;
                break;
            }
        }
    }

    // 5b. InitSkinJoints + g_skin_joint_table (optional but enables seamless cross-outfit TR4/TR5 joints!)
    for (std::size_t i = 0; i + 23 <= textSize; ++i) {
        std::uint8_t* p = textStart + i;
        if (p[0] == 0x40 && p[1] == 0x53 && p[2] == 0x55 && p[3] == 0x56 && p[4] == 0x57 &&
            p[5] == 0x41 && p[6] == 0x54 && p[7] == 0x41 && p[8] == 0x55 && p[9] == 0x41 && p[10] == 0x56 && p[11] == 0x41 && p[12] == 0x57 &&
            p[13] == 0x48 && p[14] == 0x81 && p[15] == 0xEC && p[16] == 0xF8 && p[17] == 0x00 && p[18] == 0x00 && p[19] == 0x00 &&
            p[20] == 0x45 && p[21] == 0x33 && p[22] == 0xF6) {
            slot.initSkinJointsFn = reinterpret_cast<FnInitSkinJoints>(p);
            break;
        }
    }
    for (std::size_t i = 0; i + 16 <= textSize; ++i) {
        const std::uint8_t* p = textStart + i;
        if (p[0] == 0x49 && p[1] == 0x8D && p[2] == 0xB5 &&
            p[7] == 0x49 && p[8] == 0x03 && p[9] == 0xF6 &&
            p[10] == 0x41 && p[11] == 0xBA && p[12] == 0xFF && p[13] == 0x00 && p[14] == 0x00 && p[15] == 0x00) {
            std::uint32_t rva = 0;
            std::memcpy(&rva, p + 3, 4);
            slot.skinJointTable1 = reinterpret_cast<std::uint8_t*>(gameDll) + rva;
            break;
        }
    }
    for (std::size_t i = 0; i + 14 <= textSize; ++i) {
        const std::uint8_t* p = textStart + i;
        if (p[0] == 0x43 && p[1] == 0x80 && p[2] == 0xBC && p[3] == 0x28 &&
            p[8] == 0xFF && p[9] == 0x74 && p[10] == 0x42 && p[11] == 0x49 && p[12] == 0x8B && p[13] == 0xCB) {
            std::uint32_t rva = 0;
            std::memcpy(&rva, p + 4, 4);
            slot.skinJointTable2 = reinterpret_cast<std::uint8_t*>(gameDll) + rva;
            break;
        }
    }
    for (std::size_t i = 0; i + 16 <= textSize; ++i) {
        const std::uint8_t* p = textStart + i;
        if (p[0] == 0x44 && p[1] == 0x88 && p[2] == 0x8C && p[3] == 0x10 &&
            p[8] == 0x44 && p[9] == 0x88 && p[10] == 0x9C && p[11] == 0x10) {
            std::uint32_t rva3 = 0;
            std::memcpy(&rva3, p + 4, 4);
            slot.skinJointTable3 = reinterpret_cast<std::uint8_t*>(gameDll) + rva3;
            break;
        }
    }
    CMO_LOG_INFO("[TR45] SkinJoints in %s: initFn=%d tbl1=%d tbl2=%d tbl3=%d",
                 dllLabel, slot.initSkinJointsFn != nullptr,
                 slot.skinJointTable1 != nullptr, slot.skinJointTable2 != nullptr,
                 slot.skinJointTable3 != nullptr);

    // 5c. Waterfall animated texture pointers (optional, keeps waterfalls animated when g_object_textures is extended)
    for (std::size_t i = 0; i + 20 <= textSize; ++i) {
        const std::uint8_t* p = textStart + i;
        if (p[0] == 0x81 && p[1] == 0xE1 && p[2] == 0xFF && p[3] == 0x7F && p[4] == 0x00 && p[5] == 0x00 &&
            p[6] == 0x48 && p[7] == 0x6B && (p[8] == 0xC1 || p[8] == 0xD1) && p[9] == 0x16 &&
            p[10] == 0x49 && p[11] == 0x03 && (p[12] == 0xC0 || p[12] == 0xD0) &&
            p[13] == 0x48 && p[14] == 0x89 && (p[15] == 0x05 || p[15] == 0x15)) {
            slot.waterfallTexPtrs.push_back(ResolveRipTarget<Tr4ObjectTexture**>(p + 20, p + 16));
        }
    }
    CMO_LOG_INFO("[TR45] Found %zu waterfall texture pointers in %s", slot.waterfallTexPtrs.size(), dllLabel);

    // 6. Classic DrawLara per-frame hook sites: `lea rcx, [reg + 0x1840]; call rel32`
    // Pattern: [48|49] 8D [88..8F] 40 18 00 00 E8 [rel32]
    // All hits call the same Lara matrix/draw prep helper right before Classic DrawLara reads g_lara.mesh_ptrs[0..14].
    std::vector<std::uint8_t*> drawCallSites;
    std::uint8_t* drawTargetFn = nullptr;
    for (std::size_t i = 0; i + 12 <= textSize; ++i) {
        std::uint8_t* p = textStart + i;
        if ((p[0] == 0x48 || p[0] == 0x49) && p[1] == 0x8D &&
            (p[2] >= 0x88 && p[2] <= 0x8F) &&
            p[3] == 0x40 && p[4] == 0x18 && p[5] == 0x00 && p[6] == 0x00 &&
            p[7] == 0xE8) {
            std::int32_t disp = 0;
            std::memcpy(&disp, p + 8, 4);
            std::uint8_t* tgt = p + 12 + disp;
            if (drawTargetFn == nullptr) {
                drawTargetFn = tgt;
            }
            if (tgt == drawTargetFn) {
                drawCallSites.push_back(p + 7);
            }
        }
    }

    const bool allFound =
        slot.contextPtr != nullptr &&
        slot.texPagePtrs != nullptr &&
        slot.numTexPagesPtr != nullptr &&
        slot.objectTexturesPtr != nullptr &&
        slot.meshesPtrPtr != nullptr &&
        slot.meshBasePtr != nullptr &&
        slot.meshPtrsPtrPtr != nullptr &&
        slot.laraMeshPtrs != nullptr &&
        slot.objectsBase != nullptr &&
        drawTargetFn != nullptr &&
        !drawCallSites.empty();

    if (!allFound) {
        CMO_LOG_ERROR("[TR45] AOB scan incomplete in %s (ctx=%d tp=%d ntp=%d ot=%d meshes=%d mb=%d mp=%d lmp=%d obj=%d draw=%zu)",
                      dllLabel,
                      slot.contextPtr != nullptr, slot.texPagePtrs != nullptr, slot.numTexPagesPtr != nullptr,
                      slot.objectTexturesPtr != nullptr, slot.meshesPtrPtr != nullptr, slot.meshBasePtr != nullptr,
                      slot.meshPtrsPtrPtr != nullptr, slot.laraMeshPtrs != nullptr, slot.objectsBase != nullptr,
                      drawCallSites.size());
        return;
    }

    if (adjustCallSite != nullptr) {
        std::int32_t disp = 0;
        std::memcpy(&disp, adjustCallSite + 1, 4);
        slot.origAdjustUVs = reinterpret_cast<FnAdjustObjectTextureUVs>(adjustCallSite + 5 + disp);
        if (PatchCallRel32(adjustCallSite, reinterpret_cast<void*>(kAdjustWrappers[slotIdx]))) {
            CMO_LOG_INFO("[TR45] Hooked AdjustObjectTextureUVs call in %s", dllLabel);
        } else {
            CMO_LOG_ERROR("[TR45] Failed to hook AdjustObjectTextureUVs call in %s", dllLabel);
        }
    }

    // 7. Selective Outfit menu & Photo Mode un-greying in Classic mode:
    //    Build a 24-bit bitmask of outfits that actually have a Classic donor available
    //    (including TR1-3 cross-game outfits if present and any custom ClassicOutfits\ files).
    //    Supported outfits render WHITE; unsupported Remastered-only outfits stay GREY.
    if (opts.enableOutfitMenuInClassic && textSize >= 64) {
        std::uint32_t supportedMask = 0;
        int supportedCount = 0;
        for (std::int32_t oid = 0; oid < 24; ++oid) {
            const char* name = MapTr45OutfitId(oid);
            if (name == nullptr) continue;
            tr::OutfitResolution probe;
            if (tr::ResolveOutfitDonorAnyGame(
                    opts.gameDir, opts.customAssetsDir, opts.autoExtractFromGameFiles,
                    slot.targetGame, name, probe, opts.tr123GameDir)) {
                supportedMask |= (1u << static_cast<std::uint32_t>(oid));
                ++supportedCount;
            }
        }
        CMO_LOG_INFO("[TR45] Classic supported outfit bitmask in %s: 0x%06X (%d/24)",
                     dllLabel, supportedMask, supportedCount);

        // 7a. Photo Mode Outfit row value color (in-place 17-byte patch, no stub needed):
        //     AOB: F6 80 E4 09 00 00 01 74 15 33 C0 48 6B C9 78
        //     Classic branch at +0x1E (17 bytes): 33 C0 8B D0 48 8B 05 <disp32> 3B 48 34 0F 95 C2
        for (std::size_t i = 0; i + 0x30 <= textSize; ++i) {
            std::uint8_t* p = textStart + i;
            if (p[0] == 0xF6 && p[1] == 0x80 && p[2] == 0xE4 && p[3] == 0x09 &&
                p[4] == 0x00 && p[5] == 0x00 && p[6] == 0x01 && p[7] == 0x74 && p[8] == 0x15 &&
                p[9] == 0x33 && p[10] == 0xC0 && p[11] == 0x48 && p[12] == 0x6B &&
                p[13] == 0xC9 && p[14] == 0x78 &&
                p[0x1E] == 0x33 && p[0x1F] == 0xC0 && p[0x20] == 0x8B && p[0x21] == 0xD0 &&
                p[0x22] == 0x48 && p[0x23] == 0x8B && p[0x24] == 0x05 &&
                p[0x29] == 0x3B && p[0x2A] == 0x48 && p[0x2B] == 0x34 &&
                p[0x2C] == 0x0F && p[0x2D] == 0x95 && p[0x2E] == 0xC2) {
                std::uint8_t pmPatch[17] = {
                    0x31, 0xD2,                   // xor edx, edx
                    0xB8, 0, 0, 0, 0,             // mov eax, supportedMask
                    0x0F, 0xA3, 0xC8,             // bt  eax, ecx
                    0x0F, 0x93, 0xC2,             // setnc dl (dl=0 WHITE if supported, dl=1 GREY if unsupported)
                    0x90, 0x90, 0x90, 0x90        // nop x4
                };
                std::memcpy(pmPatch + 3, &supportedMask, 4);
                if (PatchBytes(p + 0x1E, pmPatch, sizeof(pmPatch))) {
                    CMO_LOG_INFO("[TR45] Selectively un-greyed Photo Mode Outfit row in %s", dllLabel);
                }
                break;
            }
        }

        // 7b. Pause / Options Menu Outfit row color:
        //     AOB: B8 0A 00 00 00 0F 43 CD F6 83 E4 09 00 00 01 44 0F B6 C1 44 0F 44 C0
        for (std::size_t i = 0x50; i + 24 <= textSize; ++i) {
            std::uint8_t* p = textStart + i;
            if (p[0] == 0xB8 && p[1] == 0x0A && p[2] == 0x00 && p[3] == 0x00 && p[4] == 0x00 &&
                p[5] == 0x0F && p[6] == 0x43 && p[7] == 0xCD &&
                p[8] == 0xF6 && p[9] == 0x83 && p[10] == 0xE4 && p[11] == 0x09 &&
                p[12] == 0x00 && p[13] == 0x00 && p[14] == 0x01 &&
                p[15] == 0x44 && p[16] == 0x0F && p[17] == 0xB6 && p[18] == 0xC1 &&
                p[19] == 0x44 && p[20] == 0x0F && p[21] == 0x44 && p[22] == 0xC0) {
                // Locate `movsxd rax, dword ptr [g_menu_outfit_id]` (48 63 05 <disp32>) just above
                std::uintptr_t selOutfitAddr = 0;
                for (std::size_t back = 7; back <= 0x60 && back <= i; ++back) {
                    const std::uint8_t* q = p - back;
                    if (q[0] == 0x48 && q[1] == 0x63 && q[2] == 0x05) {
                        std::int32_t d = 0;
                        std::memcpy(&d, q + 3, 4);
                        selOutfitAddr = reinterpret_cast<std::uintptr_t>(q + 7) + static_cast<std::intptr_t>(d);
                        break;
                    }
                }
                if (selOutfitAddr != 0) {
                    std::uint8_t* testSite = p + 8; // 7-byte `test byte ptr [rbx+9E4h], 1`
                    std::uint8_t menuStub[41] = {
                        0xF6, 0x83, 0xE4, 0x09, 0x00, 0x00, 0x01, // [00] test byte ptr [rbx+9E4h], 1
                        0x75, 0x1C,                               // [07] jne  +0x1C -> [37] ret (ZF=0 WHITE)
                        0x50,                                     // [09] push rax
                        0x52,                                     // [10] push rdx
                        0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,       // [11] mov  rax, selOutfitAddr
                        0x8B, 0x00,                               // [21] mov  eax, [rax]
                        0xBA, 0, 0, 0, 0,                         // [23] mov  edx, supportedMask
                        0x0F, 0xA3, 0xC2,                         // [28] bt   edx, eax
                        0x5A,                                     // [31] pop  rdx
                        0x58,                                     // [32] pop  rax
                        0x72, 0x03,                               // [33] jc   +3 -> [38]
                        0x39, 0xE4,                               // [35] cmp  esp, esp (ZF=1 GREY)
                        0xC3,                                     // [37] ret
                        0x85, 0xE4,                               // [38] test esp, esp (ZF=0 WHITE)
                        0xC3                                      // [40] ret
                    };
                    std::memcpy(menuStub + 13, &selOutfitAddr, sizeof(selOutfitAddr));
                    std::memcpy(menuStub + 24, &supportedMask, sizeof(supportedMask));
                    if (std::uint8_t* stub = AllocCodeStubNear(reinterpret_cast<std::uintptr_t>(testSite), menuStub, sizeof(menuStub))) {
                        const std::intptr_t disp =
                            reinterpret_cast<std::intptr_t>(stub) - reinterpret_cast<std::intptr_t>(testSite + 5);
                        if (disp >= INT32_MIN && disp <= INT32_MAX) {
                            std::uint8_t patch[7] = {0xE8, 0, 0, 0, 0, 0x90, 0x90};
                            const auto r32 = static_cast<std::int32_t>(disp);
                            std::memcpy(patch + 1, &r32, 4);
                            if (PatchBytes(testSite, patch, sizeof(patch))) {
                                CMO_LOG_INFO("[TR45] Selectively un-greyed Pause Menu Outfit row in %s", dllLabel);
                            }
                        }
                    }
                }
                break;
            }
        }
    }

    // 8. Dynamic Young Lara 2-pigtail vs Adult 1-braid switching in Classic mode (regardless of source level):
    //    Both tomb4.dll and tomb5.dll already have dynamic outfit-based hair logic (`outfit->group == 2`)
    //    for Remastered mode, right next to a 2-byte `je` that falls back to the source level's young-Lara
    //    flag in Classic mode. NOPing those 2-byte `je` instructions makes Classic mode use the exact same
    //    outfit-driven 2-pigtail / 1-braid physics and rendering without touching gameplay/collision flags!
    {
        const std::uint8_t nop2[2] = {0x90, 0x90};
        int hairPatched = 0;
        for (std::size_t i = 2; i + 12 <= textSize; ++i) {
            std::uint8_t* p = textStart + i;
            // Pattern A: `74 <rel8>` immediately followed by `mov reg, [reg+0x4F8]; cmp dword ptr [reg], 2`
            if (p[-2] == 0x74 &&
                (p[0] == 0x48 || p[0] == 0x49) && p[1] == 0x8B && (p[2] >= 0x80 && p[2] <= 0x87) &&
                p[3] == 0xF8 && p[4] == 0x04 && p[5] == 0x00 && p[6] == 0x00 &&
                p[7] == 0x83 && (p[8] >= 0x38 && p[8] <= 0x3F) && p[9] == 0x02) {
                if (PatchBytes(p - 2, nop2, sizeof(nop2))) {
                    ++hairPatched;
                }
            }
            // Pattern B: `mov [reg+0x4F8], reg; je +7; cmp dword ptr [reg], 2` (Pause Menu / Photo Mode outfit change)
            else if (p[0] == 0x48 && p[1] == 0x89 && (p[2] >= 0x80 && p[2] <= 0x9F) &&
                     p[3] == 0xF8 && p[4] == 0x04 && p[5] == 0x00 && p[6] == 0x00 &&
                     p[7] == 0x74 && p[8] == 0x07 &&
                     p[9] == 0x83 && (p[10] >= 0x38 && p[10] <= 0x3F) && p[11] == 0x02) {
                if (PatchBytes(p + 7, nop2, sizeof(nop2))) {
                    ++hairPatched;
                }
            }
            // Pattern C: `test byte ptr [rcx+9E4h], 1; je +0x4E; test ebx, ebx; jne +0x30; mov rcx, [rcx+4F8h]; cmp dword [rcx], 2`
            else if (i >= 11 &&
                     p[-11] == 0xF6 && p[-10] == 0x81 && p[-9] == 0xE4 && p[-8] == 0x09 &&
                     p[-7] == 0x00 && p[-6] == 0x00 && p[-5] == 0x01 &&
                     p[-4] == 0x74 && p[-3] == 0x4E && p[-2] == 0x85 && p[-1] == 0xDB &&
                     p[0] == 0x75 && p[1] == 0x30 &&
                     p[2] == 0x48 && p[3] == 0x8B && p[4] == 0x89 &&
                     p[5] == 0xF8 && p[6] == 0x04 && p[7] == 0x00 && p[8] == 0x00 &&
                     p[9] == 0x83 && p[10] == 0x39 && p[11] == 0x02) {
                if (PatchBytes(p - 4, nop2, sizeof(nop2))) {
                    ++hairPatched;
                }
            }
        }
        CMO_LOG_INFO("[TR45] Enabled outfit-driven Classic braid count in %s (%d sites patched)",
                     dllLabel, hairPatched);
    }

    slot.origDrawLaraHookTarget = reinterpret_cast<FnDrawLaraHookTarget>(drawTargetFn);
    int callCount = 0;
    for (std::uint8_t* callSite : drawCallSites) {
        if (PatchCallRel32(callSite, reinterpret_cast<void*>(kDrawWrappers[slotIdx]))) {
            ++callCount;
        }
    }

    if (callCount == 0) {
        CMO_LOG_ERROR("[TR45] Failed to hook any Classic DrawLara call sites in %s", dllLabel);
        return;
    }

    slot.active = true;
    CMO_LOG_INFO("[TR45] Attached dynamic Classic outfit loader to %s (%d Classic DrawLara call sites hooked)", dllLabel, callCount);
}

void NotifyClassicDynamicTr45LevelLoaded() {
    g_tr45LevelGen.fetch_add(1, std::memory_order_release);
}

} // namespace cmo::runtime
