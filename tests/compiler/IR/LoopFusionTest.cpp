// SPDX-License-Identifier: BSD-3-Clause
#include "Target/GFIRToCpp/Analysis/LoopFusion.h"
#include "gtest/gtest.h"

namespace acir::gfir_to_cpp {
namespace {
class LoopFusionTest : public ::testing::Test {
protected:
  gfir::IndexedGraph graph;
  gfir::IndexedSchedule schedule;
  std::string error;
};

TEST_F(LoopFusionTest, ConsiderEveryProducerInPreviousGroup) {
  auto a = graph.addNode({40}, "A");
  auto b = graph.addNode({40}, "B");
  auto c = graph.addNode({40}, "C");
  graph.addEdge(a, b);
  graph.addEdge(b, c);
  graph.addEdge(a, c, {1});
  ASSERT_TRUE(gfir::scheduleIndexed(graph, schedule, error)) << error;
  ASSERT_EQ(schedule.groups.size(), 3u);
  fuseAdjacentLoops(graph, schedule);
  ASSERT_EQ(schedule.groups.size(), 2u);
  EXPECT_EQ(schedule.groups[0].body, (std::vector<unsigned>{a, b}));
  EXPECT_EQ(schedule.groups[1].body, (std::vector<unsigned>{c}));
}

TEST_F(LoopFusionTest, ProjectedNonPointwiseEdgeStillBlocksFusion) {
  auto a = graph.addNode({4}, "A");
  auto b = graph.addNode({4}, "B");
  auto c = graph.addNode({4}, "C");
  graph.addEdge(a, c, {1});
  const unsigned group[] = {a, b, b};
  ASSERT_TRUE(gfir::scheduleIndexed(graph, schedule, error, {{}, group})) << error;
  fuseAdjacentLoops(graph, schedule, group);
  ASSERT_EQ(schedule.groups.size(), 2u);
  EXPECT_EQ(schedule.groups[0].body, (std::vector<unsigned>{a}));
  EXPECT_EQ(schedule.groups[1].body, (std::vector<unsigned>{b}));
}

TEST_F(LoopFusionTest, PreserveTraversalDirectionAndRequiredInterleaving) {
  auto input = graph.addNode({4}, "Source");
  auto a = graph.addNode({4}, "A");
  auto b = graph.addNode({4}, "B");
  auto forward = graph.addNode({4}, "Forward");
  graph.addEdge(input, a);
  graph.addEdge(a, b);
  graph.addEdge(b, a, {1});
  graph.addEdge(b, forward);
  graph.addEdge(forward, forward, {-1});
  ASSERT_TRUE(gfir::scheduleIndexed(graph, schedule, error)) << error;
  fuseAdjacentLoops(graph, schedule);
  ASSERT_EQ(schedule.groups.size(), 2u);
  EXPECT_EQ(schedule.groups[0].body, (std::vector<unsigned>{input, a, b}));
  EXPECT_EQ(schedule.groups[0].axes.front().direction,
            gfir::LoopDirection::Reverse);
  EXPECT_EQ(schedule.groups[1].axes.front().direction,
            gfir::LoopDirection::Forward);
}

TEST_F(LoopFusionTest, NoFusionAcrossReductionOrBranchMask) {
  auto input = graph.addNode({4}, "Source");
  auto sum = graph.addNode({}, "Sum");
  auto result = graph.addNode({4}, "Result");
  auto boundary = graph.addNode({4}, "Boundary", {0, 3});
  graph.addEdge(input, sum);
  graph.addEdge(sum, result);
  graph.addEdge(result, boundary);
  ASSERT_TRUE(gfir::scheduleIndexed(graph, schedule, error)) << error;
  fuseAdjacentLoops(graph, schedule);
  EXPECT_EQ(schedule.groups.size(), 4u);
}
} // namespace
} // namespace acir::gfir_to_cpp
