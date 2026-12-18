#ifndef PYCIRCUIT_CPP_WORK_OUTLINING_H
#define PYCIRCUIT_CPP_WORK_OUTLINING_H
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/raw_ostream.h"
#include <algorithm>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

namespace acir::compiler {
// This is a code-size target between complete statement groups, not a limit
// on an indivisible scalar expression or region evaluator.
class CppWorkOutlining {
public:
  static constexpr std::size_t outlineTriggerBytes = 256 * 1024;
  static constexpr std::size_t partBytes = 8 * 1024;
  static constexpr std::size_t pageFields = 32;
  static constexpr std::size_t dispatchFanout = 32;
  CppWorkOutlining() : stream(pending) {}

  struct PlaneReference {
    std::string storage, value;
  };
  PlaneReference plane(llvm::StringRef type, llvm::StringRef name,
                       bool borrowedConstant = false) {
    auto page = planes.size() / pageFields;
    planes.push_back({type.str(), name.str(), borrowedConstant});
    std::string value =
        "pyc_values.page_" + std::to_string(page) + "." + name.str();
    return {value, borrowedConstant ? "(*" + value + ")" : value};
  }
  // Called only at emission-owned statement boundaries, never by inspecting
  // generated C++ syntax. Region-local temporaries remain in one group.
  void finishStatement() {
    stream.flush();
    if (!pending.empty())
      append(parts, pending);
    pending.clear();
  }
  void initialize(llvm::StringRef statement) { append(initializers, statement); }
  void emit(llvm::raw_ostream &out, bool known = false,
            llvm::StringRef guard = {}) {
    std::string prefix = known ? "pyc_known_work" : "pyc_work";
    std::string frame = prefix + "_frame";
    out << "private:\n  // Work statement target: " << partBytes
        << " bytes; largest indivisible group: " << maxStatementBytes
        << " bytes.\n";
    for (std::size_t start = 0; start < planes.size(); start += pageFields) {
      auto page = start / pageFields;
      out << "  struct " << prefix << "_page_" << page << " {\n";
      for (std::size_t i = start;
           i < std::min(start + pageFields, planes.size()); ++i) {
        auto &plane = planes[i];
        out << "    " << (plane.constant ? "const " : "") << plane.type
            << (plane.constant ? " *" : " ") << plane.name
            << (plane.constant ? " = nullptr" : "") << ";\n";
      }
      // Each constructor initializes at most one page. A single large frame
      // constructor must not become the new unbounded generated function.
      out << "    pyc_work_noinline " << prefix << "_page_" << page
          << "() {}\n  };\n";
    }
    out << "  struct " << frame << " {\n";
    for (std::size_t start = 0; start < planes.size(); start += pageFields) {
      auto page = start / pageFields;
      out << "    " << prefix << "_page_" << page << " page_" << page << ";\n";
    }
    // Dynamic fields are overwritten on each Work. Fields proved independent
    // of ports and state are filled once, before publishing the new frame.
    out << "  };\n  std::unique_ptr<" << frame << "> " << frame
        << "_storage;\n";
    auto initCalls = emitParts(out, frame, initializers, frame + "_init_",
                               frame + "_init_dispatch_", "static ");
    auto calls = emitParts(out, frame, parts, prefix + "_part_",
                           prefix + "_dispatch_", "");
    out << "  static auto " << frame << "_create() {\n"
        << "    auto storage = std::make_unique_for_overwrite<" << frame
        << ">();\n";
    for (const auto &call : initCalls)
      out << "    " << call << "(*storage);\n";
    out << "    return storage;\n  }\n";
    if (known) {
      out << "  void pyc_run_known_work() {\n";
    } else {
      out << "public:\n  void Work() {\n    pyc_clear_check_snapshots();\n"
             "    try {\n";
      if (!guard.empty())
        out << "      if (" << guard << ") return pyc_run_known_work();\n";
    }
    out << "      if (!" << frame << "_storage) " << frame << "_storage = "
        << frame << "_create();\n"
        << "      auto &pyc_values = *" << frame << "_storage;\n";
    for (auto &name : calls)
      out << "      " << name << "(pyc_values);\n";
    if (!known)
      out << "    } catch (...) { DiscardNext(); throw; }\n";
    out << "  }\n";
  }

private:
  std::string pending;

public:
  llvm::raw_string_ostream stream;

private:
  struct Plane {
    std::string type, name;
    bool constant;
  };
  static std::vector<std::string>
  emitParts(llvm::raw_ostream &out, llvm::StringRef frame,
            const std::vector<std::string> &groups, const std::string &partPrefix,
            const std::string &dispatchPrefix, llvm::StringRef qualifier) {
    std::vector<std::string> calls;
    for (std::size_t i = 0; i < groups.size(); ++i) {
      auto name = partPrefix + std::to_string(i);
      out << "  " << qualifier << "pyc_work_noinline void " << name << "(" << frame
          << " &pyc_values) {\n"
          << groups[i] << "  }\n";
      calls.push_back(name);
    }
    // Preserve order, while also bounding call-only dispatch functions.
    for (std::size_t level = 0; calls.size() > dispatchFanout; ++level) {
      std::vector<std::string> next;
      for (std::size_t start = 0; start < calls.size();
           start += dispatchFanout) {
        auto name = dispatchPrefix + std::to_string(level) + "_" +
                    std::to_string(start / dispatchFanout);
        out << "  " << qualifier << "pyc_work_noinline void " << name << "(" << frame
            << " &pyc_values) {\n";
        for (std::size_t i = start;
             i < std::min(start + dispatchFanout, calls.size()); ++i)
          out << "    " << calls[i] << "(pyc_values);\n";
        out << "  }\n";
        next.push_back(name);
      }
      calls = std::move(next);
    }
    return calls;
  }
  void append(std::vector<std::string> &groups, llvm::StringRef statement) {
    maxStatementBytes = std::max(maxStatementBytes, statement.size());
    if (groups.empty() || (!groups.back().empty() &&
                           groups.back().size() + statement.size() > partBytes))
      groups.emplace_back();
    groups.back().append(statement);
  }

  std::vector<std::string> parts, initializers;
  std::vector<Plane> planes;
  std::size_t maxStatementBytes = 0;
};

inline llvm::StringRef cppWorkModulePoolSupport() {
  static const std::string pool = [] {
    std::string text = R"cpp(
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <mutex>
#include <span>
#include <thread>
#include <vector>

// Resident pool whose callers take part in the work: PYC_WORKERS counts the
// executing threads including the calling one, so the pool starts one fewer.
// Every batch is published as a frame and each thread claims tasks from the
// frame's counter; a leader waiting for tasks claimed by others helps newer
// frames. A frame stays published until its last task reports done.
class pyc_module_pool {
public:
  static pyc_module_pool &instance() {
    static pyc_module_pool pool(workers_from_env());
    return pool;
  }
  static std::size_t workers_from_env() {
    if (const char *v = std::getenv("PYC_WORKERS")) {
      const long p = std::strtol(v, nullptr, 10);
      if (p > 0) return static_cast<std::size_t>(p);
    }
    return 1;
  }
  std::size_t workers() const { return workers_; }

  void run(std::span<const gfsim::WorkItem> items) {
    if (items.empty())
      return;
    Frame *frame = workers_ > 1 && items.size() > 1
                       ? acquire_frame(items.data(), items.size())
                       : nullptr;
    if (!frame) {
      for (const gfsim::WorkItem &it : items)
        it.work(it.instance);
      return;
    }
    for (std::size_t i; claim(*frame, i);)
      execute(*frame, items[i]);
    // Tasks claimed by other threads may still be running; help other frames
    // instead of idling until this one is complete.
    while (frame->done.load(std::memory_order_acquire) < items.size()) {
      help_frames();
      __builtin_ia32_pause();
    }
    // Every task reported done, so no thread can claim or run one again.
    std::exception_ptr error = take_error(*frame);
    frame->items.store(nullptr, std::memory_order_release);
    if (error)
      std::rethrow_exception(error);
  }

private:
  static constexpr std::size_t kMaxFrames = 128;
  static constexpr std::uint64_t kIndexMask = 0xffffffffull;
  // One published batch. head packs the batch's generation with its size and
  // next packs the same generation with the number of claimed tasks, so a
  // thread holding data of an older batch cannot claim a task of a newer one.
  // The members have no default initializer: GCC rejects an in-class static
  // definition of a member whose type still needs one.
  struct alignas(64) Frame {
    std::atomic<const gfsim::WorkItem *> items;
    std::atomic<std::uint64_t> head;
    std::atomic<std::uint64_t> next;
    std::atomic<std::size_t> done;
    std::atomic<bool> failed;
  };
  static inline Frame frames_[kMaxFrames]{};
  static inline std::atomic<unsigned> frame_hi_{0};
  static inline std::atomic<std::uint64_t> frame_generation_{0};
  static inline std::mutex errorMutex_;
  static inline std::exception_ptr errors_[kMaxFrames]{};

  explicit pyc_module_pool(std::size_t workers)
      : workers_(std::clamp<std::size_t>(workers, 1, 64)) {
    for (std::size_t i = 1; i < workers_; ++i)
      threads_.emplace_back([this] { worker(); });
  }
  ~pyc_module_pool() {
    retire_.store(true, std::memory_order_release);
    for (auto &t : threads_)
      t.join();
  }

  // Claim a free frame and publish the batch as a new generation. items is
  // written first and the generation last, so a thread that wins a claim of
  // this generation already sees the item array.
  Frame *acquire_frame(const gfsim::WorkItem *items, std::size_t size) {
    if (size > kIndexMask)
      return nullptr;
    for (std::size_t f = 0; f < kMaxFrames; ++f) {
      Frame &frame = frames_[f];
      const gfsim::WorkItem *expected = nullptr;
      if (!frame.items.compare_exchange_strong(expected, items,
                                                std::memory_order_acq_rel,
                                                std::memory_order_relaxed))
        continue;
      const std::uint64_t generation =
          frame_generation_.fetch_add(1, std::memory_order_relaxed) + 1;
      frame.head.store((generation << 32) | size, std::memory_order_relaxed);
      frame.done.store(0, std::memory_order_relaxed);
      frame.failed.store(false, std::memory_order_relaxed);
      frame.next.store(generation << 32, std::memory_order_release);
      unsigned hi = frame_hi_.load(std::memory_order_relaxed);
      while (hi < f + 1 &&
             !frame_hi_.compare_exchange_weak(hi, static_cast<unsigned>(f + 1),
                                              std::memory_order_release,
                                              std::memory_order_relaxed)) {
      }
      return &frame;
    }
    return nullptr;
  }

  // Take the next unclaimed task of a frame. The claim carries the generation
  // its thread observed, so it fails once the frame belongs to another batch.
  static bool claim(Frame &frame, std::size_t &index) {
    const std::uint64_t head = frame.head.load(std::memory_order_acquire);
    std::uint64_t next = frame.next.load(std::memory_order_relaxed);
    while ((next >> 32) == (head >> 32) &&
           (next & kIndexMask) < (head & kIndexMask)) {
      if (frame.next.compare_exchange_weak(next, next + 1,
                                           std::memory_order_acquire,
                                           std::memory_order_relaxed)) {
        index = static_cast<std::size_t>(next & kIndexMask);
        return true;
      }
    }
    return false;
  }

  // Run one task. A throwing task still reports done; the caller rethrows the
  // first exception once every task of the frame has finished.
  static void execute(Frame &frame, const gfsim::WorkItem &item) {
    try {
    item.work(item.instance);
    } catch (...) {
      if (!frame.failed.exchange(true, std::memory_order_acq_rel)) {
        std::lock_guard<std::mutex> lock(errorMutex_);
        errors_[&frame - frames_] = std::current_exception();
      }
    }
    frame.done.fetch_add(1, std::memory_order_release);
  }

  // Take the first exception of a frame. Only called after every task
  // reported done and before the frame is released for reuse.
  static std::exception_ptr take_error(Frame &frame) {
    std::exception_ptr error;
    if (frame.failed.load(std::memory_order_acquire)) {
      std::lock_guard<std::mutex> lock(errorMutex_);
      error = std::move(errors_[&frame - frames_]);
    }
    return error;
  }

  // Run one task of the newest frame that still has one. Only called by
  // threads with no work of their own.
  static void help_frames() {
    const unsigned hi =
        std::min<unsigned>(frame_hi_.load(std::memory_order_acquire),
                           static_cast<unsigned>(kMaxFrames));
    for (unsigned f = hi; f-- > 0;) {
      Frame &frame = frames_[f];
      std::size_t index;
      // A successful claim proves the frame still holds that generation.
      if (claim(frame, index)) {
        execute(frame, frame.items.load(std::memory_order_acquire)[index]);
        return;
      }
    }
  }

  void worker() noexcept {
    for (;;) {
      if (retire_.load(std::memory_order_relaxed))
        return;
      help_frames();
      __builtin_ia32_pause();
    }
  }

  std::size_t workers_ = 1;
  std::vector<std::thread> threads_;
  std::atomic<bool> retire_{false};
};
)cpp";
    return text;
  }();
  return pool;
}

inline llvm::StringRef cppWorkRuntimeSupport() {
  return R"cpp(
#if defined(_MSC_VER)
#define pyc_work_noinline __declspec(noinline)
#else
#define pyc_work_noinline __attribute__((noinline))
#endif

template <class Word, bool Value> const Word &pyc_work_bit() noexcept {
  static const Word bit = Word::known(gfsim::Bits<1>{Value});
  return bit;
}

template <std::size_t OutputLanes, std::size_t InputLanes, class Plane>
struct pyc_work_broadcast_view {
  const Plane &source;
  decltype(auto) element(std::size_t lane) const noexcept {
    return source.element(lane / OutputLanes * InputLanes + lane % InputLanes);
  }
};

template <std::size_t OutputLanes, std::size_t InputLanes, class Plane>
auto pyc_work_broadcast(const Plane &source) noexcept {
  return pyc_work_broadcast_view<OutputLanes, InputLanes, Plane>{source};
}

template <class Expression>
struct pyc_work_expression_view {
  Expression expression;
  auto element(std::size_t lane) const noexcept { return expression(lane); }
};

template <class Condition, class True, class False>
auto pyc_work_select_lane(const Condition &condition, const True &whenTrue,
                          const False &whenFalse, std::size_t lane) noexcept {
  const auto guard = condition.element(lane).packed();
  if (guard.isFullyKnown())
    return guard.value().toBool() ? whenTrue.element(lane)
                                  : whenFalse.element(lane);
  using Wire = std::remove_cvref_t<decltype(whenTrue.element(lane))>;
  return Wire::fromPacked(select(guard, whenTrue.element(lane).packed(),
                                        whenFalse.element(lane).packed()));
}

template <class Output, class Condition, class True, class False>
void pyc_work_select(Output &out, const Condition &condition,
                     const True &whenTrue, const False &whenFalse) noexcept {
  for (std::size_t lane = 0; lane < Output::size; ++lane)
    out.element(lane) = pyc_work_select_lane(condition, whenTrue, whenFalse, lane);
}

template <std::size_t Group, class Output, class Condition, class True,
          class False>
void pyc_work_select(Output &out,
                     const pyc_work_broadcast_view<Group, 1, Condition> &condition,
                     const True &whenTrue, const False &whenFalse) noexcept {
  static_assert(Output::size % Group == 0);
  using Wire = std::remove_cvref_t<decltype(out.element(0))>;
  for (std::size_t first = 0; first < Output::size; first += Group) {
    const auto guard = condition.source.element(first / Group).packed();
    if (guard.isFullyKnown()) {
      const auto copy = [&](const auto &source) {
        for (std::size_t lane = first; lane < first + Group; ++lane)
          out.element(lane) = source.element(lane);
      };
      if (guard.value().toBool())
        copy(whenTrue);
      else
        copy(whenFalse);
    } else {
      for (std::size_t lane = first; lane < first + Group; ++lane)
        out.element(lane) = Wire::fromPacked(
            select(guard, whenTrue.element(lane).packed(),
                         whenFalse.element(lane).packed()));
    }
  }
}
)cpp";
}
} // namespace acir::compiler
#endif
