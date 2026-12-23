#pragma once
#include "ports.hpp"
#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>

namespace wse {
using Mask = std::uint64_t;
constexpr Mask bit(unsigned n) { return Mask{1} << n; }

inline void check(bool ok, const std::string &message) {
  if (!ok)
    throw std::runtime_error(message);
}

// PE encoding. Opcode 0 is a bubble. Preserve all operands in the trace
// record even when the one-cycle unit only needs the instruction ticket.
constexpr std::array<std::string_view, 20> opcodes = {
    "",        "TLOAD",       "TSTORE",        "TMOV",
    "TMATMUL", "TMATMUL_ACC", "TADD",          "TADDS",
    "TMUL",    "TSUB",        "TMAX",          "TDUP",
    "TEXP",    "TMULS",       "TROWMAX",       "TROWEXPANDSUB",
    "TROWSUM", "TCVT",        "TROWEXPANDMUL", "TROWEXPANDDIV"};

enum Kind { Idle, Get, Put, WaitEvent, ReleaseEvent, WaitAll };
} // namespace wse
