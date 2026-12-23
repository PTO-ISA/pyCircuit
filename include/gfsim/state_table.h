// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include "gfsim/wire.h"

#include <array>
#include <bit>
#include <cassert>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace gfsim {

namespace detail {
template <unsigned W>
constexpr bool coordinateInRange(const Bits<W> &index, std::uint64_t extent) noexcept {
  for (unsigned word = 1; word < Bits<W>::kWords; ++word)
    if (index.word(word) != 0)
      return false;
  return index.value() < extent;
}
} // namespace detail

// The verified shape product fits signed 64 bits. Only narrow coordinates
// after checking every word. Out-of-bounds is the defined ordinal N.
template <unsigned Width, std::uint64_t... Extents, unsigned... W>
constexpr Bits<Width> tableIndex(const Bits<W> &...coords) noexcept {
  static_assert(sizeof...(Extents) == sizeof...(W) && sizeof...(W) != 0);
  constexpr auto size = (Extents * ...);
  static_assert(size > 0 && std::bit_width(size) <= Width);
  std::uint64_t ordinal = 0;
  bool valid = true;
  auto append = [&](const auto &coord, std::uint64_t extent) {
    valid &= detail::coordinateInRange(coord, extent);
    if (valid)
      ordinal = ordinal * extent + coord.value();
  };
  (append(coords, Extents), ...);
  return Bits<Width>(valid ? ordinal : size);
}

// A plain two-state Table is also the value type for constants, temporary
// computations and materialized snapshots. Reuse the existing table layout.
template <class Row, std::size_t N> struct Table : table<Row, N> {
  using row_type = Row;
  static constexpr std::size_t size = N;
  static Table splat(const Row &row) {
    Table out{};
    out.fill(row);
    return out;
  }
  static_assert(std::is_same_v<Row, typename table<Row, N>::element_type>);

  constexpr Row &operator[](std::size_t i) noexcept {
    assert(i < N);
    return this->elements[i];
  }
  constexpr const Row &operator[](std::size_t i) const noexcept {
    assert(i < N);
    return this->elements[i];
  }
  constexpr Row read(std::size_t i) const { return (*this)[i]; }
  constexpr void fill(const Row &row) { this->elements.fill(row); }

  template <std::integral I> static constexpr bool inRange(I index) noexcept {
    if constexpr (std::is_signed_v<I>)
      if (index < 0)
        return false;
    return static_cast<std::uintmax_t>(index) < N;
  }
  template <unsigned W>
  static constexpr bool inRange(const Bits<W> &index) noexcept {
    return detail::coordinateInRange(index, N);
  }
  template <std::integral I>
  constexpr std::pair<Row, bool> get(I index) const {
    if (!inRange(index))
      return {};
    return {read(static_cast<std::size_t>(index)), true};
  }
  template <unsigned W>
  constexpr std::pair<Row, bool> get(const Bits<W> &index) const {
    return inRange(index) ? get(index.value()) : std::pair<Row, bool>{};
  }
  friend constexpr bool operator==(const Table &a, const Table &b) {
    return a.elements == b.elements;
  }
};

// Preserve the ordinary table wire order at module and record boundaries.
template <class Row, std::size_t N>
struct hardware_traits<Table<Row, N>> : hardware_traits<table<Row, N>> {
  using Base = hardware_traits<table<Row, N>>;
  static Table<Row, N> unpack(const Bits<Base::width> &value) noexcept {
    return {Base::unpack(value)};
  }
};

// Each outer Rule has a private sparse overlay on the same committed rows.
// Its callees borrow that view. Only the owning module can publish it, using
// the final fire bits after the system barrier. The compiler proves writers
// disjoint or mutually exclusive. Slots do not give priority to any writer.
template <class Row, std::size_t N, std::size_t Slots = 1, auto... Members>
class StateTable {
  static_assert(Slots > 0 && std::is_nothrow_copy_assignable_v<Row> &&
                std::is_nothrow_destructible_v<Row>);
  static_assert((noexcept(std::declval<Row &>().*Members =
                          std::declval<const Row &>().*Members) && ...));
  using Rows = Table<Row, N>;

  struct Change {
    std::size_t index;
    Row value;
    bool wholeRow = false;
    std::array<bool, sizeof...(Members)> written{};
    using Projection = void (*)(Row &, const Row &) noexcept;
    std::vector<Projection> projections{};

    template <auto Member> auto &field() {
      static_assert((detail::sameHardwareMember<Member, Members>() || ...),
                    "list the projected fields in StateTable's member pack");
      std::size_t k = 0;
      ((written[k++] |= detail::sameHardwareMember<Member, Members>()), ...);
      return value.*Member;
    }
    void apply(Row &target) const noexcept {
      if (wholeRow) {
        target = value;
      } else if constexpr (sizeof...(Members) > 0) {
        std::size_t k = 0;
        ((written[k++] ? void(target.*Members = value.*Members) : void()), ...);
      }
      for (auto patch : projections)
        patch(target, value);
    }
  };

  struct Pending {
    // Only a whole-table replacement needs extra N-row storage. A snapshot
    // can keep that immutable version alive after another fill/writeAll.
    using Replacement = std::shared_ptr<const Rows>;
    using Whole = std::variant<std::monostate, Row, Replacement>;
    Whole whole;
    std::vector<Change> rows;

    void replace(Whole next) {
      whole = std::move(next);
      rows.clear();
    }
    void clear() noexcept {
      whole.template emplace<0>();
      rows.clear();
    }
    const Row &base(const Rows &current, std::size_t i) const {
      assert(i < N);
      if (const auto *fill = std::get_if<Row>(&whole))
        return *fill;
      if (const auto *all = std::get_if<Replacement>(&whole))
        return (**all)[i];
      return current[i];
    }
    Row read(const Rows &current, std::size_t i) const {
      for (const auto &change : rows)
        if (change.index == i)
          return change.value;
      return base(current, i);
    }
    Change &change(const Rows &current, std::size_t i) {
      for (auto &change : rows)
        if (change.index == i)
          return change;
      return rows.emplace_back(Change{i, base(current, i)});
    }
    void apply(Rows &target) const noexcept {
      if (const auto *fill = std::get_if<Row>(&whole))
        target.fill(*fill);
      if (const auto *all = std::get_if<Replacement>(&whole))
        target = **all;
      for (const auto &change : rows)
        change.apply(target[change.index]);
    }
  };

public:
  // Snapshots own a copy of the visible edits but borrow the stable Work
  // base. Materialize before handing the value across the Xfer boundary.
  class Snapshot {
  public:
    Snapshot(const Rows &current, const Pending &pending)
        : current_(current), saved_(pending) {}
    Row read(std::size_t i) const { return saved_.read(current_, i); }
    Rows materialize() const {
      auto rows = current_;
      saved_.apply(rows);
      return rows;
    }

  private:
    const Rows &current_;
    Pending saved_;
  };

  struct RowView;
  class View {
  public:
    View(const Rows &current, Pending &pending)
        : current_(current), pending_(pending) {}
    Row read(std::size_t i) const { return pending_.read(current_, i); }
    // References last only until the next operation on this slot. Use row()
    // for a Method argument that must survive vector growth or replacement.
    Row &edit(std::size_t i) const {
      auto &change = pending_.change(current_, i);
      change.wholeRow = true;
      return change.value;
    }
    template <auto Member> auto &field(std::size_t i) const {
      return pending_.change(current_, i).template field<Member>();
    }
    void write(std::size_t i, Row value) const { edit(i) = value; }
    Row &project(std::size_t i, typename Change::Projection apply) const {
      auto &change = pending_.change(current_, i);
      change.projections.push_back(apply);
      return change.value;
    }
    void fill(Row value) const { pending_.replace(std::move(value)); }
    void writeAll(const Rows &rows) const {
      pending_.replace(std::make_shared<const Rows>(rows));
    }
    template <class Source>
    void writeAll(const Source &saved) const {
      writeAll(saved.materialize());
    }
    Snapshot snapshot() const { return {current_, pending_}; }
    RowView row(std::size_t i) const { return {*this, i}; }

  private:
    const Rows &current_;
    Pending &pending_;
  };

  struct RowView {
    View view;
    std::size_t index;
    Row read() const { return view.read(index); }
    void write(Row value) const { view.write(index, value); }
  };

  const Rows &current() const noexcept { return current_; }
  View view(std::size_t slot) noexcept {
    assert(slot < Slots);
    return {current_, pending_[slot]};
  }
  template <std::size_t Slot = 0> View view() noexcept {
    static_assert(Slot < Slots);
    return view(Slot);
  }
  void commit(const std::array<bool, Slots> &fire) noexcept {
    for (std::size_t i = 0; i < Slots; ++i)
      if (fire[i])
        pending_[i].apply(current_);
    discard();
  }
  void commit(bool fire) noexcept requires(Slots == 1) {
    commit(std::array<bool, 1>{fire});
  }
  void discard() noexcept {
    for (auto &slot : pending_)
      slot.clear();
  }
  void reset(const Rows &rows = {}) noexcept {
    discard();
    current_ = rows;
  }

private:
  Rows current_{};
  std::array<Pending, Slots> pending_;
};

// Only actual writers use a slot. The final, permanently empty slot supplies
// a read-only view of committed state before the first write in a transaction.
template <class Rows, std::size_t Writers> class BoundTable {
  StateTable<typename Rows::row_type, Rows::size, Writers + 1> state_;
  std::array<const bool *, Writers> owners_{};
  std::size_t used_ = 0;
  std::size_t lookup(const bool &fire) const noexcept {
    for (std::size_t i = 0; i < used_; ++i)
      if (owners_[i] == &fire)
        return i;
    return Writers;
  }
public:
  const Rows &current() const noexcept { return state_.current(); }
  auto snapshot(const bool &fire) { return state_.view(lookup(fire)).snapshot(); }
  auto view(const bool &fire) {
    auto slot = lookup(fire);
    if (slot == Writers) {
      if (used_ == Writers)
        throw std::logic_error("table writer count exceeds verified capacity");
      slot = used_++;
      owners_[slot] = &fire;
    }
    return state_.view(slot);
  }
  void commit() noexcept {
    std::array<bool, Writers + 1> enabled{};
    for (std::size_t i = 0; i < used_; ++i)
      enabled[i] = *owners_[i];
    state_.commit(enabled);
    used_ = 0;
  }
  void reset(const Rows &initial) noexcept { state_.reset(initial); used_ = 0; }
  void discard() noexcept { state_.discard(); used_ = 0; }
};

// For the proven shift-only case, keep a single physical copy. Each Rule
// proposes at most one new head and at most one shift may fire per cycle.
template <class Row, std::size_t N, std::size_t Slots = 1> class HistoryTable {
  static_assert(Slots > 0 && std::is_nothrow_copy_assignable_v<Row> &&
                std::is_nothrow_destructible_v<Row>);
  using Rows = Table<Row, N>;
  using Sample = std::optional<Row>;

public:
  // A live view references the slot. A snapshot owns the optional sample
  // but borrows the same committed ring until Xfer.
  template <class Pending> class Reader {
  public:
    Reader(const Rows &rows, std::size_t first, Pending sample)
        : rows_(rows), first_(first), sample_(sample) {}
    void shift(const Row &value) const requires(std::is_reference_v<Pending>) {
      assert(!sample_);
      sample_.emplace(value);
    }
    Row read(std::size_t i) const {
      assert(i < N);
      if (sample_) {
        if (i == 0)
          return *sample_;
        --i;
      }
      const auto tail = N - first_;
      return rows_[i < tail ? first_ + i : i - tail];
    }
    Reader<Sample> snapshot() const { return {rows_, first_, sample_}; }
    Rows materialize() const {
      Rows result{};
      for (std::size_t i = 0; i < N; ++i)
        result[i] = read(i);
      return result;
    }

  private:
    const Rows &rows_;
    std::size_t first_;
    Pending sample_;
  };

  using Snapshot = Reader<Sample>;
  using View = Reader<Sample &>;
  Snapshot current() const { return {rows_, first_, std::nullopt}; }
  View view(std::size_t slot) noexcept {
    assert(slot < Slots);
    return {rows_, first_, pending_[slot]};
  }
  template <std::size_t Slot = 0> View view() noexcept {
    static_assert(Slot < Slots);
    return view(Slot);
  }
  void commit(const std::array<bool, Slots> &fire) noexcept {
    const Row *sample = nullptr;
    for (std::size_t i = 0; i < Slots; ++i)
      if (fire[i] && pending_[i]) {
        assert(!sample);
        sample = &*pending_[i];
      }
    if (sample) {
      first_ = first_ == 0 ? N - 1 : first_ - 1;
      rows_[first_] = *sample;
    }
    discard();
  }
  void commit(bool fire) noexcept requires(Slots == 1) {
    commit(std::array<bool, 1>{fire});
  }
  void discard() noexcept {
    for (auto &sample : pending_)
      sample.reset();
  }
  void reset(const Rows &rows = {}) noexcept {
    discard();
    first_ = 0;
    rows_ = rows;
  }

private:
  Rows rows_{};
  std::size_t first_ = 0;
  std::array<Sample, Slots> pending_;
};

} // namespace gfsim
