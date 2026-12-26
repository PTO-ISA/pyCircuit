#include "pycircuit/Analysis/Common/ParameterBinding.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/BuiltinTypes.h"
#include "gtest/gtest.h"

using namespace mlir;
namespace acir::analysis {
namespace {

// Builtin attributes stand in for the caller's static evaluator. No operation
// dialect or staged analysis is registered in this standalone test.
TEST(ParameterBinding, NamedArgumentsRoundTripInDeclarationOrder) {
  MLIRContext context;
  Builder b(&context);
  auto formal = [&](StringRef name) {
    return b.getDictionaryAttr({b.getNamedAttr("name", b.getStringAttr(name))});
  };
  ParameterList formals{b.getArrayAttr({formal("W"), formal("N")}),
                        b.getArrayAttr({b.getStringAttr("T")})};
  auto named = b.getDictionaryAttr({
      b.getNamedAttr("N", b.getI64IntegerAttr(3)),
      b.getNamedAttr("T", TypeAttr::get(b.getI8Type())),
      b.getNamedAttr("W", b.getI64IntegerAttr(8))});
  auto error = [&] { return emitError(b.getUnknownLoc()); };
  ac::HardwareBindings parent;
  parent.integers["W"] = b.getI64IntegerAttr(16);
  auto resolve = [&](IntegerArgument arg) {
    // The second explicit argument still sees the caller's W.
    EXPECT_EQ(arg.scope.integers.lookup("W"), b.getI64IntegerAttr(16));
    return arg.value;
  };
  auto bound = bindParameters(nullptr, formals, named, &parent, error, resolve);
  ASSERT_TRUE(succeeded(bound));
  auto ordered = orderedParameters(&context, formals, *bound);
  EXPECT_EQ(ordered.integers, b.getArrayAttr({named.get("W"), named.get("N")}));
  auto replay = bindParameters(nullptr, formals, ordered, &parent, error, resolve);
  ASSERT_TRUE(succeeded(replay));
  EXPECT_EQ(replay->types.lookup("T"), b.getI8Type());
  EXPECT_EQ(replay->integers.lookup("N"), named.get("N"));
}

} // namespace
} // namespace acir::analysis
