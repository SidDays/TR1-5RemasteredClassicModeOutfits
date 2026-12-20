#include "tr/level.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

bool ReadFileBytes(const fs::path& p, std::vector<std::uint8_t>& out) {
    std::ifstream f(p, std::ios::binary | std::ios::ate);
    if (!f) return false;
    const auto sz = f.tellg();
    if (sz <= 0) return false;
    out.resize(static_cast<std::size_t>(sz));
    f.seekg(0, std::ios::beg);
    return static_cast<bool>(f.read(reinterpret_cast<char*>(out.data()), sz));
}

bool TestSingleLevel(const fs::path& p, bool verbose) {
    std::vector<std::uint8_t> raw;
    if (!ReadFileBytes(p, raw)) {
        std::cerr << "[FAIL] Cannot read: " << p.filename().string() << "\n";
        return false;
    }

    cmo::tr::LevelFile lvl;
    std::string err;
    if (!cmo::tr::ParseLevel(raw, lvl, err)) {
        std::cerr << "[FAIL] Parse error in " << p.filename().string() << ": " << err << "\n";
        return false;
    }

    if (lvl.version != cmo::tr::GameVersion::TR4 && lvl.version != cmo::tr::GameVersion::TR5) {
        std::vector<std::uint8_t> roundTrip;
        if (!cmo::tr::SerializeLevel(lvl, roundTrip, err)) {
            std::cerr << "[FAIL] Serialize error in " << p.filename().string() << ": " << err << "\n";
            return false;
        }

        if (raw != roundTrip) {
            std::cerr << "[FAIL] Round-trip byte mismatch in " << p.filename().string()
                      << " (orig=" << raw.size() << ", out=" << roundTrip.size() << ")\n";
            return false;
        }
    }

    const std::uint32_t preferredSlot =
        (lvl.version == cmo::tr::GameVersion::TR3) ? 315u :
        ((lvl.version == cmo::tr::GameVersion::TR4 || lvl.version == cmo::tr::GameVersion::TR5) ? 8u : 0u);
    const auto* lara = cmo::tr::FindMoveable(lvl, preferredSlot);
    if (lara == nullptr) {
        lara = cmo::tr::FindMoveable(lvl, 0u);
    }
    std::uint32_t validMeshes = 0;
    if (lara != nullptr) {
        for (std::uint16_t i = 0; i < lara->numMeshes; ++i) {
            const std::uint32_t ptrIdx = lara->startingMesh + i;
            if (ptrIdx < lvl.meshPointers.size()) {
                std::uint32_t sz = 0;
                if (cmo::tr::GetMeshByteSize(lvl, lvl.meshPointers[ptrIdx], sz)) {
                    ++validMeshes;
                }
            }
        }
    }

    if (verbose) {
        std::printf("[OK] %-14s ver=%-3s textiles=%2u objTex=%4zu moveables=%3zu laraMeshes=%u/%u\n",
                    p.filename().string().c_str(),
                    cmo::tr::GameVersionName(lvl.version),
                    lvl.numTextiles,
                    lvl.objectTextures.size(),
                    lvl.moveables.size(),
                    validMeshes,
                    lara ? lara->numMeshes : 0u);
    }
    return true;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 3 || std::string(argv[1]) != "verify") {
        std::cout << "Usage:\n"
                  << "  cmo_tool verify <file-or-directory> [--verbose]\n";
        return 1;
    }

    const fs::path target(argv[2]);
    const bool verbose = (argc >= 4 && std::string(argv[3]) == "--verbose");

    int passed = 0;
    int failed = 0;

    if (fs::is_regular_file(target)) {
        if (TestSingleLevel(target, true)) ++passed; else ++failed;
    } else if (fs::is_directory(target)) {
        for (const auto& entry : fs::recursive_directory_iterator(target)) {
            if (!entry.is_regular_file()) continue;
            auto ext = entry.path().extension().string();
            for (char& c : ext) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            if (ext == ".PHD" || ext == ".TR2" || ext == ".TR4" || ext == ".TRC") {
                if (TestSingleLevel(entry.path(), verbose)) ++passed; else ++failed;
            }
        }
    } else {
        std::cerr << "Path not found.\n";
        return 1;
    }

    std::printf("\nSummary: %d passed, %d failed\n", passed, failed);
    return failed == 0 ? 0 : 1;
}
