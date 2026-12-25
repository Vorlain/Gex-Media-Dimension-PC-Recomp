#include "vr4300_lifter/cpp_emitter.hpp"
#include "vr4300_lifter/fpu_alu_ops.hpp"
#include <format>

namespace n64::lifter {

std::string CppEmitter::translate_single_instruction(const mips::Instruction& inst, EmitStats& stats) const {
    using mips::Opcode;
    if (inst.raw == 0) return "    // nop";

    const auto sext32 = [](const std::string& expr) {
        return std::format("static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>({})))", expr);
    };

    stats.instructions_translated++;
    switch (inst.op) {
        case Opcode::Addiu:
        case Opcode::Addi:
            return inst.rt == 0 ? "    // addiu $zero" : std::format("    ctx.r[{}] = {};", inst.rt, sext32(std::format("static_cast<uint32_t>(ctx.r[{}]) + static_cast<int32_t>({})", inst.rs, inst.imm)));
        case Opcode::Addu:
        case Opcode::Add:
            return inst.rd == 0 ? "    // addu $zero" : std::format("    ctx.r[{}] = {};", inst.rd, sext32(std::format("static_cast<uint32_t>(ctx.r[{}]) + static_cast<uint32_t>(ctx.r[{}])", inst.rs, inst.rt)));
        case Opcode::Subu:
        case Opcode::Sub:
            return inst.rd == 0 ? "    // subu $zero" : std::format("    ctx.r[{}] = {};", inst.rd, sext32(std::format("static_cast<uint32_t>(ctx.r[{}]) - static_cast<uint32_t>(ctx.r[{}])", inst.rs, inst.rt)));
        case Opcode::Daddu:
        case Opcode::Dadd:
            return inst.rd == 0 ? "    // daddu $zero" : std::format("    ctx.r[{}] = ctx.r[{}] + ctx.r[{}];", inst.rd, inst.rs, inst.rt);
        case Opcode::Daddiu:
        case Opcode::Daddi:
            return inst.rt == 0 ? "    // daddiu $zero" : std::format("    ctx.r[{}] = ctx.r[{}] + static_cast<int64_t>({});", inst.rt, inst.rs, inst.imm);
        case Opcode::Lui:
            return inst.rt == 0 ? "    // lui $zero" : std::format("    ctx.r[{}] = {};", inst.rt, sext32(std::format("{:#010x}u", static_cast<uint32_t>(inst.uimm) << 16)));
        case Opcode::Ori:
            return inst.rt == 0 ? "    // ori $zero" : std::format("    ctx.r[{}] = ctx.r[{}] | {:#06x}ull;", inst.rt, inst.rs, inst.uimm);
        case Opcode::Andi:
            return inst.rt == 0 ? "    // andi $zero" : std::format("    ctx.r[{}] = ctx.r[{}] & {:#06x}ull;", inst.rt, inst.rs, inst.uimm);
        case Opcode::Xori:
            return inst.rt == 0 ? "    // xori $zero" : std::format("    ctx.r[{}] = ctx.r[{}] ^ {:#06x}ull;", inst.rt, inst.rs, inst.uimm);
        case Opcode::Or:
            return inst.rd == 0 ? "    // or $zero" : std::format("    ctx.r[{}] = ctx.r[{}] | ctx.r[{}];", inst.rd, inst.rs, inst.rt);
        case Opcode::And:
            return inst.rd == 0 ? "    // and $zero" : std::format("    ctx.r[{}] = ctx.r[{}] & ctx.r[{}];", inst.rd, inst.rs, inst.rt);
        case Opcode::Xor:
            return inst.rd == 0 ? "    // xor $zero" : std::format("    ctx.r[{}] = ctx.r[{}] ^ ctx.r[{}];", inst.rd, inst.rs, inst.rt);
        case Opcode::Nor:
            return inst.rd == 0 ? "    // nor $zero" : std::format("    ctx.r[{}] = ~(ctx.r[{}] | ctx.r[{}]);", inst.rd, inst.rs, inst.rt);
        case Opcode::Sll:
            return inst.rd == 0 ? "    // nop" : std::format("    ctx.r[{}] = {};", inst.rd, sext32(std::format("static_cast<uint32_t>(ctx.r[{}]) << {}", inst.rt, inst.sa)));
        case Opcode::Srl:
            return inst.rd == 0 ? "    // srl $zero" : std::format("    ctx.r[{}] = {};", inst.rd, sext32(std::format("static_cast<uint32_t>(ctx.r[{}]) >> {}", inst.rt, inst.sa)));
        case Opcode::Sra:
            return inst.rd == 0 ? "    // sra $zero" : std::format("    ctx.r[{}] = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(ctx.r[{}]) >> {}));", inst.rd, inst.rt, inst.sa);
        case Opcode::Slt:
            return inst.rd == 0 ? "    // slt $zero" : std::format("    ctx.r[{}] = (static_cast<int64_t>(ctx.r[{}]) < static_cast<int64_t>(ctx.r[{}])) ? 1ull : 0ull;", inst.rd, inst.rs, inst.rt);
        case Opcode::Sltu:
            return inst.rd == 0 ? "    // sltu $zero" : std::format("    ctx.r[{}] = (ctx.r[{}] < ctx.r[{}]) ? 1ull : 0ull;", inst.rd, inst.rs, inst.rt);
        case Opcode::Slti:
            return inst.rt == 0 ? "    // slti $zero" : std::format("    ctx.r[{}] = (static_cast<int64_t>(ctx.r[{}]) < static_cast<int64_t>({})) ? 1ull : 0ull;", inst.rt, inst.rs, inst.imm);
        case Opcode::Sltiu:
            return inst.rt == 0 ? "    // sltiu $zero" : std::format("    ctx.r[{}] = (ctx.r[{}] < static_cast<uint64_t>(static_cast<int64_t>({}))) ? 1ull : 0ull;", inst.rt, inst.rs, inst.imm);
        case Opcode::Lw:
            return inst.rt == 0 ? "    // lw $zero" : std::format("    ctx.r[{}] = static_cast<uint64_t>(static_cast<int64_t>(n64_rt::mem_read<int32_t>(ctx, static_cast<uint32_t>(ctx.r[{}]) + {})));", inst.rt, inst.rs, inst.imm);
        case Opcode::Lwu:
            return inst.rt == 0 ? "    // lwu $zero" : std::format("    ctx.r[{}] = n64_rt::mem_read<uint32_t>(ctx, static_cast<uint32_t>(ctx.r[{}]) + {});", inst.rt, inst.rs, inst.imm);
        case Opcode::Lh:
            return inst.rt == 0 ? "    // lh $zero" : std::format("    ctx.r[{}] = static_cast<uint64_t>(static_cast<int64_t>(n64_rt::mem_read<int16_t>(ctx, static_cast<uint32_t>(ctx.r[{}]) + {})));", inst.rt, inst.rs, inst.imm);
        case Opcode::Lhu:
            return inst.rt == 0 ? "    // lhu $zero" : std::format("    ctx.r[{}] = n64_rt::mem_read<uint16_t>(ctx, static_cast<uint32_t>(ctx.r[{}]) + {});", inst.rt, inst.rs, inst.imm);
        case Opcode::Lb:
            return inst.rt == 0 ? "    // lb $zero" : std::format("    ctx.r[{}] = static_cast<uint64_t>(static_cast<int64_t>(n64_rt::mem_read<int8_t>(ctx, static_cast<uint32_t>(ctx.r[{}]) + {})));", inst.rt, inst.rs, inst.imm);
        case Opcode::Lbu:
            return inst.rt == 0 ? "    // lbu $zero" : std::format("    ctx.r[{}] = n64_rt::mem_read<uint8_t>(ctx, static_cast<uint32_t>(ctx.r[{}]) + {});", inst.rt, inst.rs, inst.imm);
        case Opcode::Sw:
            return std::format("    n64_rt::mem_write<uint32_t>(ctx, static_cast<uint32_t>(ctx.r[{}]) + {}, static_cast<uint32_t>(ctx.r[{}]));", inst.rs, inst.imm, inst.rt);
        case Opcode::Sh:
            return std::format("    n64_rt::mem_write<uint16_t>(ctx, static_cast<uint32_t>(ctx.r[{}]) + {}, static_cast<uint16_t>(ctx.r[{}]));", inst.rs, inst.imm, inst.rt);
        case Opcode::Lwl:
            return inst.rt == 0 ? "    // lwl $zero" : std::format("    {{ uint32_t a = static_cast<uint32_t>(ctx.r[{}]) + {}; uint32_t w = n64_rt::mem_read<uint32_t>(ctx, a & ~3u); uint32_t s = (a & 3u) * 8u; uint32_t m = 0xFFFFFFFFu << s; uint32_t r = (static_cast<uint32_t>(ctx.r[{}]) & ~m) | (w << s); ctx.r[{}] = {}; }}", inst.rs, inst.imm, inst.rt, inst.rt, sext32("r"));
        case Opcode::Lwr:
            return inst.rt == 0 ? "    // lwr $zero" : std::format("    {{ uint32_t a = static_cast<uint32_t>(ctx.r[{}]) + {}; uint32_t w = n64_rt::mem_read<uint32_t>(ctx, a & ~3u); uint32_t s = (3u - (a & 3u)) * 8u; uint32_t m = 0xFFFFFFFFu >> s; uint32_t r = (static_cast<uint32_t>(ctx.r[{}]) & ~m) | (w >> s); ctx.r[{}] = {}; }}", inst.rs, inst.imm, inst.rt, inst.rt, sext32("r"));
        case Opcode::Swl:
            return std::format("    {{ uint32_t a = static_cast<uint32_t>(ctx.r[{}]) + {}; uint32_t w = n64_rt::mem_read<uint32_t>(ctx, a & ~3u); uint32_t s = (a & 3u) * 8u; uint32_t m = 0xFFFFFFFFu >> s; n64_rt::mem_write<uint32_t>(ctx, a & ~3u, (w & ~m) | (static_cast<uint32_t>(ctx.r[{}]) >> s)); }}", inst.rs, inst.imm, inst.rt);
        case Opcode::Swr:
            return std::format("    {{ uint32_t a = static_cast<uint32_t>(ctx.r[{}]) + {}; uint32_t w = n64_rt::mem_read<uint32_t>(ctx, a & ~3u); uint32_t s = (3u - (a & 3u)) * 8u; uint32_t m = 0xFFFFFFFFu << s; n64_rt::mem_write<uint32_t>(ctx, a & ~3u, (w & ~m) | (static_cast<uint32_t>(ctx.r[{}]) << s)); }}", inst.rs, inst.imm, inst.rt);
        case Opcode::Sb:
            return std::format("    n64_rt::mem_write<uint8_t>(ctx, static_cast<uint32_t>(ctx.r[{}]) + {}, static_cast<uint8_t>(ctx.r[{}]));", inst.rs, inst.imm, inst.rt);
        default:
            if (auto ext = translate_extended_op(inst)) return *ext;
            stats.unhandled_instructions++;
            return std::format("    // [UNHANDLED @ {:#010x}] {}", inst.address, inst.disassemble());
    }
}

} // namespace n64::lifter

