#pragma once
#include <cstdint>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>
#include <functional>

namespace n64_rt {

struct OverlaySlot {
    uint32_t vaddr = 0;
    uint32_t size = 0;
    std::string name;
};

class OverlayHub {
public:
    void activate_for_cart(const std::string& cart_code, std::vector<uint8_t>& rdram, const std::filesystem::path& base_dir = ".");
    void capture_overlay(uint32_t vaddr, uint32_t size, const std::vector<uint8_t>& rdram);
    bool has_overlay(uint32_t vaddr) const noexcept;
    size_t loaded_count() const noexcept { return slots_.size(); }
    const std::filesystem::path& overlay_dir() const noexcept { return overlay_dir_; }
    void apply_static_overlays(std::unordered_map<uint32_t, void(*)(struct CpuContext&)>& table) const;
    static void register_static_overlay(std::function<void(std::unordered_map<uint32_t, void(*)(struct CpuContext&)>&)> fn);

private:
    void load_staged_overlays(std::vector<uint8_t>& rdram);

    std::string cart_code_;
    std::filesystem::path overlay_dir_;
    std::unordered_map<uint32_t, OverlaySlot> slots_;
};

} // namespace n64_rt