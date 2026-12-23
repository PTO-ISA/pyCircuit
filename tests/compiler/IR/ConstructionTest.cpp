// SPDX-License-Identifier: BSD-3-Clause
#include "pycircuit/Analysis/Common/Construction.h"
#include "pycircuit/Dialect/ACIR/ACIRDialect.h"
#include "pycircuit/Dialect/ACIR/ACIRTypes.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/BuiltinOps.h"
#include "mlir/IR/Diagnostics.h"
#include "gtest/gtest.h"

using namespace mlir;

namespace acir::analysis {
namespace {

class ConstructionTest : public ::testing::Test {
protected:
  MLIRContext context;
  Builder b{&context};
  Location loc = b.getUnknownLoc();
  ConstructionContext graph;

  void SetUp() override { context.loadDialect<ac::ACIRDialect>(); }
  ac::MathIntAttr n(uint64_t value) { return graph.literal(&context, value); }
};

TEST_F(ConstructionTest, PackageQueriesDoNotDependOnAnIteration) {
  OwningOpRef<ModuleOp> module{ModuleOp::create(loc)};
  ConstructionQueries queries(*module->getBody());
  auto bits = ac::BitsType::get(&context, n(13));
  auto width = ac::StaticExprAttr::get(&context, b.getDictionaryAttr({
      b.getNamedAttr("kind", b.getStringAttr("type_width")),
      b.getNamedAttr("type", TypeAttr::get(bits))}));
  auto *site = module->getOperation();
  auto result = queries.resolveStatic(width, {}, site);
  ASSERT_TRUE(succeeded(result));
  EXPECT_EQ(result->value, n(13));
  auto fields = queries.fields(bits, {}, site);
  ASSERT_TRUE(succeeded(fields));
  EXPECT_EQ((*fields)->leafCount, 1u);
  auto skip = graph.binary(loc, "and_bool", b.getBoolAttr(false),
                           [&]() -> FailureOr<Attribute> {
                             ADD_FAILURE() << "inactive operand evaluated";
                             return failure();
                           });
  ASSERT_TRUE(succeeded(skip));
  EXPECT_EQ(*skip, b.getBoolAttr(false));
}

TEST_F(ConstructionTest, SimultaneousYieldAndPerIterationSSA) {
  Block block;
  Value index = block.addArgument(b.getIndexType(), loc);
  Value next = block.addArgument(b.getIndexType(), loc);
  SmallVector<Attribute> carry{n(2), n(9)};
  unsigned visits = 0;
  auto body = [&](uint64_t i, ArrayRef<Attribute> input,
                  SmallVectorImpl<Attribute> &output) -> LogicalResult {
    if (failed(graph.bind(index, n(i))))
      return failure();
    auto compute = [&] {
      ++visits;
      return graph.binary(loc, "add", graph.lookup(index), n(1));
    };
    auto first = graph.evaluate(next, compute);
    auto second = graph.evaluate(next, compute);
    if (failed(first) || failed(second))
      return failure();
    EXPECT_EQ(*first, n(i + 1));
    EXPECT_EQ(*second, *first);
    output.append({input[1], input[0]});
    return success();
  };
  ASSERT_TRUE(succeeded(graph.forRange(loc, 0, carry, body)));
  EXPECT_EQ(visits, 0u);
  EXPECT_EQ(carry[0], n(2));
  ASSERT_TRUE(succeeded(graph.forRange(loc, 3, carry, body)));
  EXPECT_EQ(visits, 3u);
  EXPECT_EQ(carry[0], n(9));
  EXPECT_EQ(carry[1], n(2));
  EXPECT_FALSE(graph.lookup(index));
  EXPECT_FALSE(graph.lookup(next));
}

TEST_F(ConstructionTest, ConditionalLinkIdsAcrossRows) {
  SmallVector<Attribute> id{n(0)};
  ConstructionArray links(b.getI8Type(), 134);
  auto column = [&](uint64_t col, ArrayRef<Attribute> input,
                    SmallVectorImpl<Attribute> &output) -> LogicalResult {
    EXPECT_EQ(graph.coordinates().size(), 2u);
    auto row = graph.coordinates().front();
    Attribute value = input.front();
    for (bool live : {row != 0, col != 0, col < 7, row < 4}) {
      auto selected = [&](bool active) -> LogicalResult {
        if (!active)
          return success();
        auto ordinal = graph.integer(loc, value);
        if (failed(ordinal) ||
            failed(links.bind(loc, *ordinal, b.getI8Type(), row * 8 + col)))
          return failure();
        auto next = graph.binary(loc, "add", value, n(1));
        if (failed(next))
          return failure();
        value = *next;
        return success();
      };
      if (failed(graph.branch(loc, b.getBoolAttr(live), selected)))
        return failure();
    }
    output.push_back(value);
    return success();
  };
  auto row = [&](uint64_t i, ArrayRef<Attribute> input,
                 SmallVectorImpl<Attribute> &output) -> LogicalResult {
    if (i == 1)
      EXPECT_EQ(input[0], n(22));
    output.push_back(input[0]);
    return graph.forRange(loc, 8, output, column);
  };
  ASSERT_TRUE(succeeded(links.read(loc, 23)));
  ASSERT_TRUE(succeeded(graph.forRange(loc, 5, id, row)));
  EXPECT_EQ(id.front(), n(134));
  EXPECT_TRUE(succeeded(links.finish()));
  EXPECT_EQ(links.lookup(23), 8u);
  EXPECT_EQ(links.lookup(0), 0u);
  EXPECT_TRUE(graph.coordinates().empty());
}

TEST_F(ConstructionTest, FailedDemandAndNestedBudgetUnwind) {
  ScopedDiagnosticHandler suppress(&context, [](Diagnostic &) { return success(); });
  Block block;
  auto x = block.addArgument(b.getIndexType(), loc);
  auto literal = [&]() -> FailureOr<Attribute> { return Attribute(n(0)); };
  EXPECT_TRUE(failed(graph.evaluate(x, [&] { return graph.evaluate(x, literal); })));
  EXPECT_TRUE(succeeded(graph.evaluate(x, literal)));
  ConstructionContext limited(3);
  auto step = [](uint64_t) { return success(); };
  auto outer = [&](uint64_t) { return limited.forRange(loc, 2, step); };
  EXPECT_TRUE(failed(limited.forRange(loc, 2, outer)));
  EXPECT_TRUE(limited.coordinates().empty());
  ConstructionArray slots(b.getI8Type(), 2);
  EXPECT_TRUE(succeeded(slots.read(loc, 1)));
  EXPECT_TRUE(failed(slots.finish()));
  EXPECT_TRUE(succeeded(slots.bind(loc, 1, b.getI8Type(), 0)));
  EXPECT_TRUE(failed(slots.bind(loc, 1, b.getI8Type(), 7)));
  EXPECT_TRUE(failed(slots.read(loc, 2)));
  EXPECT_TRUE(succeeded(slots.finish()));
}

} // namespace
} // namespace acir::analysis
