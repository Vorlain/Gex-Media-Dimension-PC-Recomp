#include "n64_runtime/save_pak.hpp"
#include <cstring>
#include <format>
#include <fstream>

namespace n64_rt {

uint8_t SavePakSystem::calc_data_crc(const uint8_t* data32) {
    uint8_t crc = 0;
    for (int i = 0; i < 32; ++i) {
        for (int bit = 7; bit >= 0; --bit) {
            uint8_t xor_tap = (crc & 0x80) ? 0x85 : 0x00;
            crc <<= 1;
            if (data32[i] & (1 << bit)) crc |= 1;
            crc ^= xor_tap;
        }
    }
    for (int bit = 7; bit >= 0; --bit) {
        uint8_t xor_tap = (crc & 0x80) ? 0x85 : 0x00;
        crc <<= 1;
        crc ^= xor_tap;
    }
    return crc;
}

void SavePakSystem::format_bank(int bank) {
    auto& pak = cont_banks_[bank];
    pak.fill(0);
    // Standard 32 KB N64 Controller Pak ID block (libultra __osCheckId / __osIdCheckSum spec)
    uint8_t id_block[32] = {
        0x81,0x01,0x02,0x03, 0x04,0x05,0x06,0x07, 0x08,0x09,0x0A,0x0B, 0x0C,0x0D,0x0E,0x0F,
        0x10,0x11,0x12,0x13, 0x14,0x15,0x16,0x17, 0x00,0x01,0x01,0x00, 0x00,0x00,0x00,0x00
    };
    uint16_t id_sum = 0;
    for (int i = 0; i < 28; i += 2) {
        id_sum = static_cast<uint16_t>(id_sum + ((static_cast<uint16_t>(id_block[i]) << 8) | id_block[i + 1]));
    }
    const uint16_t id_inv = static_cast<uint16_t>(0xFFF2u - id_sum);
    id_block[28] = static_cast<uint8_t>(id_sum >> 8);
    id_block[29] = static_cast<uint8_t>(id_sum & 0xFF);
    id_block[30] = static_cast<uint8_t>(id_inv >> 8);
    id_block[31] = static_cast<uint8_t>(id_inv & 0xFF);

    for (uint32_t off : {0x20u, 0x60u, 0x80u, 0xC0u}) std::memcpy(&pak[off], id_block, 32);

    // Primary (page 1 = 0x100) and backup (page 2 = 0x200) inode tables:
    // Pages 5..127 marked 0x0003 (PFS_PAGE_FREE), byte 1 = 8-bit sum of bytes 10..255 (0x71)
    for (uint32_t tbl : {0x100u, 0x200u}) {
        uint8_t sum = 0;
        for (int p = 5; p < 128; ++p) {
            pak[tbl + p * 2 + 0] = 0x00;
            pak[tbl + p * 2 + 1] = 0x03;
            sum = static_cast<uint8_t>(sum + 0x03u);
        }
        pak[tbl + 0] = 0x00;
        pak[tbl + 1] = sum;
    }
}

void SavePakSystem::init(const std::filesystem::path& save_dir) {
    save_dir_ = save_dir;
    auto is_valid_id_block = [](const uint8_t* blk) -> bool {
        uint16_t s = 0;
        for (int i = 0; i < 28; i += 2) {
            s = static_cast<uint16_t>(s + ((static_cast<uint16_t>(blk[i]) << 8) | blk[i + 1]));
        }
        const uint16_t stored_s = (static_cast<uint16_t>(blk[28]) << 8) | blk[29];
        const uint16_t stored_inv = (static_cast<uint16_t>(blk[30]) << 8) | blk[31];
        return stored_s == s && static_cast<uint16_t>(stored_s + stored_inv) == 0xFFF2u && (blk[25] & 1u) != 0;
    };
    for (int b = 0; b < int(kNumBanks); ++b) {
        auto p = save_dir_ / std::format("controller_pak_bank{}.mpk", b + 1);
        if (std::filesystem::exists(p) && std::filesystem::file_size(p) == kContPakSize) {
            std::ifstream f(p, std::ios::binary);
            f.read(reinterpret_cast<char*>(cont_banks_[b].data()), kContPakSize);
            if (!is_valid_id_block(&cont_banks_[b][0x20])) {
                format_bank(b);
            }
        } else {
            format_bank(b);
        }
    }
    auto sav_p = save_dir_ / "cart_save.sav";
    if (std::filesystem::exists(sav_p) && std::filesystem::file_size(sav_p) == kCartSaveSize) {
        std::ifstream f(sav_p, std::ios::binary);
        f.read(reinterpret_cast<char*>(cart_save_.data()), kCartSaveSize);
    } else {
        cart_save_.fill(0xFF);
    }
    probe_reg_.fill(0x80u); // Default Rumble Pak ID ready for bank 0x80 probes
    rumble_active_ = false;
    flush_to_disk();
}

void SavePakSystem::select_bank(int bank) {
    if (bank >= 0 && bank < int(kNumBanks)) active_bank_ = bank;
}

void SavePakSystem::flush_to_disk() {
    if (save_dir_.empty()) return;
    for (int b = 0; b < int(kNumBanks); ++b) {
        std::ofstream f(save_dir_ / std::format("controller_pak_bank{}.mpk", b + 1), std::ios::binary | std::ios::trunc);
        if (f) f.write(reinterpret_cast<const char*>(cont_banks_[b].data()), kContPakSize);
    }
    std::ofstream fs(save_dir_ / "cart_save.sav", std::ios::binary | std::ios::trunc);
    if (fs) fs.write(reinterpret_cast<const char*>(cart_save_.data()), kCartSaveSize);
}

uint8_t SavePakSystem::pak_read32(uint16_t addr_crc, uint8_t* out32) {
    uint32_t addr = addr_crc & 0xFFE0u;
    auto& pak = cont_banks_[active_bank_];
    if (addr == 0x8000u) std::memcpy(out32, probe_reg_.data(), 32);
    else if (addr >= 0xC000u && addr < 0xE000u) std::memset(out32, rumble_active_ ? 0x01u : 0x00u, 32);
    else if (addr + 32 <= pak.size()) std::memcpy(out32, &pak[addr], 32);
    else std::memset(out32, 0, 32);
    return calc_data_crc(out32);
}

uint8_t SavePakSystem::pak_write32(uint16_t addr_crc, const uint8_t* in32) {
    uint32_t addr = addr_crc & 0xFFE0u;
    auto& pak = cont_banks_[active_bank_];
    if (addr == 0x8000u) {
        if (in32[0] == 0x80u) {
            probe_reg_.fill(0x80u); // RUMBLE_PAK_ID
        } else if (in32[0] == 0xFEu) {
            probe_reg_.fill(0x00u); // Rumble Pak reset / wake
            rumble_active_ = false;
        } else {
            std::memcpy(probe_reg_.data(), in32, 32);
        }
    } else if (addr >= 0xC000u && addr < 0xE000u) {
        rumble_active_ = (in32[0] != 0);
    } else if (addr + 32 <= pak.size()) {
        std::memcpy(&pak[addr], in32, 32);
        flush_to_disk();
    }
    return calc_data_crc(in32);
}

void SavePakSystem::eeprom_read8(uint8_t block, uint8_t* out8) {
    uint32_t off = uint32_t(block) * 8u;
    if (off + 8 <= cart_save_.size()) std::memcpy(out8, &cart_save_[off], 8);
}

void SavePakSystem::eeprom_write8(uint8_t block, const uint8_t* in8) {
    uint32_t off = uint32_t(block) * 8u;
    if (off + 8 <= cart_save_.size()) { std::memcpy(&cart_save_[off], in8, 8); flush_to_disk(); }
}

uint32_t SavePakSystem::sram_read32(uint32_t offset) {
    uint32_t off = offset & 0x0001FFFFu;
    if (off + 4 <= cart_save_.size()) {
        return (uint32_t(cart_save_[off]) << 24) | (uint32_t(cart_save_[off + 1]) << 16) |
               (uint32_t(cart_save_[off + 2]) << 8) | uint32_t(cart_save_[off + 3]);
    }
    return 0xFFFFFFFFu;
}

void SavePakSystem::sram_write32(uint32_t offset, uint32_t val) {
    uint32_t off = offset & 0x0001FFFFu;
    if (off + 4 <= cart_save_.size()) {
        cart_save_[off] = (val >> 24) & 0xFF; cart_save_[off + 1] = (val >> 16) & 0xFF;
        cart_save_[off + 2] = (val >> 8) & 0xFF; cart_save_[off + 3] = val & 0xFF;
        probe_reg_.fill(0x80u); // Default Rumble Pak ID ready for bank 0x80 probes
    rumble_active_ = false;
    flush_to_disk();
    }
}

} // namespace n64_rt
