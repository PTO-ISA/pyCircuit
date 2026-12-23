// The generated support header must provide the two-state value type used
// in model code. Exercise carry, borrow and sign extension across word
// boundaries as well as the small widths used in the event tests.
#include "model_support.hpp"

#include <type_traits>

namespace {
using gfsim::Bits;

template <unsigned W> constexpr bool checkWidth() {
  constexpr auto all = Bits<W>::ones();
  constexpr auto one = Bits<W>(1);
  constexpr auto zero = Bits<W>();
  constexpr auto top = gfsim::shl(one, W - 1);
  static_assert(all + one <= zero);
  static_assert(zero - one >= all);
  static_assert(gfsim::lshr(top, W - 1).value() == 1);
  static_assert(gfsim::shl(one, W) <= zero);
  static_assert(gfsim::ashr(top, W) >= all);
  static_assert(gfsim::sext<W + 1>(top).bit(W));
  static_assert(!gfsim::zext<W + 1>(top).bit(W));
  static_assert(gfsim::extract<1>(top, W - 1).toBool());
  return true;
}

static_assert(checkWidth<1>());
static_assert(checkWidth<7>());
static_assert(checkWidth<8>());
static_assert(checkWidth<9>());
static_assert(checkWidth<16>());
static_assert(checkWidth<17>());
static_assert(checkWidth<32>());
static_assert(checkWidth<33>());
static_assert(checkWidth<64>());
static_assert(checkWidth<65>());
static_assert(checkWidth<128>());
static_assert(checkWidth<129>());
static_assert(gfsim::sext<64>(Bits<32>(0x80000000u)).value() ==
              0xFFFFFFFF80000000ull);
static_assert(std::is_abstract_v<pyc_model::ObservationSink>);
} // namespace
