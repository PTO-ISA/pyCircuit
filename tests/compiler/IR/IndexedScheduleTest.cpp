// SPDX-License-Identifier: BSD-3-Clause
#include "pycircuit/Analysis/GFIR/IndexedSchedule.h"
#include "gtest/gtest.h"

namespace acir::gfir {
namespace {
class IndexedScheduleTest : public ::testing::Test {
protected:
  IndexedGraph graph;
  IndexedSchedule plan;
  std::string error;
};

TEST_F(IndexedScheduleTest, BroadcastTransmitRouteReceiveAndGather) {
  auto gather = graph.addNode({}, "faults");
  auto rx = graph.addNode({40}, "Node.rx");
  auto route = graph.addNode({40}, "Router.route");
  auto tx = graph.addNode({40}, "Node.tx");
  auto domain = graph.addNode({}, "domain");
  graph.addEdge(domain, tx);
  graph.addEdge(tx, route);
  graph.addEdge(route, rx);
  graph.addEdge(rx, gather);
  ASSERT_TRUE(scheduleIndexed(graph, plan, error)) << error;
  EXPECT_FALSE(plan.usedSCC);
  std::vector<unsigned> order;
  for (auto &group : plan.groups) {
    ASSERT_EQ(group.body.size(), 1u);
    order.push_back(group.body.front());
  }
  EXPECT_EQ(order, (std::vector<unsigned>{domain, tx, route, rx, gather}));
}

TEST_F(IndexedScheduleTest, DrainReadyFieldsOfOneOwnerBeforeSwitching) {
  auto firstRule = graph.addNode({});
  auto laterRule = graph.addNode({});
  auto next = graph.addNode({}, "child.input");
  auto a = graph.addNode({}, "parent.a");
  auto b = graph.addNode({}, "parent.b");
  graph.addEdge(b, next);
  graph.addEdge(next, firstRule);
  const ScheduleSite hints[] = {
      {ScheduleSite::Rule, 0}, {ScheduleSite::Rule, 0},
      {ScheduleSite::Field, 1}, {ScheduleSite::Field, 2},
      {ScheduleSite::Field, 2}};
  ASSERT_TRUE(scheduleIndexed(graph, plan, error, {hints})) << error;
  std::vector<unsigned> order;
  for (const auto &group : plan.groups)
    order.insert(order.end(), group.body.begin(), group.body.end());
  EXPECT_EQ(order, (std::vector<unsigned>{b, a, next, firstRule, laterRule}));
}

TEST_F(IndexedScheduleTest, ScalarProjectionUsesEveryInputAndKeepsSelfEdges) {
  const unsigned after[] = {2}, input[] = {3, 3};
  const ScheduleSite sites[] = {{ScheduleSite::Rule, 0, after},
                                {ScheduleSite::Field, 0},
                                {ScheduleSite::Field, 0, input},
                                {ScheduleSite::Field, 0}};
  const unsigned group[] = {0, 1, 1, 3};
  ASSERT_TRUE(scheduleIndexed(graph, plan, error, {sites, group})) << error;
  ASSERT_EQ(plan.groups.size(), 1u);
  EXPECT_TRUE(plan.groups.front().axes.empty());
  EXPECT_EQ(plan.groups.front().body, (std::vector<unsigned>{3, 1, 0}));
  const unsigned cyclic[] = {0, 1, 1, 1};
  ScheduleDiagnostic detail;
  EXPECT_FALSE(scheduleIndexed(graph, plan, error, {sites, cyclic}, &detail));
  EXPECT_TRUE(plan.groups.empty());
  EXPECT_EQ(detail.kind, ScheduleDiagnostic::Cycle);
  EXPECT_EQ(detail.cycle, (std::vector<unsigned>{1, 1}));
}

TEST_F(IndexedScheduleTest, ZeroTripAndOneLaneAreDistinctFromScalar) {
  auto scalar = graph.addNode({});
  auto empty = graph.addNode({0});
  auto lane = graph.addNode({1});
  graph.addEdge(empty, scalar);
  graph.addEdge(scalar, lane);
  ASSERT_TRUE(scheduleIndexed(graph, plan, error)) << error;
  ASSERT_EQ(plan.groups.size(), 2u);
  EXPECT_TRUE(plan.groups[0].axes.empty());
  EXPECT_EQ(plan.groups[0].body, (std::vector<unsigned>{scalar}));
  ASSERT_EQ(plan.groups[1].axes.size(), 1u);
  EXPECT_EQ(plan.groups[1].axes.front().extent, 1u);
  EXPECT_EQ(plan.groups[1].body, (std::vector<unsigned>{lane}));
}

TEST_F(IndexedScheduleTest, ProjectedMappingsKeepDirectionAndCycleCoordinate) {
  auto a = graph.addNode({3}, "A");
  auto b = graph.addNode({3}, "B");
  graph.addMapping(b, a, 0, 1);
  const unsigned group[] = {a, a};
  ScheduleDiagnostic detail;
  ASSERT_TRUE(scheduleIndexed(graph, plan, error, {{}, group}, &detail)) << error;
  ASSERT_EQ(plan.groups.size(), 1u);
  EXPECT_EQ(plan.groups.front().body, (std::vector<unsigned>{a}));
  ASSERT_EQ(plan.groups.front().axes.size(), 1u);
  EXPECT_EQ(plan.groups.front().axes[0].direction, LoopDirection::Forward);
  graph.addMapping(b, a, 1, 1);
  EXPECT_FALSE(scheduleIndexed(graph, plan, error, {{}, group}, &detail));
  EXPECT_EQ(detail.kind, ScheduleDiagnostic::Cycle);
  EXPECT_EQ(detail.coordinate, 1u);
  EXPECT_EQ(detail.cycle, (std::vector<unsigned>{a, a}));
}

TEST_F(IndexedScheduleTest, WitnessMustSatisfyAllMasksAndMappings) {
  auto a = graph.addNode({3}, "A", {0, 1, 2});
  auto b = graph.addNode({3}, "B", {0, 1, 2});
  graph.addMapping(a, b, 2, 2);
  graph.addEdge(b, a);
  ScheduleDiagnostic detail;
  EXPECT_FALSE(scheduleIndexed(graph, plan, error, {}, &detail));
  EXPECT_EQ(detail.kind, ScheduleDiagnostic::Cycle);
  EXPECT_EQ(detail.coordinate, 2u);
  graph.edges.back().coordinates = {{0, 0}};
  EXPECT_FALSE(scheduleIndexed(graph, plan, error, {}, &detail));
  EXPECT_EQ(detail.kind, ScheduleDiagnostic::Conditional);
  EXPECT_FALSE(detail.coordinate);
  EXPECT_TRUE(detail.cycle.empty());
}

TEST_F(IndexedScheduleTest, ReverseColumnsBeforeDownstream) {
  auto sum = graph.addNode({}, "sum");
  auto inner = graph.addNode({2, 3}, "inner", {0, 1, 3, 4});
  auto boundary = graph.addNode({2, 3}, "boundary", {2, 5});
  graph.addEdge(boundary, inner, {0, 1});
  graph.addEdge(inner, inner, {0, 1});
  graph.addEdge(inner, sum);
  ASSERT_TRUE(scheduleIndexed(graph, plan, error)) << error;
  EXPECT_TRUE(plan.usedSCC);
  ASSERT_EQ(plan.groups.size(), 3u);
  EXPECT_EQ(plan.groups[0].body.front(), boundary);
  auto &body = plan.groups[1];
  EXPECT_EQ(body.body.front(), inner);
  ASSERT_EQ(body.axes.size(), 2u);
  EXPECT_EQ(body.axes[0].direction, LoopDirection::Independent);
  EXPECT_EQ(body.axes[1].direction, LoopDirection::Reverse);
  EXPECT_EQ(plan.groups[2].body.front(), sum);
}

TEST_F(IndexedScheduleTest, RequiredInterleavingIsPartOfSchedule) {
  auto b = graph.addNode({4}, "B");
  auto a = graph.addNode({4}, "A");
  graph.addEdge(a, b);
  for (unsigned i = 1; i < 4; ++i)
    graph.addMapping(b, a, i - 1, i);
  ASSERT_TRUE(scheduleIndexed(graph, plan, error)) << error;
  ASSERT_EQ(plan.groups.size(), 1u);
  EXPECT_EQ(plan.groups[0].body, (std::vector<unsigned>{a, b}));
  EXPECT_EQ(plan.groups[0].axes.front().direction, LoopDirection::Forward);
}

TEST_F(IndexedScheduleTest, MixedDirectionsAndRealCycleHaveDifferentDiagnostics) {
  auto a = graph.addNode({5}, "A");
  graph.addMapping(a, a, 0, 1);
  graph.addMapping(a, a, 4, 3);
  EXPECT_FALSE(scheduleIndexed(graph, plan, error));
  EXPECT_NE(error.find("unsupported"), std::string::npos);

  graph = {};
  a = graph.addNode({5}, "A");
  auto b = graph.addNode({5}, "B");
  graph.addEdge(a, b);
  graph.addMapping(b, a, 2, 2);
  EXPECT_FALSE(scheduleIndexed(graph, plan, error));
  EXPECT_NE(error.find("cycle"), std::string::npos);
  EXPECT_NE(error.find("2"), std::string::npos);
  EXPECT_TRUE(plan.groups.empty());
}
} // namespace
} // namespace acir::gfir
