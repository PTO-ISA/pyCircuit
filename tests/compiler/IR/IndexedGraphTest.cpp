// SPDX-License-Identifier: BSD-3-Clause
#include "pycircuit/Analysis/GFIR/IndexedSchedule.h"
#include "Analysis/GFIR/TransactionAnalysis.h"
#include "pycircuit/Analysis/GFIR/ConstructionPlan.h"
#include "gtest/gtest.h"

namespace acir::gfir {
namespace {
TEST(IndexedGraphTest, CheckEachPhysicalQueuePortAcrossClientLanes) {
  // Both clients invoke one Method template. Only the broadcast route
  // contends for the same physical push port.
  mlir::MLIRContext context;
  auto site = mlir::ModuleOp::create(mlir::UnknownLoc::get(&context));
  mlir::OwningOpRef<mlir::ModuleOp> owned(site);
  ConstructionDomain clients{{2}, {0, 1}};
  StructuredHierarchy hierarchy;
  hierarchy.occurrences.resize(2);
  hierarchy.occurrences[0].domain = &clients;
  hierarchy.occurrences[1].domain = &clients;
  TransactionAnalysis analysis;
  auto &tx = analysis.transactions.emplace_back();
  tx.originOccurrence = 0;
  tx.effects.push_back({BoundEffect::Queue, site, 1, 0, analysis::Conditions::always});
  ac::detail::SourceCheckBudget budget{{}};
  PhysicalDriver writer{0, 0, analysis::Conditions::always};
  unsigned capacity;
  std::optional<DriverConflict> conflict;
  auto check = [&](llvm::ArrayRef<unsigned> mapping) {
    tx.effects.front().lanes = mapping;
    return checkDrivers(hierarchy, analysis, budget, writer, capacity,
                        analysis.comparisons, [&](DriverConflict pair) {
                          conflict = pair;
                          return mlir::failure();
                        });
  };
  EXPECT_TRUE(mlir::succeeded(check({1, 0})));
  EXPECT_EQ(capacity, 1u);
  hierarchy.occurrences[1].domain = nullptr;
  EXPECT_TRUE(mlir::failed(check({0, 0})));
  ASSERT_TRUE(conflict);
  EXPECT_EQ(conflict->firstLane, 0u);
  EXPECT_EQ(conflict->secondLane, 1u);
  EXPECT_EQ(conflict->targetLane, 0u);
}

TEST(IndexedGraphTest, ExplicitGridBindingRetainsCoordinates) {
  IndexedGraph graph;
  unsigned east = graph.addNode({2, 3}, "east", {0, 1, 3, 4});
  unsigned router = graph.addNode({6}, "router");
  for (unsigned src : graph.nodes[east].active)
    graph.addMapping(east, router, src, src + 1);

  IndexedGraph::Dependencies deps;
  std::string error;
  ASSERT_TRUE(graph.index(deps, error)) << error;
  ASSERT_EQ(deps.inputs[router].size(), 1u);
  auto &edge = graph.edges[deps.inputs[router].front().edge];
  EXPECT_EQ(edge.coordinates.size(), 4u);
  EXPECT_EQ(edge.coordinates.at(2), std::make_pair(3u, 4u));
  EXPECT_FALSE(edge.isPointwise());

  graph.addMapping(east, router, 2, 3); // right boundary has no east link
  EXPECT_FALSE(graph.index(deps, error));
  EXPECT_TRUE(deps.live.empty());
}

TEST(IndexedGraphTest, DistinguishDirectIndexFromExplicitProjection) {
  IndexedGraph graph;
  auto input = graph.addNode({40}, "input");
  auto consumer = graph.addNode({20}, "consumer");
  graph.addEdge(input, consumer);
  IndexedGraph::Dependencies deps;
  std::string error;
  EXPECT_FALSE(graph.index(deps, error));
  EXPECT_NE(error.find("input"), std::string::npos);
}

TEST(IndexedGraphTest, IgnoreEmptyAndDisjointSites) {
  IndexedGraph graph;
  auto empty = graph.addNode({0, 5});
  auto edge = graph.addNode({2, 3}, "boundary", {2, 5});
  auto inner = graph.addNode({2, 3}, "inner", {0, 1, 3, 4});
  graph.addEdge(empty, edge);
  graph.addEdge(edge, inner); // inactive at every shared coordinate
  graph.addEdge(edge, inner, {0, 1});
  graph.addEdge(edge, edge, {0, 1}); // never wraps to the next row
  IndexedGraph::Dependencies deps;
  std::string error;
  ASSERT_TRUE(graph.index(deps, error)) << error;
  EXPECT_EQ(deps.live, (std::vector<unsigned>{edge, inner}));
  EXPECT_TRUE(deps.inputs[edge].empty());
  EXPECT_EQ(deps.inputs[inner].size(), 1u);
}
} // namespace
} // namespace acir::gfir
