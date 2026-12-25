#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace n64::mips {

enum class Opcode : uint16_t {
    Invalid = 0,
    Add, Addu, Addi, Addiu, Sub, Subu,
    Dadd, Daddu, Daddi, Daddiu, Dsub, Dsubu,
    And, Andi, Or, Ori, Xor, Xori, Nor, Lui,
    Slt, Sltu, Slti, Sltiu,
    Sll, Srl, Sra, Sllv, Srlv, Srav,
    Dsll, Dsrl, Dsra, Dsllv, Dsrlv, Dsrav, Dsll32, Dsrl32, Dsra32,
    Mult, Multu, Dmult, Dmultu, Div, Divu, Ddiv, Ddivu,
    Mfhi, Mthi, Mflo, Mtlo,
    Lb, Lbu, Lh, Lhu, Lw, Lwu, Ld, Lwl, Lwr, Ldl, Ldr,
    Sb, Sh, Sw, Sd, Swl, Swr, Sdl, Sdr,
    Ll, Lld, Sc, Scd,
    Beq, Bne, Blez, Bgtz, Bltz, Bgez, Bltzal, Bgezal,
    Beql, Bnel, Blezl, Bgtzl, Bltzl, Bgezl, Bltzall, Bgezall,
    J, Jal, Jr, Jalr,
    Syscall, Break, Sync, Cache,
    Mfc0, Mtc0, Eret, Tlbp, Tlbr, Tlbwi, Tlbwr,
    Mfc1, Dmfc1, Mtc1, Dmtc1, Cfc1, Ctc1,
    Bc1f, Bc1t, Bc1fl, Bc1tl,
    Lwc1, Ldc1, Swc1, Sdc1,
    AddFmt, SubFmt, MulFmt, DivFmt, SqrtFmt, AbsFmt, MovFmt, NegFmt,
    RoundLFmt, TruncLFmt, CeilLFmt, FloorLFmt,
    RoundWFmt, TruncWFmt, CeilWFmt, FloorWFmt,
    CvtSFmt, CvtDFmt, CvtWFmt, CvtLFmt, CFmt
};

enum class FloatFmt : uint8_t { None = 0, S = 16, D = 17, W = 20, L = 21 };

struct Instruction {
    uint32_t address = 0;
    uint32_t raw = 0;
    Opcode op = Opcode::Invalid;
    FloatFmt fmt = FloatFmt::None;

    uint8_t rs = 0, rt = 0, rd = 0, sa = 0;
    uint8_t fs = 0, ft = 0, fd = 0;

    int16_t imm = 0;
    uint16_t uimm = 0;
    uint32_t target = 0;

    bool is_branch = false;
    bool is_jump = false;
    bool is_call = false;
    bool is_return = false;
    bool is_likely = false;
    bool has_delay_slot = false;

    [[nodiscard]] std::string disassemble() const;
};

[[nodiscard]] Instruction decode_instruction(uint32_t word, uint32_t pc);
[[nodiscard]] std::string_view gpr_name(uint8_t reg);

} // namespace n64::mips
