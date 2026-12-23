// SPDX-License-Identifier: BSD-3-Clause
// Reused hardware value representation from the existing primitive library.
#pragma once

#include "gfsim/bits.h"

#include <stdexcept>

namespace gfsim {

class FourStateViolation final : public std::runtime_error {
public:
  using std::runtime_error::runtime_error;
};

namespace detail {

// Walk each affected destination word once. All representation planes use
// the same bit positions and masks.
template <unsigned Width, unsigned N, class Apply>
void assignPackedSlice(unsigned low, Apply apply) noexcept {
  static_assert(N <= Width);
  if (low > Width - N)
    return;
  if constexpr (N <= Bits<Width>::kWordBits) {
    // A single source word touches at most two destination words.
    const auto word = low / Bits<Width>::kWordBits;
    const auto shift = low % Bits<Width>::kWordBits;
    constexpr auto mask = Bits<N>::ones().word(0);
    auto update = [&](Bits<Width> &target, const Bits<N> &input) {
      const auto value = input.word(0);
      const auto firstMask = mask << shift;
      target.setWord(word, (target.word(word) & ~firstMask) |
                               ((value & mask) << shift));
      if (N > Bits<Width>::kWordBits - shift) {
        const auto remaining = Bits<Width>::kWordBits - shift;
        const auto secondMask = mask >> remaining;
        target.setWord(word + 1, (target.word(word + 1) & ~secondMask) |
                                     ((value & mask) >> remaining));
      }
    };
    apply(update);
    return;
  }
  unsigned position = 0;
  while (position < N) {
    unsigned destinationBit = low + position;
    unsigned destinationWord = destinationBit / 64;
    unsigned destinationOffset = destinationBit % 64;
    unsigned count = N - position;
    if (count > 64 - destinationOffset)
      count = 64 - destinationOffset;
    const std::uint64_t bits =
        count == 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << count) - 1;
    const std::uint64_t mask = bits << destinationOffset;
    auto update = [&](Bits<Width> &target, const Bits<N> &input) {
      unsigned sourceOffset = position % 64;
      auto word = input.word(position / 64) >> sourceOffset;
      if (sourceOffset && sourceOffset + count > 64)
        word |= input.word(position / 64 + 1) << (64 - sourceOffset);
      target.setWord(destinationWord, (target.word(destinationWord) & ~mask) |
                                          ((word & bits) << destinationOffset));
    };
    apply(update);
    position += count;
  }
}

} // namespace detail

#if defined(PYC_GFSIM_TWO_STATE)
// The experimental binary build keeps the typed value API. It resolves
// unspecified bits to zero at construction and stores only the value plane.
// Translation units exchanging these types must use the same build mode.
template <unsigned Width> class FourState final {
public:
  using Mask = Bits<Width>;

  static constexpr FourState known(Mask value) noexcept {
    return FourState(value);
  }
  static constexpr FourState unknown(Mask = {}) noexcept {
    return known({});
  }
  static constexpr FourState highImpedance(Mask = {}) noexcept {
    return known({});
  }
  static FourState fromMasks(Mask value, Mask knownMask, Mask zMask) {
    if ((knownMask & zMask) != Mask{})
      throw std::invalid_argument("four-state masks require (known & z) == 0");
    return known(value & knownMask);
  }

  constexpr const Mask &value() const noexcept { return value_; }
  constexpr const Mask &knownMask() const noexcept { return allKnown_; }
  constexpr const Mask &zMask() const noexcept { return noZ_; }
  constexpr bool isFullyKnown() const noexcept { return true; }
  constexpr bool invariantHolds() const noexcept { return true; }

  template <unsigned N>
  void assignSlice(unsigned low, const FourState<N> &source) noexcept {
    detail::assignPackedSlice<Width, N>(
        low, [&](const auto &update) { update(value_, source.value()); });
  }

  bool parityEquivalent(const FourState &other) const {
    return value_ == other.value_;
  }

private:
  explicit constexpr FourState(Mask value) noexcept : value_(value) {}

  static constexpr Mask allKnown_ = Mask::ones();
  static constexpr Mask noZ_{};
  Mask value_{};
};
#else
template <unsigned Width> class FourState final {
public:
  using Mask = Bits<Width>;

  static FourState known(Mask value) {
    return FourState(value, Mask::ones(), Mask{0});
  }
  static FourState unknown(Mask value = Mask{0}) {
    return FourState(value, Mask{0}, Mask{0});
  }
  static FourState highImpedance(Mask value = Mask{0}) {
    return FourState(value, Mask{0}, Mask::ones());
  }
  static FourState fromMasks(Mask value, Mask knownMask, Mask zMask) {
    auto result = FourState(value, knownMask, zMask);
    if (!result.invariantHolds())
      throw std::invalid_argument("four-state masks require (known & z) == 0");
    return result;
  }

  const Mask &value() const { return value_; }
  const Mask &knownMask() const { return knownMask_; }
  const Mask &zMask() const { return zMask_; }

  // A fully known value cannot also have any Z bits by construction.
  bool isFullyKnown() const { return knownMask_ == Mask::ones(); }
  bool invariantHolds() const { return (knownMask_ & zMask_) == Mask{0}; }

  // Update only the words touched by a verified field assignment. This is a
  // value-buffer operation, never a write to a leaf's committed state.
  template <unsigned N>
  void assignSlice(unsigned low, const FourState<N> &source) noexcept {
    detail::assignPackedSlice<Width, N>(low, [&](const auto &update) {
      update(value_, source.value());
      update(knownMask_, source.knownMask());
      update(zMask_, source.zMask());
    });
  }

  bool parityEquivalent(const FourState &other) const {
    if (!invariantHolds() || !other.invariantHolds() ||
        knownMask_ != other.knownMask_ || zMask_ != other.zMask_)
      return false;
    return ((value_ ^ other.value_) & knownMask_) == Mask{0};
  }

private:
  template <unsigned W>
  friend FourState<W> select(const FourState<1> &, const FourState<W> &,
                             const FourState<W> &) noexcept;
  template <unsigned Out, unsigned In>
  friend FourState<Out> extract(const FourState<In> &, unsigned) noexcept;

  // Internal construction requires disjoint masks.
  FourState(Mask value, Mask knownMask, Mask zMask) noexcept
      : value_(value), knownMask_(knownMask), zMask_(zMask) {}

  Mask value_{};
  Mask knownMask_{};
  Mask zMask_{};
};
#endif

// Finite hardware operators. They preserve knownness/Z where Verilog does,
// and never use unchecked host shifts, arithmetic conversions or division.
// Arithmetic widths/truncation are chosen by verified ACIR, not by these
// helpers.
template <unsigned W> FourState<W> bit_not(const FourState<W> &value) noexcept {
#if defined(PYC_GFSIM_TWO_STATE)
  return FourState<W>::known(~value.value());
#else
  return FourState<W>::fromMasks(~value.value(), value.knownMask(), Bits<W>{0});
#endif
}

template <unsigned W>
FourState<W> bit_and(const FourState<W> &lhs,
                     const FourState<W> &rhs) noexcept {
#if defined(PYC_GFSIM_TWO_STATE)
  return FourState<W>::known(lhs.value() & rhs.value());
#else
  const auto zero =
      (lhs.knownMask() & ~lhs.value()) | (rhs.knownMask() & ~rhs.value());
  const auto one =
      lhs.knownMask() & lhs.value() & rhs.knownMask() & rhs.value();
  return FourState<W>::fromMasks(lhs.value() & rhs.value(), zero | one,
                                 Bits<W>{0});
#endif
}

template <unsigned W>
FourState<W> bit_or(const FourState<W> &lhs, const FourState<W> &rhs) noexcept {
#if defined(PYC_GFSIM_TWO_STATE)
  return FourState<W>::known(lhs.value() | rhs.value());
#else
  const auto one =
      (lhs.knownMask() & lhs.value()) | (rhs.knownMask() & rhs.value());
  const auto zero =
      lhs.knownMask() & ~lhs.value() & rhs.knownMask() & ~rhs.value();
  return FourState<W>::fromMasks(lhs.value() | rhs.value(), zero | one,
                                 Bits<W>{0});
#endif
}

template <unsigned W>
FourState<W> bit_xor(const FourState<W> &lhs,
                     const FourState<W> &rhs) noexcept {
#if defined(PYC_GFSIM_TWO_STATE)
  return FourState<W>::known(lhs.value() ^ rhs.value());
#else
  return FourState<W>::fromMasks(lhs.value() ^ rhs.value(),
                                 lhs.knownMask() & rhs.knownMask(), Bits<W>{0});
#endif
}

template <unsigned W>
FourState<W> add(const FourState<W> &lhs, const FourState<W> &rhs) noexcept {
  if (!lhs.isFullyKnown() || !rhs.isFullyKnown())
    return FourState<W>::unknown();
  return FourState<W>::known(lhs.value() + rhs.value());
}

template <unsigned W>
FourState<W> sub(const FourState<W> &lhs, const FourState<W> &rhs) noexcept {
  if (!lhs.isFullyKnown() || !rhs.isFullyKnown())
    return FourState<W>::unknown();
  return FourState<W>::known(lhs.value() - rhs.value());
}

template <unsigned W>
FourState<W> mul(const FourState<W> &lhs, const FourState<W> &rhs) noexcept {
  if (!lhs.isFullyKnown() || !rhs.isFullyKnown())
    return FourState<W>::unknown();
  return FourState<W>::known(lhs.value() * rhs.value());
}

template <unsigned W>
FourState<W> udiv(const FourState<W> &lhs, const FourState<W> &rhs) noexcept {
  if (!lhs.isFullyKnown() || !rhs.isFullyKnown() || rhs.value() == Bits<W>{0})
    return FourState<W>::unknown();
  return FourState<W>::known(udiv<W>(lhs.value(), rhs.value()));
}

template <unsigned W>
FourState<W> urem(const FourState<W> &lhs, const FourState<W> &rhs) noexcept {
  if (!lhs.isFullyKnown() || !rhs.isFullyKnown() || rhs.value() == Bits<W>{0})
    return FourState<W>::unknown();
  return FourState<W>::known(urem<W>(lhs.value(), rhs.value()));
}

enum class ComparePredicate {
  EQ,
  NE,
  ULT,
  ULE,
  UGT,
  UGE,
  SLT,
  SLE,
  SGT,
  SGE,
  CASE_EQ
};

template <ComparePredicate Predicate, unsigned W>
FourState<1> compare(const FourState<W> &lhs,
                     const FourState<W> &rhs) noexcept {
  if constexpr (Predicate == ComparePredicate::CASE_EQ)
    return FourState<1>::known(Bits<1>{lhs.parityEquivalent(rhs) ? 1u : 0u});
  if constexpr (Predicate == ComparePredicate::EQ ||
                Predicate == ComparePredicate::NE) {
#if defined(PYC_GFSIM_TWO_STATE)
    const bool equal = lhs.value() == rhs.value();
    return FourState<1>::known(Bits<1>{
        (Predicate == ComparePredicate::EQ ? equal : !equal) ? 1u : 0u});
#else
    const auto difference =
        (lhs.value() ^ rhs.value()) & lhs.knownMask() & rhs.knownMask();
    if (difference != Bits<W>{0})
      return FourState<1>::known(
          Bits<1>{Predicate == ComparePredicate::NE ? 1u : 0u});
    if (!lhs.isFullyKnown() || !rhs.isFullyKnown())
      return FourState<1>::unknown();
    return FourState<1>::known(
        Bits<1>{Predicate == ComparePredicate::EQ ? 1u : 0u});
#endif
  }
  if (!lhs.isFullyKnown() || !rhs.isFullyKnown())
    return FourState<1>::unknown();
  bool result = false;
  if constexpr (Predicate == ComparePredicate::ULT)
    result = lhs.value() < rhs.value();
  else if constexpr (Predicate == ComparePredicate::ULE)
    result = lhs.value() <= rhs.value();
  else if constexpr (Predicate == ComparePredicate::UGT)
    result = lhs.value() > rhs.value();
  else if constexpr (Predicate == ComparePredicate::UGE)
    result = lhs.value() >= rhs.value();
  else if constexpr (Predicate == ComparePredicate::SLT)
    result = slt(lhs.value(), rhs.value());
  else if constexpr (Predicate == ComparePredicate::SLE)
    result = !slt(rhs.value(), lhs.value());
  else if constexpr (Predicate == ComparePredicate::SGT)
    result = slt(rhs.value(), lhs.value());
  else if constexpr (Predicate == ComparePredicate::SGE)
    result = !slt(lhs.value(), rhs.value());
  return FourState<1>::known(Bits<1>{result ? 1u : 0u});
}

template <unsigned W>
FourState<W> select(const FourState<1> &condition, const FourState<W> &whenTrue,
                    const FourState<W> &whenFalse) noexcept {
#if defined(PYC_GFSIM_TWO_STATE)
  return condition.value().toBool() ? whenTrue : whenFalse;
#else
  if (condition.isFullyKnown())
    return condition.value().toBool() ? whenTrue : whenFalse;
  const auto commonKnown = whenTrue.knownMask() & whenFalse.knownMask() &
                           ~(whenTrue.value() ^ whenFalse.value());
  const auto commonZ = whenTrue.zMask() & whenFalse.zMask();
  // Both masks are subsets of the corresponding masks in either arm.
  return FourState<W>(whenTrue.value(), commonKnown, commonZ);
#endif
}

template <unsigned Out, unsigned In>
FourState<Out> zero_extend(const FourState<In> &value) noexcept {
#if defined(PYC_GFSIM_TWO_STATE)
  return FourState<Out>::known(zext<Out, In>(value.value()));
#else
  const auto inputMask = zext<Out, In>(Bits<In>::ones());
  return FourState<Out>::fromMasks(zext<Out, In>(value.value()),
                                   zext<Out, In>(value.knownMask()) |
                                       ~inputMask,
                                   zext<Out, In>(value.zMask()));
#endif
}

template <unsigned Out, unsigned In>
FourState<Out> truncate(const FourState<In> &value) noexcept {
#if defined(PYC_GFSIM_TWO_STATE)
  return FourState<Out>::known(trunc<Out, In>(value.value()));
#else
  return FourState<Out>::fromMasks(trunc<Out, In>(value.value()),
                                   trunc<Out, In>(value.knownMask()),
                                   trunc<Out, In>(value.zMask()));
#endif
}

template <unsigned Out, unsigned In>
FourState<Out> sign_extend(const FourState<In> &value) noexcept {
#if defined(PYC_GFSIM_TWO_STATE)
  return FourState<Out>::known(sext<Out, In>(value.value()));
#else
  return FourState<Out>::fromMasks(sext<Out, In>(value.value()),
                                   sext<Out, In>(value.knownMask()),
                                   sext<Out, In>(value.zMask()));
#endif
}

template <unsigned Out, unsigned In>
FourState<Out> extract(const FourState<In> &value, unsigned low) noexcept {
  // Invalid static slices are rejected by ACIR. Keep the runtime safe even for
  // a direct caller: no out-of-range host access or arithmetic wraparound.
  if (Out > In || low > In - Out)
    return FourState<Out>::unknown();
#if defined(PYC_GFSIM_TWO_STATE)
  return FourState<Out>::known(extract<Out, In>(value.value(), low));
#else
  return FourState<Out>(extract<Out, In>(value.value(), low),
                        extract<Out, In>(value.knownMask(), low),
                        extract<Out, In>(value.zMask(), low));
#endif
}

template <unsigned High, unsigned Low>
FourState<High + Low> concat(const FourState<High> &high,
                             const FourState<Low> &low) noexcept {
#if defined(PYC_GFSIM_TWO_STATE)
  return FourState<High + Low>::known(concat(high.value(), low.value()));
#else
  return FourState<High + Low>::fromMasks(
      concat(high.value(), low.value()),
      concat(high.knownMask(), low.knownMask()),
      concat(high.zMask(), low.zMask()));
#endif
}

namespace detail {
// First source bit of a slice taken after a logical right shift. Saturate
// before adding the static offset, including for multiword shift amounts.
template <unsigned W, unsigned AmountWidth>
unsigned shiftedBitOffset(const Bits<AmountWidth> &amount, unsigned low) noexcept {
  for (unsigned word = 1; word < Bits<AmountWidth>::kWords; ++word)
    if (amount.word(word) != 0)
      return W;
  if (low >= W || amount.value() >= W - low)
    return W;
  return low + static_cast<unsigned>(amount.value());
}
} // namespace detail

template <unsigned W, unsigned AmountWidth>
unsigned boundedShift(const FourState<AmountWidth> &amount) noexcept {
  return detail::shiftedBitOffset<W>(amount.value(), 0);
}

template <unsigned Out, unsigned In, unsigned A>
FourState<Out> extract_lshr(const FourState<In> &value,
                            const FourState<A> &amount, unsigned low) noexcept {
  static_assert(Out <= In);
  if (low > In - Out || !amount.isFullyKnown())
    return FourState<Out>::unknown();
  const unsigned first = detail::shiftedBitOffset<In>(amount.value(), low);
  if (first <= In - Out)
    return extract<Out>(value, first);
  // Bits beyond the original value become known zeros in a logical shift.
#if defined(PYC_GFSIM_TWO_STATE)
  return FourState<Out>::known(extract<Out>(value.value(), first));
#else
  const auto fill = shl(Bits<Out>::ones(), In - first);
  return FourState<Out>::fromMasks(extract<Out>(value.value(), first),
                                   extract<Out>(value.knownMask(), first) | fill,
                                   extract<Out>(value.zMask(), first));
#endif
}

template <unsigned W, unsigned AmountWidth>
FourState<W> shl(const FourState<W> &value,
                 const FourState<AmountWidth> &amount) noexcept {
  if (!amount.isFullyKnown())
    return FourState<W>::unknown();
  const unsigned count = boundedShift<W>(amount);
#if defined(PYC_GFSIM_TWO_STATE)
  return FourState<W>::known(shl<W>(value.value(), count));
#else
  const auto fill = ~shl<W>(Bits<W>::ones(), count);
  return FourState<W>::fromMasks(shl<W>(value.value(), count),
                                 shl<W>(value.knownMask(), count) | fill,
                                 shl<W>(value.zMask(), count));
#endif
}

template <unsigned W, unsigned AmountWidth>
FourState<W> lshr(const FourState<W> &value,
                  const FourState<AmountWidth> &amount) noexcept {
  if (!amount.isFullyKnown())
    return FourState<W>::unknown();
  const unsigned count = boundedShift<W>(amount);
#if defined(PYC_GFSIM_TWO_STATE)
  return FourState<W>::known(lshr<W>(value.value(), count));
#else
  const auto fill = ~lshr<W>(Bits<W>::ones(), count);
  return FourState<W>::fromMasks(lshr<W>(value.value(), count),
                                 lshr<W>(value.knownMask(), count) | fill,
                                 lshr<W>(value.zMask(), count));
#endif
}

template <unsigned W, unsigned AmountWidth>
FourState<W> ashr(const FourState<W> &value,
                  const FourState<AmountWidth> &amount) noexcept {
  if (!amount.isFullyKnown())
    return FourState<W>::unknown();
  const unsigned count = boundedShift<W>(amount);
#if defined(PYC_GFSIM_TWO_STATE)
  return FourState<W>::known(ashr<W>(value.value(), count));
#else
  return FourState<W>::fromMasks(ashr<W>(value.value(), count),
                                 ashr<W>(value.knownMask(), count),
                                 ashr<W>(value.zMask(), count));
#endif
}

} // namespace gfsim
