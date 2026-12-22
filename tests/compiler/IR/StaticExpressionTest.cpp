#include "pycircuit/Analysis/Common/StaticExpression.h"
#include "pycircuit/Dialect/ACIR/ACIRDialect.h"
#include "pycircuit/Dialect/ACIR/ACIRTypes.h"
#include "pycircuit/Dialect/ACIR/HardwareAnalysis.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/BuiltinOps.h"
#include "mlir/IR/Diagnostics.h"
#include "mlir/IR/SymbolTable.h"
#include "gtest/gtest.h"

using namespace mlir;

namespace acir::analysis {
namespace {

class StaticExpressionTest : public ::testing::Test {
protected:
  MLIRContext context;
  Builder b{&context};
  OwningOpRef<ModuleOp> module{ModuleOp::create(b.getUnknownLoc())};
  ac::HardwareBindings bindings;
  StaticExpressionAnalysis statics;

  void SetUp() override {
    context.loadDialect<ac::ACIRDialect>();
    bindings.owner = module->getOperation();
    bindings.owner->setAttr(SymbolTable::getSymbolAttrName(),
                            b.getStringAttr("Core"));
  }

  ac::MathIntAttr number(int64_t value) {
    return ac::MathIntAttr::get(&context, llvm::APSInt::get(value));
  }
  ac::StaticExprAttr expr(StringRef kind, ArrayRef<NamedAttribute> attrs) {
    NamedAttrList fields(attrs);
    fields.set("kind", b.getStringAttr(kind));
    return ac::StaticExprAttr::get(&context, fields.getDictionary(&context));
  }
  ac::StaticExprAttr ref(StringRef name, StringRef owner = "Core") {
    auto payload = b.getDictionaryAttr({
        b.getNamedAttr("kind", b.getStringAttr("parameter")),
        b.getNamedAttr("owner", FlatSymbolRefAttr::get(&context, owner)),
        b.getNamedAttr("name", b.getStringAttr(name))});
    return expr("reference", {b.getNamedAttr("ref", payload)});
  }
  ac::StaticExprAttr binary(StringRef op, Attribute lhs, Attribute rhs) {
    return expr("binary", {b.getNamedAttr("operator", b.getStringAttr(op)),
                           b.getNamedAttr("lhs", asStaticExpr(lhs)),
                           b.getNamedAttr("rhs", asStaticExpr(rhs))});
  }
  FailureOr<Attribute> run(ac::StaticExprAttr value) {
    auto width = [](Type) -> FailureOr<StaticWidth> {
      ADD_FAILURE() << "unexpected layout demand";
      return failure();
    };
    auto result = statics.resolveStatic(value, bindings,
        snapshotBindings(&context, bindings), bindings.owner, width);
    if (failed(result))
      return failure();
    return result->value;
  }
};

TEST_F(StaticExpressionTest, PartialFoldingKeepsTheDeclaringScope) {
  auto w = ref("W");
  auto location = b.getDictionaryAttr({
      b.getNamedAttr("path", b.getStringAttr("core.py")),
      b.getNamedAttr("line", b.getI64IntegerAttr(1)),
      b.getNamedAttr("column", b.getI64IntegerAttr(1)),
      b.getNamedAttr("end_line", b.getI64IntegerAttr(1)),
      b.getNamedAttr("end_column", b.getI64IntegerAttr(2))});
  auto sourced =
      expr("reference", {b.getNamedAttr("ref", w.getTree().get("ref")),
                         b.getNamedAttr("location", location)});
  auto input = binary("add", sourced, binary("mul", ref("N"), number(2)));
  bindings.integers["N"] = number(4);
  auto partial = run(input);
  ASSERT_TRUE(succeeded(partial));
  EXPECT_EQ(*partial, binary("add", w, number(8)));
  EXPECT_EQ(sourced.getTree().get("location"), location);

  bindings.integers["W"] = number(24);
  auto closed = run(input);
  ASSERT_TRUE(succeeded(closed));
  EXPECT_EQ(*closed, number(32));
  auto sibling = run(ref("W", "Sibling"));
  ASSERT_TRUE(succeeded(sibling));
  EXPECT_EQ(*sibling, ref("W", "Sibling"));
}

TEST_F(StaticExpressionTest, DeferredChoiceCapturesBindingsWithoutEvaluating) {
  auto width = expr("type_width", {b.getNamedAttr(
      "type", TypeAttr::get(ac::BitsType::get(&context, number(9))))});
  auto choice = expr("select", {
      b.getNamedAttr("condition", binary("eq", ref("D"), number(0))),
      b.getNamedAttr("yes", ref("W")),
      b.getNamedAttr("no", binary("add", width,
                                 binary("floordiv", number(1), number(0))))});
  bindings.integers["W"] = number(40);
  auto partial = run(choice);
  ASSERT_TRUE(succeeded(partial));
  bindings.integers.clear();
  bindings.integers["D"] = number(0);
  auto result = run(cast<ac::StaticExprAttr>(*partial));
  ASSERT_TRUE(succeeded(result));
  EXPECT_EQ(*result, number(40));
  auto skipped = run(binary("and_bool", b.getBoolAttr(false),
                            binary("eq", width, number(0))));
  ASSERT_TRUE(succeeded(skipped));
  EXPECT_EQ(*skipped, b.getBoolAttr(false));
}

TEST_F(StaticExpressionTest, DeferredWidthCapturesTheOriginalTypeAndSizes) {
  auto t = ac::TypeParamType::get(&context, FlatSymbolRefAttr::get(&context, "Core"),
                                 b.getStringAttr("T"));
  auto width = expr("type_width", {b.getNamedAttr("type", TypeAttr::get(t))});
  auto choice = expr("select", {
      b.getNamedAttr("condition", binary("eq", ref("D"), number(0))),
      b.getNamedAttr("yes", width),
      b.getNamedAttr("no", asStaticExpr(number(7)))});
  bindings.types["T"] = ac::TableType::get(&context, b.getArrayAttr({ref("N")}),
                                           ac::BitsType::get(&context, ref("W")));
  bindings.integers["N"] = number(2);
  bindings.integers["W"] = number(40);
  auto pending = run(choice);
  ASSERT_TRUE(succeeded(pending));
  bindings.integers["W"] = number(0);
  auto unused = run(choice);
  ASSERT_TRUE(succeeded(unused));

  ac::HardwareAnalysis analysis(*module);
  bindings.types["T"] = ac::BitsType::get(&context, number(8));
  bindings.integers.clear();
  bindings.integers["D"] = number(0);
  auto result = analysis.evaluateStatic(*pending, bindings, bindings.owner);
  ASSERT_TRUE(succeeded(result));
  EXPECT_EQ(*result, number(80));
  bindings.integers["D"] = number(1);
  auto skipped = analysis.evaluateStatic(*unused, bindings, bindings.owner);
  ASSERT_TRUE(succeeded(skipped));
  EXPECT_EQ(*skipped, number(7));
}

TEST_F(StaticExpressionTest, SharedDemandUsesTheEffectiveBindings) {
  auto bits = ac::BitsType::get(&context, ref("W"));
  auto width = expr("type_width", {b.getNamedAttr("type", TypeAttr::get(bits))});
  unsigned calls = 0;
  auto lookup = [&](Type type) -> FailureOr<StaticWidth> {
    ++calls;
    EXPECT_EQ(type, bits);
    auto w = bindings.integers.lookup("W");
    if (!w)
      return StaticWidth(type);
    return StaticWidth(w == number(8) ? uint64_t(8) : uint64_t(32));
  };
  auto query = [&](ac::StaticExprAttr input) {
    return statics.resolveStatic(input, bindings, snapshotBindings(&context, bindings),
                                 bindings.owner, lookup);
  };
  // A shared leaf is reusable even when first visited in a larger expression.
  auto sum = binary("add", width, width);
  auto open = query(sum);
  ASSERT_TRUE(succeeded(open));
  EXPECT_FALSE(open->isResolved());
  auto leaf = query(width);
  ASSERT_TRUE(succeeded(leaf));
  EXPECT_FALSE(leaf->isResolved());
  EXPECT_EQ(calls, 1u);
  for (int w : {8, 32, 8}) {
    bindings.integers["W"] = number(w);
    auto result = query(sum);
    ASSERT_TRUE(succeeded(result));
    ASSERT_TRUE(result->isResolved());
    EXPECT_EQ(result->value, number(2 * w));
  }
  RecordProperty("layout_queries", calls);
  EXPECT_EQ(calls, 3u);
}

TEST_F(StaticExpressionTest, DeferredWidthAndFailedQueryDoNotPolluteCache) {
  auto width = expr("type_width", {b.getNamedAttr(
      "type", TypeAttr::get(ac::BitsType::get(&context, number(9))))});
  auto choice = expr("select", {
      b.getNamedAttr("condition", binary("eq", ref("N"), number(0))),
      b.getNamedAttr("yes", width),
      b.getNamedAttr("no", asStaticExpr(number(0)))});
  ASSERT_TRUE(succeeded(run(choice)));
  unsigned calls = 0;
  auto query = [&]() {
    return statics.resolveStatic(width, bindings, snapshotBindings(&context, bindings),
        bindings.owner, [&](Type) -> FailureOr<StaticWidth> {
          if (++calls == 1)
            return failure();
          return StaticWidth(uint64_t(9));
        });
  };
  EXPECT_TRUE(failed(query()));
  auto retried = query();
  ASSERT_TRUE(succeeded(retried));
  EXPECT_EQ(retried->value, number(9));
  EXPECT_TRUE(succeeded(query()));
  EXPECT_EQ(calls, 2u);
}

TEST_F(StaticExpressionTest, DemandedCycleFailsWithoutPoisoningLaterQueries) {
  auto w = ref("W");
  bindings.integers["W"] = binary("add", w, number(1));
  ScopedDiagnosticHandler capture(&context,
                                  [](Diagnostic &) { return success(); });
  EXPECT_TRUE(failed(run(w)));
  bindings.integers["W"] = number(8);
  auto valid = run(w);
  ASSERT_TRUE(succeeded(valid));
  EXPECT_EQ(*valid, number(8));
}

} // namespace
} // namespace acir::analysis
