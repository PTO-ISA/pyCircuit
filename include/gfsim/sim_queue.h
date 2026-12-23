// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <type_traits>
#include <utility>

namespace gfsim {

// The model resolves ready policy and Rule admission before combining the two
// directions. A pop and a push need not come from the same Rule.
template <class T> struct QueueRequest {
  bool pop = false;
  bool push = false;
  T payload{};
};

// Single-clock, two-state behavioral queue. One ring holds both the readable
// prefix and the delayed suffix. Waiting tokens reserve capacity immediately.
template <class T, std::size_t Depth, std::uint64_t Latency = 1> class SimQueue {
  static_assert(Depth > 0 && Latency > 0);
  static_assert(std::is_nothrow_move_assignable_v<T> &&
                std::is_nothrow_destructible_v<T>,
                "SimQueue must publish or discard a token without throwing");

public:
  bool valid() const noexcept {
    if constexpr (Latency == 1)
      return count_ != 0;
    else
      return delay_.readable != 0;
  }
  bool space() const noexcept { return count_ < Depth; }
  std::size_t size() const noexcept { return count_; }

  // Borrowed only until the next commit/reset. Generated value types have
  // zero-initialized fields. Other callers can supply an explicit packed zero.
  const T &front() const noexcept {
    assert(valid());
    return slots_[head_];
  }
  T data(const T &zero = T{}) const { return valid() ? front() : zero; }

  // Work snapshots the payload while the old head is still intact. A failed
  // preflight invalidates the cycle, including any earlier duplicate proposal.
  [[nodiscard]] bool prepare(const QueueRequest<T> &request) {
    if (prepared_ || (request.pop && !valid()) ||
        (request.push && !space() && !request.pop)) {
      discard();
      return false;
    }
    if (request.push)
      push_.emplace(request.payload);
    pop_ = request.pop;
    prepared_ = true;
    return true;
  }

  // Prepare an empty request on idle edges too. Only a successful Xfer ages
  // tokens, and a discarded or already published request cannot age them.
  void commit() noexcept {
    if (!prepared_)
      return;
    if (pop_) {
      head_ = (head_ + 1) % Depth;
      --count_;
      if constexpr (Latency > 1)
        --delay_.readable;
    }
    if (push_) {
      const auto tail = (head_ + count_) % Depth;
      slots_[tail] = std::move(*push_);
      if constexpr (Latency > 1)
        delay_.due[tail] = delay_.edge + Latency;
      ++count_;
    }
    if constexpr (Latency > 1) {
      ++delay_.edge;
      // At most one fixed-latency token can mature per edge. Compare only
      // the oldest waiting deadline, so unsigned wrap cannot age a stalled
      // readable token back into the waiting suffix.
      if (delay_.readable < count_ &&
          delay_.due[(head_ + delay_.readable) % Depth] == delay_.edge)
        ++delay_.readable;
    }
    discard();
  }

  void discard() noexcept {
    push_.reset();
    pop_ = false;
    prepared_ = false;
  }

  void reset() noexcept {
    discard();
    head_ = count_ = 0;
    if constexpr (Latency > 1) {
      delay_.edge = 0;
      delay_.readable = 0;
    }
  }

private:
  struct NoDelay {};
  struct Delay {
    std::array<std::uint64_t, Depth> due{};
    std::uint64_t edge = 0;
    std::size_t readable = 0;
  };

  std::array<T, Depth> slots_{};
  std::size_t head_ = 0;
  std::size_t count_ = 0;
  [[no_unique_address]] std::conditional_t<Latency == 1, NoDelay, Delay> delay_;
  std::optional<T> push_;
  bool pop_ = false;
  bool prepared_ = false;
};

} // namespace gfsim
