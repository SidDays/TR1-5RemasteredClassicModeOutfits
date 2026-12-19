#include "tr/level.h"
#include "tr/outfit_splicer.h"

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

    const auto* lara = cmo::tr::FindMoveable(lvl, 0);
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
    if (argc >= 4 && std::string(argv[1]) == "splice-test") {
        std::vector<std::uint8_t> donorRaw, targetRaw;
        if (!ReadFileBytes(argv[2], donorRaw) || !ReadFileBytes(argv[3], targetRaw)) {
            std::cerr << "[FAIL] Cannot read donor or target file.\n";
            return 1;
        }
        cmo::tr::LevelFile donor, target;
        std::string err;
        if (!cmo::tr::ParseLevel(donorRaw, donor, err)) {
            std::cerr << "[FAIL] Donor parse: " << err << "\n";
            return 1;
        }
        if (!cmo::tr::ParseLevel(targetRaw, target, err)) {
            std::cerr << "[FAIL] Target parse: " << err << "\n";
            return 1;
        }
        cmo::tr::SpliceStats stats;
        if (!cmo::tr::SpliceOutfitFromLevel(donor, target, stats, err)) {
            std::cerr << "[FAIL] Splice: " << err << "\n";
            return 1;
        }
        std::vector<std::uint8_t> patchedBytes;
        if (!cmo::tr::SerializeLevel(target, patchedBytes, err)) {
            std::cerr << "[FAIL] Serialize: " << err << "\n";
            return 1;
        }
        cmo::tr::LevelFile reParsed;
        if (!cmo::tr::ParseLevel(patchedBytes, reParsed, err)) {
            std::cerr << "[FAIL] Re-parse patched buffer: " << err << "\n";
            return 1;
        }
        std::printf("[OK] Spliced %s -> %s (%s): moveables=%u meshes=%u +textiles=%u (total=%u) +objTex=%u (total=%zu) size=%zu->%zu\n",
                    fs::path(argv[2]).filename().string().c_str(),
                    fs::path(argv[3]).filename().string().c_str(),
                    cmo::tr::GameVersionName(reParsed.version),
                    stats.moveablesReplaced, stats.meshesCopied,
                    stats.textilesAdded, reParsed.numTextiles,
                    stats.objectTexturesAdded, reParsed.objectTextures.size(),
                    targetRaw.size(), patchedBytes.size());
        return 0;
    }

    if (argc < 3 || std::string(argv[1]) != "verify") {
        std::cout << "Usage:\n"
                  << "  cmo_tool verify <file-or-directory> [--verbose]\n"
                  << "  cmo_tool splice-test <donor-level> <target-level>\n";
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
            if (ext == ".PHD" || ext == ".TR2") {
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
