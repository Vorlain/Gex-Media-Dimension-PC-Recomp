#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace n64 {

enum class RomFormat {
    Unknown,
    Z64_BigEndian,     // 0x80371240 (Native N64)
    V64_ByteSwapped,   // 0x37804012 (Doctor V64)
    N64_LittleEndian   // 0x40123780
};

enum class CicChip {
    Unknown,
    CIC_NUS_6101,
    CIC_NUS_6102,
    CIC_NUS_6103,
    CIC_NUS_6105,
    CIC_NUS_6106
};

struct RomHeader {
    uint32_t pi_bsd_dom1_config = 0;
    uint32_t clock_rate = 0;
    uint32_t entry_point = 0;
    uint32_t release_version = 0;
    uint32_t crc1 = 0;
    uint32_t crc2 = 0;
    std::string internal_name;
    std::string game_code;
    uint8_t mask_rom_version = 0;
    CicChip cic = CicChip::Unknown;
};

class RomImage {
public:
    static std::optional<RomImage> load_from_file(const std::filesystem::path& path);
    static std::optional<RomImage> from_overlay_buffer(const std::vector<uint8_t>& ovl_bytes, uint32_t base_vaddr);

    [[nodiscard]] const RomHeader& header() const noexcept { return header_; }
    [[nodiscard]] RomFormat original_format() const noexcept { return original_format_; }
    [[nodiscard]] const std::vector<uint8_t>& data() const noexcept { return data_; }
    [[nodiscard]] size_t size() const noexcept { return data_.size(); }

    [[nodiscard]] uint32_t read_u32(size_t offset) const;
    [[nodiscard]] uint16_t read_u16(size_t offset) const;

private:
    RomFormat original_format_ = RomFormat::Unknown;
    RomHeader header_{};
    std::vector<uint8_t> data_;

    static RomFormat detect_and_normalize(std::vector<uint8_t>& buffer);
    static CicChip detect_cic_from_bootcode(const std::vector<uint8_t>& buffer);
    void parse_header();
};

} // namespace n64
