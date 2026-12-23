// SPDX-License-Identifier: BSD-3-Clause
// Compiler-owned adapters emitted into the GFIR C++ support header.
constexpr llvm::StringLiteral behavioralValueSupport = R"cpp(#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace pyc_behavior {

using gfsim::Bits;
using gfsim::FourState;
using gfsim::table;
using gfsim::wire;

template <unsigned Out, unsigned In>
Bits<Out> sliceWords(const Bits<In> &value, unsigned low) noexcept {
  Bits<Out> result{};
  const unsigned first = low / 64;
  const unsigned shift = low % 64;
  for (unsigned i = 0; i < Bits<Out>::kWords; ++i) {
    auto word = value.word(first + i) >> shift;
    if (shift)
      word |= value.word(first + i + 1) << (64 - shift);
    result.setWord(i, word);
  }
  return result;
}

template <unsigned Out, unsigned In>
FourState<Out> slice(const FourState<In> &value, unsigned low) noexcept {
  if constexpr (Out > In) {
    return FourState<Out>::unknown();
  } else if constexpr (Out == In) {
    return low == 0 ? value : FourState<Out>::unknown();
  } else if constexpr (In <= 64) {
    return gfsim::extract<Out>(value, low);
  } else {
    if (low > In - Out)
      return FourState<Out>::unknown();
    return FourState<Out>::fromMasks(sliceWords<Out>(value.value(), low),
                                     sliceWords<Out>(value.knownMask(), low),
                                     sliceWords<Out>(value.zMask(), low));
  }
}

template <class T> const auto &pack(const wire<T> &value) noexcept {
  return value.packed();
}

template <class T, std::size_t... Extents>
auto pack(const wire<table<T, Extents...>> &rows) noexcept {
  using Table = wire<table<T, Extents...>>;
  if constexpr (Table::width <= 64) {
    return rows.packed();
  } else {
    auto result = Table::packed_type::unknown();
    constexpr unsigned width = wire<T>::width;
    for (std::size_t i = 0; i < Table::size; ++i)
      result.assignSlice((Table::size - 1 - i) * width, pack(rows.element(i)));
    return result;
  }
}

template <class Wire>
Wire unpack(const typename Wire::packed_type &value) noexcept {
  if constexpr (requires { typename Wire::element_type; } && Wire::width > 64) {
    using Lane = wire<typename Wire::element_type>;
    Wire result;
    for (std::size_t i = 0; i < Wire::size; ++i)
      result.element(i) =
          unpack<Lane>(slice<Lane::width>(value, (Wire::size - 1 - i) * Lane::width));
    return result;
  } else {
    return Wire::fromPacked(value);
  }
}

template <unsigned Width>
constexpr std::uint64_t limitBits(std::uint64_t value) noexcept {
  if constexpr (Width < 64)
    return value & ((std::uint64_t{1} << Width) - 1);
  return value;
}

template <unsigned Width, unsigned Total>
void writeKnownBits(Bits<Total> &image, unsigned low, std::uint64_t value) noexcept {
  static_assert(Width <= 64 && Width <= Total);
  const unsigned word = low / 64;
  const unsigned shift = low % 64;
  constexpr std::uint64_t mask = limitBits<Width>(~std::uint64_t{0});
  value &= mask;
  image.setWord(word, (image.word(word) & ~(mask << shift)) | (value << shift));
  if (shift + Width > 64) {
    const unsigned tail = 64 - shift;
    image.setWord(word + 1, (image.word(word + 1) & ~(mask >> tail)) | (value >> tail));
  }
}

template <unsigned... Width, class... Scalar>
auto concatenateKnown(Scalar... fields) noexcept {
  constexpr unsigned total = (Width + ...);
  Bits<total> image{};
  unsigned low = total;
  (writeKnownBits<Width>(image, low -= Width, fields), ...);
  return FourState<total>::known(image);
}

template <unsigned... Width>
auto concatenate(const FourState<Width> &...fields) noexcept {
  constexpr unsigned total = (Width + ...);
  if constexpr (sizeof...(Width) == 2 && total <= 64) {
    return gfsim::concat(fields...);
  } else {
    if constexpr (total > 64 && ((Width <= 64) && ...)) {
      if ((fields.isFullyKnown() && ...))
        return concatenateKnown<Width...>(fields.value().value()...);
    }
    auto result = FourState<total>::unknown();
    unsigned low = total;
    (result.assignSlice(low -= Width, fields), ...);
    return result;
  }
}

template <unsigned Width>
constexpr std::uint64_t extendSign(std::uint64_t value) noexcept {
  constexpr auto sign = std::uint64_t{1} << (Width - 1);
  return (value ^ sign) - sign;
}

template <unsigned Width>
constexpr std::uint64_t shiftLeft(std::uint64_t value, std::uint64_t count) noexcept {
  return count < Width ? value << count : 0;
}

template <unsigned Width>
constexpr std::uint64_t shiftRight(std::uint64_t value, std::uint64_t count) noexcept {
  return count < Width ? value >> count : 0;
}

template <class Evaluate, class... Inputs>
#if defined(__GNUC__) || defined(__clang__)
[[gnu::cold, gnu::noinline]]
#endif
auto evaluateFourState(Evaluate evaluate, const Inputs &...inputs) noexcept {
  return evaluate(inputs...);
}

} // namespace pyc_behavior
)cpp";

constexpr llvm::StringLiteral behavioralBitRegionMemoSupport = R"cpp(
namespace pyc_behavior {

template <class Key, class Result>
class BitRegionMemo {
  struct Entry {
    template <class Evaluate, class... Inputs>
    Entry(Evaluate evaluate, const Inputs &...inputs) noexcept
        : key(inputs...), result(evaluate(inputs...)) {}

    Key key;
    Result result;
  };

  std::optional<Entry> entry_;

public:
  template <class Evaluate, class... Inputs>
  const Result &evaluate(Evaluate evaluate, const Inputs &...inputs) noexcept {
    if (!entry_ || !std::apply([&](const auto &...saved) {
          return (sameMasks(saved, inputs) && ...);
        }, entry_->key))
      entry_.emplace(evaluate, inputs...);
    return entry_->result;
  }
};

} // namespace pyc_behavior
)cpp";

constexpr llvm::StringLiteral behavioralCppSupport = R"cpp(#include <gfsim/byte_mem.h>
#include <gfsim/fifo.h>
#include <gfsim/sync_mem.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <optional>

namespace pyc_behavior {

using Level = wire<Bits<1>>;

template <unsigned W>
bool sameMasks(const FourState<W> &left, const FourState<W> &right) noexcept {
  return left.value() == right.value() && left.knownMask() == right.knownMask() &&
         left.zMask() == right.zMask();
}

inline Level level(bool value) noexcept {
  return Level::known(Bits<1>{value});
}

inline bool isOne(const Level &value) noexcept {
  return value.isFullyKnown() && value.value().toBool();
}

// Behavioral owners query Current directly and prepare all transfers after the
// caller has resolved both sides. Only the enclosing sample may commit them.
template <class T, std::size_t Depth, gfsim::QueueReadyPolicy Policy,
          std::uint64_t Latency>
class Fifo {
  using Kernel = gfsim::fifo_kernel<T, Depth, Policy, Latency>;

public:
  std::uint64_t windowLimit(std::uint64_t requested) const noexcept {
    return Kernel::windowLimit(current_, pending_, requested);
  }

  auto consumerWindow(std::uint64_t cycles) const {
    return Kernel::consumerWindow(current_, pending_, cycles);
  }

  template <class Recipient>
  bool visitConsumerWindow(std::uint64_t cycles, Recipient &&recipient) const {
    return Kernel::visitConsumerWindow(current_, pending_, cycles, recipient);
  }

  Level ready(const Level &recipient) const noexcept {
    return Kernel::readReady(current_, recipient);
  }
  Level valid() const noexcept { return Kernel::readValid(current_); }
  wire<T> data() const noexcept { return Kernel::readData(current_); }

  void prepare(const Level &clock, const Level &reset, const Level &offered,
               const wire<T> &value, const Level &recipient) {
    Kernel::work(current_, {clock, reset, offered, value, recipient}, pending_,
                 outputs());
  }
  void reset() noexcept {
    Kernel::reset(current_, {Level{}, Level{}, Level{}, wire<T>{}, Level{}},
                  pending_);
  }
  void commit() noexcept { Kernel::xfer(current_, pending_, outputs()); }
  void discard() noexcept { Kernel::discard(current_, pending_); }

private:
  typename Kernel::Outputs outputs() noexcept {
    return {unusedReady_, unusedValid_, unusedData_};
  }
  typename Kernel::Current current_;
  typename Kernel::Pending pending_;
  Level unusedReady_, unusedValid_;
  wire<T> unusedData_;
};

template <class T, unsigned AddressWidth, std::size_t Depth, std::size_t Ports>
class SyncMemory {
  using Kernel = gfsim::sync_mem_kernel<T, AddressWidth, Depth, Ports>;
  using Address = wire<Bits<AddressWidth>>;
  using Mask = wire<Bits<Kernel::STRB_WIDTH>>;

public:
  const wire<T> &result(unsigned port) const noexcept { return responses_[port]; }
  Level live(unsigned port) const noexcept { return level(current_.live[port]); }

  void prepare(const Level &clock, const Level &reset,
               const std::array<Level, Ports> &readEnabled,
               const std::array<Address, Ports> &readAddress,
               const Level &writeEnabled, const Address &writeAddress,
               const wire<T> &data, const Mask &mask) {
    typename Kernel::Inputs inputs{clock, reset, {}, {}, writeEnabled,
                                  writeAddress, data, mask};
    for (std::size_t port = 0; port < Ports; ++port) {
      inputs.ren[port] = &readEnabled[port];
      inputs.raddr[port] = &readAddress[port];
    }
    Kernel::work(current_, inputs, pending_, outputs());
  }
  void reset() noexcept {
    Kernel::reset(current_, {Level{}, Level{}, {}, {}, Level{}, Address{},
                             wire<T>{}, Mask{}}, pending_);
  }
  void commit() noexcept { Kernel::xfer(current_, pending_, outputs()); }
  void discard() noexcept { Kernel::discard(current_, pending_); }

private:
  typename Kernel::Outputs outputs() noexcept {
    typename Kernel::Outputs pins{};
    for (std::size_t port = 0; port < Ports; ++port)
      pins.rdata[port] = &responses_[port];
    return pins;
  }

  typename Kernel::Current current_;
  typename Kernel::Pending pending_;
  std::array<wire<T>, Ports> responses_;
};

template <class T, unsigned AddressWidth, std::size_t Depth>
class ByteMemory {
  using Kernel = gfsim::byte_mem_kernel<T, AddressWidth, Depth>;
  using Address = wire<Bits<AddressWidth>>;
  using Mask = wire<Bits<Kernel::STRB_WIDTH>>;

public:
  wire<T> read(const Address &address) const noexcept {
    wire<T> data;
    Kernel::read(current_, address, {data});
    return data;
  }
  void prepare(const Level &clock, const Level &reset, const Address &address,
               const Level &writeEnabled, const Address &writeAddress,
               const wire<T> &data, const Mask &mask) {
    wire<T> unused;
    Kernel::work(current_, {clock, reset, address, writeEnabled, writeAddress,
                            data, mask}, pending_, {unused});
  }
  void reset() noexcept {
    Kernel::reset(current_, {Level{}, Level{}, Address{}, Level{}, Address{},
                             wire<T>{}, Mask{}}, pending_);
  }
  void commit() noexcept {
    wire<T> unused;
    Kernel::xfer(current_, pending_, {unused});
  }
  void discard() noexcept { Kernel::discard(current_, pending_); }

private:
  typename Kernel::Current current_;
  typename Kernel::Pending pending_;
};

// All logical state in a verified domain shares committed edge history.
// Clock-only samples still prepare their history for the enclosing Xfer.
class SampledDomain {
public:
  gfsim::SampledClockEvaluation evaluate(const Level &clock,
                                         const Level &reset) const noexcept {
    return gfsim::evaluateSampledClock(clock_, clock, reset);
  }

  void prepare(const gfsim::SampledClockEvaluation &sample) {
    if (sample.fault == gfsim::SampledClockFault::UnknownClock)
      throw gfsim::FourStateViolation("dffe clock must be known");
    if (sample.fault == gfsim::SampledClockFault::UnknownReset)
      throw gfsim::FourStateViolation("dffe reset must be known at posedge");
    nextClock_ = sample.nextClock;
    writesState_ = sample.rising;
    valid_ = true;
  }

  void reset() noexcept {
    nextClock_ = false;
    writesState_ = true;
    valid_ = true;
  }

  bool commit() noexcept {
    if (!valid_)
      return false;
    clock_ = nextClock_;
    valid_ = false;
    return writesState_;
  }

  void discard() noexcept { valid_ = false; }

private:
  bool clock_ = false;
  bool nextClock_ = false;
  bool writesState_ = false;
  bool valid_ = false;
};

// A value proposal is read only when the domain commits a sample with writes.
// Every such sample replaces all of its owner's proposals, including holds.
template <class T> class State {
public:
  const wire<T> &value() const noexcept { return current_; }

  void prepare(const Level &enabled, const std::optional<wire<T>> &candidate) {
    if (!enabled.isFullyKnown())
      throw gfsim::FourStateViolation("dffe enable must be known at posedge");
    if (isOne(enabled))
      pending_ = candidate;
    else
      hold();
  }

  void hold() noexcept { pending_.reset(); }
  void reset(const wire<T> &initial) noexcept { pending_ = initial; }

  void commit() noexcept {
    if (pending_)
      current_ = *pending_;
  }

private:
  wire<T> current_;
  std::optional<wire<T>> pending_;
};

template <class Wire> struct BoundState {
  const Wire &committed;
  std::optional<Wire> &candidate;

  const Wire &value() const noexcept { return candidate ? *candidate : committed; }
  void write(const Wire &next) noexcept { candidate = next; }
  Wire &edit() noexcept {
    if (!candidate)
      candidate.emplace(committed);
    return *candidate;
  }
};

template <std::size_t Size, class T>
wire<table<T, Size>> splat(const wire<T> &element) noexcept {
  wire<table<T, Size>> result;
  for (std::size_t row = 0; row < Size; ++row)
    result.element(row) = element;
  return result;
}

template <std::size_t Offset, class T, std::size_t Size>
wire<table<T, Size>> rotate(const wire<table<T, Size>> &source) noexcept {
  static_assert(Offset < Size);
  wire<table<T, Size>> result;
  std::rotate_copy(source.data(), source.data() + Offset, source.data() + Size,
                   result.data());
  return result;
}

template <std::size_t Size, unsigned IndexWidth>
FourState<1> inRange(const wire<Bits<IndexWidth>> &index) noexcept {
  constexpr auto extentWidth = std::bit_width(Size);
  constexpr unsigned width = IndexWidth > extentWidth ? IndexWidth : extentWidth;
  return gfsim::compare<gfsim::ComparePredicate::ULT>(
      gfsim::zero_extend<width>(index.packed()), FourState<width>::known(Bits<width>{Size}));
}

template <class T, std::size_t Size, unsigned IndexWidth>
std::tuple<wire<T>, Level> lookup(const wire<table<T, Size>> &rows,
                                 const wire<Bits<IndexWidth>> &index) noexcept {
  auto range = Level::fromPacked(inRange<Size>(index));
  if (isOne(range))
    return {rows.element(index.value().value()), range};
  return {wire<T>::unknown(), range};
}

template <class Table, unsigned Width, unsigned IndexWidth>
auto lookupPacked(const FourState<Width> &value, unsigned low,
                  const wire<Bits<IndexWidth>> &index) noexcept {
  using Lane = wire<typename Table::element_type>;
  auto range = Level::fromPacked(inRange<Table::size>(index));
  if (!isOne(range))
    return std::tuple{Lane::unknown(), range};
  unsigned offset = (Table::size - 1 - index.value().value()) * Lane::width;
  return std::tuple{unpack<Lane>(slice<Lane::width>(value, low + offset)), range};
}

template <class T, std::size_t Size, unsigned IndexWidth>
void replace(wire<table<T, Size>> &rows, const wire<Bits<IndexWidth>> &index,
             const wire<T> &value) noexcept {
  if (index.isFullyKnown()) {
    if (isOne(Level::fromPacked(inRange<Size>(index))))
      rows.element(index.value().value()) = value;
    return;
  }
  constexpr auto extentWidth = std::bit_width(Size);
  constexpr unsigned width = IndexWidth > extentWidth ? IndexWidth : extentWidth;
  const auto key = gfsim::zero_extend<width>(index.packed());
  for (std::size_t row = 0; row < Size; ++row) {
    const auto equal = gfsim::compare<gfsim::ComparePredicate::EQ>(
        key, FourState<width>::known(Bits<width>{row}));
    auto &old = rows.element(row);
    old = wire<T>::fromPacked(gfsim::select(equal, value.packed(), old.packed()));
  }
}

template <class T, std::size_t Size>
wire<table<T, Size>> selectRows(const Level &condition,
                                const wire<table<T, Size>> &yes,
                                const wire<table<T, Size>> &no) noexcept {
  if (condition.isFullyKnown())
    return condition.value().toBool() ? yes : no;
  wire<table<T, Size>> result;
  for (std::size_t row = 0; row < Size; ++row)
    result.element(row) = wire<T>::fromPacked(
        gfsim::select(condition.packed(), yes.element(row).packed(), no.element(row).packed()));
  return result;
}

template <class T, std::size_t Size, unsigned IndexWidth>
wire<table<T, Size>> updatedTable(wire<table<T, Size>> rows,
                                  const wire<Bits<IndexWidth>> &index,
                                  const wire<T> &value) noexcept {
  replace(rows, index, value);
  return rows;
}

template <class Table, class State, unsigned IndexWidth>
void replacePackedRows(wire<State> &state, unsigned low,
                       const wire<Bits<IndexWidth>> &index,
                       const wire<typename Table::element_type> &value) noexcept {
  if (index.isFullyKnown()) {
    if (isOne(Level::fromPacked(inRange<Table::size>(index)))) {
      unsigned offset = (Table::size - 1 - index.value().value()) * value.width;
      state.assignSlice(low + offset, pack(value));
    }
    return;
  }
  auto rows = unpack<Table>(slice<Table::width>(state.packed(), low));
  replace(rows, index, value);
  state.assignSlice(low, pack(rows));
}

template <class Field, unsigned Low, class Whole> struct BoundField {
  BoundState<Whole> owner;
  Field value() const noexcept {
    return unpack<Field>(slice<Field::width>(pack(owner.value()), Low));
  }
  void write(const Field &next) noexcept { owner.edit().assignSlice(Low, pack(next)); }
};

template <class Field, unsigned Low, class Whole>
auto bindField(BoundState<Whole> owner) noexcept {
  return BoundField<Field, Low, Whole>{owner};
}

template <class Table, unsigned Low, class Whole, class Index> struct BoundRow {
  using Row = wire<typename Table::element_type>;
  BoundState<Whole> owner;
  Index index;

  Row value() const noexcept {
    if constexpr (std::is_same_v<Whole, Table>)
      return std::get<0>(lookup(owner.value(), index));
    else
      return std::get<0>(lookupPacked<Table>(owner.value().packed(), Low, index));
  }
  void write(const Row &next) noexcept {
    if constexpr (std::is_same_v<Whole, Table>)
      replace(owner.edit(), index, next);
    else
      replacePackedRows<Table>(owner.edit(), Low, index, next);
  }
};

template <class Table, unsigned Low, class Whole, class Index>
auto bindRow(BoundState<Whole> owner, const Index &index) noexcept {
  return BoundRow<Table, Low, Whole, Index>{owner, index};
}

} // namespace pyc_behavior
)cpp";

constexpr llvm::StringLiteral behavioralRecordSupport = R"cpp(namespace pyc_behavior {

template <class Wire, class Layout, bool Deferred = false, bool Shared = false>
class RecordState {
  using Image = Bits<Wire::width>;
  using Packed = typename Wire::packed_type;

  struct KnownWire {
    const Image &image;
    operator Wire() const noexcept { return Wire::fromPacked(Packed::known(image)); }
  };

  struct DeferredMirror {
    mutable std::optional<Wire> packed{std::in_place};
    // Native commits keep the value plane current until a packed read.
    Image image;
    mutable bool dirty = false;
  };

public:
  using Candidate = typename Layout::Candidate;

  Layout fields;
  decltype(auto) value() const noexcept {
    if constexpr (Shared) {
      if (mirror_.dirty)
        return Wire::fromPacked(Packed::known(mirror_.image));
      return Wire(*mirror_.packed);
    } else if constexpr (Deferred) {
      materialize();
      return static_cast<const Wire &>(*mirror_.packed);
    } else {
      return (mirror_);
    }
  }

  template <unsigned Low, unsigned Width, class Field>
  decltype(auto) readField(const Field &field) const noexcept {
    if constexpr (Shared && std::is_integral_v<Field>) {
      if (mirror_.dirty)
        return FourState<Width>::known(gfsim::extract<Width>(mirror_.image, Low));
      return slice<Width>(mirror_.packed->packed(), Low);
    } else if constexpr (std::is_integral_v<Field>) {
      return slice<Width>(value().packed(), Low);
    } else {
      return field.packed();
    }
  }

  void prepare(const Level &enabled, const Candidate &candidate) {
    if (!enabled.isFullyKnown())
      throw gfsim::FourStateViolation("dffe enable must be known at posedge");
    if (isOne(enabled)) {
      reset_.reset();
      pending_ = candidate;
    } else {
      hold();
    }
  }

  void hold() noexcept {
    pending_.reset();
    reset_.reset();
  }

  void reset(const Wire &initial) noexcept {
    pending_.reset();
    reset_ = initial;
  }

  bool commit() noexcept {
    if (reset_) {
      if constexpr (Deferred)
        mirror_.dirty = false;
      auto &committed = packedMirror();
      committed = *reset_;
      fields.load(committed);
      return true;
    }
    if (!pending_)
      return false;
    if constexpr (Deferred)
      materialize(); // Preserve committed bits outside the partial edit.
    fields.apply(packedMirror(), *pending_);
    return true;
  }

  void merge(Candidate &result, const Level &condition, const Candidate &yes,
             const Candidate &no) const noexcept {
    fields.merge(value(), result, condition, yes, no);
  }

protected:
  template <class Edit>
  void applyKnown(const Edit &edit) noexcept {
    if constexpr (Deferred) {
      fields.applyKnown(mirror_.image, edit);
      mirror_.dirty = true;
    } else {
      fields.applyKnown(mirror_, edit);
    }
  }

  bool refreshKnownness() noexcept {
    const auto &current = packedMirror().packed();
    const bool known = current.isFullyKnown();
    if constexpr (Deferred)
      if (known)
        mirror_.image = current.value();
    return known;
  }

private:
  void materialize() const noexcept {
    if (mirror_.dirty) {
      mirror_.packed.emplace(KnownWire{mirror_.image});
      mirror_.dirty = false;
    }
  }

  Wire &packedMirror() noexcept {
    if constexpr (Deferred)
      return *mirror_.packed;
    else
      return mirror_;
  }

  std::conditional_t<Deferred, DeferredMirror, Wire> mirror_;
  std::optional<Wire> reset_;
  std::optional<Candidate> pending_;
};

template <class Wire, class Layout, bool Deferred = false, bool Shared = false>
class KnownRecordState : public RecordState<Wire, Layout, Deferred, Shared> {
  using Base = RecordState<Wire, Layout, Deferred, Shared>;

public:
  void prepare(const Level &enabled, const typename Layout::Candidate &candidate) {
    Base::prepare(enabled, candidate);
    pendingKnown_ = false;
  }

  void prepareKnown() noexcept {
    Base::hold();
    pendingKnown_ = true;
  }

  void reset(const Wire &initial) noexcept {
    Base::reset(initial);
    pendingKnown_ = false;
  }

  void discard() noexcept { pendingKnown_ = false; }
  bool isFullyKnown() const noexcept { return known_; }

  template <unsigned Low, unsigned Width, class Field>
  decltype(auto) readField(const Field &field) const noexcept {
    if constexpr (Deferred && std::is_integral_v<Field>)
      if (known_)
        return FourState<Width>::known(Bits<Width>{static_cast<std::uint64_t>(field)});
    return Base::template readField<Low, Width>(field);
  }

  // The caller owns the memo entry until commit. Keep only the prepared
  // intent here so neither a pointer nor a copy survives a subsequent Work.
  void commit(const typename Layout::KnownEdit *edit) noexcept {
    if (pendingKnown_ && edit) {
      // Native capture requires a fully known record. Only a writing Xfer
      // can change committed state, and it invalidates the capture key.
      Base::applyKnown(*edit);
    } else if (Base::commit()) {
      known_ = Base::refreshKnownness();
    }
    pendingKnown_ = false;
  }

private:
  bool known_ = false;
  bool pendingKnown_ = false;
};

template <class Image, class Row>
void applyKnownRecordRow(Image &image, Row &row, unsigned low,
                         std::uint64_t value) noexcept {
  row = Row::fromPacked(FourState<Row::width>::known(Bits<Row::width>{value}));
  writeKnownBits<Row::width>(image, low, value);
}

template <unsigned Low, unsigned Width, class State, class Field>
decltype(auto) readRecordField(const State &mirror, const Field &field) noexcept {
  // Compact scalar members carry the value plane. Cold reads use the
  // committed mirror, which also holds their known and Z planes.
  if constexpr (std::is_integral_v<Field>)
    return slice<Width>(mirror.packed(), Low);
  else
    return field.packed();
}

template <unsigned Low, class State, class Storage, class Field>
void applyRecordField(State &mirror, Storage &current,
                      const std::optional<Field> &edit) noexcept {
  if (edit) {
    if constexpr (std::is_integral_v<Storage>)
      current = static_cast<Storage>(edit->packed().value().value());
    else
      current = *edit;
    mirror.assignSlice(Low, pack(*edit));
  }
}

template <class Field>
std::optional<Field> mergeRecordField(const Level &condition,
                                      const typename Field::packed_type &current,
                                      const std::optional<Field> &yes,
                                      const std::optional<Field> &no) noexcept {
  if (!yes && !no)
    return std::nullopt;
  return Field::fromPacked(gfsim::select(condition.packed(),
      yes ? pack(*yes) : current, no ? pack(*no) : current));
}

enum class RowMerge { None, NewValue, OldValue };

template <class Index, class Row> struct RecordRowEdit {
  Index index;
  Row value;
  RowMerge merge = RowMerge::None;
};

template <class Edit>
std::optional<Edit> mergeRecordRowEdit(std::optional<Edit> yes,
                                        std::optional<Edit> no) noexcept {
  // A single lexical row write with no loop or call can reach both arms
  // only if it precedes the branch. Both candidates then contain that same
  // edit. One-sided edits meet the committed row, but keep the true arm's
  // value plane even where the output becomes unknown.
  if (yes) {
    if (!no && yes->merge == RowMerge::None)
      yes->merge = RowMerge::NewValue;
    return yes;
  }
  if (no)
    no->merge = RowMerge::OldValue;
  return no;
}

template <unsigned Low, class State, class Table, class Edit>
void applyRecordRow(State &mirror, Table &current,
                    const std::optional<Edit> &candidate) noexcept {
  if (!candidate)
    return;
  const auto &edit = *candidate;
  using Row = wire<typename Table::element_type>;
  auto apply = [&](std::size_t index, const Row &value) {
    auto &old = current.element(index);
    if (edit.merge == RowMerge::OldValue)
      old = Row::fromPacked(gfsim::select(FourState<1>::unknown(), old.packed(), value.packed()));
    else if (edit.merge == RowMerge::NewValue)
      old = Row::fromPacked(gfsim::select(FourState<1>::unknown(), value.packed(), old.packed()));
    else
      old = value;
    mirror.assignSlice(Low + (Table::size - 1 - index) * Row::width, old.packed());
  };
  if (edit.index.isFullyKnown()) {
    const auto index = edit.index.value().value();
    if (index < Table::size)
      apply(index, edit.value);
    return;
  }
  evaluateFourState([&] {
    auto updated = current;
    replace(updated, edit.index, edit.value);
    for (std::size_t index = 0; index < Table::size; ++index)
      apply(index, updated.element(index));
  });
}

} // namespace pyc_behavior
)cpp";
constexpr llvm::StringLiteral behavioralParallelSupport = R"cpp(#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <mutex>
#include <thread>
#include <vector>

namespace pyc_bpar {

inline double nowMicros() noexcept {
  return std::chrono::duration<double, std::micro>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

struct Options {
  unsigned workers = 1;
  unsigned spin = 64;
  double thresholdUs = 30.0;
  double minGainUs = 30.0;
  bool log = false;
};

inline Options &options() {
  static Options value = [] {
    Options result;
    if (const char *workers = std::getenv("PYC_WORKERS"))
      if (const long parsed = std::strtol(workers, nullptr, 10); parsed > 0)
        result.workers = static_cast<unsigned>(parsed);
    if (result.workers > 64)
      result.workers = 64;
    if (const char *threshold = std::getenv("PYC_PAR_MIN_US"))
      if (const double parsed = std::strtod(threshold, nullptr); parsed > 0.0)
        result.thresholdUs = parsed;
    if (const char *gain = std::getenv("PYC_PAR_MIN_GAIN_US"))
      if (const double parsed = std::strtod(gain, nullptr); parsed >= 0.0)
        result.minGainUs = parsed;
    if (const char *spin = std::getenv("PYC_PAR_SPIN"))
      if (const long parsed = std::strtol(spin, nullptr, 10); parsed >= 0)
        result.spin = static_cast<unsigned>(parsed);
    result.log = std::getenv("PYC_PAR_LOG") != nullptr;
    return result;
  }();
  return value;
}

#if defined(PYC_BPAR_TEST_LOAD_US)
inline void testLoadUs(double microseconds) {
  static const double nanosecondsPerIteration = [] {
    volatile unsigned long long accumulator = 1;
    const long iterations = 200000;
    const double start = nowMicros();
    for (long index = 0; index < iterations; ++index)
      accumulator = accumulator * 6364136223846793005ULL + 1442695040888963407ULL;
    return (nowMicros() - start) * 1000.0 / static_cast<double>(iterations);
  }();
  const long iterations =
      static_cast<long>(microseconds * 1000.0 / nanosecondsPerIteration);
  volatile unsigned long long accumulator = 7;
  for (long index = 0; index < iterations; ++index)
    accumulator = accumulator * 6364136223846793005ULL + 1442695040888963407ULL;
}

// Test-only path: compile with -DPYC_BPAR_TEST_LOAD_US=<us> and select a batch
// with PYC_BPAR_TEST_LOAD_BATCH=<id> to model a heavier child.
inline void testLoad(unsigned batch) {
  static const long selected = [] {
    const char *value = std::getenv("PYC_BPAR_TEST_LOAD_BATCH");
    return value ? std::strtol(value, nullptr, 10) : -1;
  }();
  if (selected >= 0 && static_cast<long>(batch) == selected)
    testLoadUs(static_cast<double>(PYC_BPAR_TEST_LOAD_US));
}
#else
inline void testLoad(unsigned) noexcept {}
#endif

inline void spinHint(unsigned &spins) noexcept {
  ++spins;
  if (spins <= options().spin) {
#if defined(__GNUC__) && (defined(__x86_64__) || defined(__i386__))
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    asm volatile("yield" ::: "memory");
#endif
    return;
  }
  std::this_thread::yield();
}

struct Job {
  void (*invoke)(void *, unsigned) = nullptr;
  void *context = nullptr;
  unsigned count = 0;
  unsigned batch = 0;
};

// Resident pool whose callers take part in the work: PYC_WORKERS counts the
// executing threads including the calling one, so the pool starts one fewer.
// Every batch is published as a frame and each thread claims tasks from the
// frame's counter. A caller waiting for tasks claimed by others helps newer
// frames, so a batch opened inside a task finishes before the enclosing one
// moves on. A frame stays published until its last task reports done.
class Pool {
public:
  Pool() {
    workers_ = options().workers;
    threads_.reserve(workers_);
    for (unsigned index = 1; index < workers_; ++index)
      threads_.emplace_back([this] { worker(); });
  }

  ~Pool() {
    stop_.store(true, std::memory_order_release);
    for (auto &thread : threads_)
      thread.join();
  }

  unsigned workers() const noexcept { return workers_; }

  // Returns false when every frame is in use; the caller then runs the batch
  // inline.
  bool dispatch(const Job &job) {
    Frame *frame = acquire(job);
    if (!frame)
      return false;
    assist(*frame);
    unsigned spins = 0;
    while (frame->done.load(std::memory_order_acquire) < job.count) {
      if (help(static_cast<unsigned>(frame - frames_)))
        spins = 0;
      else
        spinHint(spins);
    }
    // Every task reported done, so no thread can claim or run one again.
    std::exception_ptr error;
    if (frame->failed.load(std::memory_order_acquire)) {
      std::lock_guard<std::mutex> lock(errorMutex_);
      error = std::move(errors_[frame - frames_]);
    }
    frame->job.store(nullptr, std::memory_order_release);
    if (error)
      std::rethrow_exception(error);
    return true;
  }

private:
  static constexpr unsigned kMaxFrames = 128;
  static constexpr std::uint64_t kIndexMask = 0xffffffffull;
  // One published batch. head packs the batch's generation with its size and
  // next packs the same generation with the number of claimed tasks, so a
  // thread holding data of an older batch cannot claim a task of a newer one.
  // The members have no default initializer: GCC rejects an in-class static
  // definition of a member whose type still needs one.
  struct alignas(64) Frame {
    std::atomic<const Job *> job;
    std::atomic<std::uint64_t> head;
    std::atomic<std::uint64_t> next;
    std::atomic<unsigned> done;
    std::atomic<bool> failed;
  };
  static inline Frame frames_[kMaxFrames]{};
  static inline std::atomic<unsigned> frameHigh_{0};
  static inline std::atomic<std::uint64_t> generation_{0};
  static inline std::mutex errorMutex_;
  static inline std::exception_ptr errors_[kMaxFrames]{};

  // Claim a free frame and publish the batch as a new generation. The job is
  // written first and the generation last, so a thread that wins a claim of
  // this generation already sees the job.
  Frame *acquire(const Job &job) {
    if (job.count > kIndexMask)
      return nullptr;
    for (unsigned slot = 0; slot < kMaxFrames; ++slot) {
      Frame &frame = frames_[slot];
      const Job *expected = nullptr;
      if (!frame.job.compare_exchange_strong(expected, &job,
                                             std::memory_order_acq_rel,
                                             std::memory_order_relaxed))
        continue;
      const std::uint64_t generation =
          generation_.fetch_add(1, std::memory_order_relaxed) + 1;
      frame.head.store((generation << 32) | job.count,
                       std::memory_order_relaxed);
      frame.done.store(0, std::memory_order_relaxed);
      frame.failed.store(false, std::memory_order_relaxed);
      frame.next.store(generation << 32, std::memory_order_release);
      unsigned high = frameHigh_.load(std::memory_order_relaxed);
      while (high < slot + 1 &&
             !frameHigh_.compare_exchange_weak(high, slot + 1,
                                               std::memory_order_release,
                                               std::memory_order_relaxed)) {
      }
      return &frame;
    }
    return nullptr;
  }

  // Take the next unclaimed task of a frame. The claim carries the generation
  // its thread observed, so it fails once the frame belongs to another batch.
  static bool claim(Frame &frame, unsigned &index) {
    const std::uint64_t head = frame.head.load(std::memory_order_acquire);
    std::uint64_t next = frame.next.load(std::memory_order_relaxed);
    while ((next >> 32) == (head >> 32) &&
           (next & kIndexMask) < (head & kIndexMask)) {
      if (frame.next.compare_exchange_weak(next, next + 1,
                                           std::memory_order_acquire,
                                           std::memory_order_relaxed)) {
        index = static_cast<unsigned>(next & kIndexMask);
        return true;
      }
    }
    return false;
  }

  // Run the remaining tasks of a frame. A successful claim proves the frame
  // still holds that generation.
  static bool assist(Frame &frame) {
    bool worked = false;
    for (unsigned index; claim(frame, index);) {
      const Job job = *frame.job.load(std::memory_order_acquire);
      try {
        testLoad(job.batch);
        job.invoke(job.context, index);
      } catch (...) {
        if (!frame.failed.exchange(true, std::memory_order_acq_rel)) {
          std::lock_guard<std::mutex> lock(errorMutex_);
          errors_[&frame - frames_] = std::current_exception();
        }
      }
      frame.done.fetch_add(1, std::memory_order_release);
      worked = true;
    }
    return worked;
  }

  // Run one task of the newest frame above the given slot that still has one.
  // Only called by threads with no work of their own.
  static bool help(unsigned above) {
    const unsigned high = std::min(frameHigh_.load(std::memory_order_acquire),
                                   kMaxFrames);
    for (unsigned slot = high; slot-- > above;)
      if (assist(frames_[slot]))
        return true;
    return false;
  }

  void worker() {
    unsigned spins = 0;
    double lastWork = nowMicros();
    for (;;) {
      if (stop_.load(std::memory_order_acquire))
        return;
      if (help(0)) {
        lastWork = nowMicros();
        spins = 0;
      } else if (nowMicros() - lastWork > 200.0) {
        // Stop burning a core when the model runs serially for a long stretch.
        std::this_thread::sleep_for(std::chrono::microseconds(20));
      } else {
        spinHint(spins);
      }
    }
  }

  unsigned workers_ = 1;
  std::vector<std::thread> threads_;
  std::atomic<bool> stop_{false};
};

inline Pool &pool() {
  static Pool instance;
  return instance;
}

// The emitted serial arm stays a straight sequence of direct preparations
// when there is no helper to overlap with.
inline bool serial() { return pool().workers() <= 1; }

struct AdaptiveState {
  std::atomic<double> serialUs{0.0};
  std::atomic<unsigned> samples{0};
  std::atomic<unsigned> strikes{0};
  std::atomic<unsigned> parallelSamples{0};
  std::atomic<unsigned> cooldown{0};
  std::atomic<bool> parallel{false};
};

// One state per batch, fixed in size: the instances of one body prepare
// their batches on different threads at once and share the state.
inline AdaptiveState &stateFor(unsigned batch) {
  static std::vector<AdaptiveState> states(4096);
  static AdaptiveState never;
  return batch < states.size() ? states[batch] : never;
}

template <class T> inline T load(const std::atomic<T> &value) noexcept {
  return value.load(std::memory_order_relaxed);
}

template <class T>
inline void store(std::atomic<T> &target, T value) noexcept {
  target.store(value, std::memory_order_relaxed);
}

template <class Body>
inline void invokeSerial(Body &body, unsigned batch, unsigned count) {
  for (unsigned index = 0; index < count; ++index) {
    testLoad(batch);
    body(index);
  }
}

template <class Body>
inline void run(unsigned batch, unsigned count, Body &&body) {
  if (count == 0)
    return;
  if (pool().workers() <= 1) {
    invokeSerial(body, batch, count);
    return;
  }
  const Options &config = options();
  AdaptiveState &state = stateFor(batch);
  if (!load(state.parallel)) {
    const double start = nowMicros();
    invokeSerial(body, batch, count);
    const double elapsed = nowMicros() - start;
    const unsigned samples = load(state.samples);
    store(state.serialUs, samples == 0
                              ? elapsed
                              : load(state.serialUs) * 0.75 + elapsed * 0.25);
    store(state.samples, samples + 1);
    if (config.log && samples < 3)
      std::fprintf(stderr,
                   "[pyc_bpar] batch=%u n=%u serial=%.2fus avg=%.2fus\n",
                   batch, count, elapsed, load(state.serialUs));
    const unsigned cooldown = load(state.cooldown);
    if (samples + 1 >= (cooldown != 0 ? cooldown : 3) &&
        load(state.serialUs) > config.thresholdUs) {
      store(state.parallel, true);
      store(state.strikes, 0u);
      store(state.parallelSamples, 0u);
      store(state.cooldown, 0u);
      if (config.log)
        std::fprintf(stderr,
                     "[pyc_bpar] batch=%u n=%u enable parallel avg=%.2fus "
                     "threshold=%.2fus\n",
                     batch, count, load(state.serialUs), config.thresholdUs);
    }
    return;
  }
  Job job;
  job.invoke = [](void *context, unsigned index) {
    (*static_cast<Body *>(context))(index);
  };
  job.context = &body;
  job.count = count;
  job.batch = batch;
  const double start = nowMicros();
  if (!pool().dispatch(job)) {
    invokeSerial(body, batch, count);
    return;
  }
  const double span = nowMicros() - start;
  const unsigned parallelSamples = load(state.parallelSamples);
  if (config.log && parallelSamples < 3)
    std::fprintf(stderr,
                 "[pyc_bpar] batch=%u n=%u parallel span=%.2fus serial=%.2fus\n",
                 batch, count, span, load(state.serialUs));
  store(state.parallelSamples, parallelSamples + 1);
  const double serialUs = load(state.serialUs);
  const bool profitable =
      span + config.minGainUs <= serialUs && span < serialUs * 0.95;
  if (!profitable) {
    const unsigned strikes = load(state.strikes) + 1;
    store(state.strikes, strikes);
    if (strikes >= 2) {
      const unsigned cooldown = load(state.cooldown);
      store(state.parallel, false);
      store(state.samples, 0u);
      store(state.strikes, 0u);
      store(state.cooldown, cooldown == 0 ? 16u : std::min(cooldown * 2, 512u));
      if (config.log)
        std::fprintf(stderr,
                     "[pyc_bpar] batch=%u n=%u revert serial span=%.2fus "
                     "serial=%.2fus\n",
                     batch, count, span, serialUs);
    }
  } else {
    store(state.strikes, 0u);
  }
}
} // namespace pyc_bpar
)cpp";
