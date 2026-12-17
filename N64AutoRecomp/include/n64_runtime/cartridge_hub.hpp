#pragma once
#include <cstdint>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>

namespace n64_rt {

class CartridgeHub {
public:
    static std::string detect_cart_code(const std::vector<uint8_t>& rom_data);
    void activate_for_rom(const std::vector<uint8_t>& rom_data, const std::filesystem::path& staging_dir = ".");
    const std::string* lookup(uint32_t vaddr) const noexcept;
    const std::string& cart_code() const noexcept { return cart_code_; }
    size_t hook_count() const noexcept { return hooks_.size(); }

private:
    void load_builtin_profile(const std::string& code);
    void load_staging_file(const std::filesystem::path& file_path);

    std::string cart_code_;
    std::unordered_map<uint32_t, std::string> hooks_;
};

} // namespace n64_rt
