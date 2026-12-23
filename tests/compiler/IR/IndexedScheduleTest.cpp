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
