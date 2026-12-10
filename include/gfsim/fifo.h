// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include "gfsim/sampled_clock.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <type_traits>

namespace gfsim {

enum class QueueReadyPolicy { LocalOccupancy, DownstreamPop };

// One queue lane. Outputs read committed state; Work only prepares a
// transaction for the existing collection_storage completion/Discard/Xfer
// barriers.
template <class T, std::size_t Depth, QueueReadyPolicy Policy,
          std::uint64_t AvailabilityLatency>
struct fifo_kernel {
  static_assert(Depth > 0, "FIFO depth must be positive");
  static_assert(AvailabilityLatency > 0, "FIFO latency must be positive");
  static_assert(Policy == QueueReadyPolicy::LocalOccupancy ||
                    Policy == QueueReadyPolicy::DownstreamPop,
                "unsupported FIFO ready policy");

  struct EmptyTiming {};
  struct DelayedTiming {
    std::array<std::uint64_t, Depth> deadline{};
    std::uint64_t tick = 0;
    std::size_t mature_ptr = 0, eligible_count = 0;
  };
  using Timing =
      std::conditional_t<(AvailabilityLatency > 1), DelayedTiming, EmptyTiming>;
  static constexpr unsigned TimestampWidth =
      std::bit_width(AvailabilityLatency - 1);

  static constexpr bool EmptyHoldEnabled =
      singleEdgeSamples && AvailabilityLatency > 1;

  struct Current {
    std::array<wire<T>, Depth> storage;
    std::size_t rd = 0, wr = 0, count = 0;
    bool initialized = false, clock = false;
    [[no_unique_address]] Timing timing;
  };
  struct Pending {
    wire<T> token;
    bool valid = false, clock = false, reset = false;
    bool push = false, pop = false;
    bool advance_time = false, mature = false, empty_hold = false;
  };
  struct Inputs {
    const wire<Bits<1>> &clk, &rst, &in_valid;
    const wire<T> &in_data;
    const wire<Bits<1>> &out_ready;
  };
  struct Outputs {
    wire<Bits<1>> &in_ready, &out_valid;
    wire<T> &out_data;
  };

  static constexpr std::uint64_t wrapTick(std::uint64_t value) noexcept {
    if constexpr (TimestampWidth == 64)
      return value;
    else
      return value & ((std::uint64_t{1} << TimestampWidth) - 1);
  }

  static std::size_t eligibleCount(const Current &current) noexcept {
    if constexpr (AvailabilityLatency == 1)
      return current.count;
    else
      return current.timing.eligible_count;
  }

  // A local-occupancy sender sees invariant credit before it can consume the
  // last free slot, and newly appended tokens cannot reach the receiver
  // before their latency. The host must still bound every external effect.
  static std::uint64_t windowLimit(const Current &current, const Pending &pending,
                                   std::uint64_t requested) noexcept {
    if constexpr (Policy == QueueReadyPolicy::DownstreamPop)
      return 0;
    if (!current.initialized || pending.valid || current.count > Depth)
      return 0;
    const auto credit = std::max<std::uint64_t>(1, Depth - current.count);
    return std::min({requested, AvailabilityLatency, credit});
  }

  // A window borrows committed tokens and deadlines. The owner must finish
  // reading every cursor before mutating the queue.
  class ConsumerWindow {
  public:
    wire<Bits<1>> valid() const {
      requireSample();
      return wire<Bits<1>>::known(Bits<1>{eligible_ != 0});
    }

    const wire<T> &data() const {
      requireSample();
      if (eligible_)
        return current_->storage[rd_];
      static const auto empty = zeroHead();
      return empty;
    }

    void advance(const wire<Bits<1>> &take) {
      requireSample();
      const bool pop = checkedTransfer(eligible_ != 0, take);
      if constexpr (AvailabilityLatency > 1) {
        const bool mature = occupied_ > eligible_ &&
                            current_->timing.deadline[maturity_] == wrapTick(tick_ + 1);
        advanceTiming(tick_, maturity_, eligible_, true, mature, pop);
      } else if (pop) {
        --eligible_;
      }
      if (pop) {
        rd_ = nextIndex(rd_);
        --occupied_;
      }
      --remaining_;
    }

  private:
    friend struct fifo_kernel;

    ConsumerWindow(const Current &current, std::uint64_t cycles)
        : current_(&current), rd_(current.rd), occupied_(current.count),
          eligible_(eligibleCount(current)), remaining_(cycles) {
      if constexpr (AvailabilityLatency > 1) {
        tick_ = current.timing.tick;
        maturity_ = current.timing.mature_ptr;
      }
    }

    void requireSample() const {
      if (!remaining_)
        throw std::out_of_range("FIFO consumer window exhausted");
    }

    const Current *current_;
    std::size_t rd_, occupied_, eligible_;
    std::uint64_t remaining_, tick_ = 0;
    std::size_t maturity_ = 0;
  };

  static std::optional<ConsumerWindow>
  consumerWindow(const Current &current, const Pending &pending,
                 std::uint64_t cycles) noexcept {
    if (!cycles || windowLimit(current, pending, cycles) != cycles)
      return std::nullopt;
    return ConsumerWindow(current, cycles);
  }

  // Read each old head and use the returned take on its rising sample.
  template <class Recipient>
  static bool visitConsumerWindow(const Current &current, const Pending &pending,
                                  std::uint64_t cycles, Recipient &&recipient) {
    auto cursor = consumerWindow(current, pending, cycles);
    if (!cursor)
      return false;
    for (std::uint64_t i = 0; i < cycles; ++i)
      cursor->advance(recipient(i, cursor->valid(), cursor->data()));
    return true;
  }

  static wire<Bits<1>> readValid(const Current &current) noexcept {
    if (!current.initialized)
      return wire<Bits<1>>::unknown();
    return wire<Bits<1>>::known(Bits<1>{eligibleCount(current) != 0});
  }

  static wire<T> readData(const Current &current) noexcept {
    if (!current.initialized)
      return wire<T>::unknown();
    if (eligibleCount(current) != 0)
      return current.storage[current.rd];
    return zeroHead();
  }

  static wire<Bits<1>> readReady(const Current &current,
                                 const wire<Bits<1>> &outReady) noexcept {
    if (!current.initialized)
      return wire<Bits<1>>::unknown();
    const bool space = current.count < Depth;
    if constexpr (Policy == QueueReadyPolicy::DownstreamPop) {
      if (!space && eligibleCount(current) != 0) {
        // Ready is a logical signal. An unknown or high-impedance
        // downstream input contributes X when replacement is possible.
        const auto &take = outReady.packed();
        return wire<Bits<1>>::fromPacked(
            FourState<1>::fromMasks(take.value(), take.knownMask(), Bits<1>{}));
      }
    }
    return wire<Bits<1>>::known(Bits<1>{space});
  }

  static void discard(const Current &current, Pending &pending) noexcept {
    pending.valid = false;
    pending.reset = false;
    pending.push = false;
    pending.pop = false;
    pending.advance_time = false;
    pending.mature = false;
    if constexpr (EmptyHoldEnabled)
      pending.empty_hold = false;
    pending.clock = current.clock;
  }

#if defined(PYC_GFSIM_TWO_STATE) && __has_cpp_attribute(gnu::always_inline)
  [[gnu::always_inline]]
#endif
  static void work(const Current &current, Inputs inputs, Pending &pending,
                   Outputs) {
    if constexpr (EmptyHoldEnabled) {
      // An empty queue has no deadlines to age. The next push establishes a
      // deadline relative to the queue's tick. Keep a pending sample so it
      // still participates in the transaction and closes the window API.
      if (!pending.valid && current.initialized && current.clock &&
          current.count == 0 && inputs.clk.isFullyKnown() &&
          inputs.clk.value().toBool() && inputs.rst.isFullyKnown() &&
          !inputs.rst.value().toBool() && inputs.in_valid.isFullyKnown() &&
          !inputs.in_valid.value().toBool()) {
        pending.clock = true;
        pending.empty_hold = true;
        pending.valid = true;
        return;
      }
    }
    discard(current, pending);
    try {
      if (!inputs.clk.isFullyKnown())
        throw FourStateViolation("fifo clock must be known");
      pending.clock = inputs.clk.value().toBool();
      pending.valid = true;
      if (!sampledRisingEdge(current.clock, pending.clock))
        return;
      if (!inputs.rst.isFullyKnown())
        throw FourStateViolation("fifo reset must be known at posedge");
      if (inputs.rst.value().toBool()) {
        pending.reset = true;
        return;
      }
      if (!current.initialized) {
        // Both queue endpoints are unknown before reset. A known false
        // request is the only way to suppress either transfer.
        if (!inputs.in_valid.isFullyKnown() || inputs.in_valid.value().toBool() ||
            !inputs.out_ready.isFullyKnown() ||
            inputs.out_ready.value().toBool())
          throw FourStateViolation("fifo effective transfers must be known");
        return;
      }
      pending.pop = checkedTransfer(eligibleCount(current) != 0, inputs.out_ready);
      const bool space =
          current.count < Depth ||
          (Policy == QueueReadyPolicy::DownstreamPop && pending.pop);
      pending.push = checkedTransfer(space, inputs.in_valid);
      if (pending.push)
        pending.token = inputs.in_data;
      if constexpr (AvailabilityLatency > 1) {
        const auto &timing = current.timing;
        const auto nextTick = wrapTick(timing.tick + std::uint64_t{1});
        pending.advance_time = true;
        // Only the delayed suffix uses deadlines. Eligibility persists
        // through arbitrary timestamp wraps and backpressure.
        pending.mature = current.count > timing.eligible_count &&
                         timing.deadline[timing.mature_ptr] == nextTick;
      }
    } catch (...) {
      discard(current, pending);
      throw;
    }
  }

#if defined(PYC_GFSIM_TWO_STATE) && __has_cpp_attribute(gnu::always_inline)
  [[gnu::always_inline]]
#endif
  static void xfer(Current &current, Pending &pending, Outputs) noexcept {
    if (!pending.valid)
      return;
    if constexpr (EmptyHoldEnabled) {
      if (pending.empty_hold) {
        pending.empty_hold = false;
        pending.valid = false;
        return;
      }
    }
    current.clock = pending.clock;
    if (pending.reset) {
      current.initialized = true;
      current.rd = current.wr = current.count = 0;
      if constexpr (AvailabilityLatency > 1) {
        auto &timing = current.timing;
        timing.tick = 0;
        timing.mature_ptr = timing.eligible_count = 0;
      }
    } else if (current.initialized) {
      if constexpr (AvailabilityLatency > 1) {
        auto &timing = current.timing;
        advanceTiming(timing.tick, timing.mature_ptr, timing.eligible_count,
                      pending.advance_time, pending.mature, pending.pop);
        if (pending.push)
          timing.deadline[current.wr] =
              wrapTick(timing.tick + (AvailabilityLatency - 1));
      }
      if (pending.push) {
        current.storage[current.wr] = pending.token;
        current.wr = nextIndex(current.wr);
      }
      if (pending.pop)
        current.rd = nextIndex(current.rd);
      if (pending.push != pending.pop) {
        if (pending.push)
          ++current.count;
        else
          --current.count;
      }
    }
    discard(current, pending);
  }

  static void reset(const Current &current, Inputs, Pending &pending) noexcept {
    discard(current, pending);
    pending.valid = true;
    pending.reset = true;
    pending.clock = false;
  }

private:
  static wire<T> zeroHead() noexcept {
    using Packed = typename wire<T>::packed_type;
    return wire<T>::fromPacked(Packed::known(Bits<wire<T>::width>{}));
  }

  static bool checkedTransfer(bool available, const wire<Bits<1>> &request) {
    if (!available)
      return false;
    if (!request.isFullyKnown())
      throw FourStateViolation("fifo effective transfers must be known");
    return request.value().toBool();
  }

  static std::size_t nextIndex(std::size_t index) noexcept {
    return index == Depth - 1 ? 0 : index + 1;
  }

  static void advanceTiming(std::uint64_t &tick, std::size_t &maturity,
                            std::size_t &eligible, bool advance, bool mature,
                            bool pop) noexcept {
    if (advance)
      tick = wrapTick(tick + std::uint64_t{1});
    if (mature)
      maturity = nextIndex(maturity);
    // Pop uses old eligibility. A simultaneous maturity cancels its count.
    if (mature != pop) {
      if (mature)
        ++eligible;
      else
        --eligible;
    }
  }
};

} // namespace gfsim
