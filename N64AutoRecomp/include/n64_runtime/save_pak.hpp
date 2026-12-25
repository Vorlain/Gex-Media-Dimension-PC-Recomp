#pragma once

#include <array>
#include <cstdint>
#include <filesystem>

namespace n64_rt {

class SavePakSystem {
public:
    static constexpr size_t kContPakSize = 32768;   // 32 KB per bank (128 pages x 256 bytes)
    static constexpr size_t kNumBanks    = 4;       // 4-Bank Mega Memory Card (128 KB total)
    static constexpr size_t kCartSaveSize = 131072; // 128 KB Cartridge EEPROM/SRAM/FlashRAM

    void init(const std::filesystem::path& save_dir = ".");
    void flush_to_disk();

    // 4-Bank Mega Memory Card switch (0..3 -> Banks 1..4)
    void select_bank(int bank);
    int active_bank() const { return active_bank_; }
    bool rumble_active() const { return rumble_active_; }

    uint8_t pak_read32(uint16_t addr_crc, uint8_t* out32);
    uint8_t pak_write32(uint16_t addr_crc, const uint8_t* in32);
    void eeprom_read8(uint8_t block, uint8_t* out8);
    void eeprom_write8(uint8_t block, const uint8_t* in8);

    uint32_t sram_read32(uint32_t offset);
    void sram_write32(uint32_t offset, uint32_t val);

private:
    void format_bank(int bank);
    static uint8_t calc_data_crc(const uint8_t* data32);

    std::filesystem::path save_dir_;
    int active_bank_ = 0;
    bool rumble_active_ = false;
    std::array<std::array<uint8_t, kContPakSize>, kNumBanks> cont_banks_{};
    std::array<uint8_t, 32> probe_reg_{};
    std::array<uint8_t, kCartSaveSize> cart_save_{};
};

} // namespace n64_rt
