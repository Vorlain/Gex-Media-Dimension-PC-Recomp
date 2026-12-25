#pragma once
#include "n64_analyzer/vr4300_decoder.hpp"
#include <optional>
#include <string>

namespace n64::lifter {
// Translates COP1 FPU, MULT/DIV, variable shifts, and 64-bit LD/SD ops
[[nodiscard]] std::optional<std::string> translate_extended_op(const mips::Instruction& inst);
} // namespace n64::lifter
