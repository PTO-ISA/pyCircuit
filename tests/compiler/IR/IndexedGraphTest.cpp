// SPDX-License-Identifier: BSD-3-Clause
#include "pycircuit/Analysis/GFIR/IndexedSchedule.h"
#include "Analysis/GFIR/DependencyAnalysis.h"
#include "pycircuit/Analysis/GFIR/ConstructionPlan.h"
#include "pycircuit/Dialect/GFIR/GFIRDialect.h"
#include "mlir/IR/Diagnostics.h"
#include "mlir/Parser/Parser.h"
#include "gtest/gtest.h"

namespace acir::gfir {
namespace {
TEST(IndexedGraphTest, ModuleReferenceNeedsAConcreteReceiverForEachLane) {
  mlir::MLIRContext context;
  context.loadDialect<GFIRDialect>();
  auto package = mlir::parseSourceString<mlir::ModuleOp>(R"(
    module {
      gfir.module @bank.Top() -> () attributes {
          input_names = [], output_names = [],
          source_owner = {package = "", path = "bank.py"}} {
        gfir.instance @client of @bank.Client
        gfir.instance @counter of @bank.Counter
        gfir.yield
      }
    }
  )", &context);
  ASSERT_TRUE(package);
  auto top = *package->getOps<ModuleOp>().begin();
  auto children = top.getBody().front().getOps<InstanceOp>().begin();
  InstanceOp client = *children;
  InstanceOp counter = *++children;

  // Supply bound occurrences directly. The caller borrows a single scalar
  // Counter. It cannot implicitly borrow that same resource in two lanes.
  StructuredProgram program;
  program.rootIndex = 0;
  program.definitions.resize(3);
  program.definitions[0].module = top;
  auto &instances = program.hierarchy.emplace().occurrences;
  instances.push_back({0, {}, {}, {1, 2}, {}});
  instances.push_back({1, client, 0, {}, {2}});
  instances.push_back({2, counter, 0, {}, {}});
  program.transactions.emplace();
  auto plan = std::make_shared<ConstructionPlan>();
  plan->domains[client] = {{2}, {0, 1}};
  program.definitions[0].construction = plan;
  ac::detail::SourceCheckBudget budget{{}};
  mlir::ScopedDiagnosticHandler ignore(&context, [](mlir::Diagnostic &) {
    return mlir::success();
  });
  EXPECT_TRUE(mlir::failed(analyzeDependencies(program, budget, TableDemand::Fields)));
  EXPECT_FALSE(program.dependencies);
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
