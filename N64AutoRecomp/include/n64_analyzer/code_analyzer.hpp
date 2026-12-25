#pragma once

#include "n64_analyzer/fault_logger.hpp"
#include "n64_analyzer/rom_loader.hpp"
#include "n64_analyzer/vr4300_decoder.hpp"
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace n64 {

struct DiscoveredFunction {
    uint32_t start_vaddr = 0;
    uint32_t end_vaddr = 0;
    size_t rom_offset = 0;
    std::string name;
    bool is_leaf = true;
    int32_t stack_frame_size = 0;
    std::set<uint32_t> calls;
    std::set<uint32_t> branch_targets;
    std::vector<uint32_t> jump_table_targets;
};

struct AnalysisReport {
    uint32_t boot_vaddr_start = 0;
    uint32_t boot_vaddr_end = 0;
    std::map<uint32_t, DiscoveredFunction> functions;
    size_t total_decoded_instructions = 0;
    size_t invalid_instructions_hit = 0;
};

class CodeAnalyzer {
public:
    CodeAnalyzer(const RomImage& rom, FaultLogger& logger);
    [[nodiscard]] AnalysisReport analyze_boot_segment() const;

private:
    const RomImage& rom_;
    FaultLogger& logger_;
    [[nodiscard]] bool vaddr_to_rom_offset(uint32_t vaddr, uint32_t base_vaddr, size_t max_bytes, size_t& out_offset) const;
};

} // namespace n64
