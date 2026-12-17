#include "n64_analyzer/rom_loader.hpp"

#include <algorithm>
#include <bit>
#include <fstream>
#include <stdexcept>

namespace n64 {

std::optional<RomImage> RomImage::load_from_file(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) {
        return std::nullopt;
    }

    const auto file_size = static_cast<size_t>(file.tellg());
    if (file_size < 0x1000) {
        return std::nullopt;
    }

    RomImage rom;
    rom.data_.resize(file_size);
    file.seekg(0, std::ios::beg);
    file.read(reinterpret_cast<char*>(rom.data_.data()), static_cast<std::streamsize>(file_size));

    rom.original_format_ = detect_and_normalize(rom.data_);
    if (rom.original_format_ == RomFormat::Unknown) {
        return std::nullopt;
    }

    rom.parse_header();
    return rom;
}

RomFormat RomImage::detect_and_normalize(std::vector<uint8_t>& buffer) {
    const uint32_t magic = (static_cast<uint32_t>(buffer[0]) << 24) |
                           (static_cast<uint32_t>(buffer[1]) << 16) |
                           (static_cast<uint32_t>(buffer[2]) << 8)  |
                            static_cast<uint32_t>(buffer[3]);

    if (magic == 0x80371240) {
        return RomFormat::Z64_BigEndian;
    }

    if (magic == 0x37804012) {
        for (size_t i = 0; i + 1 < buffer.size(); i += 2) {
            std::swap(buffer[i], buffer[i + 1]);
        }
        return RomFormat::V64_ByteSwapped;
    }

    if (magic == 0x40123780) {
        for (size_t i = 0; i + 3 < buffer.size(); i += 4) {
            std::swap(buffer[i], buffer[i + 3]);
            std::swap(buffer[i + 1], buffer[i + 2]);
        }
        return RomFormat::N64_LittleEndian;
    }

    return RomFormat::Unknown;
}

uint32_t RomImage::read_u32(size_t offset) const {
    if (offset + 4 > data_.size()) {
        throw std::out_of_range("ROM read_u32 out of bounds");
    }
    return (static_cast<uint32_t>(data_[offset]) << 24) |
           (static_cast<uint32_t>(data_[offset + 1]) << 16) |
           (static_cast<uint32_t>(data_[offset + 2]) << 8) |
            static_cast<uint32_t>(data_[offset + 3]);
}

uint16_t RomImage::read_u16(size_t offset) const {
    if (offset + 2 > data_.size()) {
        throw std::out_of_range("ROM read_u16 out of bounds");
    }
    return static_cast<uint16_t>((data_[offset] << 8) | data_[offset + 1]);
}

CicChip RomImage::detect_cic_from_bootcode(const std::vector<uint8_t>& buffer) {
    uint32_t sum = 0;
    for (size_t i = 0x40; i < 0x1000; i += 4) {
        uint32_t word = (static_cast<uint32_t>(buffer[i]) << 24) |
                        (static_cast<uint32_t>(buffer[i + 1]) << 16) |
                        (static_cast<uint32_t>(buffer[i + 2]) << 8) |
                         static_cast<uint32_t>(buffer[i + 3]);
        sum = std::rotl(sum, 1) ^ word;
    }

    switch (sum) {
        case 0x6170A4A1: return CicChip::CIC_NUS_6101;
        case 0x90BB6CB5: return CicChip::CIC_NUS_6102;
        case 0x0B050EE0: return CicChip::CIC_NUS_6103;
        case 0x98BC2C86: return CicChip::CIC_NUS_6105;
        case 0xACC8580A: return CicChip::CIC_NUS_6106;
        default:         return CicChip::Unknown;
    }
}

void RomImage::parse_header() {
    header_.pi_bsd_dom1_config = read_u32(0x00);
    header_.clock_rate         = read_u32(0x04);
    header_.entry_point        = read_u32(0x08);
    header_.release_version    = read_u32(0x0C);
    header_.crc1               = read_u32(0x10);
    header_.crc2               = read_u32(0x14);

    header_.internal_name.assign(reinterpret_cast<const char*>(&data_[0x20]), 20);
    while (!header_.internal_name.empty() && header_.internal_name.back() == ' ') {
        header_.internal_name.pop_back();
    }

    header_.game_code.assign(reinterpret_cast<const char*>(&data_[0x3B]), 4);
    header_.mask_rom_version = data_[0x3F];
    header_.cic = detect_cic_from_bootcode(data_);

    if (header_.cic == CicChip::CIC_NUS_6103) {
        header_.entry_point -= 0x100000;
    } else if (header_.cic == CicChip::CIC_NUS_6106) {
        header_.entry_point -= 0x200000;
    }
}

std::optional<RomImage> RomImage::from_overlay_buffer(const std::vector<uint8_t>& ovl_bytes, uint32_t base_vaddr) {
    if (ovl_bytes.empty()) return std::nullopt;
    RomImage img;
    img.original_format_ = RomFormat::Z64_BigEndian;
    img.data_.resize(0x1000 + ovl_bytes.size(), 0);
    img.data_[0] = 0x80; img.data_[1] = 0x37; img.data_[2] = 0x12; img.data_[3] = 0x40;
    img.data_[0x08] = (base_vaddr >> 24) & 0xFF;
    img.data_[0x09] = (base_vaddr >> 16) & 0xFF;
    img.data_[0x0A] = (base_vaddr >> 8) & 0xFF;
    img.data_[0x0B] = base_vaddr & 0xFF;
    std::copy(ovl_bytes.begin(), ovl_bytes.end(), img.data_.begin() + 0x1000);
    img.parse_header();
    img.header_.entry_point = base_vaddr;
    return img;
}

} // namespace n64
