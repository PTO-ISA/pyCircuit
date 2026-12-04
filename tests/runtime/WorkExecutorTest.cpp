#include "gfsim/WorkExecutor.h"
#include "gfsim/SimSystem.h"
#include "gfsim/dff.h"
#include "gtest/gtest.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>

extern "C" gfsim::WorkExecutor *makeBorrowedExecutor();
extern "C" void destroyBorrowedExecutor(gfsim::WorkExecutor *);
extern "C" void runBorrowedExecutor(gfsim::WorkExecutor *, const gfsim::WorkItem *);

namespace {
using namespace std::chrono_literals;
template <unsigned W> auto known(unsigned value) {
  return gfsim::wire<gfsim::Bits<W>>::known(gfsim::Bits<W>{value});
}

TEST(WorkExecutorTest, PositiveWorkerCountAndExactOnceBorrowedTasks) {
  EXPECT_THROW(gfsim::WorkExecutor(0), std::invalid_argument);
  for (unsigned workers : {1u, 2u}) {
    gfsim::WorkExecutor executor(workers);
    EXPECT_EQ(executor.workers(), workers);
    std::array<std::atomic<unsigned>, 7> counts{};
    std::array<gfsim::WorkItem, 7> tasks{};
    for (std::size_t i = 0; i < tasks.size(); ++i)
      tasks[i] = {&counts[i],
                  [](void *p) { ++*static_cast<std::atomic<unsigned> *>(p); }};
    executor.run(tasks);
    executor.run(tasks);
    for (const auto &count : counts)
      EXPECT_EQ(count.load(), 2u);
    executor.run({});
    auto invalid = tasks;
    invalid.back().work = nullptr;
    EXPECT_THROW(executor.run(invalid), std::invalid_argument);
    for (const auto &count : counts)
      EXPECT_EQ(count.load(), 2u);
  }
}

TEST(WorkExecutorTest, WideBatchWakesBothWorkerGroupsAfterIdle) {
  constexpr std::size_t workers = 33;
  std::array<std::atomic<unsigned>, workers> calls{};
  std::array<gfsim::WorkItem, workers> tasks{};
  for (std::size_t i = 0; i != calls.size(); ++i)
    tasks[i] = {&calls[i], [](void *ptr) {
                  ++*static_cast<std::atomic<unsigned> *>(ptr);
                }};
  gfsim::WorkExecutor executor(tasks.size());
  executor.run(tasks);
  std::this_thread::sleep_for(2ms);
  executor.run(std::span(tasks).first(3));
  std::this_thread::sleep_for(2ms);
  executor.run(tasks);
  for (std::size_t i = 0; i != calls.size(); ++i)
    EXPECT_EQ(calls[i].load(), i < 3 ? 3u : 2u);
}

TEST(WorkExecutorTest, EveryTaskFinishesAndEarliestIndexFailureWins) {
  struct Order {
    std::mutex mutex;
    std::condition_variable changed;
    bool secondFinished = false;
  };
  struct Job {
    unsigned index;
    std::array<std::atomic<unsigned>, 3> &counts;
    Order &order;
    bool forceReverseCompletion;
    static void work(void *p) {
      auto &self = *static_cast<Job *>(p);
      ++self.counts[self.index];
      if (self.index == 0 && self.forceReverseCompletion) {
        std::unique_lock lock(self.order.mutex);
        if (!self.order.changed.wait_for(
                lock, 5s, [&] { return self.order.secondFinished; }))
          throw std::runtime_error("second task never finished");
      }
      if (self.index == 1) {
        {
          std::lock_guard lock(self.order.mutex);
          self.order.secondFinished = true;
        }
        self.order.changed.notify_all();
      }
      if (self.index < 2)
        throw std::runtime_error(std::to_string(self.index));
    }
  };
  for (unsigned workers : {1u, 2u}) {
    gfsim::WorkExecutor executor(workers);
    std::array<std::atomic<unsigned>, 3> counts{};
    Order order;
    std::array jobs{Job{0, counts, order, workers == 2},
                    Job{1, counts, order, workers == 2},
                    Job{2, counts, order, workers == 2}};
    std::array<gfsim::WorkItem, 3> tasks{};
    for (unsigned i = 0; i < tasks.size(); ++i)
      tasks[i] = {&jobs[i], &Job::work};
    for (unsigned run = 0; run < 2; ++run) {
      {
        std::lock_guard lock(order.mutex);
        order.secondFinished = false;
      }
      try {
        executor.run(tasks);
        FAIL() << "both throwing tasks were ignored";
      } catch (const std::runtime_error &error) {
        EXPECT_STREQ(error.what(), "0");
      }
      EXPECT_FALSE(executor.isWorkerThread());
      for (const auto &count : counts)
        EXPECT_EQ(count.load(), run + 1);
    }
  }
}

TEST(WorkExecutorTest, FailedBatchReleasesCallbackExceptions) {
  struct Failure {
    std::shared_ptr<int> payload;
  };
  auto first = std::make_shared<int>(1);
  auto second = std::make_shared<int>(2);
  std::weak_ptr<int> firstLifetime = first, secondLifetime = second;
  auto work = [](void *ptr) {
    throw Failure{std::move(*static_cast<std::shared_ptr<int> *>(ptr))};
  };
  const std::array tasks{gfsim::WorkItem{&first, work},
                         gfsim::WorkItem{&second, work}};
  gfsim::WorkExecutor executor(2);
  EXPECT_THROW(executor.run(tasks), Failure);
  EXPECT_TRUE(firstLifetime.expired());
  EXPECT_TRUE(secondLifetime.expired());
}

TEST(WorkExecutorTest, CallerAndWorkerRunNestedTasksOnTheirOwnThreads) {
  struct Gate {
    std::mutex mutex;
    std::condition_variable changed;
    unsigned entered = 0;
  };
  struct Parent {
    gfsim::WorkExecutor &executor;
    Gate &gate;
    std::thread::id thread{};
    std::array<std::thread::id, 2> children{};
    static void work(void *p) {
      auto &self = *static_cast<Parent *>(p);
      self.thread = std::this_thread::get_id();
      if (self.executor.workers() == 2) {
        std::unique_lock lock(self.gate.mutex);
        ++self.gate.entered;
        self.gate.changed.notify_all();
        if (!self.gate.changed.wait_for(lock, 5s, [&] { return self.gate.entered == 2; }))
          throw std::runtime_error("two parent callbacks did not overlap");
      }
      std::array<gfsim::WorkItem, 2> inner{};
      for (unsigned i = 0; i < inner.size(); ++i)
        inner[i] = {&self.children[i], [](void *q) {
                      *static_cast<std::thread::id *>(q) = std::this_thread::get_id();
                    }};
      self.executor.run(inner);
    }
  };
  for (unsigned workers : {1u, 2u}) {
    gfsim::WorkExecutor executor(workers);
    Gate gate;
    Parent first{executor, gate}, second{executor, gate};
    const std::array tasks{gfsim::WorkItem{&first, &Parent::work},
                           gfsim::WorkItem{&second, &Parent::work}};
    executor.run(tasks);
    EXPECT_FALSE(executor.isWorkerThread());
    const auto caller = std::this_thread::get_id();
    EXPECT_TRUE(first.thread == caller || second.thread == caller);
    EXPECT_EQ(first.thread == second.thread, workers == 1);
    for (const auto &parent : {&first, &second})
      for (const auto &child : parent->children)
        EXPECT_EQ(child, parent->thread);
  }
}

TEST(WorkExecutorTest, BorrowedPoolWorkersCanReenterOuterPool) {
  gfsim::WorkExecutor outer;
  const std::unique_ptr<gfsim::WorkExecutor, decltype(&destroyBorrowedExecutor)>
      inner(makeBorrowedExecutor(), &destroyBorrowedExecutor);
  struct Nested {
    gfsim::WorkExecutor &outer, &inner;
    std::atomic<unsigned> calls{0};
  } nested{outer, *inner};
  const gfsim::WorkItem enter{&nested, [](void *ptr) {
    auto &state = *static_cast<Nested *>(ptr);
    const gfsim::WorkItem reenter{&state, [](void *context) {
      auto &nested = *static_cast<Nested *>(context);
      // A missing inherited frame would make run() wait on the caller.
      if (!nested.outer.isWorkerThread())
        return;
      const gfsim::WorkItem count{&nested.calls, [](void *value) {
        ++*static_cast<std::atomic<unsigned> *>(value);
      }};
      nested.outer.run(std::span(&count, 1));
    }};
    const std::array callbacks{reenter, reenter};
    state.inner.run(callbacks);
  }};
  outer.run(std::span(&enter, 1));
  EXPECT_EQ(nested.calls.load(), 2u);
  EXPECT_FALSE(outer.isWorkerThread());
  EXPECT_FALSE(inner->isWorkerThread());
}

TEST(WorkExecutorTest, WorkerInheritsBothVisibleImageFrames) {
  using Borrowed = std::unique_ptr<gfsim::WorkExecutor, decltype(&destroyBorrowedExecutor)>;
  gfsim::WorkExecutor host;
  const Borrowed middle(makeBorrowedExecutor(), &destroyBorrowedExecutor);
  const Borrowed leaf(makeBorrowedExecutor(), &destroyBorrowedExecutor);
  struct Nested {
    gfsim::WorkExecutor &host, &middle, &leaf;
    std::atomic<unsigned> calls{0};
  } nested{host, *middle, *leaf};
  const gfsim::WorkItem enter{&nested, [](void *ptr) {
    auto &state = *static_cast<Nested *>(ptr);
    const gfsim::WorkItem borrow{&state, [](void *context) {
      auto &state = *static_cast<Nested *>(context);
      const gfsim::WorkItem check{&state, [](void *checkContext) {
        auto &state = *static_cast<Nested *>(checkContext);
        // Missing either ancestry link would block on an outer active pool.
        if (state.host.isWorkerThread() && state.middle.isWorkerThread())
          ++state.calls;
      }};
      const std::array checks{check, check};
      state.leaf.run(checks);
    }};
    runBorrowedExecutor(&state.middle, &borrow);
  }};
  host.run(std::span(&enter, 1));
  EXPECT_EQ(nested.calls.load(), 2u);
  EXPECT_FALSE(host.isWorkerThread());
  EXPECT_FALSE(middle->isWorkerThread());
  EXPECT_FALSE(leaf->isWorkerThread());
}

class ParallelRoot final : public gfsim::SimModule {
public:
  using Kernel = gfsim::dffe_kernel<gfsim::Bits<9>>;
  struct Leaf {
    Kernel::Current current;
    Kernel::Pending pending;
    gfsim::wire<gfsim::Bits<1>> clk = known<1>(1), rst = known<1>(0),
                                en = known<1>(1);
    gfsim::wire<gfsim::Bits<9>> data, init, output;
    Kernel::Inputs inputs() const noexcept {
      return {clk, rst, en, data, init};
    }
  };
  explicit ParallelRoot(gfsim::WorkExecutor &executor)
      : SimModule("root"), executor(executor) {
    leaves[0].init = known<9>(3);
    leaves[0].data = known<9>(11);
    leaves[1].init = known<9>(7);
    leaves[1].data = known<9>(22);
  }
  void Work() override {
    staged.store(false);
    struct Job {
      ParallelRoot *root;
      unsigned index;
    };
    std::array jobs{Job{this, 0}, Job{this, 1}};
    auto work = [](void *p) {
      auto &job = *static_cast<Job *>(p);
      if (job.index == 1) {
        std::unique_lock lock(job.root->mutex);
        if (!job.root->changed.wait_for(
                lock, 5s, [&] { return job.root->staged.load(); }))
          throw std::runtime_error("first module failed to finish Work");
      }
      auto &leaf = job.root->leaves[job.index];
      Kernel::work(leaf.current, leaf.inputs(), leaf.pending, {leaf.output});
      if (job.index == 0) {
        {
          std::lock_guard lock(job.root->mutex);
          job.root->staged.store(true);
        }
        job.root->changed.notify_all();
      }
    };
    const std::array tasks{gfsim::WorkItem{&jobs[0], work},
                           gfsim::WorkItem{&jobs[1], work}};
    executor.run(tasks);
  }
  void Xfer() noexcept override {
    ++transfers;
    for (auto &leaf : leaves)
      Kernel::xfer(leaf.current, leaf.pending, {leaf.output});
  }
  void DiscardNext() noexcept override {
    for (auto &leaf : leaves)
      Kernel::discard(leaf.current, leaf.pending);
  }
  void Reset() noexcept override {
    for (auto &leaf : leaves)
      Kernel::reset(leaf.current, leaf.inputs(), leaf.pending);
  }
  bool HasWork() const noexcept override { return true; }
  std::array<Leaf, 2> leaves;
  unsigned transfers = 0;
  std::atomic<bool> staged{false};

private:
  gfsim::WorkExecutor &executor;
  std::mutex mutex;
  std::condition_variable changed;
};
class System final : public gfsim::SimSystem {
  bool Precheck() noexcept override { return true; }
};

TEST(WorkExecutorTest, WorkerFailureDiscardsAllRegistersAndPendingClocks) {
  for (unsigned workers : {1u, 2u}) {
    gfsim::WorkExecutor executor(workers);
    ParallelRoot root(executor);
    System system;
    ASSERT_TRUE(system.AddModule(root));
    system.Build();
    system.Reset();
    ASSERT_EQ(system.state(), gfsim::SimSystemState::Ready);
    const unsigned transfers = root.transfers;
    root.leaves[1].en = gfsim::wire<gfsim::Bits<1>>::unknown();
    EXPECT_EQ(system.Step(), gfsim::SimStepResult::Failed);
    EXPECT_TRUE(root.staged.load());
    EXPECT_EQ(root.transfers, transfers);
    EXPECT_EQ(system.cycle(), 0u);
    for (unsigned i = 0; i < 2; ++i) {
      EXPECT_EQ(root.leaves[i].current.q.value(),
                gfsim::Bits<9>{i == 0 ? 3u : 7u});
      EXPECT_FALSE(root.leaves[i].current.clock);
      EXPECT_FALSE(root.leaves[i].pending.valid);
      EXPECT_FALSE(root.leaves[i].pending.clock);
    }
    root.leaves[1].en = known<1>(1);
    system.Reset();
    EXPECT_EQ(system.Step(), gfsim::SimStepResult::Running);
    EXPECT_EQ(root.leaves[0].current.q.value(), gfsim::Bits<9>{11});
    EXPECT_EQ(root.leaves[1].current.q.value(), gfsim::Bits<9>{22});
  }
}
} // namespace
