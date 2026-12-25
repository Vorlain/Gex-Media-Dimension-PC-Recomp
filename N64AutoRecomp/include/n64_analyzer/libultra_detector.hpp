#pragma once

#include "n64_analyzer/code_analyzer.hpp"
#include "n64_analyzer/rom_loader.hpp"
#include <cstdint>
#include <string>
#include <vector>

namespace n64 {

struct LibultraMatch {
    uint32_t vaddr = 0;
    std::string symbol_name;
    std::string reason;
};

class LibultraDetector {
public:
    LibultraDetector(const RomImage& rom, FaultLogger& logger);

    // Identifies standard libultra OS functions via MMIO hardware registers & instruction fingerprints
    [[nodiscard]] std::vector<LibultraMatch> detect_symbols(AnalysisReport& report) const;

private:
    const RomImage& rom_;
    FaultLogger& logger_;
};

} // namespace n64
