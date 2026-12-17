#include "n64_runtime/cartridge_hub.hpp"
#include <cctype>
#include <fstream>
#include <sstream>

namespace n64_rt {

std::string CartridgeHub::detect_cart_code(const std::vector<uint8_t>& rom_data) {
    if (rom_data.size() < 0x3F) return "UNKN";
    std::string code(4, ' ');
    for (size_t i = 0; i < 4; ++i) {
        const unsigned char c = rom_data[0x3B + i];
        code[i] = std::isalnum(c) ? static_cast<char>(c) : '_';
    }
    return code;
}

void CartridgeHub::activate_for_rom(const std::vector<uint8_t>& rom_data, const std::filesystem::path& staging_dir) {
    hooks_.clear();
    cart_code_ = detect_cart_code(rom_data);
    load_builtin_profile(cart_code_);
    load_staging_file(staging_dir / (cart_code_ + ".hooks.txt"));
}

const std::string* CartridgeHub::lookup(uint32_t vaddr) const noexcept {
    const auto it = hooks_.find(vaddr);
    return (it != hooks_.end()) ? &it->second : nullptr;
}

void CartridgeHub::load_builtin_profile(const std::string& code) {
    if (code == "NX2E") {
        hooks_[0x80066340u] = "osGetCount";
        hooks_[0x800571c0u] = "osCreateThread";
        hooks_[0x80057950u] = "osStartThread";
        hooks_[0x80057880u] = "osSetThreadPri";
        hooks_[0x80057820u] = "osSetEventMesg";
        hooks_[0x800575c0u] = "osRecvMesg";
        hooks_[0x800576f0u] = "osSendMesg";
        hooks_[0x8005c0b0u] = "osPiStartDma";
        hooks_[0x8005e520u] = "osSetTimer";
        hooks_[0x8005e5d0u] = "osStopTimer";
        hooks_[0x80062ba0u] = "__osSiDeviceBusy";
        hooks_[0x80062bc0u] = "__osSiRawStartDma";
        hooks_[0x80058900u] = "osAiGetLength";
        hooks_[0x80058910u] = "osAiSetFrequency";
        hooks_[0x80058a40u] = "osAiSetNextBuffer";
        hooks_[0x80058d78u] = "osContGetReadData";
        hooks_[0x8005d9fcu] = "__osDispatchThread";
        hooks_[0x8005db5cu] = "__osDispatchThread";
    } else if (code == "NX3E") {
        hooks_[0x80069dc0u] = "osCreateMesgQueue";
        hooks_[0x80069df0u] = "osCreateThread";
        hooks_[0x8006a280u] = "osStartThread";
        hooks_[0x80069cc0u] = "osRecvMesg";
        hooks_[0x80069f50u] = "osRecvMesg";
        hooks_[0x8006a080u] = "osSendMesg";
        hooks_[0x8006c3d0u] = "osPiStartDma";
        hooks_[0x80072ae4u] = "__osDispatchThread";
        hooks_[0x80072c44u] = "__osDispatchThread";
        hooks_[0x80078ff0u] = "osSpTaskStartGo";
        hooks_[0x80073480u] = "osGetCount";
        hooks_[0x80073260u] = "osSetEventMesg";
        hooks_[0x80071770u] = "__osSiRawStartDma";
        hooks_[0x8006bf00u] = "osAiGetLength";
        hooks_[0x8006bf20u] = "osAiSetNextBuffer";
        hooks_[0x8006f870u] = "osAiSetFrequency";
        hooks_[0x8006bfc0u] = "osContInit";
        hooks_[0x8006fb10u] = "osContStartReadData";
        hooks_[0x8006fb98u] = "osContGetReadData";
        hooks_[0x80074640u] = "osViSwapBuffer";    } else if (code == "NBQE") {
        hooks_[0x80110560u] = "osStartThread";
        hooks_[0x8010d880u] = "osRecvMesg";
    }
}

void CartridgeHub::load_staging_file(const std::filesystem::path& file_path) {
    std::ifstream in(file_path);
    if (!in.is_open()) return;
    std::string line;
    while (std::getline(in, line)) {
        const size_t comment = line.find_first_of("#;");
        if (comment != std::string::npos) line.erase(comment);
        std::istringstream iss(line);
        std::string addr_str, sym_name;
        if (!(iss >> addr_str >> sym_name)) continue;
        try {
            const uint32_t vaddr = static_cast<uint32_t>(std::stoul(addr_str, nullptr, 0));
            if (vaddr != 0 && !sym_name.empty()) hooks_[vaddr] = sym_name;
        } catch (...) {}
    }
}

} // namespace n64_rt
