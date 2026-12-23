// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include "gfsim/SimSystem.h"
#include "gfsim/sim_queue.h"
#include <array>
#include <cstddef>
#include <stdexcept>
#include <vector>

namespace gfsim {

// One frame per outer Rule. All Method calls share its identity, including
// calls through aliases. Storage belongs to the destination instance.
// Pop credit becomes visible outside the frame only on normal completion.
template <std::size_t Pops> struct RuleFrame {
  bool &fire;
  bool ok = true;
  SimFailureInfo error{};
  std::array<bool *, Pops> credits{};
  std::size_t count = 0;

  explicit RuleFrame(bool &enabled) : fire(enabled) { fire = false; }
  void pop(bool &credit) {
    if (count == Pops)
      throw std::logic_error("pop count exceeds verified transaction");
    credits[count++] = &credit;
  }
  bool hasPop(const bool &credit) const noexcept {
    for (std::size_t i = 0; i < count; ++i)
      if (credits[i] == &credit)
        return true;
    return false;
  }
  void finish(SimFailureInfo &failure) noexcept {
    fire = ok;
    if (!fire)
      return;
    for (std::size_t i = 0; i < count; ++i)
      *credits[i] = true;
    if (error.phase != SimFailurePhase::None && failure.phase == SimFailurePhase::None)
      failure = error;
  }
};

// Slots are bounded by the distinct writers in an instance. Looking up by
// the address of a stable fire flag keeps reads local to the originating Rule.
template <class T, std::size_t Writers> class Candidates {
  struct Entry {
    const bool *fire = nullptr;
    T value{};
  };
  std::array<Entry, Writers> slots_{};
  std::size_t used_ = 0;

public:
  void clear() noexcept { used_ = 0; }
  const T &read(const bool &fire, const T &current) const noexcept {
    for (std::size_t i = 0; i < used_; ++i)
      if (slots_[i].fire == &fire)
        return slots_[i].value;
    return current;
  }
  T &edit(const bool &fire, const T &initial) {
    for (std::size_t i = 0; i < used_; ++i)
      if (slots_[i].fire == &fire)
        return slots_[i].value;
    if (used_ == Writers)
      throw std::logic_error("writer count exceeds verified capacity");
    auto &slot = slots_[used_++];
    slot.fire = &fire;
    slot.value = initial;
    return slot.value;
  }
  const T *accepted() const noexcept {
    for (std::size_t i = 0; i < used_; ++i)
      if (*slots_[i].fire)
        return &slots_[i].value;
    return nullptr;
  }
  void commit(T &current) noexcept {
    static_assert(std::is_nothrow_copy_assignable_v<T>);
    if (const T *value = accepted())
      current = *value;
    clear();
  }
};

// Copy only written paths from each private snapshot into the shared value.
template <class T, std::size_t Writers> class FieldCandidates {
  using Projection = void (*)(T &, const T &) noexcept;
  struct Patch { const bool *fire; Projection apply; };
  Candidates<T, Writers> values_;
  std::vector<Patch> patches_;
public:
  const T &read(const bool &fire, const T &current) const noexcept {
    return values_.read(fire, current);
  }
  T &project(const bool &fire, const T &initial, Projection apply) {
    patches_.push_back({&fire, apply});
    return values_.edit(fire, initial);
  }
  T &edit(const bool &fire, const T &initial) {
    return project(fire, initial, [](T &dst, const T &src) noexcept { dst = src; });
  }
  void clear() noexcept { patches_.clear(); values_.clear(); }
  void commit(T &current) noexcept {
    for (auto &patch : patches_)
      if (*patch.fire)
        patch.apply(current, values_.read(*patch.fire, current));
    clear();
  }
};

template <class T, std::size_t Writers> struct QueueSlot {
  bool pop = false;
  Candidates<T, Writers> input;
  bool push() const noexcept { return input.accepted() != nullptr; }
  void clear() noexcept {
    pop = false;
    input.clear();
  }
  template <class Queue> bool prepare(Queue &queue) const {
    if (const T *value = input.accepted())
      return queue.prepare({pop, true, *value});
    return queue.prepare({pop, false, {}});
  }
};
} // namespace gfsim
