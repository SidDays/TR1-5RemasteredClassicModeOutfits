#include "tr/outfit_splicer.h"

#include <array>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace cmo::tr {

namespace {

constexpr std::uint32_t kMaxTextilesSafe = 64;
constexpr std::uint32_t kMaxObjectTexturesSafe = 8192;

std::vector<std::uint32_t> GetLaraMoveableIds(GameVersion ver) {
    switch (ver) {
        case GameVersion::TR1:
            return {0, 1, 2, 3, 4, 5};
        case GameVersion::TR2:
            return {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 12};
        case GameVersion::TR3:
            return {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 315};
        default:
            return {};
    }
}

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

    // Index 0 is always transparent in TR1 8-bit textiles.
    lut[0] = 0;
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

bool RemapMeshAndCollectRefs(
    std::vector<std::uint8_t>& meshBytes,
    GameVersion ver,
    const std::array<std::uint8_t, 256>& palLut,
    bool remapTr1Palette,
    const LevelFile& donor,
    std::unordered_map<std::uint16_t, std::uint16_t>& tileMap,
    std::unordered_map<std::uint16_t, std::uint16_t>& objTexMap,
    std::vector<std::uint16_t>& newTilesOrdered,
    std::vector<ObjectTexture>& newObjTexOrdered,
    std::uint32_t baseTileCount,
    std::uint32_t baseObjTexCount) {
    const std::size_t total = meshBytes.size();
    std::size_t off = 0;

    auto readI16 = [&](std::int16_t& v) -> bool {
        if (off + 2 > total) return false;
        std::memcpy(&v, meshBytes.data() + off, 2);
        off += 2;
        return true;
    };

    // Center (6) + CollRadius (4)
    if (off + 10 > total) return false;
    off += 10;

    // Vertices
    std::int16_t numVerts = 0;
    if (!readI16(numVerts) || numVerts < 0) return false;
    off += static_cast<std::size_t>(numVerts) * 6;
    if (off > total) return false;

    // Normals / Lights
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

        auto it = objTexMap.find(oldIdx);
        if (it == objTexMap.end()) {
            ObjectTexture ot = donor.objectTextures[oldIdx];
            const std::uint16_t oldTile = ot.tileAndFlag & 0x7FFFu;
            const std::uint16_t tileFlags = ot.tileAndFlag & 0x8000u;
            if (oldTile >= donor.numTextiles) {
                return false;
            }

            auto tit = tileMap.find(oldTile);
            std::uint16_t newTile = 0;
            if (tit == tileMap.end()) {
                newTile = static_cast<std::uint16_t>(baseTileCount + newTilesOrdered.size());
                tileMap[oldTile] = newTile;
                newTilesOrdered.push_back(oldTile);
            } else {
                newTile = tit->second;
            }

            ot.tileAndFlag = static_cast<std::uint16_t>(tileFlags | (newTile & 0x7FFFu));
            const auto newIdx = static_cast<std::uint16_t>(baseObjTexCount + newObjTexOrdered.size());
            objTexMap[oldIdx] = newIdx;
            newObjTexOrdered.push_back(ot);
            rawTexField = static_cast<std::uint16_t>(flags | newIdx);
        } else {
            rawTexField = static_cast<std::uint16_t>(flags | it->second);
        }
        return true;
    };

    // TexturedQuads: 4x uint16 verts + uint16 texture (10 bytes)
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

    // TexturedTriangles: 3x uint16 verts + uint16 texture (8 bytes)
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

    // ColouredQuads: 4x uint16 verts + uint16 colour (10 bytes)
    std::int16_t numColQuads = 0;
    if (!readI16(numColQuads) || numColQuads < 0) return false;
    for (int i = 0; i < numColQuads; ++i) {
        if (off + 10 > total) return false;
        if (remapTr1Palette) {
            std::uint16_t col = 0;
            std::memcpy(&col, meshBytes.data() + off + 8, 2);
            const std::uint8_t pal8 = palLut[col & 0xFFu];
            col = static_cast<std::uint16_t>((col & 0xFF00u) | pal8);
            std::memcpy(meshBytes.data() + off + 8, &col, 2);
        }
        off += 10;
    }

    // ColouredTriangles: 3x uint16 verts + uint16 colour (8 bytes)
    std::int16_t numColTris = 0;
    if (!readI16(numColTris) || numColTris < 0) return false;
    for (int i = 0; i < numColTris; ++i) {
        if (off + 8 > total) return false;
        if (remapTr1Palette) {
            std::uint16_t col = 0;
            std::memcpy(&col, meshBytes.data() + off + 6, 2);
            const std::uint8_t pal8 = palLut[col & 0xFFu];
            col = static_cast<std::uint16_t>((col & 0xFF00u) | pal8);
            std::memcpy(meshBytes.data() + off + 6, &col, 2);
        }
        off += 8;
    }

    return true;
}

} // namespace

bool SpliceOutfitFromLevel(
    const LevelFile& donor,
    LevelFile& target,
    SpliceStats& outStats,
    std::string& outError) {
    outStats = SpliceStats{};

    if (donor.version == GameVersion::Unknown || target.version == GameVersion::Unknown) {
        outError = "Unknown level version";
        return false;
    }
    if (donor.version != target.version) {
        outError = "Cross-game outfit splicing not enabled yet (falling back to default)";
        return false;
    }

    const auto slotIds = GetLaraMoveableIds(target.version);
    const bool remapTr1Pal = (target.version == GameVersion::TR1);
    const auto palLut = remapTr1Pal ? BuildPaletteRemapLut(donor.tr1Palette, target.tr1Palette)
                                    : std::array<std::uint8_t, 256>{};

    // Stage all edits so target remains completely untouched if anything fails or hits limits.
    std::unordered_map<std::uint16_t, std::uint16_t> tileMap;
    std::unordered_map<std::uint16_t, std::uint16_t> objTexMap;
    std::vector<std::uint16_t> newTilesOrdered;
    std::vector<ObjectTexture> newObjTexOrdered;

    std::vector<std::uint16_t> appendedMeshWords;
    std::vector<std::uint32_t> appendedMeshPtrs;
    struct PendingMoveableUpdate {
        std::uint32_t objectId = 0;
        std::uint16_t newStartingMesh = 0;
    };
    std::vector<PendingMoveableUpdate> pendingUpdates;

    // Ensure appended meshData starts on a 4-byte boundary.
    std::size_t baseMeshWords = target.meshData.size();
    if ((baseMeshWords & 1u) != 0) {
        appendedMeshWords.push_back(0);
    }

    const auto* donorMeshRaw = reinterpret_cast<const std::uint8_t*>(donor.meshData.data());
    const std::size_t donorMeshTotalBytes = donor.meshData.size() * 2;

    for (std::uint32_t objId : slotIds) {
        const Moveable* donorMov = FindMoveable(donor, objId);
        const Moveable* targetMov = FindMoveable(target, objId);
        if (donorMov == nullptr || targetMov == nullptr) {
            continue;
        }
        if (donorMov->numMeshes == 0 || donorMov->numMeshes != targetMov->numMeshes) {
            continue;
        }

        const auto newStartMeshIdx = static_cast<std::uint16_t>(target.meshPointers.size() + appendedMeshPtrs.size());

        for (std::uint16_t m = 0; m < donorMov->numMeshes; ++m) {
            const std::uint32_t donorPtrIdx = donorMov->startingMesh + m;
            if (donorPtrIdx >= donor.meshPointers.size()) {
                outError = "Donor mesh pointer index out of range";
                return false;
            }
            const std::uint32_t donorByteOff = donor.meshPointers[donorPtrIdx];
            std::uint32_t meshByteSize = 0;
            if (!GetMeshByteSize(donor, donorByteOff, meshByteSize) ||
                donorByteOff + meshByteSize > donorMeshTotalBytes) {
                outError = "Failed to measure donor mesh size";
                return false;
            }

            std::vector<std::uint8_t> meshBuf(
                donorMeshRaw + donorByteOff,
                donorMeshRaw + donorByteOff + meshByteSize);

            if (!RemapMeshAndCollectRefs(
                    meshBuf, target.version, palLut, remapTr1Pal, donor,
                    tileMap, objTexMap, newTilesOrdered, newObjTexOrdered,
                    target.numTextiles, static_cast<std::uint32_t>(target.objectTextures.size()))) {
                outError = "Failed to remap donor mesh textures";
                return false;
            }

            // Pad to 4-byte alignment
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

        pendingUpdates.push_back({objId, newStartMeshIdx});
        outStats.moveablesReplaced += 1;
    }

    if (outStats.moveablesReplaced == 0) {
        outError = "No matching Lara moveable slots found between donor and target";
        return false;
    }

    if (target.numTextiles + newTilesOrdered.size() > kMaxTextilesSafe) {
        outError = "Adding donor textiles would exceed safe texture page limit";
        return false;
    }
    if (target.objectTextures.size() + newObjTexOrdered.size() > kMaxObjectTexturesSafe) {
        outError = "Adding donor object textures would exceed safe limit";
        return false;
    }

    // Commit staged changes into target.
    for (std::uint16_t donorTile : newTilesOrdered) {
        const std::size_t off8 = static_cast<std::size_t>(donorTile) * 65536;
        if (remapTr1Pal) {
            const std::size_t dstStart = target.textiles8.size();
            target.textiles8.resize(dstStart + 65536);
            for (std::size_t p = 0; p < 65536; ++p) {
                target.textiles8[dstStart + p] = palLut[donor.textiles8[off8 + p]];
            }
        } else {
            target.textiles8.insert(target.textiles8.end(),
                                    donor.textiles8.begin() + static_cast<std::ptrdiff_t>(off8),
                                    donor.textiles8.begin() + static_cast<std::ptrdiff_t>(off8 + 65536));
        }

        if (target.version == GameVersion::TR2 || target.version == GameVersion::TR3) {
            const std::size_t off16 = static_cast<std::size_t>(donorTile) * 131072;
            target.textiles16.insert(target.textiles16.end(),
                                     donor.textiles16.begin() + static_cast<std::ptrdiff_t>(off16),
                                     donor.textiles16.begin() + static_cast<std::ptrdiff_t>(off16 + 131072));
        }
    }
    target.numTextiles += static_cast<std::uint32_t>(newTilesOrdered.size());
    outStats.textilesAdded = static_cast<std::uint32_t>(newTilesOrdered.size());

    target.objectTextures.insert(target.objectTextures.end(), newObjTexOrdered.begin(), newObjTexOrdered.end());
    outStats.objectTexturesAdded = static_cast<std::uint32_t>(newObjTexOrdered.size());

    target.meshData.insert(target.meshData.end(), appendedMeshWords.begin(), appendedMeshWords.end());
    target.meshPointers.insert(target.meshPointers.end(), appendedMeshPtrs.begin(), appendedMeshPtrs.end());

    for (const auto& u : pendingUpdates) {
        if (Moveable* m = FindMoveable(target, u.objectId); m != nullptr) {
            m->startingMesh = u.newStartingMesh;
        }
    }

    return true;
}

} // namespace cmo::tr
