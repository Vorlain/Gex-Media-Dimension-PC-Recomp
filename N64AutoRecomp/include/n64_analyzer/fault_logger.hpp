#pragma once

#include "n64_analyzer/rom_loader.hpp"
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace n64 {

enum class FaultSeverity {
    Info,
    Warning,
    Fault,
    Critical
};

struct FaultEntry {
    FaultSeverity severity = FaultSeverity::Info;
    std::string category;
    uint32_t vaddr = 0;
    size_t rom_offset = 0;
    uint32_t raw_word = 0;
    std::string message;
};

struct AnalysisReport;

class FaultLogger {
public:
    void log(FaultSeverity sev, std::string category, uint32_t vaddr,
             size_t rom_offset, uint32_t raw_word, std::string message);

    [[nodiscard]] const std::vector<FaultEntry>& entries() const noexcept { return entries_; }
    [[nodiscard]] size_t count_by_severity(FaultSeverity sev) const noexcept;

    bool export_html_report(const std::filesystem::path& output_path,
                            const RomImage& rom,
                            const AnalysisReport& report) const;

private:
    std::vector<FaultEntry> entries_;
};

} // namespace n64
