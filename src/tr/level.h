#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace cmo::tr {

enum class GameVersion {
    Unknown = 0,
    TR1, // .PHD (0x00000020)
    TR2, // .TR2 (0x0000002D)
    TR3, // .TR2 (0xFF080038 or 0xFF180038)
    TR4, // .TR4 ("TRX4")
    TR5, // .TRC ("TRX5")
};

#pragma pack(push, 1)
struct Moveable {
    std::uint32_t objectId;
    std::uint16_t numMeshes;
    std::uint16_t startingMesh;
    std::uint32_t meshTree;
    std::uint32_t frameOffset;
    std::uint16_t animation;
};

struct ObjectTexture {
    std::uint16_t attribute;
    std::uint16_t tileAndFlag;
    std::uint8_t vertices[16]; // 4x (xcoord, xpixel, ycoord, ypixel)
};
#pragma pack(pop)

static_assert(sizeof(Moveable) == 18, "Moveable must be 18 bytes");
static_assert(sizeof(ObjectTexture) == 20, "ObjectTexture must be 20 bytes");

// Exact section-preserving representation of a TR1 (.PHD) or TR2/TR3 (.TR2) level file.
// Unmodified sections (rooms, animations, frames, sounds, etc.) are kept as raw byte spans
// so external mods' edits (such as Reforged's animations) are preserved byte-for-byte.
struct LevelFile {
    GameVersion version = GameVersion::Unknown;
    std::uint32_t rawVersion = 0;

    // TR2/TR3 have palettes before NumTextiles; TR1 has palette near the end.
    std::vector<std::uint8_t> preTextilesBlock; // 8-bit + 16-bit palettes for TR2/TR3

    std::uint32_t numTextiles = 0;
    std::vector<std::uint8_t> textiles8;  // numTextiles * 65536 (TR1-3)
    std::vector<std::uint8_t> textiles16; // TR2/TR3: numTextiles * 131072 (empty for TR1/TR4/TR5)
    std::vector<std::uint8_t> textiles32; // TR4/TR5: numTextiles * 262144 RGBA32 (empty for TR1-3)

    // Unused uint32 + Rooms + FloorData (preserved verbatim)
    std::vector<std::uint8_t> roomsAndFloorBlock;

    // Mesh data (uint16 words) and mesh pointer table (byte offsets into meshData)
    std::vector<std::uint16_t> meshData;
    std::vector<std::uint32_t> meshPointers;

    // Animations, StateChanges, AnimDispatches, AnimCommands, MeshTrees, Frames (preserved verbatim)
    std::vector<std::uint8_t> animsAndFramesBlock;

    // Moveables table
    std::vector<Moveable> moveables;

    // StaticMeshes (preserved verbatim)
    std::vector<std::uint8_t> staticMeshesBlock;

    // TR1/TR2: ObjectTextures comes here; TR3: Sprites/Cameras/Boxes/Overlaps/Zones/AnimTex come before ObjectTextures!
    std::vector<std::uint8_t> preObjectTexturesBlock; // TR3 only (StaticMeshes -> ObjectTextures)
    std::vector<ObjectTexture> objectTextures;
    std::vector<std::uint16_t> objectTextureNewFlags; // TR4/TR5 parallel array (empty for TR1-3)

    // Everything after ObjectTextures to EOF (Sprites, Entities, Palette [TR1], Sounds, etc. — preserved verbatim)
    std::vector<std::uint8_t> tailBlock;

    // Optional TR1 8-bit palette copy (768 bytes, 6-bit RGB) for reference
    std::vector<std::uint8_t> tr1Palette;
};

// Parses a .PHD or .TR2 file from raw bytes.
bool ParseLevel(const std::vector<std::uint8_t>& bytes, LevelFile& outLevel, std::string& outError);

// Serializes a LevelFile back into raw .PHD / .TR2 bytes.
bool SerializeLevel(const LevelFile& level, std::vector<std::uint8_t>& outBytes, std::string& outError);

// Finds a moveable by objectId, or returns nullptr if absent.
const Moveable* FindMoveable(const LevelFile& level, std::uint32_t objectId);
Moveable* FindMoveable(LevelFile& level, std::uint32_t objectId);

// Computes the exact byte size of a single mesh inside level.meshData starting at byteOffset.
bool GetMeshByteSize(const LevelFile& level, std::uint32_t byteOffset, std::uint32_t& outSizeBytes);

// Returns a human-readable version string ("TR1", "TR2", "TR3", "TR4", "TR5", "Unknown").
const char* GameVersionName(GameVersion v);

} // namespace cmo::tr
