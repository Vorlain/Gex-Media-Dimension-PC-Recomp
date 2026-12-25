#include "n64_analyzer/vr4300_decoder.hpp"
#include <array>
#include <format>

namespace n64::mips {

namespace {
constexpr std::array<std::string_view, 32> kGprNames = {
    "zero", "at", "v0", "v1", "a0", "a1", "a2", "a3",
    "t0",   "t1", "t2", "t3", "t4", "t5", "t6", "t7",
    "s0",   "s1", "s2", "s3", "s4", "s5", "s6", "s7",
    "t8",   "t9", "k0", "k1", "gp", "sp", "fp", "ra"
};
} // namespace

std::string_view gpr_name(uint8_t reg) {
    return reg < 32 ? kGprNames[reg] : "invalid";
}

Instruction decode_instruction(uint32_t word, uint32_t pc) {
    Instruction inst{};
    inst.address = pc;
    inst.raw = word;

    const uint8_t opcode = (word >> 26) & 0x3F;
    inst.rs = (word >> 21) & 0x1F;
    inst.rt = (word >> 16) & 0x1F;
    inst.rd = (word >> 11) & 0x1F;
    inst.sa = (word >> 6) & 0x1F;
    inst.fs = inst.rd;
    inst.ft = inst.rt;
    inst.fd = inst.sa;
    inst.uimm = static_cast<uint16_t>(word & 0xFFFF);
    inst.imm = static_cast<int16_t>(inst.uimm);

    const auto branch_target = [&]() -> uint32_t {
        return pc + 4 + (static_cast<int32_t>(inst.imm) << 2);
    };
    const auto jump_target = [&]() -> uint32_t {
        return ((pc + 4) & 0xF0000000u) | ((word & 0x03FFFFFFu) << 2);
    };

    switch (opcode) {
        case 0x00: { // SPECIAL
            switch (word & 0x3F) {
                case 0x00: inst.op = Opcode::Sll; break;
                case 0x02: inst.op = Opcode::Srl; break;
                case 0x03: inst.op = Opcode::Sra; break;
                case 0x04: inst.op = Opcode::Sllv; break;
                case 0x06: inst.op = Opcode::Srlv; break;
                case 0x07: inst.op = Opcode::Srav; break;
                case 0x08:
                    inst.op = Opcode::Jr; inst.is_jump = true; inst.has_delay_slot = true;
                    if (inst.rs == 31) inst.is_return = true;
                    break;
                case 0x09:
                    inst.op = Opcode::Jalr; inst.is_jump = true; inst.is_call = true; inst.has_delay_slot = true;
                    break;
                case 0x0C: inst.op = Opcode::Syscall; break;
                case 0x0D: inst.op = Opcode::Break; break;
                case 0x0F: inst.op = Opcode::Sync; break;
                case 0x10: inst.op = Opcode::Mfhi; break;
                case 0x11: inst.op = Opcode::Mthi; break;
                case 0x12: inst.op = Opcode::Mflo; break;
                case 0x13: inst.op = Opcode::Mtlo; break;
                case 0x14: inst.op = Opcode::Dsllv; break;
                case 0x16: inst.op = Opcode::Dsrlv; break;
                case 0x17: inst.op = Opcode::Dsrav; break;
                case 0x18: inst.op = Opcode::Mult; break;
                case 0x19: inst.op = Opcode::Multu; break;
                case 0x1A: inst.op = Opcode::Div; break;
                case 0x1B: inst.op = Opcode::Divu; break;
                case 0x1C: inst.op = Opcode::Dmult; break;
                case 0x1D: inst.op = Opcode::Dmultu; break;
                case 0x1E: inst.op = Opcode::Ddiv; break;
                case 0x1F: inst.op = Opcode::Ddivu; break;
                case 0x20: inst.op = Opcode::Add; break;
                case 0x21: inst.op = Opcode::Addu; break;
                case 0x22: inst.op = Opcode::Sub; break;
                case 0x23: inst.op = Opcode::Subu; break;
                case 0x24: inst.op = Opcode::And; break;
                case 0x25: inst.op = Opcode::Or; break;
                case 0x26: inst.op = Opcode::Xor; break;
                case 0x27: inst.op = Opcode::Nor; break;
                case 0x2A: inst.op = Opcode::Slt; break;
                case 0x2B: inst.op = Opcode::Sltu; break;
                case 0x2C: inst.op = Opcode::Dadd; break;
                case 0x2D: inst.op = Opcode::Daddu; break;
                case 0x2E: inst.op = Opcode::Dsub; break;
                case 0x2F: inst.op = Opcode::Dsubu; break;
                case 0x38: inst.op = Opcode::Dsll; break;
                case 0x3A: inst.op = Opcode::Dsrl; break;
                case 0x3B: inst.op = Opcode::Dsra; break;
                case 0x3C: inst.op = Opcode::Dsll32; break;
                case 0x3E: inst.op = Opcode::Dsrl32; break;
                case 0x3F: inst.op = Opcode::Dsra32; break;
                default: break;
            }
            break;
        }
        case 0x01: { // REGIMM
            inst.is_branch = true; inst.has_delay_slot = true; inst.target = branch_target();
            switch (inst.rt) {
                case 0x00: inst.op = Opcode::Bltz; break;
                case 0x01: inst.op = Opcode::Bgez; break;
                case 0x02: inst.op = Opcode::Bltzl; inst.is_likely = true; break;
                case 0x03: inst.op = Opcode::Bgezl; inst.is_likely = true; break;
                case 0x10: inst.op = Opcode::Bltzal; inst.is_call = true; break;
                case 0x11: inst.op = Opcode::Bgezal; inst.is_call = true; break;
                case 0x12: inst.op = Opcode::Bltzall; inst.is_call = true; inst.is_likely = true; break;
                case 0x13: inst.op = Opcode::Bgezall; inst.is_call = true; inst.is_likely = true; break;
                default: inst.is_branch = false; inst.has_delay_slot = false; break;
            }
            break;
        }
        case 0x02: inst.op = Opcode::J;   inst.is_jump = true; inst.has_delay_slot = true; inst.target = jump_target(); break;
        case 0x03: inst.op = Opcode::Jal; inst.is_jump = true; inst.is_call = true; inst.has_delay_slot = true; inst.target = jump_target(); break;
        case 0x04: inst.op = Opcode::Beq;  inst.is_branch = true; inst.has_delay_slot = true; inst.target = branch_target(); break;
        case 0x05: inst.op = Opcode::Bne;  inst.is_branch = true; inst.has_delay_slot = true; inst.target = branch_target(); break;
        case 0x06: inst.op = Opcode::Blez; inst.is_branch = true; inst.has_delay_slot = true; inst.target = branch_target(); break;
        case 0x07: inst.op = Opcode::Bgtz; inst.is_branch = true; inst.has_delay_slot = true; inst.target = branch_target(); break;
        case 0x08: inst.op = Opcode::Addi; break;
        case 0x09: inst.op = Opcode::Addiu; break;
        case 0x0A: inst.op = Opcode::Slti; break;
        case 0x0B: inst.op = Opcode::Sltiu; break;
        case 0x0C: inst.op = Opcode::Andi; break;
        case 0x0D: inst.op = Opcode::Ori; break;
        case 0x0E: inst.op = Opcode::Xori; break;
        case 0x0F: inst.op = Opcode::Lui; break;
        case 0x10: { // COP0
            if (inst.rs == 0x00) inst.op = Opcode::Mfc0;
            else if (inst.rs == 0x04) inst.op = Opcode::Mtc0;
            else if (inst.rs == 0x10) {
                switch (word & 0x3F) {
                    case 0x01: inst.op = Opcode::Tlbr; break;
                    case 0x02: inst.op = Opcode::Tlbwi; break;
                    case 0x06: inst.op = Opcode::Tlbwr; break;
                    case 0x08: inst.op = Opcode::Tlbp; break;
                    case 0x18: inst.op = Opcode::Eret; break;
                    default: break;
                }
            }
            break;
        }
        case 0x11: { // COP1 (FPU)
            const uint8_t funct = word & 0x3F;
            if (inst.rs == 0x00) inst.op = Opcode::Mfc1;
            else if (inst.rs == 0x01) inst.op = Opcode::Dmfc1;
            else if (inst.rs == 0x02) inst.op = Opcode::Cfc1;
            else if (inst.rs == 0x04) inst.op = Opcode::Mtc1;
            else if (inst.rs == 0x05) inst.op = Opcode::Dmtc1;
            else if (inst.rs == 0x06) inst.op = Opcode::Ctc1;
            else if (inst.rs == 0x08) {
                inst.is_branch = true; inst.has_delay_slot = true; inst.target = branch_target();
                switch (inst.rt & 0x03) {
                    case 0: inst.op = Opcode::Bc1f; break;
                    case 1: inst.op = Opcode::Bc1t; break;
                    case 2: inst.op = Opcode::Bc1fl; inst.is_likely = true; break;
                    case 3: inst.op = Opcode::Bc1tl; inst.is_likely = true; break;
                }
            } else if (inst.rs == 16 || inst.rs == 17 || inst.rs == 20 || inst.rs == 21) {
                inst.fmt = static_cast<FloatFmt>(inst.rs);
                switch (funct) {
                    case 0x00: inst.op = Opcode::AddFmt; break;
                    case 0x01: inst.op = Opcode::SubFmt; break;
                    case 0x02: inst.op = Opcode::MulFmt; break;
                    case 0x03: inst.op = Opcode::DivFmt; break;
                    case 0x04: inst.op = Opcode::SqrtFmt; break;
                    case 0x05: inst.op = Opcode::AbsFmt; break;
                    case 0x06: inst.op = Opcode::MovFmt; break;
                    case 0x07: inst.op = Opcode::NegFmt; break;
                    case 0x08: inst.op = Opcode::RoundLFmt; break;
                    case 0x09: inst.op = Opcode::TruncLFmt; break;
                    case 0x0A: inst.op = Opcode::CeilLFmt; break;
                    case 0x0B: inst.op = Opcode::FloorLFmt; break;
                    case 0x0C: inst.op = Opcode::RoundWFmt; break;
                    case 0x0D: inst.op = Opcode::TruncWFmt; break;
                    case 0x0E: inst.op = Opcode::CeilWFmt; break;
                    case 0x0F: inst.op = Opcode::FloorWFmt; break;
                    case 0x20: inst.op = Opcode::CvtSFmt; break;
                    case 0x21: inst.op = Opcode::CvtDFmt; break;
                    case 0x24: inst.op = Opcode::CvtWFmt; break;
                    case 0x25: inst.op = Opcode::CvtLFmt; break;
                    default: if ((funct & 0x30) == 0x30) inst.op = Opcode::CFmt; break;
                }
            }
            break;
        }
        case 0x14: inst.op = Opcode::Beql;  inst.is_branch = true; inst.is_likely = true; inst.has_delay_slot = true; inst.target = branch_target(); break;
        case 0x15: inst.op = Opcode::Bnel;  inst.is_branch = true; inst.is_likely = true; inst.has_delay_slot = true; inst.target = branch_target(); break;
        case 0x16: inst.op = Opcode::Blezl; inst.is_branch = true; inst.is_likely = true; inst.has_delay_slot = true; inst.target = branch_target(); break;
        case 0x17: inst.op = Opcode::Bgtzl; inst.is_branch = true; inst.is_likely = true; inst.has_delay_slot = true; inst.target = branch_target(); break;
        case 0x18: inst.op = Opcode::Daddi; break;
        case 0x19: inst.op = Opcode::Daddiu; break;
        case 0x1A: inst.op = Opcode::Ldl; break;
        case 0x1B: inst.op = Opcode::Ldr; break;
        case 0x20: inst.op = Opcode::Lb; break;
        case 0x21: inst.op = Opcode::Lh; break;
        case 0x22: inst.op = Opcode::Lwl; break;
        case 0x23: inst.op = Opcode::Lw; break;
        case 0x24: inst.op = Opcode::Lbu; break;
        case 0x25: inst.op = Opcode::Lhu; break;
        case 0x26: inst.op = Opcode::Lwr; break;
        case 0x27: inst.op = Opcode::Lwu; break;
        case 0x28: inst.op = Opcode::Sb; break;
        case 0x29: inst.op = Opcode::Sh; break;
        case 0x2A: inst.op = Opcode::Swl; break;
        case 0x2B: inst.op = Opcode::Sw; break;
        case 0x2C: inst.op = Opcode::Sdl; break;
        case 0x2D: inst.op = Opcode::Sdr; break;
        case 0x2E: inst.op = Opcode::Swr; break;
        case 0x2F: inst.op = Opcode::Cache; break;
        case 0x30: inst.op = Opcode::Ll; break;
        case 0x31: inst.op = Opcode::Lwc1; break;
        case 0x34: inst.op = Opcode::Lld; break;
        case 0x35: inst.op = Opcode::Ldc1; break;
        case 0x37: inst.op = Opcode::Ld; break;
        case 0x38: inst.op = Opcode::Sc; break;
        case 0x39: inst.op = Opcode::Swc1; break;
        case 0x3C: inst.op = Opcode::Scd; break;
        case 0x3D: inst.op = Opcode::Sdc1; break;
        case 0x3F: inst.op = Opcode::Sd; break;
        default: break;
    }
    return inst;
}

std::string Instruction::disassemble() const {
    if (raw == 0) return "nop";
    switch (op) {
        case Opcode::Addiu: return std::format("addiu ${}, ${}, {:#x}", gpr_name(rt), gpr_name(rs), imm);
        case Opcode::Lui:   return std::format("lui ${}, {:#06x}", gpr_name(rt), uimm);
        case Opcode::Ori:   return std::format("ori ${}, ${}, {:#06x}", gpr_name(rt), gpr_name(rs), uimm);
        case Opcode::Lw:    return std::format("lw ${}, {:#x}(${})", gpr_name(rt), imm, gpr_name(rs));
        case Opcode::Sw:    return std::format("sw ${}, {:#x}(${})", gpr_name(rt), imm, gpr_name(rs));
        case Opcode::Jal:   return std::format("jal {:#010x}", target);
        case Opcode::J:     return std::format("j {:#010x}", target);
        case Opcode::Jr:    return std::format("jr ${}", gpr_name(rs));
        case Opcode::Beq:   return std::format("beq ${}, ${}, {:#010x}", gpr_name(rs), gpr_name(rt), target);
        case Opcode::Bne:   return std::format("bne ${}, ${}, {:#010x}", gpr_name(rs), gpr_name(rt), target);
        default:            return std::format("op_{} (raw={:#010x})", static_cast<uint16_t>(op), raw);
    }
}

} // namespace n64::mips

