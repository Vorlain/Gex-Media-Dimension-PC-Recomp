#include "n64_analyzer/overlay_scanner.hpp"
#include "n64_analyzer/zlib_inflate.hpp"
#include <format>

namespace n64 {

OverlayScanner::OverlayScanner(const RomImage& rom, FaultLogger& logger)
    : rom_(rom), logger_(logger) {}

size_t OverlayScanner::count_mips_prologues(const std::vector<uint8_t>& buf) {
    size_t count = 0;
    for (size_t i = 0; i + 4 <= buf.size(); i += 4) {
        const uint32_t word = (static_cast<uint32_t>(buf[i]) << 24) |
                              (static_cast<uint32_t>(buf[i + 1]) << 16) |
                              (static_cast<uint32_t>(buf[i + 2]) << 8) |
                               static_cast<uint32_t>(buf[i + 3]);
        if ((word & 0xFFFF8000u) == 0x27BD8000u) count++;
    }
    return count;
}

std::vector<DetectedOverlay> OverlayScanner::scan_rom(size_t start_offset) const {
    std::vector<DetectedOverlay> overlays;
    const auto& data = rom_.data();
    if (start_offset >= data.size()) return overlays;

    for (size_t off = start_offset; off + 16 < data.size(); off += 4) {
        if (data[off] == 0x78 && (data[off + 1] == 0x9C || data[off + 1] == 0xDA ||
                                  data[off + 1] == 0x5E || data[off + 1] == 0x01)) {
            std::vector<uint8_t> out_buf;
            size_t consumed = 0;
            const size_t avail = std::min<size_t>(data.size() - off, 2 * 1024 * 1024);

            if (inflate_zlib_stream(&data[off], avail, out_buf, consumed) &&
                out_buf.size() >= 64 && consumed >= 16) {
                const size_t prologues = count_mips_prologues(out_buf);

                DetectedOverlay ov{};
                ov.rom_offset = off;
                ov.compressed_size = consumed;
                ov.decompressed_size = out_buf.size();
                ov.compression = CompressionType::Zlib;
                ov.estimated_functions = prologues;
                ov.contains_mips_code = (prologues >= 2);
                ov.payload = std::move(out_buf);
                overlays.push_back(std::move(ov));

                off += ((consumed + 3) & ~size_t{3}) - 4;
            }
        }
    }

    logger_.log(FaultSeverity::Info, "OVERLAY_SCAN", 0, start_offset, 0,
                std::format("Found {} zlib streams across ROM.", overlays.size()));
    return overlays;
}

} // namespace n64
