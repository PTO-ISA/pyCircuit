// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include "gfsim/bits.h"
#include "gfsim/sim_queue.h"
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

namespace gfsim {

// All domains start at t=0. The next edge is number / rate. Comparing
// cross-products avoids both floating-point drift and an unbounded LCM.
template <std::size_t N> class EdgeSchedule {
  using Counts = std::array<std::uint64_t, N>;
  Counts rates_, next_{};
  std::array<bool, N> active_{};

  auto product(std::size_t i, std::size_t j) const noexcept {
    std::array<std::uint64_t, 2> words;
    Bits<64>::mulWord(next_[i], rates_[j], words[0], words[1]);
    return words;
  }

public:
  explicit EdgeSchedule(Counts rates) : rates_(rates) {}
  void select() noexcept {
    std::size_t first = 0;
    for (std::size_t i = 1; i < N; ++i)
      if (product(i, first) < product(first, i))
        first = i;
    for (std::size_t i = 0; i < N; ++i)
      active_[i] = product(i, first) == product(first, i);
  }
  bool active(std::size_t domain) const noexcept { return active_[domain]; }
  void commit() noexcept {
    // Each counter is bounded by the system's committed step count.
    for (std::size_t i = 0; i < N; ++i)
      next_[i] += active_[i];
  }
  void reset() noexcept { next_.fill(0); }
};

// Both endpoints borrow one FIFO. Each contributes its local Rule's accepted
// request in Collect. Only the root advances the FIFO, after all checks pass.
template <class T> class SimAsyncFIFO {
  static_assert(std::is_nothrow_move_assignable_v<T>);

  template <class V> struct Synchronizer {
    V first{}, second{};
    void sample(V value) noexcept {
      second = first;
      first = value;
    }
  };
  struct Side {
    std::size_t pointer = 0;
    Synchronizer<bool> released, peerReleased;
    Synchronizer<std::size_t> peerPointer;

    bool ready() const noexcept {
      return released.second && peerReleased.second;
    }
    void sample(const Side &peer) noexcept {
      released.sample(true);
      peerReleased.sample(peer.released.second);
      peerPointer.sample(peer.pointer);
    }
  };

  Side write_, read_;
  std::vector<T> slots_;
  std::optional<T> push_;
  bool pop_ = false;

public:
  explicit SimAsyncFIFO(std::size_t depth) : slots_(depth) {
    assert(depth >= 2 && (depth & (depth - 1)) == 0);
  }

  // Sampling a committed binary pointer is equivalent to synchronizing its
  // Gray encoding and decoding it after two edges in this two-state model.
  bool space() const noexcept {
    return write_.ready() &&
           write_.pointer != (write_.peerPointer.second ^ slots_.size());
  }
  bool valid() const noexcept {
    return read_.ready() && read_.pointer != read_.peerPointer.second;
  }
  const T &front() const noexcept {
    assert(valid());
    return slots_[read_.pointer & (slots_.size() - 1)];
  }
  bool prepare(const QueueRequest<T> &request) {
    if ((request.push && (push_ || !space())) ||
        (request.pop && (pop_ || !valid())))
      return false;
    if (request.push)
      push_.emplace(request.payload);
    pop_ |= request.pop;
    return true;
  }
  void discard() noexcept {
    push_.reset();
    pop_ = false;
  }
  void reset() noexcept {
    discard();
    write_ = {};
    read_ = {};
  }
  void commit(bool writeEdge, bool readEdge) noexcept {
    // Coincident edges sample the same pre-commit state, including release.
    const Side oldWrite = write_;
    if (writeEdge)
      write_.sample(read_);
    if (readEdge)
      read_.sample(oldWrite);
    if (push_) {
      assert(writeEdge);
      slots_[write_.pointer & (slots_.size() - 1)] = std::move(*push_);
      write_.pointer = (write_.pointer + 1) & (2 * slots_.size() - 1);
    }
    if (pop_) {
      assert(readEdge);
      read_.pointer = (read_.pointer + 1) & (2 * slots_.size() - 1);
    }
    discard();
  }
};

} // namespace gfsim
