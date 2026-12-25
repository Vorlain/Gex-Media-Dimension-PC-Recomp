#include "n64_analyzer/fault_logger.hpp"
#include "n64_analyzer/code_analyzer.hpp"
#include <algorithm>
#include <format>
#include <fstream>

namespace n64 {

void FaultLogger::log(FaultSeverity sev, std::string category, uint32_t vaddr,
                      size_t rom_offset, uint32_t raw_word, std::string message) {
    entries_.push_back(FaultEntry{
        .severity = sev,
        .category = std::move(category),
        .vaddr = vaddr,
        .rom_offset = rom_offset,
        .raw_word = raw_word,
        .message = std::move(message)
    });
}

size_t FaultLogger::count_by_severity(FaultSeverity sev) const noexcept {
    return static_cast<size_t>(std::count_if(entries_.begin(), entries_.end(),
        [sev](const FaultEntry& e) { return e.severity == sev; }));
}

bool FaultLogger::export_html_report(const std::filesystem::path& output_path,
                                     const RomImage& rom,
                                     const AnalysisReport& report) const {
    std::ofstream out(output_path);
    if (!out) return false;

    const auto& hdr = rom.header();
    out << R"(<!DOCTYPE html><html lang="en"><head><meta charset="utf-8"><title>N64 AutoRecomp Diagnostic Report</title>
<style>
body{font-family:Segoe UI,system-ui,sans-serif;background:#0f172a;color:#e2e8f0;margin:24px}
h1,h2{color:#38bdf8;margin-bottom:8px}
.grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(180px,1fr));gap:12px;margin:16px 0}
.card{background:#1e293b;border:1px solid #334155;border-radius:8px;padding:12px}
.label{font-size:12px;color:#94a3b8;text-transform:uppercase}
.val{font-size:20px;font-weight:700;margin-top:4px;font-family:Consolas,monospace}
table{width:100%;border-collapse:collapse;background:#1e293b;border-radius:8px;overflow:hidden;margin-top:12px}
th,td{padding:8px 12px;text-align:left;border-bottom:1px solid #334155;font-family:Consolas,monospace;font-size:13px}
th{background:#020617;color:#38bdf8}
.sev-Info{color:#38bdf8}.sev-Warning{color:#facc15}.sev-Fault{color:#fb923c}.sev-Critical{color:#f87171;font-weight:bold}
</style></head><body>)";

    out << std::format("<h1>N64AutoRecomp Report: {} ({})</h1>\n", hdr.internal_name, hdr.game_code);
    out << "<div class='grid'>";
    out << std::format("<div class='card'><div class='label'>Entry Point</div><div class='val'>{:#010x}</div></div>", hdr.entry_point);
    out << std::format("<div class='card'><div class='label'>ROM Size</div><div class='val'>{} MB</div></div>", rom.size() / (1024 * 1024));
    out << std::format("<div class='card'><div class='label'>Functions</div><div class='val'>{}</div></div>", report.functions.size());
    out << std::format("<div class='card'><div class='label'>Instructions</div><div class='val'>{}</div></div>", report.total_decoded_instructions);
    out << std::format("<div class='card'><div class='label'>Faults / Warnings</div><div class='val'>{} / {}</div></div>",
                       count_by_severity(FaultSeverity::Fault) + count_by_severity(FaultSeverity::Critical),
                       count_by_severity(FaultSeverity::Warning));
    out << "</div><h2>Fault & Analysis Log</h2><table><tr><th>Severity</th><th>Category</th><th>VAddr</th><th>ROM Off</th><th>Word</th><th>Details</th></tr>";

    for (const auto& e : entries_) {
        const char* sev_str = (e.severity == FaultSeverity::Info) ? "Info" :
                              (e.severity == FaultSeverity::Warning) ? "Warning" :
                              (e.severity == FaultSeverity::Fault) ? "Fault" : "Critical";
        out << std::format("<tr><td class='sev-{}'>{}</td><td>{}</td><td>{:#010x}</td><td>{:#08x}</td><td>{:#010x}</td><td>{}</td></tr>\n",
                           sev_str, sev_str, e.category, e.vaddr, e.rom_offset, e.raw_word, e.message);
    }

    out << "</table><h2>Discovered Functions (Top 100)</h2><table><tr><th>Name</th><th>Start</th><th>End</th><th>Frame</th><th>Leaf</th><th>Calls</th></tr>";
    size_t shown = 0;
    for (const auto& [addr, fn] : report.functions) {
        if (++shown > 100) break;
        out << std::format("<tr><td>{}</td><td>{:#010x}</td><td>{:#010x}</td><td>{}</td><td>{}</td><td>{}</td></tr>\n",
                           fn.name, fn.start_vaddr, fn.end_vaddr, fn.stack_frame_size, fn.is_leaf ? "Yes" : "No", fn.calls.size());
    }
    out << "</table></body></html>";
    return true;
}

} // namespace n64
