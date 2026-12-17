#include "n64_runtime/overlay_hub.hpp"
#include <format>
#include <fstream>
#include <sstream>

namespace n64_rt {

void OverlayHub::activate_for_cart(const std::string& cart_code, std::vector<uint8_t>& rdram, const std::filesystem::path& base_dir) {
    slots_.clear();
    cart_code_ = cart_code;
    overlay_dir_ = base_dir / "overlays" / cart_code_;
    std::error_code ec;
    std::filesystem::create_directories(overlay_dir_, ec);
    load_staged_overlays(rdram);
}

void OverlayHub::load_staged_overlays(std::vector<uint8_t>& rdram) {
    const auto manifest = overlay_dir_ / "overlays.txt";
    std::ifstream in(manifest);
    if (!in.is_open()) return;
    std::string line;
    while (std::getline(in, line)) {
        const size_t comment = line.find_first_of("#;");
        if (comment != std::string::npos) line.erase(comment);
        std::istringstream iss(line);
        std::string addr_str, file_name;
        if (!(iss >> addr_str >> file_name)) continue;
        try {
            const uint32_t vaddr = static_cast<uint32_t>(std::stoul(addr_str, nullptr, 0));
            const uint32_t phys = vaddr & 0x1FFFFFFFu;
            std::ifstream bin(overlay_dir_ / file_name, std::ios::binary | std::ios::ate);
            if (!bin.is_open()) continue;
            const size_t sz = static_cast<size_t>(bin.tellg());
            bin.seekg(0, std::ios::beg);
            if (phys + sz <= rdram.size() && sz > 0) {
                bin.read(reinterpret_cast<char*>(rdram.data() + phys), static_cast<std::streamsize>(sz));
                slots_[vaddr] = OverlaySlot{vaddr, static_cast<uint32_t>(sz), file_name};
            }
        } catch (...) {}
    }
}

void OverlayHub::capture_overlay(uint32_t vaddr, uint32_t size, const std::vector<uint8_t>& rdram) {
    if (size == 0 || slots_.contains(vaddr)) return;
    const uint32_t phys = vaddr & 0x1FFFFFFFu;
    if (phys + size > rdram.size()) return;
    const std::string fname = std::format("ovl_{:08x}.bin", vaddr);
    std::ofstream out(overlay_dir_ / fname, std::ios::binary);
    if (out.is_open()) {
        out.write(reinterpret_cast<const char*>(rdram.data() + phys), static_cast<std::streamsize>(size));
    }
    slots_[vaddr] = OverlaySlot{vaddr, size, fname};
}

bool OverlayHub::has_overlay(uint32_t vaddr) const noexcept {
    return slots_.contains(vaddr);
}

namespace {
std::vector<std::function<void(std::unordered_map<uint32_t, void(*)(struct CpuContext&)>&)>>& static_ovl_registrars() {
    static std::vector<std::function<void(std::unordered_map<uint32_t, void(*)(struct CpuContext&)>&)>> vec;
    return vec;
}
} // namespace

void OverlayHub::register_static_overlay(std::function<void(std::unordered_map<uint32_t, void(*)(struct CpuContext&)>&)> fn) {
    static_ovl_registrars().push_back(std::move(fn));
}

void OverlayHub::apply_static_overlays(std::unordered_map<uint32_t, void(*)(struct CpuContext&)>& table) const {
    for (const auto& fn : static_ovl_registrars()) {
        fn(table);
    }
}

} // namespace n64_rt