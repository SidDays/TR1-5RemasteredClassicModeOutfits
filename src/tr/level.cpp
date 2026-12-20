#include "tr/level.h"

#include <cstring>

namespace cmo::tr {

namespace {

class Reader {
public:
    explicit Reader(const std::vector<std::uint8_t>& buf) : buf_(buf) {}

    std::size_t Pos() const { return pos_; }
    std::size_t Size() const { return buf_.size(); }
    std::size_t Remaining() const { return pos_ <= buf_.size() ? buf_.size() - pos_ : 0; }

    bool Skip(std::size_t n) {
        if (n > Remaining()) {
            return false;
        }
        pos_ += n;
        return true;
    }

    template <typename T>
    bool Read(T& out) {
        if (sizeof(T) > Remaining()) {
            return false;
        }
        std::memcpy(&out, buf_.data() + pos_, sizeof(T));
        pos_ += sizeof(T);
        return true;
    }

    bool ReadBytes(std::size_t n, std::vector<std::uint8_t>& out) {
        if (n > Remaining()) {
            return false;
        }
        out.assign(buf_.begin() + static_cast<std::ptrdiff_t>(pos_),
                   buf_.begin() + static_cast<std::ptrdiff_t>(pos_ + n));
        pos_ += n;
        return true;
    }

    std::vector<std::uint8_t> Slice(std::size_t start, std::size_t end) const {
        return std::vector<std::uint8_t>(
            buf_.begin() + static_cast<std::ptrdiff_t>(start),
            buf_.begin() + static_cast<std::ptrdiff_t>(end));
    }

private:
    const std::vector<std::uint8_t>& buf_;
    std::size_t pos_ = 0;
};

template <typename T>
void AppendPod(std::vector<std::uint8_t>& out, const T& val) {
    const auto* p = reinterpret_cast<const std::uint8_t*>(&val);
    out.insert(out.end(), p, p + sizeof(T));
}

void AppendBytes(std::vector<std::uint8_t>& out, const std::vector<std::uint8_t>& src) {
    out.insert(out.end(), src.begin(), src.end());
}

bool SkipRooms(Reader& r, GameVersion ver, std::string& err) {
    std::uint16_t numRooms = 0;
    if (!r.Read(numRooms)) {
        err = "EOF reading numRooms";
        return false;
    }

    for (std::uint16_t i = 0; i < numRooms; ++i) {
        // RoomInfo: x, z, yBottom, yTop (16 bytes)
        if (!r.Skip(16)) { err = "EOF in RoomInfo"; return false; }

        // NumDataWords + RoomData (uint16 array)
        std::uint32_t numDataWords = 0;
        if (!r.Read(numDataWords)) { err = "EOF reading RoomData count"; return false; }
        if (!r.Skip(static_cast<std::size_t>(numDataWords) * 2)) { err = "EOF skipping RoomData"; return false; }

        // Portals: uint16 count, 32 bytes each
        std::uint16_t numPortals = 0;
        if (!r.Read(numPortals) || !r.Skip(static_cast<std::size_t>(numPortals) * 32)) {
            err = "EOF in RoomPortals";
            return false;
        }

        // Sectors: NumZsectors * NumXsectors * 8 bytes
        std::uint16_t numZ = 0, numX = 0;
        if (!r.Read(numZ) || !r.Read(numX)) { err = "EOF in RoomSectors dims"; return false; }
        if (!r.Skip(static_cast<std::size_t>(numZ) * numX * 8)) { err = "EOF in RoomSectors"; return false; }

        // Ambient intensity: TR1=2 bytes, TR2=6 bytes (Ambient1, Ambient2, LightMode), TR3=4 bytes (Ambient1, LightMode)
        const std::size_t ambientBytes = (ver == GameVersion::TR1) ? 2 : (ver == GameVersion::TR2 ? 6 : 4);
        if (!r.Skip(ambientBytes)) { err = "EOF in Room ambient"; return false; }

        // Lights: TR1=18 bytes, TR2=24 bytes, TR3=24 bytes
        std::uint16_t numLights = 0;
        if (!r.Read(numLights)) { err = "EOF in RoomLights count"; return false; }
        const std::size_t lightSize = (ver == GameVersion::TR1) ? 18 : 24;
        if (!r.Skip(static_cast<std::size_t>(numLights) * lightSize)) { err = "EOF in RoomLights"; return false; }

        // StaticMeshes: TR1=18 bytes, TR2/TR3=20 bytes
        std::uint16_t numStatic = 0;
        if (!r.Read(numStatic)) { err = "EOF in RoomStaticMeshes count"; return false; }
        const std::size_t staticSize = (ver == GameVersion::TR1) ? 18 : 20;
        if (!r.Skip(static_cast<std::size_t>(numStatic) * staticSize)) { err = "EOF in RoomStaticMeshes"; return false; }

        // AlternateRoom (int16) + Flags (int16) + TR3 extra 3 bytes (WaterScheme, ReverbInfo, Filler)
        const std::size_t roomTail = (ver == GameVersion::TR3) ? 7 : 4;
        if (!r.Skip(roomTail)) { err = "EOF in Room tail"; return false; }
    }

    return true;
}

} // namespace

const char* GameVersionName(GameVersion v) {
    switch (v) {
        case GameVersion::TR1: return "TR1";
        case GameVersion::TR2: return "TR2";
        case GameVersion::TR3: return "TR3";
        case GameVersion::TR4: return "TR4";
        case GameVersion::TR5: return "TR5";
        default:               return "Unknown";
    }
}

namespace {

bool ParseTrx45Level(Reader& r, GameVersion ver, LevelFile& outLevel, std::string& outError) {
    const bool isTr5 = (ver == GameVersion::TR5);
    outLevel.version = ver;

    std::int16_t numRoomPages = 0, numObjPages = 0, numBumpPages = 0;
    std::uint32_t texBytes = 0;
    if (!r.Read(numRoomPages) || !r.Read(numObjPages) || !r.Read(numBumpPages) || !r.Read(texBytes)) {
        outError = "EOF reading TRX4/TRX5 texture header";
        return false;
    }

    const std::size_t extraPages = isTr5 ? 3u : 2u;
    const std::size_t totalTexBytes = static_cast<std::size_t>(texBytes) + extraPages * 0x40000u;
    if (totalTexBytes > r.Remaining()) {
        outError = "EOF reading TRX4/TRX5 RGBA32 textiles";
        return false;
    }
    outLevel.numTextiles = static_cast<std::uint32_t>(totalTexBytes / 0x40000u);
    if (!r.ReadBytes(totalTexBytes, outLevel.textiles32)) {
        outError = "Failed reading TRX4/TRX5 textiles32";
        return false;
    }

    // Skip rooms
    if (!isTr5) {
        std::uint16_t numRooms = 0;
        if (!r.Read(numRooms)) { outError = "EOF reading TRX4 numRooms"; return false; }
        for (std::uint16_t i = 0; i < numRooms; ++i) {
            if (!r.Skip(16)) { outError = "EOF in TRX4 RoomInfo"; return false; }
            std::uint32_t dataWords = 0;
            if (!r.Read(dataWords) || !r.Skip(static_cast<std::size_t>(dataWords) * 2)) {
                outError = "EOF in TRX4 RoomData"; return false;
            }
            std::uint16_t nDoors = 0;
            if (!r.Read(nDoors) || !r.Skip(static_cast<std::size_t>(nDoors) * 32)) {
                outError = "EOF in TRX4 RoomDoors"; return false;
            }
            std::uint16_t nz = 0, nx = 0;
            if (!r.Read(nz) || !r.Read(nx) || !r.Skip(static_cast<std::size_t>(nz) * nx * 8)) {
                outError = "EOF in TRX4 RoomSectors"; return false;
            }
            if (!r.Skip(4)) { outError = "EOF in TRX4 RoomAmbient"; return false; }
            std::uint16_t nLights = 0;
            if (!r.Read(nLights) || !r.Skip(static_cast<std::size_t>(nLights) * 46)) {
                outError = "EOF in TRX4 RoomLights"; return false;
            }
            std::uint16_t nStatics = 0;
            if (!r.Read(nStatics) || !r.Skip(static_cast<std::size_t>(nStatics) * 20)) {
                outError = "EOF in TRX4 RoomStatics"; return false;
            }
            if (!r.Skip(7)) { outError = "EOF in TRX4 RoomTail"; return false; }
        }
    } else {
        std::uint16_t unk = 0, numRooms = 0;
        if (!r.Read(unk) || !r.Read(numRooms)) { outError = "EOF reading TRX5 numRooms"; return false; }
        for (std::uint16_t i = 0; i < numRooms; ++i) {
            if (!r.Skip(16)) { outError = "EOF in TRX5 RoomInfo"; return false; }
            std::uint16_t nDoors = 0;
            if (!r.Read(nDoors) || !r.Skip(static_cast<std::size_t>(nDoors) * 32)) {
                outError = "EOF in TRX5 RoomDoors"; return false;
            }
            std::uint16_t nz = 0, nx = 0;
            if (!r.Read(nz) || !r.Read(nx) || !r.Skip(static_cast<std::size_t>(nz) * nx * 8)) {
                outError = "EOF in TRX5 RoomSectors"; return false;
            }
            if (!r.Skip(4)) { outError = "EOF in TRX5 RoomAmbient"; return false; }
            std::uint16_t nLights = 0;
            if (!r.Read(nLights) || !r.Skip(static_cast<std::size_t>(nLights) * 88)) {
                outError = "EOF in TRX5 RoomLights"; return false;
            }
            std::uint32_t nFogBulbs = 0;
            if (!r.Read(nFogBulbs) || !r.Skip(static_cast<std::size_t>(nFogBulbs) * 36)) {
                outError = "EOF in TRX5 FogBulbs"; return false;
            }
            std::uint16_t nStatics = 0;
            if (!r.Read(nStatics) || !r.Skip(static_cast<std::size_t>(nStatics) * 20)) {
                outError = "EOF in TRX5 RoomStatics"; return false;
            }
            if (!r.Skip(7)) { outError = "EOF in TRX5 RoomTail"; return false; }
            std::uint32_t nLayers = 0;
            if (!r.Read(nLayers)) { outError = "EOF in TRX5 nLayers"; return false; }
            for (std::uint32_t li = 0; li < nLayers; ++li) {
                std::uint16_t nv = 0, u1 = 0, u2 = 0, nq = 0, nt = 0, u3 = 0, u4 = 0;
                if (!r.Read(nv) || !r.Read(u1) || !r.Read(u2) || !r.Read(nq) ||
                    !r.Read(nt) || !r.Read(u3) || !r.Read(u4)) {
                    outError = "EOF in TRX5 layer header"; return false;
                }
                const std::size_t layerBytes =
                    24u +
                    static_cast<std::size_t>(nv) * 28u +
                    static_cast<std::size_t>(nq) * 12u +
                    static_cast<std::size_t>(nt) * 10u;
                if (!r.Skip(layerBytes)) { outError = "EOF in TRX5 layer data"; return false; }
            }
            if (!r.Skip(4)) { outError = "EOF in TRX5 room end uint32"; return false; }
        }
    }

    // FloorData
    std::uint32_t nFloorData = 0;
    if (!r.Read(nFloorData) || !r.Skip(static_cast<std::size_t>(nFloorData) * 2)) {
        outError = "EOF reading TRX4/5 FloorData"; return false;
    }

    // MeshData (uint16 words)
    std::uint32_t nMeshDataWords = 0;
    if (!r.Read(nMeshDataWords)) { outError = "EOF reading TRX4/5 nMeshDataWords"; return false; }
    if (static_cast<std::size_t>(nMeshDataWords) * 2 > r.Remaining()) {
        outError = "EOF reading TRX4/5 MeshData"; return false;
    }
    outLevel.meshData.resize(nMeshDataWords);
    for (std::uint32_t i = 0; i < nMeshDataWords; ++i) {
        r.Read(outLevel.meshData[i]);
    }

    // MeshPointers (uint32 byte offsets into meshData)
    std::uint32_t nMeshPtrs = 0;
    if (!r.Read(nMeshPtrs)) { outError = "EOF reading TRX4/5 nMeshPtrs"; return false; }
    if (static_cast<std::size_t>(nMeshPtrs) * 4 > r.Remaining()) {
        outError = "EOF reading TRX4/5 MeshPointers"; return false;
    }
    outLevel.meshPointers.resize(nMeshPtrs);
    for (std::uint32_t i = 0; i < nMeshPtrs; ++i) {
        r.Read(outLevel.meshPointers[i]);
    }

    // Animations (40 bytes each in TR4/TR5!), StateChanges, AnimDispatches, AnimCommands, MeshTrees, Frames
    auto skipTable = [&](std::size_t elemSize, const char* errMsg) -> bool {
        std::uint32_t cnt = 0;
        if (!r.Read(cnt) || !r.Skip(static_cast<std::size_t>(cnt) * elemSize)) {
            outError = errMsg;
            return false;
        }
        return true;
    };

    if (!skipTable(40, "EOF reading TRX4/5 Animations") ||
        !skipTable(6, "EOF reading TRX4/5 StateChanges") ||
        !skipTable(8, "EOF reading TRX4/5 AnimDispatches") ||
        !skipTable(2, "EOF reading TRX4/5 AnimCommands") ||
        !skipTable(4, "EOF reading TRX4/5 MeshTrees") ||
        !skipTable(2, "EOF reading TRX4/5 Frames")) {
        return false;
    }

    // Moveables (18 bytes each)
    std::uint32_t nMoveables = 0;
    if (!r.Read(nMoveables) || static_cast<std::size_t>(nMoveables) * sizeof(Moveable) > r.Remaining()) {
        outError = "EOF reading TRX4/5 Moveables"; return false;
    }
    outLevel.moveables.resize(nMoveables);
    for (std::uint32_t i = 0; i < nMoveables; ++i) {
        r.Read(outLevel.moveables[i]);
    }

    if (!skipTable(32, "EOF reading TRX4/5 StaticMeshes")) {
        return false;
    }

    // "SPR" marker
    std::vector<std::uint8_t> tag;
    if (!r.ReadBytes(3, tag) || tag[0] != 'S' || tag[1] != 'P' || tag[2] != 'R') {
        outError = "Missing SPR marker in TRX4/5 level";
        return false;
    }

    if (!skipTable(16, "EOF reading TRX4/5 SpriteTextures") ||
        !skipTable(8, "EOF reading TRX4/5 SpriteSeqs") ||
        !skipTable(16, "EOF reading TRX4/5 Cameras") ||
        !skipTable(40, "EOF reading TRX4/5 Flybys") ||
        !skipTable(16, "EOF reading TRX4/5 SoundSources")) {
        return false;
    }

    std::uint32_t nBoxes = 0;
    if (!r.Read(nBoxes) || !r.Skip(static_cast<std::size_t>(nBoxes) * 8)) {
        outError = "EOF reading TRX4/5 Boxes"; return false;
    }
    if (!skipTable(2, "EOF reading TRX4/5 Overlaps")) {
        return false;
    }
    if (!r.Skip(static_cast<std::size_t>(nBoxes) * 20)) {
        outError = "EOF reading TRX4/5 Zones"; return false;
    }
    if (!skipTable(2, "EOF reading TRX4/5 AnimTex")) {
        return false;
    }
    if (!r.Skip(1)) {
        outError = "EOF reading TRX4/5 uvRotate"; return false;
    }

    // "TEX" marker
    if (!r.ReadBytes(3, tag) || tag[0] != 'T' || tag[1] != 'E' || tag[2] != 'X') {
        outError = "Missing TEX marker in TRX4/5 level";
        return false;
    }

    std::uint32_t nObjTex = 0;
    if (!r.Read(nObjTex) || static_cast<std::size_t>(nObjTex) * 38u > r.Remaining()) {
        outError = "EOF reading TRX4/5 ObjectTextures"; return false;
    }
    outLevel.objectTextures.resize(nObjTex);
    outLevel.objectTextureNewFlags.resize(nObjTex);
    for (std::uint32_t i = 0; i < nObjTex; ++i) {
        std::uint16_t attr = 0, tileAndFlag = 0, newFlags = 0;
        std::uint16_t uvWords[8] = {};
        if (!r.Read(attr) || !r.Read(tileAndFlag) || !r.Read(newFlags)) {
            outError = "EOF inside TRX4/5 ObjectTexture header"; return false;
        }
        for (int k = 0; k < 8; ++k) {
            if (!r.Read(uvWords[k])) {
                outError = "EOF inside TRX4/5 ObjectTexture UVs"; return false;
            }
        }
        if (!r.Skip(16)) {
            outError = "EOF skipping TRX4/5 ObjectTexture tail"; return false;
        }
        ObjectTexture& ot = outLevel.objectTextures[i];
        ot.attribute = attr;
        ot.tileAndFlag = tileAndFlag;
        for (int v = 0; v < 4; ++v) {
            ot.vertices[v * 4 + 0] = static_cast<std::uint8_t>(uvWords[v * 2 + 0] & 0xFFu);
            ot.vertices[v * 4 + 1] = static_cast<std::uint8_t>((uvWords[v * 2 + 0] >> 8) & 0xFFu);
            ot.vertices[v * 4 + 2] = static_cast<std::uint8_t>(uvWords[v * 2 + 1] & 0xFFu);
            ot.vertices[v * 4 + 3] = static_cast<std::uint8_t>((uvWords[v * 2 + 1] >> 8) & 0xFFu);
        }
        outLevel.objectTextureNewFlags[i] = newFlags;
    }

    return true;
}

} // namespace

bool ParseLevel(const std::vector<std::uint8_t>& bytes, LevelFile& outLevel, std::string& outError) {
    outLevel = LevelFile{};
    Reader r(bytes);

    if (!r.Read(outLevel.rawVersion)) {
        outError = "File too small for version header";
        return false;
    }

    if (outLevel.rawVersion == 0x34585254u) { // "TRX4"
        return ParseTrx45Level(r, GameVersion::TR4, outLevel, outError);
    }
    if (outLevel.rawVersion == 0x35585254u) { // "TRX5"
        return ParseTrx45Level(r, GameVersion::TR5, outLevel, outError);
    }

    if (outLevel.rawVersion == 0x00000020u) {
        outLevel.version = GameVersion::TR1;
    } else if (outLevel.rawVersion == 0x0000002Du) {
        outLevel.version = GameVersion::TR2;
    } else if (outLevel.rawVersion == 0xFF080038u || outLevel.rawVersion == 0xFF180038u) {
        outLevel.version = GameVersion::TR3;
    } else {
        outError = "Unrecognized TR level version header";
        return false;
    }

    // TR2 and TR3 store Palette (768 bytes) + Palette16 (1024 bytes) before NumTextiles.
    if (outLevel.version == GameVersion::TR2 || outLevel.version == GameVersion::TR3) {
        if (!r.ReadBytes(768 + 1024, outLevel.preTextilesBlock)) {
            outError = "EOF reading TR2/TR3 palettes";
            return false;
        }
    }

    if (!r.Read(outLevel.numTextiles)) {
        outError = "EOF reading numTextiles";
        return false;
    }
    if (outLevel.numTextiles > 256) {
        outError = "Implausible numTextiles count";
        return false;
    }

    if (!r.ReadBytes(static_cast<std::size_t>(outLevel.numTextiles) * 65536, outLevel.textiles8)) {
        outError = "EOF reading 8-bit textiles";
        return false;
    }
    if (outLevel.version == GameVersion::TR2 || outLevel.version == GameVersion::TR3) {
        if (!r.ReadBytes(static_cast<std::size_t>(outLevel.numTextiles) * 131072, outLevel.textiles16)) {
            outError = "EOF reading 16-bit textiles";
            return false;
        }
    }

    // Unused uint32 + Rooms + FloorData
    const std::size_t roomsStart = r.Pos();
    if (!r.Skip(4)) { outError = "EOF reading unused uint32"; return false; }
    if (!SkipRooms(r, outLevel.version, outError)) {
        return false;
    }
    std::uint32_t numFloorData = 0;
    if (!r.Read(numFloorData) || !r.Skip(static_cast<std::size_t>(numFloorData) * 2)) {
        outError = "EOF reading FloorData";
        return false;
    }
    outLevel.roomsAndFloorBlock = r.Slice(roomsStart, r.Pos());

    // MeshData (uint16 array)
    std::uint32_t numMeshData = 0;
    if (!r.Read(numMeshData)) { outError = "EOF reading numMeshData"; return false; }
    if (static_cast<std::size_t>(numMeshData) * 2 > r.Remaining()) {
        outError = "EOF reading MeshData words";
        return false;
    }
    outLevel.meshData.resize(numMeshData);
    for (std::uint32_t i = 0; i < numMeshData; ++i) {
        r.Read(outLevel.meshData[i]);
    }

    // MeshPointers (uint32 array)
    std::uint32_t numMeshPointers = 0;
    if (!r.Read(numMeshPointers)) { outError = "EOF reading numMeshPointers"; return false; }
    if (static_cast<std::size_t>(numMeshPointers) * 4 > r.Remaining()) {
        outError = "EOF reading MeshPointers";
        return false;
    }
    outLevel.meshPointers.resize(numMeshPointers);
    for (std::uint32_t i = 0; i < numMeshPointers; ++i) {
        r.Read(outLevel.meshPointers[i]);
    }

    // Animations, StateChanges, AnimDispatches, AnimCommands, MeshTrees, Frames
    const std::size_t animsStart = r.Pos();
    std::uint32_t numAnimations = 0;
    if (!r.Read(numAnimations) || !r.Skip(static_cast<std::size_t>(numAnimations) * 32)) {
        outError = "EOF reading Animations";
        return false;
    }
    std::uint32_t numStateChanges = 0;
    if (!r.Read(numStateChanges) || !r.Skip(static_cast<std::size_t>(numStateChanges) * 6)) {
        outError = "EOF reading StateChanges";
        return false;
    }
    std::uint32_t numAnimDispatches = 0;
    if (!r.Read(numAnimDispatches) || !r.Skip(static_cast<std::size_t>(numAnimDispatches) * 8)) {
        outError = "EOF reading AnimDispatches";
        return false;
    }
    std::uint32_t numAnimCommands = 0;
    if (!r.Read(numAnimCommands) || !r.Skip(static_cast<std::size_t>(numAnimCommands) * 2)) {
        outError = "EOF reading AnimCommands";
        return false;
    }
    std::uint32_t numMeshTrees = 0;
    if (!r.Read(numMeshTrees) || !r.Skip(static_cast<std::size_t>(numMeshTrees) * 4)) {
        outError = "EOF reading MeshTrees";
        return false;
    }
    std::uint32_t numFrames = 0;
    if (!r.Read(numFrames) || !r.Skip(static_cast<std::size_t>(numFrames) * 2)) {
        outError = "EOF reading Frames";
        return false;
    }
    outLevel.animsAndFramesBlock = r.Slice(animsStart, r.Pos());

    // Moveables (18 bytes each)
    std::uint32_t numMoveables = 0;
    if (!r.Read(numMoveables)) { outError = "EOF reading numMoveables"; return false; }
    if (static_cast<std::size_t>(numMoveables) * sizeof(Moveable) > r.Remaining()) {
        outError = "EOF reading Moveables";
        return false;
    }
    outLevel.moveables.resize(numMoveables);
    for (std::uint32_t i = 0; i < numMoveables; ++i) {
        r.Read(outLevel.moveables[i]);
    }

    // StaticMeshes (32 bytes each)
    const std::size_t staticStart = r.Pos();
    std::uint32_t numStaticMeshes = 0;
    if (!r.Read(numStaticMeshes) || !r.Skip(static_cast<std::size_t>(numStaticMeshes) * 32)) {
        outError = "EOF reading StaticMeshes";
        return false;
    }
    outLevel.staticMeshesBlock = r.Slice(staticStart, r.Pos());

    if (outLevel.version == GameVersion::TR3) {
        // In TR3, SpriteTextures, SpriteSequences, Cameras, SoundSources, Boxes, Overlaps, Zones,
        // and AnimatedTextures appear BEFORE ObjectTextures.
        const std::size_t preObjStart = r.Pos();

        std::uint32_t numSpriteTextures = 0;
        if (!r.Read(numSpriteTextures) || !r.Skip(static_cast<std::size_t>(numSpriteTextures) * 16)) {
            outError = "EOF reading TR3 SpriteTextures";
            return false;
        }
        std::uint32_t numSpriteSequences = 0;
        if (!r.Read(numSpriteSequences) || !r.Skip(static_cast<std::size_t>(numSpriteSequences) * 8)) {
            outError = "EOF reading TR3 SpriteSequences";
            return false;
        }
        std::uint32_t numCameras = 0;
        if (!r.Read(numCameras) || !r.Skip(static_cast<std::size_t>(numCameras) * 16)) {
            outError = "EOF reading TR3 Cameras";
            return false;
        }
        std::uint32_t numSoundSources = 0;
        if (!r.Read(numSoundSources) || !r.Skip(static_cast<std::size_t>(numSoundSources) * 16)) {
            outError = "EOF reading TR3 SoundSources";
            return false;
        }
        std::uint32_t numBoxes = 0;
        if (!r.Read(numBoxes) || !r.Skip(static_cast<std::size_t>(numBoxes) * 8)) {
            outError = "EOF reading TR3 Boxes";
            return false;
        }
        std::uint32_t numOverlaps = 0;
        if (!r.Read(numOverlaps) || !r.Skip(static_cast<std::size_t>(numOverlaps) * 2)) {
            outError = "EOF reading TR3 Overlaps";
            return false;
        }
        // Zones: 10 * numBoxes * uint16 (20 bytes per box)
        if (!r.Skip(static_cast<std::size_t>(numBoxes) * 20)) {
            outError = "EOF reading TR3 Zones";
            return false;
        }
        std::uint32_t numAnimTextures = 0;
        if (!r.Read(numAnimTextures) || !r.Skip(static_cast<std::size_t>(numAnimTextures) * 2)) {
            outError = "EOF reading TR3 AnimatedTextures";
            return false;
        }

        outLevel.preObjectTexturesBlock = r.Slice(preObjStart, r.Pos());
    }

    // ObjectTextures (20 bytes each)
    std::uint32_t numObjectTextures = 0;
    if (!r.Read(numObjectTextures)) { outError = "EOF reading numObjectTextures"; return false; }
    if (static_cast<std::size_t>(numObjectTextures) * sizeof(ObjectTexture) > r.Remaining()) {
        outError = "EOF reading ObjectTextures";
        return false;
    }
    outLevel.objectTextures.resize(numObjectTextures);
    for (std::uint32_t i = 0; i < numObjectTextures; ++i) {
        r.Read(outLevel.objectTextures[i]);
    }

    // Tail block: everything from after ObjectTextures to EOF
    const std::size_t tailStart = r.Pos();
    outLevel.tailBlock = r.Slice(tailStart, r.Size());

    // For TR1 (.PHD), also extract a copy of the 768-byte 6-bit RGB palette from tailBlock
    // so we can remap donor 8-bit textile indices into the target level's palette.
    if (outLevel.version == GameVersion::TR1) {
        Reader tr(outLevel.tailBlock);
        auto skipTable = [&](std::size_t elemSize) -> bool {
            std::uint32_t cnt = 0;
            return tr.Read(cnt) && tr.Skip(static_cast<std::size_t>(cnt) * elemSize);
        };
        std::uint32_t numBoxes = 0;
        if (skipTable(16) && // SpriteTextures
            skipTable(8) &&  // SpriteSequences
            skipTable(16) && // Cameras
            skipTable(16) && // SoundSources
            tr.Read(numBoxes) && tr.Skip(static_cast<std::size_t>(numBoxes) * 20) && // Boxes
            skipTable(2) &&  // Overlaps
            tr.Skip(static_cast<std::size_t>(numBoxes) * 12) && // Zones (6 * uint16 per box)
            skipTable(2) &&  // AnimatedTextures
            skipTable(22) && // Entities
            tr.Skip(8192)) { // LightMap (32 * 256)
            tr.ReadBytes(768, outLevel.tr1Palette);
        }
    }

    return true;
}

bool SerializeLevel(const LevelFile& level, std::vector<std::uint8_t>& outBytes, std::string& outError) {
    if (level.version == GameVersion::Unknown) {
        outError = "Cannot serialize unknown level version";
        return false;
    }
    if (level.version == GameVersion::TR4 || level.version == GameVersion::TR5) {
        outError = "Serialization is not supported for TR4/TR5 levels";
        return false;
    }

    outBytes.clear();
    AppendPod(outBytes, level.rawVersion);

    if (level.version == GameVersion::TR2 || level.version == GameVersion::TR3) {
        AppendBytes(outBytes, level.preTextilesBlock);
    }

    AppendPod(outBytes, level.numTextiles);
    AppendBytes(outBytes, level.textiles8);
    if (level.version == GameVersion::TR2 || level.version == GameVersion::TR3) {
        AppendBytes(outBytes, level.textiles16);
    }

    AppendBytes(outBytes, level.roomsAndFloorBlock);

    const auto numMeshData = static_cast<std::uint32_t>(level.meshData.size());
    AppendPod(outBytes, numMeshData);
    for (std::uint16_t w : level.meshData) {
        AppendPod(outBytes, w);
    }

    const auto numMeshPointers = static_cast<std::uint32_t>(level.meshPointers.size());
    AppendPod(outBytes, numMeshPointers);
    for (std::uint32_t p : level.meshPointers) {
        AppendPod(outBytes, p);
    }

    AppendBytes(outBytes, level.animsAndFramesBlock);

    const auto numMoveables = static_cast<std::uint32_t>(level.moveables.size());
    AppendPod(outBytes, numMoveables);
    for (const Moveable& m : level.moveables) {
        AppendPod(outBytes, m);
    }

    AppendBytes(outBytes, level.staticMeshesBlock);
    if (level.version == GameVersion::TR3) {
        AppendBytes(outBytes, level.preObjectTexturesBlock);
    }

    const auto numObjTex = static_cast<std::uint32_t>(level.objectTextures.size());
    AppendPod(outBytes, numObjTex);
    for (const ObjectTexture& ot : level.objectTextures) {
        AppendPod(outBytes, ot);
    }

    AppendBytes(outBytes, level.tailBlock);
    return true;
}

const Moveable* FindMoveable(const LevelFile& level, std::uint32_t objectId) {
    for (const auto& m : level.moveables) {
        if (m.objectId == objectId) {
            return &m;
        }
    }
    return nullptr;
}

Moveable* FindMoveable(LevelFile& level, std::uint32_t objectId) {
    for (auto& m : level.moveables) {
        if (m.objectId == objectId) {
            return &m;
        }
    }
    return nullptr;
}

bool GetMeshByteSize(const LevelFile& level, std::uint32_t byteOffset, std::uint32_t& outSizeBytes) {
    const std::size_t totalBytes = level.meshData.size() * 2;
    if (byteOffset >= totalBytes || (byteOffset & 1u) != 0) {
        return false;
    }

    const auto* raw = reinterpret_cast<const std::uint8_t*>(level.meshData.data());
    std::size_t off = byteOffset;

    auto readI16 = [&](std::int16_t& v) -> bool {
        if (off + 2 > totalBytes) return false;
        std::memcpy(&v, raw + off, 2);
        off += 2;
        return true;
    };

    // Center (6 bytes) + CollRadius (4 bytes) = 10 bytes
    if (off + 10 > totalBytes) return false;
    off += 10;

    const bool isTr45 = (level.version == GameVersion::TR4 || level.version == GameVersion::TR5);

    // NumVertices (int16) + Vertices (6 bytes each)
    std::int16_t numVertsRaw = 0;
    if (!readI16(numVertsRaw)) return false;
    const std::int16_t numVerts = isTr45 ? static_cast<std::int16_t>(numVertsRaw & 0x00FF) : numVertsRaw;
    if (numVerts < 0) return false;
    off += static_cast<std::size_t>(numVerts) * 6;
    if (off > totalBytes) return false;

    // NumNormals (int16): >0 => normals (6 bytes each), <=0 => lights (-numNormals * 2 bytes)
    std::int16_t numNormals = 0;
    if (!readI16(numNormals)) return false;
    if (numNormals > 0) {
        off += static_cast<std::size_t>(numNormals) * 6;
    } else if (numNormals < 0) {
        off += static_cast<std::size_t>(-numNormals) * 2;
    }
    if (off > totalBytes) return false;

    if (isTr45) {
        // TR4/TR5: TexturedQuads (12 bytes each: 4 verts + texIdx + effects),
        //          TexturedTriangles (10 bytes each: 3 verts + texIdx + effects).
        std::int16_t numTexQuads = 0;
        if (!readI16(numTexQuads) || numTexQuads < 0) return false;
        off += static_cast<std::size_t>(numTexQuads) * 12;
        if (off > totalBytes) return false;

        std::int16_t numTexTris = 0;
        if (!readI16(numTexTris) || numTexTris < 0) return false;
        off += static_cast<std::size_t>(numTexTris) * 10;
        if (off > totalBytes) return false;
    } else {
        // TexturedQuads: count (int16) + 10 bytes each
        std::int16_t numTexQuads = 0;
        if (!readI16(numTexQuads) || numTexQuads < 0) return false;
        off += static_cast<std::size_t>(numTexQuads) * 10;
        if (off > totalBytes) return false;

        // TexturedTriangles: count (int16) + 8 bytes each
        std::int16_t numTexTris = 0;
        if (!readI16(numTexTris) || numTexTris < 0) return false;
        off += static_cast<std::size_t>(numTexTris) * 8;
        if (off > totalBytes) return false;

        // ColouredQuads: count (int16) + 10 bytes each
        std::int16_t numColQuads = 0;
        if (!readI16(numColQuads) || numColQuads < 0) return false;
        off += static_cast<std::size_t>(numColQuads) * 10;
        if (off > totalBytes) return false;

        // ColouredTriangles: count (int16) + 8 bytes each
        std::int16_t numColTris = 0;
        if (!readI16(numColTris) || numColTris < 0) return false;
        off += static_cast<std::size_t>(numColTris) * 8;
        if (off > totalBytes) return false;
    }

    // Meshes in MeshData are aligned to 4-byte boundaries in TR1-3.
    const std::size_t unpadded = off - byteOffset;
    const std::size_t padded = (unpadded + 3u) & ~std::size_t{3u};
    outSizeBytes = static_cast<std::uint32_t>((byteOffset + padded <= totalBytes) ? padded : unpadded);
    return true;
}

} // namespace cmo::tr
