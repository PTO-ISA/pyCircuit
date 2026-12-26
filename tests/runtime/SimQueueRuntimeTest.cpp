// SPDX-License-Identifier: BSD-3-Clause
#include "gfsim/sim_queue.h"
#include "gfsim/SimSystem.h"
#include "gfsim/bits.h"
#include "gtest/gtest.h"

#include <deque>

namespace {

TEST(SimQueue, OnlyAcceptedRequestsCanPublish) {
  gfsim::SimQueue<unsigned, 1> queue;
  EXPECT_FALSE(queue.prepare({true, true, 1})); // No empty bypass.
  ASSERT_TRUE(queue.prepare({false, true, 2}));
  EXPECT_FALSE(queue.prepare({false, true, 3}));
  queue.commit();
  EXPECT_EQ(queue.size(), 0u);
  ASSERT_TRUE(queue.prepare({false, true, 4}));
  EXPECT_TRUE(queue.space());
  EXPECT_FALSE(queue.valid());
  queue.commit();
  EXPECT_FALSE(queue.prepare({false, true, 5}));
  ASSERT_TRUE(queue.prepare({true, true, 6}));
  EXPECT_EQ(queue.front(), 4u);
  EXPECT_EQ(queue.data(), 4u);
  queue.commit();
  EXPECT_EQ(queue.data(), 6u);
  ASSERT_TRUE(queue.prepare({true, true, 7}));
  queue.reset();
  queue.commit();
  EXPECT_TRUE(queue.space());
  EXPECT_EQ(queue.data(), 0u);
}

TEST(SimQueue, SnapshotsWideValuesBeforePublication) {
  struct Packet {
    gfsim::Bits<80> route;
    unsigned tag = 42;
  };
  gfsim::SimQueue<Packet, 1, 3> queue;
  gfsim::QueueRequest<Packet> request{false, true,
                                      {gfsim::Bits<80>{9, 0xabcd}, 7}};
  ASSERT_TRUE(queue.prepare(request));
  request.payload = {};
  queue.commit();
  EXPECT_FALSE(queue.space());
  EXPECT_FALSE(queue.valid());
  EXPECT_EQ(queue.data(Packet{{}, 0}).tag, 0u);
  EXPECT_FALSE(queue.prepare({true, true, {}}));
  ASSERT_TRUE(queue.prepare({}));
  queue.commit();
  EXPECT_FALSE(queue.valid());
  ASSERT_TRUE(queue.prepare({}));
  queue.commit();
  ASSERT_TRUE(queue.valid());
  EXPECT_EQ(queue.front().route.word(1), 0xabcdu);
  EXPECT_EQ(queue.front().route.word(0), 9u);
  EXPECT_EQ(queue.front().tag, 7u);
}

// The reference stores absolute arrival cycles independently of the ring.
template <unsigned Depth, unsigned Latency>
void checkStream(bool downstream, bool consumerFirst) {
  gfsim::SimQueue<unsigned, Depth, Latency> queue;
  std::deque<unsigned> entries;
  for (unsigned edge = 0; edge < 128; ++edge) {
    SCOPED_TRACE(edge);
    const bool readable = !entries.empty() && entries.front() + Latency <= edge;
    const bool take = edge % 5 != 0;
    const bool send = edge % 7 != 6;
    const bool pop = take && readable;
    const bool push = send && (entries.size() < Depth || (downstream && pop));
    gfsim::QueueRequest<unsigned> request;
    auto consume = [&] { request.pop = take && queue.valid(); };
    auto produce = [&] {
      request.push = send && (queue.space() || (downstream && request.pop));
      request.payload = edge + 1;
    };
    if (consumerFirst) {
      consume();
      produce();
    } else {
      produce();
      consume();
    }
    ASSERT_EQ(request.pop, pop);
    ASSERT_EQ(request.push, push);
    ASSERT_TRUE(queue.prepare(request));
    ASSERT_EQ(queue.valid(), readable);
    ASSERT_EQ(queue.data(), readable ? entries.front() + 1 : 0u);
    ASSERT_EQ(queue.size(), entries.size());
    queue.commit();
    if (pop)
      entries.pop_front();
    if (push)
      entries.push_back(edge);
  }
}

TEST(SimQueue, CommittedCapacityIsIndependentOfLocalCallOrder) {
  for (bool consumerFirst : {false, true}) {
    checkStream<1, 1>(false, consumerFirst);
    checkStream<2, 1>(false, consumerFirst);
    checkStream<3, 3>(false, consumerFirst);
  }
  checkStream<3, 3>(true, true);
}

TEST(SimQueue, FailedSystemCheckDiscardsReplacementAndMaturity) {
  struct Owner : gfsim::SimModule {
    Owner() : SimModule("owner") {}
    gfsim::SimQueue<unsigned, 1> current;
    gfsim::SimQueue<unsigned, 1, 3> delayed;
    gfsim::QueueRequest<unsigned> move;
    gfsim::QueueRequest<unsigned> wait;
    bool ok = false;

    bool HasWork() const noexcept override { return true; }
    void Work() override { ok = current.prepare(move) && delayed.prepare(wait); }
    bool CanXfer() const noexcept override { return ok; }
    void DiscardNext() noexcept override {
      current.discard();
      delayed.discard();
    }
    void Xfer() noexcept override {
      current.commit();
      delayed.commit();
    }
    void Reset() noexcept override {
      current.reset();
      delayed.reset();
    }
  } owner;
  struct System : gfsim::SimSystem {
    bool accept = true;
    bool Precheck() noexcept override { return accept; }
  } system;
  ASSERT_TRUE(system.AddModule(owner));
  system.Build();
  system.Reset();
  owner.move = {false, true, 11};
  owner.wait = {false, true, 22};
  ASSERT_EQ(system.Step(), gfsim::SimStepResult::Running);
  owner.move = owner.wait = {};
  ASSERT_EQ(system.Step(), gfsim::SimStepResult::Running);
  owner.move = {true, true, 33};
  system.accept = false;
  ASSERT_EQ(system.Step(), gfsim::SimStepResult::Failed);
  EXPECT_TRUE(owner.ok);
  EXPECT_EQ(system.cycle(), 2u);
  EXPECT_EQ(owner.current.data(), 11u);
  EXPECT_EQ(owner.delayed.size(), 1u);
  EXPECT_FALSE(owner.delayed.valid());

  // SimSystem latches failure until reset. Retry the owner directly to verify
  // that discard has removed the failed proposal without consuming the edge.
  owner.move.payload = 44;
  owner.Work();
  ASSERT_TRUE(owner.CanXfer());
  owner.Xfer();
  EXPECT_EQ(owner.current.data(), 44u);
  EXPECT_EQ(owner.delayed.data(), 22u);
  system.Reset();
  EXPECT_EQ(owner.current.size(), 0u);
  EXPECT_EQ(owner.delayed.size(), 0u);
}

} // namespace
