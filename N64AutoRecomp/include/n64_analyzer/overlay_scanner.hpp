#pragma once

#include "n64_analyzer/fault_logger.hpp"
#include "n64_analyzer/rom_loader.hpp"
#include <cstdint>
#include <string>
#include <vector>

namespace n64 {

enum class CompressionType {
    None,
    Zlib,
    MIO0,
    Yay0
};

struct DetectedOverlay {
    size_t rom_offset = 0;
    size_t compressed_size = 0;
    size_t decompressed_size = 0;
    CompressionType compression = CompressionType::None;
    bool contains_mips_code = false;
    size_t estimated_functions = 0;
    std::vector<uint8_t> payload;
};

class OverlayScanner {
public:
    OverlayScanner(const RomImage& rom, FaultLogger& logger);

    // Scans past the 1 MB boot region for compressed code/asset blocks
    [[nodiscard]] std::vector<DetectedOverlay> scan_rom(size_t start_offset = 0x101000) const;

private:
    const RomImage& rom_;
    FaultLogger& logger_;

    [[nodiscard]] static size_t count_mips_prologues(const std::vector<uint8_t>& buf);
};

} // namespace n64
