#pragma once

#include "n64_analyzer/code_analyzer.hpp"
#include "n64_analyzer/fault_logger.hpp"
#include "n64_analyzer/libultra_detector.hpp"
#include "n64_analyzer/rom_loader.hpp"
#include <cstdint>
#include <filesystem>
#include <string>
#include <unordered_map>

namespace n64::lifter {

struct EmitStats {
    size_t functions_emitted = 0;
    size_t libultra_hooks_emitted = 0;
    size_t instructions_translated = 0;
    size_t unhandled_instructions = 0;
};

class CppEmitter {
public:
    CppEmitter(const RomImage& rom,
               const AnalysisReport& report,
               const std::vector<LibultraMatch>& os_matches,
               FaultLogger& logger);

    // Generates C++20 source files, function dispatch table, and CMakeLists.txt in out_dir
    [[nodiscard]] EmitStats emit_project(const std::filesystem::path& out_dir) const;
    [[nodiscard]] EmitStats emit_overlay_unit(const std::filesystem::path& out_dir, uint32_t base_vaddr) const;

private:
    const RomImage& rom_;
    const AnalysisReport& report_;
    FaultLogger& logger_;
    std::unordered_map<uint32_t, std::string> hooked_symbols_;

    [[nodiscard]] std::string emit_function_cpp(const DiscoveredFunction& fn, EmitStats& stats) const;
    [[nodiscard]] std::string translate_single_instruction(const mips::Instruction& inst, EmitStats& stats) const;
    void write_runtime_header(const std::filesystem::path& out_dir) const;
    void write_project_cmake(const std::filesystem::path& out_dir) const;
};

} // namespace n64::lifter
