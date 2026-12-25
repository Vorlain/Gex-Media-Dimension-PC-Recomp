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
    patches_.clear();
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
        hooks_[0x80074640u] = "osViSwapBuffer";
    } else if (code == "NBME") {
        hooks_[0x800018ccu] = "osCreateMesgQueue";
        hooks_[0x800018f8u] = "osCreateMesgQueue";
        hooks_[0x80001a50u] = "osStartThread";
        hooks_[0x80001dc0u] = "osRecvMesg";
        hooks_[0x80001f00u] = "osPiStartDma";
        hooks_[0x80002650u] = "osSetEventMesg";
        hooks_[0x800026c0u] = "osViSetEvent";
        hooks_[0x80002730u] = "osCreateThread";
        hooks_[0x80002880u] = "osStartThread"; // real osStartThread (calls __osDispatchThread)
        hooks_[0x80002b00u] = "osSendMesg";
        hooks_[0x80005350u] = "osAiSetNextBuffer";
        hooks_[0x80005540u] = "osPiRawStartDma";
        hooks_[0x8000307cu] = "osSpTaskStartGo";
        hooks_[0x80003170u] = "osViSwapBuffer";
        hooks_[0x80003470u] = "osSetThreadPri";
        hooks_[0x800039c0u] = "osGetThreadPri";
        hooks_[0x80003a30u] = "osSetTimer";
        hooks_[0x80012860u] = "osSpTaskStartGo";
        hooks_[0x80003c10u] = "osEepromProbe";
        hooks_[0x80004460u] = "osEepromLongRead";
        hooks_[0x800045a0u] = "osEepromLongWrite";
    } else if (code == "NBQE") {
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
            if (vaddr == 0 || sym_name.empty()) continue;
            if (sym_name == "PATCH_U32" || sym_name == "PATCH_U16" || sym_name == "PATCH_U8") {
                std::string val_str;
                if (iss >> val_str) {
                    const uint32_t val = static_cast<uint32_t>(std::stoul(val_str, nullptr, 0));
                    const uint8_t width = (sym_name == "PATCH_U32") ? 4 : (sym_name == "PATCH_U16") ? 2 : 1;
                    patches_.push_back({vaddr, val, width});
                }
            } else {
                hooks_[vaddr] = sym_name;
            }
        } catch (...) {}
    }
}

} // namespace n64_rt
