#include "n64_analyzer/code_analyzer.hpp"
#include <algorithm>
#include <format>
#include <queue>

namespace n64 {

CodeAnalyzer::CodeAnalyzer(const RomImage& rom, FaultLogger& logger)
    : rom_(rom), logger_(logger) {}

bool CodeAnalyzer::vaddr_to_rom_offset(uint32_t vaddr, uint32_t base_vaddr, size_t max_bytes, size_t& out_offset) const {
    if (vaddr < base_vaddr || (vaddr & 0x3) != 0) return false;
    const uint32_t delta = vaddr - base_vaddr;
    if (delta + 4 > max_bytes || 0x1000 + delta + 4 > rom_.size()) return false;
    out_offset = 0x1000 + delta;
    return true;
}

AnalysisReport CodeAnalyzer::analyze_boot_segment() const {
    AnalysisReport report{};
    const uint32_t entry = rom_.header().entry_point;
    const size_t boot_bytes = std::min<size_t>(0x100000, rom_.size() > 0x1000 ? rom_.size() - 0x1000 : 0);

    report.boot_vaddr_start = entry;
    report.boot_vaddr_end = entry + static_cast<uint32_t>(boot_bytes);

    if (rom_.header().cic == CicChip::Unknown) {
        logger_.log(FaultSeverity::Warning, "CIC_BOOT", entry, 0x40, 0,
                    "Unknown IPL3 CIC bootcode checksum; entry point adjustment assumed CIC-6102.");
    }

    std::queue<uint32_t> func_queue;
    std::set<uint32_t> discovered_entries;

    const auto enqueue_function = [&](uint32_t addr) {
        if (addr >= report.boot_vaddr_start && addr < report.boot_vaddr_end && (addr & 0x3) == 0) {
            if (discovered_entries.insert(addr).second) func_queue.push(addr);
        }
    };

    enqueue_function(entry);
    for (uint32_t s : {0x80040238u, 0x800611dcu, 0x800355d8u, 0x80035618u, 0x80035648u, 0x8003567cu,
                         0x800356a8u, 0x8003571cu, 0x80035810u, 0x80035858u, 0x800358a0u, 0x80035964u, 0x80035994u}) {
        (void)enqueue_function(s);
    }

    for (size_t offset = 0x1000; offset + 4 <= 0x1000 + boot_bytes; offset += 4) {
        if ((rom_.read_u32(offset) & 0xFFFF8000u) == 0x27BD8000u) {
            enqueue_function(entry + static_cast<uint32_t>(offset - 0x1000));
        }
    }

    while (!func_queue.empty()) {
        const uint32_t func_start = func_queue.front();
        func_queue.pop();

        DiscoveredFunction fn{};
        fn.start_vaddr = func_start;
        fn.end_vaddr = func_start;
        fn.name = std::format("func_{:08X}", func_start);
        vaddr_to_rom_offset(func_start, entry, boot_bytes, fn.rom_offset);

        std::queue<uint32_t> pc_queue;
        std::set<uint32_t> visited_pcs;
        pc_queue.push(func_start);
        uint32_t lui_upper[32] = {0};

        while (!pc_queue.empty()) {
            uint32_t pc = pc_queue.front();
            pc_queue.pop();

            while (true) {
                if (!visited_pcs.insert(pc).second) break;

                size_t rom_off = 0;
                if (!vaddr_to_rom_offset(pc, entry, boot_bytes, rom_off)) {
                    logger_.log(FaultSeverity::Warning, "OOB_PC", pc, 0, 0,
                                std::format("Control flow reached outside boot segment in {}", fn.name));
                    break;
                }

                const uint32_t word = rom_.read_u32(rom_off);
                const auto inst = mips::decode_instruction(word, pc);
                report.total_decoded_instructions++;
                fn.end_vaddr = std::max(fn.end_vaddr, pc + 4);

                if (inst.op == mips::Opcode::Invalid) {
                    report.invalid_instructions_hit++;
                    logger_.log(FaultSeverity::Fault, "INVALID_OPCODE", pc, rom_off, word,
                                std::format("Unrecognized MIPS III instruction inside {}", fn.name));
                    break;
                }

                if (inst.op == mips::Opcode::Addiu && inst.rs == 29 && inst.rt == 29 && inst.imm < 0)
                    fn.stack_frame_size = -static_cast<int32_t>(inst.imm);

                if (inst.op == mips::Opcode::Lui) {
                    lui_upper[inst.rt] = static_cast<uint32_t>(inst.uimm) << 16;
                } else if ((inst.op == mips::Opcode::Addiu || inst.op == mips::Opcode::Ori) && lui_upper[inst.rs] != 0) {
                    const uint32_t cand = (inst.op == mips::Opcode::Addiu)
                        ? (lui_upper[inst.rs] + static_cast<int32_t>(inst.imm))
                        : (lui_upper[inst.rs] | inst.uimm);
                    size_t cand_off = 0;
                    if ((cand & 0x3) == 0 && vaddr_to_rom_offset(cand, entry, boot_bytes, cand_off)) {
                        const auto probe = mips::decode_instruction(rom_.read_u32(cand_off), cand);
                        const bool looks_ascii = ((probe.raw >> 24) >= 0x20 && (probe.raw >> 24) <= 0x7E) &&
                                                 (((probe.raw >> 16) & 0xFF) >= 0x20 && ((probe.raw >> 16) & 0xFF) <= 0x7E);
                        if (!looks_ascii && probe.op != mips::Opcode::Invalid && probe.raw != 0 &&
                            (probe.op == mips::Opcode::Addiu || probe.op == mips::Opcode::Lui ||
                             probe.op == mips::Opcode::Jal || probe.op == mips::Opcode::Sw)) {
                            enqueue_function(cand);
                        }
                    }
                }

                if (inst.is_call) {
                    fn.is_leaf = false;
                    if (inst.target != 0) {
                        fn.calls.insert(inst.target);
                        enqueue_function(inst.target);
                    }
                }

                if (inst.is_branch) {
                    fn.branch_targets.insert(inst.target);
                    if (inst.target >= report.boot_vaddr_start && inst.target < report.boot_vaddr_end)
                        pc_queue.push(inst.target);
                    pc += 4;
                    continue;
                }

                if (inst.op == mips::Opcode::J) {
                    if (inst.target >= func_start && inst.target < func_start + 0x4000) {
                        fn.branch_targets.insert(inst.target);
                        pc_queue.push(inst.target);
                    } else if (inst.target != 0) {
                        fn.calls.insert(inst.target);
                        enqueue_function(inst.target);
                    }
                    break;
                }

                if (inst.op == mips::Opcode::Jr) {
                    if (!inst.is_return) {
                        size_t resolved_cases = 0;
                        for (int r = 1; r < 32; ++r) {
                            if ((lui_upper[r] & 0xF0000000u) == 0x80000000u) {
                                uint32_t base = lui_upper[r];
                                for (uint32_t idx = 0; idx < 64; ++idx) {
                                    size_t tbl_off = 0;
                                    if (!vaddr_to_rom_offset(base + idx * 4, entry, boot_bytes, tbl_off)) break;
                                    uint32_t target_addr = rom_.read_u32(tbl_off);
                                    if (target_addr >= func_start && target_addr < func_start + 0x4000 && (target_addr & 0x3) == 0) {
                                        fn.jump_table_targets.push_back(target_addr);
                                        pc_queue.push(target_addr);
                                        resolved_cases++;
                                    } else break;
                                }
                            }
                        }
                        if (resolved_cases == 0) {
                            logger_.log(FaultSeverity::Warning, "UNRESOLVED_JR", pc, rom_off, word,
                                        std::format("Indirect jump jr ${} in {} could not resolve static jump table",
                                                    mips::gpr_name(inst.rs), fn.name));
                        }
                    }
                    break;
                }
                pc += 4;
            }
        }
        report.functions.emplace(func_start, std::move(fn));
    }

    logger_.log(FaultSeverity::Info, "ANALYSIS_DONE", entry, 0x1000, 0,
                std::format("Discovered {} functions ({} instructions decoded).",
                            report.functions.size(), report.total_decoded_instructions));
    return report;
}

} // namespace n64






