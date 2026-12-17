#include "n64_analyzer/code_analyzer.hpp"
#include "n64_analyzer/fault_logger.hpp"
#include "n64_analyzer/libultra_detector.hpp"
#include "n64_analyzer/overlay_scanner.hpp"
#include "n64_analyzer/rom_loader.hpp"
#include "vr4300_lifter/cpp_emitter.hpp"
#include <format>
#include <fstream>
#include <iostream>
#include <string_view>

int main(int argc, char** argv) {
    if (argc >= 5 && std::string_view(argv[1]) == "--lift-overlay") {
        std::ifstream f(argv[2], std::ios::binary | std::ios::ate);
        if (!f.is_open()) { std::cerr << "Cannot open overlay bin.\n"; return 1; }
        std::vector<uint8_t> buf(static_cast<size_t>(f.tellg()));
        f.seekg(0, std::ios::beg);
        f.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
        const uint32_t base_vaddr = static_cast<uint32_t>(std::stoul(argv[3], nullptr, 0));
        auto ovl_img = n64::RomImage::from_overlay_buffer(buf, base_vaddr);
        if (!ovl_img) return 1;
        n64::FaultLogger logger;
        n64::CodeAnalyzer analyzer(*ovl_img, logger);
        auto report = analyzer.analyze_boot_segment();
        std::vector<n64::LibultraMatch> no_os;
        n64::lifter::CppEmitter emitter(*ovl_img, report, no_os, logger);
        const auto stats = emitter.emit_overlay_unit(argv[4], base_vaddr);
        std::cout << std::format("Overlay {:#010x} -> {} functions lifted ({} instructions)\n",
                                 base_vaddr, stats.functions_emitted, stats.instructions_translated);
        return 0;
    }

    if (argc < 2) {
        std::cerr << "Usage: n64_recomp_cli <rom_path> [out_project_dir]\n"
                  << "       n64_recomp_cli --lift-overlay <ovl_bin> <base_vaddr> <out_project_dir>\n";
        return 1;
    }

    auto rom = n64::RomImage::load_from_file(argv[1]);
    if (!rom) {
        std::cerr << "Failed to load or recognize N64 ROM.\n";
        return 1;
    }

    const auto& hdr = rom->header();
    std::cout << std::format("Title: {} ({} v1.{}) | Entry: {:#010x}\n",
                             hdr.internal_name, hdr.game_code, hdr.mask_rom_version, hdr.entry_point);

    n64::FaultLogger logger;
    n64::CodeAnalyzer analyzer(*rom, logger);
    auto report = analyzer.analyze_boot_segment();

    n64::LibultraDetector os_detector(*rom, logger);
    const auto os_matches = os_detector.detect_symbols(report);

    const std::filesystem::path out_dir = (argc >= 3) ? argv[2] : (std::string(hdr.game_code) + "_Recomp");
    n64::lifter::CppEmitter emitter(*rom, report, os_matches, logger);
    const auto stats = emitter.emit_project(out_dir);

    std::cout << std::format("Functions Emitted:     {}\n", stats.functions_emitted);
    std::cout << std::format("Auto-Hooked libultra:  {}\n", stats.libultra_hooks_emitted);
    std::cout << std::format("Instructions Emitted:  {}\n", stats.instructions_translated);
    std::cout << std::format("Unhandled Op Comments: {}\n", stats.unhandled_instructions);

    const auto html_out = out_dir / "n64_analysis_report.html";
    if (logger.export_html_report(html_out, *rom, report)) {
        std::cout << std::format("Project & Report Dir:  {}\n", std::filesystem::absolute(out_dir).string());
    }
    return 0;
}
