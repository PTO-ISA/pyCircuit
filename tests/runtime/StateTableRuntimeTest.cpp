// SPDX-License-Identifier: BSD-3-Clause
#include "gfsim/state_table.h"
#include "gtest/gtest.h"

namespace {

using Rows = gfsim::Table<unsigned, 3>;

TEST(StateTable, PortRoundTripPreservesRowOrderAndWidePayload) {
  using Word = gfsim::Bits<80>;
  using Payload = gfsim::Table<Word, 2>;
  Payload rows{{Word{21, 42}, Word{23, 45}}};
  auto pins = gfsim::wire<Payload>::known(rows);
  ASSERT_TRUE(pins.isFullyKnown());
  EXPECT_EQ(pins.value(), rows);
  const auto packed = gfsim::hardware_traits<Payload>::pack(rows);
  EXPECT_EQ(gfsim::extract<80>(packed, 80), rows[0]);
  EXPECT_EQ(gfsim::extract<80>(packed, 0), rows[1]);
}

TEST(StateTable, RangeChecksPrecedeIndexNarrowing) {
  constexpr Rows rows{{30, 20, 10}};
  static_assert(rows[2] == 10 && rows.get(0).second);
  static_assert(!rows.inRange(-1) && !rows.inRange(3u));
  EXPECT_FALSE(rows.get(gfsim::Bits<80>{1, 1}).second);
  const auto [row, valid] = rows.get(gfsim::Bits<80>{1, 0});
  EXPECT_TRUE(valid);
  EXPECT_EQ(row, 20u);
  auto copy = rows;
  copy.fill(77);
  EXPECT_EQ(copy, (Rows{{77, 77, 77}}));
  EXPECT_EQ(rows.read(1), 20u);
}

TEST(StateTable, MethodBindingsAndSnapshotsFollowDifferentVersions) {
  gfsim::StateTable<unsigned, 3> state;
  state.reset(Rows{{1, 2, 3}});
  auto entries = state.view();
  const auto before = entries.snapshot();
  auto bound = entries.row(1);
  bound.write(22);
  const auto partial = entries.snapshot();
  entries.write(1, 23);
  entries.write(2, 33);
  entries.write(0, 11);
  EXPECT_EQ(bound.read(), 23u);
  EXPECT_EQ(partial.read(1), 22u);
  EXPECT_EQ(partial.read(2), 3u);
  entries.fill(9);
  const auto filled = entries.snapshot();
  EXPECT_EQ(bound.read(), 9u);
  Rows replacement{{7, 8, 9}};
  entries.writeAll(replacement);
  replacement.fill(0);
  const auto replaced = entries.snapshot();
  bound.write(5);
  entries.fill(0);
  EXPECT_EQ(before.read(1), 2u);
  EXPECT_EQ(partial.materialize(), (Rows{{1, 22, 3}}));
  EXPECT_EQ(filled.materialize(), (Rows{{9, 9, 9}}));
  EXPECT_EQ(replaced.materialize(), (Rows{{7, 8, 9}}));
  EXPECT_EQ(state.current(), (Rows{{1, 2, 3}}));
  entries.writeAll(replaced);
  entries.edit(2) += 1;
  state.commit(true);
  EXPECT_EQ(state.current(), (Rows{{7, 8, 10}}));
}

TEST(StateTable, WholeWritesCaptureSourceBeforeEitherOwnerCommits) {
  gfsim::StateTable<unsigned, 3, 2> source;
  gfsim::StateTable<unsigned, 3> dest;
  source.reset(Rows{{1, 2, 3}});
  source.view<1>().write(0, 4);
  dest.view().writeAll(source.view<1>().snapshot());
  source.view<1>().fill(8);
  source.commit({false, true});
  dest.commit(true);
  EXPECT_EQ(dest.current(), (Rows{{4, 2, 3}}));
  dest.view().fill(0);
  dest.view().write(1, 5);
  dest.commit(false);
  dest.commit(true);
  EXPECT_EQ(dest.current(), (Rows{{4, 2, 3}}));
  dest.view().fill(0);
  dest.view().write(1, 5);
  dest.commit(true);
  EXPECT_EQ(dest.current(), (Rows{{0, 5, 0}}));
}

TEST(StateTable, RuleIsolationAndFieldProjectionForEveryFirePair) {
  struct Entry {
    unsigned a, b;
  };
  using Entries = gfsim::Table<Entry, 2>;
  using State = gfsim::StateTable<Entry, 2, 2, &Entry::a, &Entry::b>;
  State state;
  for (bool fireA : {false, true})
    for (bool fireB : {false, true}) {
      state.reset(Entries{{Entry{1, 2}, Entry{3, 4}}});
      auto a = state.view<0>();
      auto b = state.view(1);
      a.field<&Entry::a>(0) = 10;
      a.field<&Entry::a>(1) = 30;
      a.field<&Entry::b>(1) = 40;
      b.field<&Entry::b>(0) = 20;
      EXPECT_EQ(a.read(0).b, 2u);
      EXPECT_EQ(b.read(0).a, 1u);
      EXPECT_EQ(a.snapshot().materialize()[1].b, 40u);
      state.commit({fireA, fireB});
      EXPECT_EQ(state.current()[0].a, fireA ? 10u : 1u);
      EXPECT_EQ(state.current()[0].b, fireB ? 20u : 2u);
      EXPECT_EQ(state.current()[1].a, fireA ? 30u : 3u);
      EXPECT_EQ(state.current()[1].b, fireA ? 40u : 4u);
    }
  state.view<0>().write(0, {91, 92});
  state.view<1>().fill({99, 99});
  state.discard();
  state.commit({true, true});
  EXPECT_EQ(state.current()[0].a, 10u);
  EXPECT_EQ(state.current()[0].b, 20u);
}

TEST(HistoryTable, LogicalOrderSpansWrapAndDiscard) {
  gfsim::HistoryTable<unsigned, 3, 2> history;
  history.reset(Rows{{30, 20, 10}});
  Rows expected = history.current().materialize();
  for (unsigned value = 40; value <= 120; value += 10) {
    auto first = history.view<0>();
    const auto old = first.snapshot();
    first.shift(value);
    history.view<1>().shift(value + 1);
    EXPECT_EQ(old.materialize(), expected);
    EXPECT_EQ(history.current().materialize(), expected);
    EXPECT_EQ(first.read(0), value);
    EXPECT_EQ(first.read(1), expected[0]);
    EXPECT_EQ(history.view<1>().read(0), value + 1);
    if (value == 60) {
      history.discard();
    } else if (value == 80) {
      history.commit({false, false});
    } else {
      const bool useFirst = value % 20 == 0;
      history.commit({useFirst, !useFirst});
      expected = Rows{{value + !useFirst, expected[0], expected[1]}};
    }
    EXPECT_EQ(history.current().materialize(), expected);
  }
  history.view<0>().shift(200);
  history.reset();
  history.commit({true, false});
  EXPECT_EQ(history.current().materialize(), Rows{});
}

TEST(HistoryTable, SingleEntryRetainsOnlyAcceptedSamples) {
  gfsim::HistoryTable<unsigned, 1> history;
  history.view().shift(5);
  history.commit(true);
  history.view().shift(6);
  EXPECT_EQ(history.view().read(0), 6u);
  history.commit(false);
  EXPECT_EQ(history.current().read(0), 5u);
}

} // namespace
