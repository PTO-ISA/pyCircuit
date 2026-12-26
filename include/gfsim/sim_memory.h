// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include "gfsim/memory_detail.h"
#include "gfsim/rule_frame.h"

#include <cstddef>
#include <memory>

namespace gfsim {

// Transactional 1R1W memory for single-step behavioral models. Port exclusion
// is proven per physical instance. Each candidate belongs to its outer Rule,
// including requests made by Methods through different receiver aliases.
template <class T, std::size_t Depth, std::size_t Requesters, std::size_t Writers>
class SimMemory {
  static_assert(Depth > 0);
  using Traits = hardware_traits<T>;
  using Word = Bits<Traits::width>;
  using Mask = Bits<1 + (Traits::width - 1) / 8>;
  struct Write {
    std::size_t address;
    Word data;
    Mask mask;
  };

public:
  template <unsigned Width>
  void request(const bool &fire, Bits<Width> address) {
    requests_.edit(fire, {}) = detail::memory_index(address);
  }

  template <unsigned Width>
  void write(const bool &fire, Bits<Width> address, const T &value,
             const Mask &mask) {
    writes_.edit(fire, {}) = {detail::memory_index(address), Traits::pack(value), mask};
  }

  bool available() const noexcept { return remaining_ != 0; }
  const T &result() const noexcept { return response_; }

  void discard() noexcept {
    requests_.clear();
    writes_.clear();
  }

  void reset() noexcept {
    discard();
    remaining_ = 0;
  }

  // Exactly once per committed hardware cycle, even on an idle port. The
  // response survives the first idle cycle. Reading it never extends its life.
  void commit() noexcept {
    if (const auto *read = requests_.accepted()) {
      response_ = Traits::unpack(*read < Depth ? rows_[*read] : Word{});
      remaining_ = 2;
    } else if (remaining_) {
      --remaining_;
    }
    // Sample the old row before applying a same-address byte write.
    if (const auto *write = writes_.accepted(); write && write->address < Depth) {
      auto &row = rows_[write->address];
      if (write->mask == Mask::ones())
        row = write->data;
      else
        row = detail::memory_strobe(row, write->data, write->mask);
    }
    discard();
  }

private:
  std::unique_ptr<Word[]> rows_ = std::make_unique<Word[]>(Depth);
  Candidates<std::size_t, Requesters> requests_;
  Candidates<Write, Writers> writes_;
  T response_{};
  unsigned remaining_ = 0;
};

} // namespace gfsim
