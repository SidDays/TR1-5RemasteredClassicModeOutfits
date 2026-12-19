#include "tr/outfit_splicer.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace cmo::tr {

namespace {

constexpr std::uint32_t kMaxTextilesSafe = 30;
constexpr std::uint32_t kMaxObjectTexturesSafe = 4000;
constexpr std::uint32_t kMaxMeshPointersSafe = 1500;

std::array<std::uint8_t, 256> BuildPaletteRemapLut(
    const std::vector<std::uint8_t>& donorPal,
    const std::vector<std::uint8_t>& targetPal) {
    std::array<std::uint8_t, 256> lut{};
    for (std::size_t i = 0; i < 256; ++i) {
        lut[i] = static_cast<std::uint8_t>(i);
    }
    if (donorPal.size() != 768 || targetPal.size() != 768) {
        return lut;
    }

    lut[0] = 0; // Transparent index in TR1
    for (std::size_t i = 1; i < 256; ++i) {
        const int dr = donorPal[i * 3 + 0];
        const int dg = donorPal[i * 3 + 1];
        const int db = donorPal[i * 3 + 2];

        int bestDist = 0x7FFFFFFF;
        std::uint8_t bestIdx = 1;
        for (std::size_t j = 1; j < 256; ++j) {
            const int tr = targetPal[j * 3 + 0];
            const int tg = targetPal[j * 3 + 1];
            const int tb = targetPal[j * 3 + 2];
            const int dist = (dr - tr) * (dr - tr) + (dg - tg) * (dg - tg) + (db - tb) * (db - tb);
            if (dist < bestDist) {
                bestDist = dist;
                bestIdx = static_cast<std::uint8_t>(j);
                if (dist == 0) break;
            }
        }
        lut[i] = bestIdx;
    }
    return lut;
}

std::array<std::uint8_t, 256> BuildPalette16RemapLut(
    const std::vector<std::uint8_t>& donorPreTex,
    const std::vector<std::uint8_t>& targetPreTex) {
    std::array<std::uint8_t, 256> lut{};
    for (std::size_t i = 0; i < 256; ++i) {
        lut[i] = static_cast<std::uint8_t>(i);
    }
    // preTextilesBlock = 768-byte 8-bit palette + 1024-byte 16-bit palette (256 x RGBA)
    if (donorPreTex.size() < 768 + 1024 || targetPreTex.size() < 768 + 1024) {
        return lut;
    }
    const std::uint8_t* dp = donorPreTex.data() + 768;
    const std::uint8_t* tp = targetPreTex.data() + 768;
    lut[0] = 0;
    for (std::size_t i = 1; i < 256; ++i) {
        const int dr = dp[i * 4 + 0];
        const int dg = dp[i * 4 + 1];
        const int db = dp[i * 4 + 2];
        int bestDist = 0x7FFFFFFF;
        std::uint8_t bestIdx = 1;
        for (std::size_t j = 1; j < 256; ++j) {
            const int tr = tp[j * 4 + 0];
            const int tg = tp[j * 4 + 1];
            const int tb = tp[j * 4 + 2];
            const int dist = (dr - tr) * (dr - tr) + (dg - tg) * (dg - tg) + (db - tb) * (db - tb);
            if (dist < bestDist) {
                bestDist = dist;
                bestIdx = static_cast<std::uint8_t>(j);
                if (dist == 0) break;
            }
        }
        lut[i] = bestIdx;
    }
    return lut;
}

// Shelf-based 256x256 texture atlas packer that copies only the UV sub-rectangles
// referenced by donor outfit meshes into minimal fresh textile pages.
class AtlasPacker {
public:
    AtlasPacker(GameVersion ver, std::uint32_t baseTileIndex)
        : ver_(ver), baseTileIndex_(baseTileIndex) {}

    struct PackedRect {
        std::uint16_t dstTile = 0;
        std::uint8_t dstX = 0;
        std::uint8_t dstY = 0;
    };

    bool PackObjectTexture(
        const LevelFile& donor,
        const ObjectTexture& donorOt,
        const std::array<std::uint8_t, 256>& tr1PalLut,
        bool remapTr1Pal,
        std::uint32_t donorTag,
        ObjectTexture& outOt) {
        const std::uint16_t srcTile = donorOt.tileAndFlag & 0x7FFFu;
        const std::uint16_t tileFlags = donorOt.tileAndFlag & 0x8000u;
        if (srcTile >= donor.numTextiles) {
            return false;
        }

        // Compute bounding box of active UV vertices.
        int minX = 255, maxX = 0, minY = 255, maxY = 0;
        bool active[4] = {false, false, false, false};
        for (int v = 0; v < 4; ++v) {
            const std::uint8_t xc = donorOt.vertices[v * 4 + 0];
            const std::uint8_t xp = donorOt.vertices[v * 4 + 1];
            const std::uint8_t yc = donorOt.vertices[v * 4 + 2];
            const std::uint8_t yp = donorOt.vertices[v * 4 + 3];
            if (v < 3 || (xc | xp | yc | yp) != 0) {
                active[v] = true;
                minX = (std::min)(minX, static_cast<int>(xp));
                maxX = (std::max)(maxX, static_cast<int>(xp));
                minY = (std::min)(minY, static_cast<int>(yp));
                maxY = (std::max)(maxY, static_cast<int>(yp));
            }
        }
        if (maxX < minX || maxY < minY) {
            return false;
        }

        const int w = maxX - minX + 1;
        const int h = maxY - minY + 1;
        // Add 1-pixel edge-clamped padding when possible to eliminate UV bleed on linear filtering.
        const int pad = (w <= 254 && h <= 254) ? 1 : 0;
        const int allocW = w + pad * 2;
        const int allocH = h + pad * 2;

        // Deduplicate identical (donorTag, srcTile, minX, minY, w, h) regions.
        const std::uint64_t key =
            (static_cast<std::uint64_t>(donorTag) << 48) |
            (static_cast<std::uint64_t>(srcTile) << 32) |
            (static_cast<std::uint64_t>(minX) << 24) |
            (static_cast<std::uint64_t>(minY) << 16) |
            (static_cast<std::uint64_t>(w - 1) << 8) |
            static_cast<std::uint64_t>(h - 1);

        PackedRect placed{};
        auto it = rectCache_.find(key);
        if (it != rectCache_.end()) {
            placed = it->second;
        } else {
            if (!AllocateRect(allocW, allocH, placed)) {
                return false;
            }
            CopyPixelsWithPad(donor, srcTile, minX, minY, w, h, pad, placed, tr1PalLut, remapTr1Pal);
            placed.dstX = static_cast<std::uint8_t>(placed.dstX + pad);
            placed.dstY = static_cast<std::uint8_t>(placed.dstY + pad);
            rectCache_[key] = placed;
        }

        outOt = donorOt;
        outOt.tileAndFlag = static_cast<std::uint16_t>(tileFlags | (placed.dstTile & 0x7FFFu));
        for (int v = 0; v < 4; ++v) {
            if (active[v]) {
                outOt.vertices[v * 4 + 1] =
                    static_cast<std::uint8_t>(static_cast<int>(donorOt.vertices[v * 4 + 1]) - minX + placed.dstX);
                outOt.vertices[v * 4 + 3] =
                    static_cast<std::uint8_t>(static_cast<int>(donorOt.vertices[v * 4 + 3]) - minY + placed.dstY);
            }
        }
        return true;
    }

    std::uint32_t NumPages() const { return static_cast<std::uint32_t>(pages8_.size()); }

    void CommitToLevel(LevelFile& target) const {
        for (std::size_t i = 0; i < pages8_.size(); ++i) {
            target.textiles8.insert(target.textiles8.end(), pages8_[i].begin(), pages8_[i].end());
            if (ver_ == GameVersion::TR2 || ver_ == GameVersion::TR3) {
                target.textiles16.insert(target.textiles16.end(), pages16_[i].begin(), pages16_[i].end());
            }
        }
        target.numTextiles += static_cast<std::uint32_t>(pages8_.size());
    }

private:
    struct Shelf {
        int y = 0;
        int height = 0;
        int nextX = 0;
    };

    struct PageState {
        std::vector<Shelf> shelves;
        int nextY = 0;
    };

    bool AllocateRect(int w, int h, PackedRect& out) {
        if (w <= 0 || h <= 0 || w > 256 || h > 256) {
            return false;
        }

        // Try existing pages first (best-fit shelf).
        for (std::size_t p = 0; p < pageStates_.size(); ++p) {
            auto& ps = pageStates_[p];
            for (auto& s : ps.shelves) {
                if (h <= s.height && s.nextX + w <= 256) {
                    out.dstTile = static_cast<std::uint16_t>(baseTileIndex_ + p);
                    out.dstX = static_cast<std::uint8_t>(s.nextX);
                    out.dstY = static_cast<std::uint8_t>(s.y);
                    s.nextX += w;
                    return true;
                }
            }
            if (ps.nextY + h <= 256) {
                Shelf s{ps.nextY, h, w};
                ps.nextY += h;
                ps.shelves.push_back(s);
                out.dstTile = static_cast<std::uint16_t>(baseTileIndex_ + p);
                out.dstX = 0;
                out.dstY = static_cast<std::uint8_t>(s.y);
                return true;
            }
        }

        // Allocate a new 256x256 page.
        if (baseTileIndex_ + pages8_.size() >= kMaxTextilesSafe) {
            return false;
        }
        pages8_.emplace_back(std::size_t{65536}, std::uint8_t{0});
        if (ver_ == GameVersion::TR2 || ver_ == GameVersion::TR3) {
            pages16_.emplace_back(std::size_t{131072}, std::uint8_t{0});
        }
        PageState ps;
        ps.shelves.push_back(Shelf{0, h, w});
        ps.nextY = h;
        pageStates_.push_back(std::move(ps));

        out.dstTile = static_cast<std::uint16_t>(baseTileIndex_ + pages8_.size() - 1);
        out.dstX = 0;
        out.dstY = 0;
        return true;
    }

    void CopyPixelsWithPad(
        const LevelFile& donor,
        std::uint16_t srcTile,
        int minX,
        int minY,
        int w,
        int h,
        int pad,
        const PackedRect& placed,
        const std::array<std::uint8_t, 256>& tr1PalLut,
        bool remapTr1Pal) {
        const std::size_t localPage = placed.dstTile - baseTileIndex_;
        auto& dst8 = pages8_[localPage];
        const std::size_t srcBase8 = static_cast<std::size_t>(srcTile) * 65536;
        const int totalW = w + pad * 2;
        const int totalH = h + pad * 2;

        for (int row = 0; row < totalH; ++row) {
            const int clampedRow = (std::max)(0, (std::min)(h - 1, row - pad));
            const int sy = minY + clampedRow;
            const int dy = placed.dstY + row;
            for (int col = 0; col < totalW; ++col) {
                const int clampedCol = (std::max)(0, (std::min)(w - 1, col - pad));
                const int sx = minX + clampedCol;
                const int dx = placed.dstX + col;
                const std::uint8_t px = donor.textiles8[srcBase8 + static_cast<std::size_t>(sy) * 256 + sx];
                dst8[static_cast<std::size_t>(dy) * 256 + dx] = remapTr1Pal ? tr1PalLut[px] : px;
            }
        }

        if (ver_ == GameVersion::TR2 || ver_ == GameVersion::TR3) {
            auto& dst16 = pages16_[localPage];
            const std::size_t srcBase16 = static_cast<std::size_t>(srcTile) * 131072;
            for (int row = 0; row < totalH; ++row) {
                const int clampedRow = (std::max)(0, (std::min)(h - 1, row - pad));
                const int sy = minY + clampedRow;
                const int dy = placed.dstY + row;
                for (int col = 0; col < totalW; ++col) {
                    const int clampedCol = (std::max)(0, (std::min)(w - 1, col - pad));
                    const int sx = minX + clampedCol;
                    const int dx = placed.dstX + col;
                    const std::size_t srcOff = srcBase16 + (static_cast<std::size_t>(sy) * 256 + sx) * 2;
                    const std::size_t dstOff = (static_cast<std::size_t>(dy) * 256 + dx) * 2;
                    dst16[dstOff + 0] = donor.textiles16[srcOff + 0];
                    dst16[dstOff + 1] = donor.textiles16[srcOff + 1];
                }
            }
        }
    }

    GameVersion ver_;
    std::uint32_t baseTileIndex_;
    std::vector<std::vector<std::uint8_t>> pages8_;
    std::vector<std::vector<std::uint8_t>> pages16_;
    std::vector<PageState> pageStates_;
    std::unordered_map<std::uint64_t, PackedRect> rectCache_;
};

bool RemapMeshWithAtlas(
    std::vector<std::uint8_t>& meshBytes,
    GameVersion ver,
    const std::array<std::uint8_t, 256>& pal8Lut,
    const std::array<std::uint8_t, 256>& pal16Lut,
    bool remapTr1Palette,
    const LevelFile& donor,
    std::uint32_t donorTag,
    AtlasPacker& packer,
    std::unordered_map<std::uint16_t, std::uint16_t>& donorObjTexMap,
    std::vector<ObjectTexture>& newObjTexOrdered,
    std::uint32_t baseObjTexCount) {
    const std::size_t total = meshBytes.size();
    std::size_t off = 0;

    auto readI16 = [&](std::int16_t& v) -> bool {
        if (off + 2 > total) return false;
        std::memcpy(&v, meshBytes.data() + off, 2);
        off += 2;
        return true;
    };

    if (off + 10 > total) return false;
    off += 10;

    std::int16_t numVerts = 0;
    if (!readI16(numVerts) || numVerts < 0) return false;
    off += static_cast<std::size_t>(numVerts) * 6;
    if (off > total) return false;

    std::int16_t numNormals = 0;
    if (!readI16(numNormals)) return false;
    off += (numNormals > 0) ? static_cast<std::size_t>(numNormals) * 6
                            : static_cast<std::size_t>(-numNormals) * 2;
    if (off > total) return false;

    auto remapObjTexIndex = [&](std::uint16_t& rawTexField) -> bool {
        const std::uint16_t flagsMask = (ver == GameVersion::TR3) ? 0x8000u : 0x0000u;
        const std::uint16_t flags = rawTexField & flagsMask;
        const std::uint16_t oldIdx = rawTexField & static_cast<std::uint16_t>(~flagsMask);

        if (oldIdx >= donor.objectTextures.size()) {
            return false;
        }

        auto it = donorObjTexMap.find(oldIdx);
        if (it == donorObjTexMap.end()) {
            ObjectTexture packedOt{};
            if (!packer.PackObjectTexture(donor, donor.objectTextures[oldIdx], pal8Lut, remapTr1Palette, donorTag, packedOt)) {
                return false;
            }
            const auto newIdx = static_cast<std::uint16_t>(baseObjTexCount + newObjTexOrdered.size());
            if (baseObjTexCount + newObjTexOrdered.size() >= kMaxObjectTexturesSafe) {
                return false;
            }
            donorObjTexMap[oldIdx] = newIdx;
            newObjTexOrdered.push_back(packedOt);
            rawTexField = static_cast<std::uint16_t>(flags | newIdx);
        } else {
            rawTexField = static_cast<std::uint16_t>(flags | it->second);
        }
        return true;
    };

    // TexturedQuads
    std::int16_t numTexQuads = 0;
    if (!readI16(numTexQuads) || numTexQuads < 0) return false;
    for (int i = 0; i < numTexQuads; ++i) {
        if (off + 10 > total) return false;
        std::uint16_t tex = 0;
        std::memcpy(&tex, meshBytes.data() + off + 8, 2);
        if (!remapObjTexIndex(tex)) return false;
        std::memcpy(meshBytes.data() + off + 8, &tex, 2);
        off += 10;
    }

    // TexturedTriangles
    std::int16_t numTexTris = 0;
    if (!readI16(numTexTris) || numTexTris < 0) return false;
    for (int i = 0; i < numTexTris; ++i) {
        if (off + 8 > total) return false;
        std::uint16_t tex = 0;
        std::memcpy(&tex, meshBytes.data() + off + 6, 2);
        if (!remapObjTexIndex(tex)) return false;
        std::memcpy(meshBytes.data() + off + 6, &tex, 2);
        off += 8;
    }

    // ColouredQuads: remap 8-bit palette index (low byte) and TR2/TR3 16-bit palette index (high byte)
    std::int16_t numColQuads = 0;
    if (!readI16(numColQuads) || numColQuads < 0) return false;
    for (int i = 0; i < numColQuads; ++i) {
        if (off + 10 > total) return false;
        std::uint16_t col = 0;
        std::memcpy(&col, meshBytes.data() + off + 8, 2);
        const std::uint8_t p8 = pal8Lut[col & 0xFFu];
        const std::uint8_t p16 = (ver == GameVersion::TR2 || ver == GameVersion::TR3)
                                     ? pal16Lut[(col >> 8) & 0xFFu]
                                     : static_cast<std::uint8_t>((col >> 8) & 0xFFu);
        col = static_cast<std::uint16_t>((static_cast<std::uint16_t>(p16) << 8) | p8);
        std::memcpy(meshBytes.data() + off + 8, &col, 2);
        off += 10;
    }

    // ColouredTriangles: remap 8-bit palette index (low byte) and TR2/TR3 16-bit palette index (high byte)
    std::int16_t numColTris = 0;
    if (!readI16(numColTris) || numColTris < 0) return false;
    for (int i = 0; i < numColTris; ++i) {
        if (off + 8 > total) return false;
        std::uint16_t col = 0;
        std::memcpy(&col, meshBytes.data() + off + 6, 2);
        const std::uint8_t p8 = pal8Lut[col & 0xFFu];
        const std::uint8_t p16 = (ver == GameVersion::TR2 || ver == GameVersion::TR3)
                                     ? pal16Lut[(col >> 8) & 0xFFu]
                                     : static_cast<std::uint8_t>((col >> 8) & 0xFFu);
        col = static_cast<std::uint16_t>((static_cast<std::uint16_t>(p16) << 8) | p8);
        std::memcpy(meshBytes.data() + off + 6, &col, 2);
        off += 8;
    }

    return true;
}

} // namespace

std::vector<std::uint32_t> GetLaraMoveableIds(GameVersion ver) {
    switch (ver) {
        case GameVersion::TR1:
            return {0, 1, 2, 3, 4, 5};
        case GameVersion::TR2:
            return {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 12};
        case GameVersion::TR3:
            // In TR3, LARA_SKIN (315) + LARA_HAIR (2) keeps all 6 outfits (~1100 objTex total)
            // comfortably under TR3's 4096 ObjectTexture limit on every level (including ANTARC & JUNGLE).
            return {315, 2};
        default:
            return {};
    }
}

bool PreloadOutfitsIntoLevel(
    const std::vector<std::pair<std::string, const LevelFile*>>& donors,
    const std::string& activeOutfitId,
    LevelFile& target,
    PreloadManifest& outManifest,
    SpliceStats& outStats,
    std::string& outError) {
    outManifest = PreloadManifest{};
    outStats = SpliceStats{};

    if (target.version == GameVersion::Unknown) {
        outError = "Unknown target level version";
        return false;
    }

    outManifest.version = target.version;
    const auto slotIds = GetLaraMoveableIds(target.version);
    const bool remapTr1Pal = (target.version == GameVersion::TR1);

    // Record the level's original ("default") outfit slots first.
    PreloadedOutfit defaultOutfit;
    defaultOutfit.outfitId = "default";
    for (std::uint32_t objId : slotIds) {
        if (const Moveable* m = FindMoveable(target, objId); m != nullptr) {
            defaultOutfit.slotStartingMesh[objId] = m->startingMesh;
        }
    }
    outManifest.outfits["default"] = std::move(defaultOutfit);

    AtlasPacker packer(target.version, target.numTextiles);
    std::vector<ObjectTexture> newObjTexOrdered;
    std::vector<std::uint16_t> appendedMeshWords;
    std::vector<std::uint32_t> appendedMeshPtrs;

    const std::size_t baseMeshWords = target.meshData.size();
    if ((baseMeshWords & 1u) != 0) {
        appendedMeshWords.push_back(0);
    }

    std::uint32_t donorTag = 1;
    for (const auto& [outfitId, donorPtr] : donors) {
        if (donorPtr == nullptr || donorPtr->version != target.version) {
            continue;
        }
        const LevelFile& donor = *donorPtr;
        std::vector<std::uint8_t> donorPal8, targetPal8;
        if (remapTr1Pal) {
            donorPal8 = donor.tr1Palette;
            targetPal8 = target.tr1Palette;
        } else if (donor.preTextilesBlock.size() >= 768 && target.preTextilesBlock.size() >= 768) {
            donorPal8.assign(donor.preTextilesBlock.begin(), donor.preTextilesBlock.begin() + 768);
            targetPal8.assign(target.preTextilesBlock.begin(), target.preTextilesBlock.begin() + 768);
        }
        const auto pal8Lut = BuildPaletteRemapLut(donorPal8, targetPal8);
        const auto pal16Lut = BuildPalette16RemapLut(donor.preTextilesBlock, target.preTextilesBlock);
        std::unordered_map<std::uint16_t, std::uint16_t> donorObjTexMap;

        PreloadedOutfit entry;
        entry.outfitId = outfitId;

        const auto* donorMeshRaw = reinterpret_cast<const std::uint8_t*>(donor.meshData.data());
        const std::size_t donorMeshTotalBytes = donor.meshData.size() * 2;
        bool donorOk = true;

        // Snapshot counts so a failed donor rolls back cleanly without aborting other outfits.
        const std::size_t snapMeshWords = appendedMeshWords.size();
        const std::size_t snapMeshPtrs = appendedMeshPtrs.size();
        const std::size_t snapObjTex = newObjTexOrdered.size();

        for (std::uint32_t objId : slotIds) {
            // In TR1 GYM.PHD, weapon slots (1..5) contain leftover Classic meshes, not Gym meshes.
            // Skip weapon slots for tr1_gym so the Gym body outfit isn't mixed with Classic holsters/torso.
            if (outfitId == "tr1_gym" && objId != 0) {
                continue;
            }
            const Moveable* donorMov = FindMoveable(donor, objId);
            const Moveable* targetMov = FindMoveable(target, objId);
            if (donorMov == nullptr || targetMov == nullptr) {
                continue;
            }
            if (donorMov->numMeshes == 0 || donorMov->numMeshes != targetMov->numMeshes) {
                continue;
            }
            if (target.meshPointers.size() + appendedMeshPtrs.size() + donorMov->numMeshes > kMaxMeshPointersSafe) {
                donorOk = false;
                break;
            }

            const auto newStartMeshIdx = static_cast<std::uint16_t>(target.meshPointers.size() + appendedMeshPtrs.size());

            for (std::uint16_t m = 0; m < donorMov->numMeshes; ++m) {
                const std::uint32_t donorPtrIdx = donorMov->startingMesh + m;
                if (donorPtrIdx >= donor.meshPointers.size()) {
                    donorOk = false;
                    break;
                }
                const std::uint32_t donorByteOff = donor.meshPointers[donorPtrIdx];
                std::uint32_t meshByteSize = 0;
                if (!GetMeshByteSize(donor, donorByteOff, meshByteSize) ||
                    donorByteOff + meshByteSize > donorMeshTotalBytes) {
                    donorOk = false;
                    break;
                }

                std::vector<std::uint8_t> meshBuf(
                    donorMeshRaw + donorByteOff,
                    donorMeshRaw + donorByteOff + meshByteSize);

                if (!RemapMeshWithAtlas(
                        meshBuf, target.version, pal8Lut, pal16Lut, remapTr1Pal,
                        donor, donorTag, packer, donorObjTexMap, newObjTexOrdered,
                        static_cast<std::uint32_t>(target.objectTextures.size()))) {
                    donorOk = false;
                    break;
                }

                while ((meshBuf.size() & 3u) != 0) {
                    meshBuf.push_back(0);
                }

                const auto newByteOff = static_cast<std::uint32_t>((baseMeshWords + appendedMeshWords.size()) * 2);
                appendedMeshPtrs.push_back(newByteOff);

                const std::size_t wordCount = meshBuf.size() / 2;
                const std::size_t oldSize = appendedMeshWords.size();
                appendedMeshWords.resize(oldSize + wordCount);
                std::memcpy(appendedMeshWords.data() + oldSize, meshBuf.data(), meshBuf.size());
                outStats.meshesCopied += 1;
            }

            if (!donorOk) {
                break;
            }
            entry.slotStartingMesh[objId] = newStartMeshIdx;
            outStats.moveablesReplaced += 1;
        }

        if (donorOk && !entry.slotStartingMesh.empty()) {
            outManifest.outfits[outfitId] = std::move(entry);
        } else {
            appendedMeshWords.resize(snapMeshWords);
            appendedMeshPtrs.resize(snapMeshPtrs);
            newObjTexOrdered.resize(snapObjTex);
        }

        ++donorTag;
    }

    if (outManifest.outfits.size() <= 1) {
        outError = "No donor outfits could be preloaded into target level";
        return false;
    }

    // Commit atlas pages, objectTextures, meshData, meshPointers.
    packer.CommitToLevel(target);
    outStats.textilesAdded = packer.NumPages();
    outStats.objectTexturesAdded = static_cast<std::uint32_t>(newObjTexOrdered.size());

    target.objectTextures.insert(target.objectTextures.end(), newObjTexOrdered.begin(), newObjTexOrdered.end());
    target.meshData.insert(target.meshData.end(), appendedMeshWords.begin(), appendedMeshWords.end());
    target.meshPointers.insert(target.meshPointers.end(), appendedMeshPtrs.begin(), appendedMeshPtrs.end());

    // Apply activeOutfitId if present in preloaded outfits.
    if (!activeOutfitId.empty()) {
        auto it = outManifest.outfits.find(activeOutfitId);
        if (it != outManifest.outfits.end()) {
            for (const auto& [objId, startMesh] : it->second.slotStartingMesh) {
                if (Moveable* m = FindMoveable(target, objId); m != nullptr) {
                    m->startingMesh = startMesh;
                }
            }
        }
    }

    // Snapshot the final meshPointers and Lara moveables as served to the engine
    // so the runtime live swapper can find objects[] and meshes[] version-independently.
    outManifest.meshPointers = target.meshPointers;
    for (std::uint32_t objId : slotIds) {
        if (const Moveable* m = FindMoveable(target, objId); m != nullptr) {
            outManifest.originalLaraMoveables.push_back(*m);
        }
    }
    for (const auto& m : target.moveables) {
        if (m.numMeshes > 0 && outManifest.sampleMoveables.size() < 16) {
            outManifest.sampleMoveables.push_back(m);
        }
    }

    return true;
}

bool SpliceOutfitFromLevel(
    const LevelFile& donor,
    LevelFile& target,
    SpliceStats& outStats,
    std::string& outError) {
    if (donor.version != target.version) {
        outError = "Cross-game outfit splicing not enabled yet (falling back to default)";
        return false;
    }
    PreloadManifest manifest;
    return PreloadOutfitsIntoLevel({{"single", &donor}}, "single", target, manifest, outStats, outError);
}

} // namespace cmo::tr
