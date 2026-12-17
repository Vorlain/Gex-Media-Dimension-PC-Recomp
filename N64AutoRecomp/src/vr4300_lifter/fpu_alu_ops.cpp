#include "vr4300_lifter/fpu_alu_ops.hpp"
#include <format>

namespace n64::lifter {

std::optional<std::string> translate_extended_op(const mips::Instruction& inst) {
    using mips::Opcode;
    using mips::FloatFmt;
    const auto sext32 = [](const std::string& e) {
        return std::format("static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>({})))", e);
    };
    const auto fsrc_as_f64 = [&](uint8_t reg) {
        return (inst.fmt == FloatFmt::S)
            ? std::format("static_cast<double>(ctx.fpr_f32({}))", reg)
            : std::format("ctx.fpr_f64({})", reg);
    };

    switch (inst.op) {
        // 64-bit integer sub & variable/64-bit shifts
        case Opcode::Dsub:
        case Opcode::Dsubu: return inst.rd == 0 ? "    // nop" : std::format("    ctx.r[{}] = ctx.r[{}] - ctx.r[{}];", inst.rd, inst.rs, inst.rt);
        case Opcode::Sllv:  return inst.rd == 0 ? "    // nop" : std::format("    ctx.r[{}] = {};", inst.rd, sext32(std::format("static_cast<uint32_t>(ctx.r[{}]) << (ctx.r[{}] & 31)", inst.rt, inst.rs)));
        case Opcode::Srlv:  return inst.rd == 0 ? "    // nop" : std::format("    ctx.r[{}] = {};", inst.rd, sext32(std::format("static_cast<uint32_t>(ctx.r[{}]) >> (ctx.r[{}] & 31)", inst.rt, inst.rs)));
        case Opcode::Srav:  return inst.rd == 0 ? "    // nop" : std::format("    ctx.r[{}] = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(ctx.r[{}]) >> (ctx.r[{}] & 31)));", inst.rd, inst.rt, inst.rs);
        case Opcode::Dsll:  return inst.rd == 0 ? "    // nop" : std::format("    ctx.r[{}] = ctx.r[{}] << {};", inst.rd, inst.rt, inst.sa);
        case Opcode::Dsrl:  return inst.rd == 0 ? "    // nop" : std::format("    ctx.r[{}] = ctx.r[{}] >> {};", inst.rd, inst.rt, inst.sa);
        case Opcode::Dsra:  return inst.rd == 0 ? "    // nop" : std::format("    ctx.r[{}] = static_cast<uint64_t>(static_cast<int64_t>(ctx.r[{}]) >> {});", inst.rd, inst.rt, inst.sa);
        case Opcode::Dsllv: return inst.rd == 0 ? "    // nop" : std::format("    ctx.r[{}] = ctx.r[{}] << (ctx.r[{}] & 63);", inst.rd, inst.rt, inst.rs);
        case Opcode::Dsrlv: return inst.rd == 0 ? "    // nop" : std::format("    ctx.r[{}] = ctx.r[{}] >> (ctx.r[{}] & 63);", inst.rd, inst.rt, inst.rs);
        case Opcode::Dsrav: return inst.rd == 0 ? "    // nop" : std::format("    ctx.r[{}] = static_cast<uint64_t>(static_cast<int64_t>(ctx.r[{}]) >> (ctx.r[{}] & 63));", inst.rd, inst.rt, inst.rs);
        case Opcode::Dsll32:return inst.rd == 0 ? "    // nop" : std::format("    ctx.r[{}] = ctx.r[{}] << ({} + 32);", inst.rd, inst.rt, inst.sa);
        case Opcode::Dsrl32:return inst.rd == 0 ? "    // nop" : std::format("    ctx.r[{}] = ctx.r[{}] >> ({} + 32);", inst.rd, inst.rt, inst.sa);
        case Opcode::Dsra32:return inst.rd == 0 ? "    // nop" : std::format("    ctx.r[{}] = static_cast<uint64_t>(static_cast<int64_t>(ctx.r[{}]) >> ({} + 32));", inst.rd, inst.rt, inst.sa);

        // Multiply / Divide & HI/LO
        case Opcode::Mult:  return std::format("    {{ int64_t p = static_cast<int64_t>(static_cast<int32_t>(ctx.r[{}])) * static_cast<int32_t>(ctx.r[{}]); ctx.lo = {}; ctx.hi = {}; }}", inst.rs, inst.rt, sext32("static_cast<uint32_t>(p)"), sext32("static_cast<uint32_t>(static_cast<uint64_t>(p) >> 32)"));
        case Opcode::Multu: return std::format("    {{ uint64_t p = static_cast<uint64_t>(static_cast<uint32_t>(ctx.r[{}])) * static_cast<uint32_t>(ctx.r[{}]); ctx.lo = {}; ctx.hi = {}; }}", inst.rs, inst.rt, sext32("static_cast<uint32_t>(p)"), sext32("static_cast<uint32_t>(p >> 32)"));
        case Opcode::Dmult: return std::format("    ctx.dmult(static_cast<int64_t>(ctx.r[{}]), static_cast<int64_t>(ctx.r[{}]));", inst.rs, inst.rt);
        case Opcode::Dmultu:return std::format("    ctx.dmultu(ctx.r[{}], ctx.r[{}]);", inst.rs, inst.rt);
        case Opcode::Div:   return std::format("    if (static_cast<int32_t>(ctx.r[{}]) != 0) {{ ctx.lo = {}; ctx.hi = {}; }}", inst.rt, sext32(std::format("static_cast<int32_t>(ctx.r[{}]) / static_cast<int32_t>(ctx.r[{}])", inst.rs, inst.rt)), sext32(std::format("static_cast<int32_t>(ctx.r[{}]) % static_cast<int32_t>(ctx.r[{}])", inst.rs, inst.rt)));
        case Opcode::Divu:  return std::format("    if (static_cast<uint32_t>(ctx.r[{}]) != 0) {{ ctx.lo = {}; ctx.hi = {}; }}", inst.rt, sext32(std::format("static_cast<uint32_t>(ctx.r[{}]) / static_cast<uint32_t>(ctx.r[{}])", inst.rs, inst.rt)), sext32(std::format("static_cast<uint32_t>(ctx.r[{}]) % static_cast<uint32_t>(ctx.r[{}])", inst.rs, inst.rt)));
        case Opcode::Ddiv:  return std::format("    if (static_cast<int64_t>(ctx.r[{}]) != 0) {{ ctx.lo = static_cast<uint64_t>(static_cast<int64_t>(ctx.r[{}]) / static_cast<int64_t>(ctx.r[{}])); ctx.hi = static_cast<uint64_t>(static_cast<int64_t>(ctx.r[{}]) % static_cast<int64_t>(ctx.r[{}])); }}", inst.rt, inst.rs, inst.rt, inst.rs, inst.rt);
        case Opcode::Ddivu: return std::format("    if (ctx.r[{}] != 0) {{ ctx.lo = ctx.r[{}] / ctx.r[{}]; ctx.hi = ctx.r[{}] % ctx.r[{}]; }}", inst.rt, inst.rs, inst.rt, inst.rs, inst.rt);
        case Opcode::Mfhi:  return inst.rd == 0 ? "    // nop" : std::format("    ctx.r[{}] = ctx.hi;", inst.rd);
        case Opcode::Mflo:  return inst.rd == 0 ? "    // nop" : std::format("    ctx.r[{}] = ctx.lo;", inst.rd);
        case Opcode::Mthi:  return std::format("    ctx.hi = ctx.r[{}];", inst.rs);
        case Opcode::Mtlo:  return std::format("    ctx.lo = ctx.r[{}];", inst.rs);

        // System / Cache / COP0
        case Opcode::Syscall: return "    // syscall";
        case Opcode::Break:   return "    // break";
        case Opcode::Sync:    return "    // sync";
        case Opcode::Cache:   return "    // cache";
        case Opcode::Mfc0:
            if (inst.rt == 0) return "    // nop";
            if (inst.rd == 9) return std::format("    ctx.r[{}] = {};", inst.rt, sext32("n64_rt::global_runtime().read_cp0_count()"));
            return std::format("    ctx.r[{}] = 0;", inst.rt);
        case Opcode::Mtc0:
        case Opcode::Eret:
        case Opcode::Tlbp:
        case Opcode::Tlbr:
        case Opcode::Tlbwi:
        case Opcode::Tlbwr:   return "    // cop0";

        // 64-bit Loads & Stores
        case Opcode::Ld:    return inst.rt == 0 ? "    // nop" : std::format("    ctx.r[{}] = n64_rt::mem_read<uint64_t>(ctx, static_cast<uint32_t>(ctx.r[{}]) + {});", inst.rt, inst.rs, inst.imm);
        case Opcode::Sd:    return std::format("    n64_rt::mem_write<uint64_t>(ctx, static_cast<uint32_t>(ctx.r[{}]) + {}, ctx.r[{}]);", inst.rs, inst.imm, inst.rt);

        // COP1 Floating Point Loads, Stores & Moves (VR4300 FR=0 paired 32-bit FGRs)
        case Opcode::Lwc1:  return std::format("    ctx.set_fpr_u32({}, n64_rt::mem_read<uint32_t>(ctx, static_cast<uint32_t>(ctx.r[{}]) + {}));", inst.ft, inst.rs, inst.imm);
        case Opcode::Swc1:  return std::format("    n64_rt::mem_write<uint32_t>(ctx, static_cast<uint32_t>(ctx.r[{}]) + {}, ctx.fpr_u32({}));", inst.rs, inst.imm, inst.ft);
        case Opcode::Ldc1:  return std::format("    ctx.set_fpr_u64({}, n64_rt::mem_read<uint64_t>(ctx, static_cast<uint32_t>(ctx.r[{}]) + {}));", inst.ft, inst.rs, inst.imm);
        case Opcode::Sdc1:  return std::format("    n64_rt::mem_write<uint64_t>(ctx, static_cast<uint32_t>(ctx.r[{}]) + {}, ctx.fpr_u64({}));", inst.rs, inst.imm, inst.ft);
        case Opcode::Mfc1:  return inst.rt == 0 ? "    // nop" : std::format("    ctx.r[{}] = {};", inst.rt, sext32(std::format("ctx.fpr_u32({})", inst.fs)));
        case Opcode::Dmfc1: return inst.rt == 0 ? "    // nop" : std::format("    ctx.r[{}] = ctx.fpr_u64({});", inst.rt, inst.fs);
        case Opcode::Mtc1:  return std::format("    ctx.set_fpr_u32({}, static_cast<uint32_t>(ctx.r[{}]));", inst.fs, inst.rt);
        case Opcode::Dmtc1: return std::format("    ctx.set_fpr_u64({}, ctx.r[{}]);", inst.fs, inst.rt);
        case Opcode::Cfc1:  return inst.rt == 0 ? "    // nop" : std::format("    ctx.r[{}] = {};", inst.rt, sext32("ctx.fcr31"));
        case Opcode::Ctc1:  return std::format("    {{ ctx.fcr31 = static_cast<uint32_t>(ctx.r[{}]); ctx.cp1_cond = ((ctx.fcr31 >> 23) & 1u) != 0; }}", inst.rt);

        // COP1 Arithmetic
        case Opcode::AddFmt:
            return (inst.fmt == FloatFmt::S)
                ? std::format("    ctx.set_fpr_f32({}, ctx.fpr_f32({}) + ctx.fpr_f32({}));", inst.fd, inst.fs, inst.ft)
                : std::format("    ctx.set_fpr_f64({}, ctx.fpr_f64({}) + ctx.fpr_f64({}));", inst.fd, inst.fs, inst.ft);
        case Opcode::SubFmt:
            return (inst.fmt == FloatFmt::S)
                ? std::format("    ctx.set_fpr_f32({}, ctx.fpr_f32({}) - ctx.fpr_f32({}));", inst.fd, inst.fs, inst.ft)
                : std::format("    ctx.set_fpr_f64({}, ctx.fpr_f64({}) - ctx.fpr_f64({}));", inst.fd, inst.fs, inst.ft);
        case Opcode::MulFmt:
            return (inst.fmt == FloatFmt::S)
                ? std::format("    ctx.set_fpr_f32({}, ctx.fpr_f32({}) * ctx.fpr_f32({}));", inst.fd, inst.fs, inst.ft)
                : std::format("    ctx.set_fpr_f64({}, ctx.fpr_f64({}) * ctx.fpr_f64({}));", inst.fd, inst.fs, inst.ft);
        case Opcode::DivFmt:
            return (inst.fmt == FloatFmt::S)
                ? std::format("    ctx.set_fpr_f32({}, ctx.fpr_f32({}) / ctx.fpr_f32({}));", inst.fd, inst.fs, inst.ft)
                : std::format("    ctx.set_fpr_f64({}, ctx.fpr_f64({}) / ctx.fpr_f64({}));", inst.fd, inst.fs, inst.ft);
        case Opcode::SqrtFmt:
            return (inst.fmt == FloatFmt::S)
                ? std::format("    ctx.set_fpr_f32({}, std::sqrt(ctx.fpr_f32({})));", inst.fd, inst.fs)
                : std::format("    ctx.set_fpr_f64({}, std::sqrt(ctx.fpr_f64({})));", inst.fd, inst.fs);
        case Opcode::AbsFmt:
            return (inst.fmt == FloatFmt::S)
                ? std::format("    ctx.set_fpr_f32({}, std::fabs(ctx.fpr_f32({})));", inst.fd, inst.fs)
                : std::format("    ctx.set_fpr_f64({}, std::fabs(ctx.fpr_f64({})));", inst.fd, inst.fs);
        case Opcode::MovFmt:
            return (inst.fmt == FloatFmt::S)
                ? std::format("    ctx.set_fpr_u32({}, ctx.fpr_u32({}));", inst.fd, inst.fs)
                : std::format("    ctx.set_fpr_u64({}, ctx.fpr_u64({}));", inst.fd, inst.fs);
        case Opcode::NegFmt:
            return (inst.fmt == FloatFmt::S)
                ? std::format("    ctx.set_fpr_f32({}, -ctx.fpr_f32({}));", inst.fd, inst.fs)
                : std::format("    ctx.set_fpr_f64({}, -ctx.fpr_f64({}));", inst.fd, inst.fs);

        // COP1 Format Conversions
        case Opcode::CvtSFmt:
            if (inst.fmt == FloatFmt::W)
                return std::format("    ctx.set_fpr_f32({}, static_cast<float>(static_cast<int32_t>(ctx.fpr_u32({}))));", inst.fd, inst.fs);
            if (inst.fmt == FloatFmt::L)
                return std::format("    ctx.set_fpr_f32({}, static_cast<float>(static_cast<int64_t>(ctx.fpr_u64({}))));", inst.fd, inst.fs);
            return std::format("    ctx.set_fpr_f32({}, static_cast<float>(ctx.fpr_f64({})));", inst.fd, inst.fs);

        case Opcode::CvtDFmt:
            if (inst.fmt == FloatFmt::W)
                return std::format("    ctx.set_fpr_f64({}, static_cast<double>(static_cast<int32_t>(ctx.fpr_u32({}))));", inst.fd, inst.fs);
            if (inst.fmt == FloatFmt::L)
                return std::format("    ctx.set_fpr_f64({}, static_cast<double>(static_cast<int64_t>(ctx.fpr_u64({}))));", inst.fd, inst.fs);
            return std::format("    ctx.set_fpr_f64({}, static_cast<double>(ctx.fpr_f32({})));", inst.fd, inst.fs);

        case Opcode::RoundWFmt: return std::format("    ctx.set_fpr_u32({}, static_cast<uint32_t>(static_cast<int32_t>(std::nearbyint({}))));", inst.fd, fsrc_as_f64(inst.fs));
        case Opcode::TruncWFmt: return std::format("    ctx.set_fpr_u32({}, static_cast<uint32_t>(static_cast<int32_t>({})));", inst.fd, fsrc_as_f64(inst.fs));
        case Opcode::CeilWFmt:  return std::format("    ctx.set_fpr_u32({}, static_cast<uint32_t>(static_cast<int32_t>(std::ceil({}))));", inst.fd, fsrc_as_f64(inst.fs));
        case Opcode::FloorWFmt: return std::format("    ctx.set_fpr_u32({}, static_cast<uint32_t>(static_cast<int32_t>(std::floor({}))));", inst.fd, fsrc_as_f64(inst.fs));
        case Opcode::CvtWFmt:   return std::format("    ctx.set_fpr_u32({}, ctx.cvt_w({}));", inst.fd, fsrc_as_f64(inst.fs));

        case Opcode::RoundLFmt: return std::format("    ctx.set_fpr_u64({}, static_cast<uint64_t>(static_cast<int64_t>(std::nearbyint({}))));", inst.fd, fsrc_as_f64(inst.fs));
        case Opcode::TruncLFmt: return std::format("    ctx.set_fpr_u64({}, static_cast<uint64_t>(static_cast<int64_t>({})));", inst.fd, fsrc_as_f64(inst.fs));
        case Opcode::CeilLFmt:  return std::format("    ctx.set_fpr_u64({}, static_cast<uint64_t>(static_cast<int64_t>(std::ceil({}))));", inst.fd, fsrc_as_f64(inst.fs));
        case Opcode::FloorLFmt: return std::format("    ctx.set_fpr_u64({}, static_cast<uint64_t>(static_cast<int64_t>(std::floor({}))));", inst.fd, fsrc_as_f64(inst.fs));
        case Opcode::CvtLFmt:   return std::format("    ctx.set_fpr_u64({}, ctx.cvt_l({}));", inst.fd, fsrc_as_f64(inst.fs));

        // COP1 Floating-Point Compare (all 16 MIPS condition codes: unord | eq | lt)
        case Opcode::CFmt: {
            const uint8_t cond = static_cast<uint8_t>(inst.raw & 0x0Fu);
            return std::format("    ctx.eval_fpu_cond({}, {}, {:#04x}u);",
                               fsrc_as_f64(inst.fs), fsrc_as_f64(inst.ft), cond);
        }

        default:
            return std::nullopt;
    }
}

} // namespace n64::lifter
