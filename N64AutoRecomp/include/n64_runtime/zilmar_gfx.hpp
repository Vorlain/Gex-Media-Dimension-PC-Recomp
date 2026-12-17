#pragma once

#include <array>
#include <cstdint>
#include <cstddef>
#include <vector>

namespace n64_rt {

class ZilmarGfxBridge {
public:
    bool init(void* hwnd, uint8_t* rom_hdr, uint8_t* rdram, size_t rdram_size);
    bool is_loaded() const { return loaded_; }
    void process_dlist(const uint8_t* ostask64, const uint8_t* rdram = nullptr, size_t rdram_size = 0);
    void update_screen(uint32_t fb_phys);
    void set_vi_reg(uint32_t idx, uint32_t val);
    void shutdown();

private:
    void sync_rdram_swapped(const uint8_t* rdram, size_t rdram_size);

    bool loaded_ = false;
    void* dll_ = nullptr;
    const uint8_t* host_rdram_ = nullptr;
    size_t host_rdram_size_ = 0;

    using FnVoid = void(__cdecl*)();
    FnVoid fn_rom_open_ = nullptr;
    FnVoid fn_rom_closed_ = nullptr;
    FnVoid fn_process_dlist_ = nullptr;
    FnVoid fn_update_screen_ = nullptr;
    FnVoid fn_vi_status_changed_ = nullptr;
    FnVoid fn_vi_width_changed_ = nullptr;

    std::array<uint8_t, 64> header_swapped_{};
    std::vector<uint8_t> rdram_swapped_;
    std::array<uint8_t, 4096> dmem_{};
    std::array<uint8_t, 4096> imem_{};
    uint32_t mi_intr_ = 0;
    uint32_t dpc_[8]{};
    uint32_t vi_[14]{};
};

} // namespace n64_rt
