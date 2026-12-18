#pragma once
#include "ports.hpp"
#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <string>

namespace wse {
using Mask = std::uint64_t;
constexpr Mask bit(unsigned n) { return Mask{1} << n; }

inline void check(bool ok, const std::string &message) {
  if (!ok)
    throw std::runtime_error(message);
}

enum Kind { Idle, Get, Put, Compute, WaitEvent, ReleaseEvent, WaitAll };
struct Add {
  unsigned lhs, rhs, dst, bytes;
};
inline void check_add(const Add &a) {
  check(a.bytes && !(a.bytes % 4), "ADD requires complete FP32 words");
  for (auto addr : {a.lhs, a.rhs, a.dst})
    check(!(addr % 4) && Mask{addr} + a.bytes <= bit(32),
          "unaligned or out-of-range ADD operand");

  for (auto src : {a.lhs, a.rhs})
    check(src == a.dst || Mask{src} + a.bytes <= a.dst ||
              Mask{a.dst} + a.bytes <= src,
          "misaligned in-place ADD");
}
} // namespace wse
