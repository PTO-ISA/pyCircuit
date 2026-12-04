#include "mlir/IR/Builders.h"
#include "mlir/IR/BuiltinOps.h"
#include "mlir/IR/Diagnostics.h"
#include "mlir/IR/Verifier.h"
#include "mlir/Interfaces/SideEffectInterfaces.h"
#include "mlir/Parser/Parser.h"
#include "pycircuit/Dialect/ACIR/ACIRDialect.h"
#include "pycircuit/Dialect/SAC/SACDialect.h"
#include "pycircuit/Dialect/SAC/SACOps.h"
#include "pycircuit/Dialect/ACIR/ACIROps.h"
#include "pycircuit/Dialect/ACIR/HWIRPackageValidation.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/Support/raw_ostream.h"
#include "gtest/gtest.h"

#include <string>

namespace acir::ac {
namespace {

constexpr llvm::StringLiteral methods = R"sac(
module {
  sac.module @surface.design.Counter(%enable: !ac.bits<1>) -> () attributes {domains = ["default"], input_names = ["enable"], output_names = [], parameters = [], root_kind = "module", source_owner = {package = "surface", path = "design.py"}} {
    sac.method @combine(%left: !ac.bits<8>, %right: !ac.bits<8>)[%ready = %enable : !ac.bits<1>] attributes {argument_names = ["left", "right"]} guard {
      sac.yield %ready : !ac.bits<1>
    } -> (!ac.bits<8>) {
      sac.yield %left : !ac.bits<8>
    }
    sac.yield
  }
}
)sac";

class TransactionEffectsTest : public ::testing::Test {
protected:
  mlir::MLIRContext context;
  mlir::OpBuilder builder{&context};
  std::string diagnostics;

  void SetUp() override { context.loadDialect<ACIRDialect, sac::SACDialect>(); }

  mlir::OwningOpRef<mlir::ModuleOp> parseMethods() {
    return mlir::parseSourceString<mlir::ModuleOp>(methods, &context);
  }

  mlir::Operation *find(mlir::ModuleOp file, llvm::StringRef name,
                        unsigned ordinal = 0) {
    mlir::Operation *result = nullptr;
    file.walk([&](mlir::Operation *op) {
      if (op->getName().getStringRef() == name && !ordinal-- && !result)
        result = op;
    });
    EXPECT_NE(result, nullptr) << name.str();
    return result;
  }

  void reject(mlir::ModuleOp file, llvm::StringRef reason) {
    mlir::ScopedDiagnosticHandler handler(&context, [&](mlir::Diagnostic &error) {
      llvm::raw_string_ostream stream(diagnostics);
      error.print(stream);
      return mlir::success();
    });
    ASSERT_TRUE(mlir::failed(mlir::verify(file)));
    EXPECT_NE(diagnostics.find(reason.str()), std::string::npos) << diagnostics;
  }

  template <typename Effect>
  bool hasEffect(mlir::Operation *op, llvm::StringRef resource) {
    auto effects = mlir::getEffectsRecursively(op);
    EXPECT_TRUE(effects.has_value());
    return effects && llvm::any_of(*effects, [&](const auto &effect) {
             return mlir::isa<Effect>(effect.getEffect()) &&
                    effect.getResource()->getName() == resource;
           });
  }
  void retained(mlir::Operation *op) {
    EXPECT_FALSE(mlir::isMemoryEffectFree(op));
    EXPECT_FALSE(mlir::isSpeculatable(op));
    EXPECT_FALSE(mlir::isOpTriviallyDead(op));
  }
};

TEST_F(TransactionEffectsTest, StateEffectsAreDistinctFromCheckEffects) {
  context.loadDialect<sac::SACDialect>();
  auto unit = mlir::parseSourceString<mlir::ModuleOp>(R"sac(
module {
  sac.module @surface.design.Counter() -> (!ac.bits<8>) attributes {domains = ["default"], input_names = [], output_names = ["result"], parameters = [], root_kind = "module", source_owner = {package = "surface", path = "design.py"}} {
    %zero = "ac.bits.constant"() <{value = #ac.math_int<0>}> : () -> !ac.bits<8>
    %state = sac.state @count init %zero : !ac.bits<8>
    %old = sac.load %state : (!ac.state<!ac.bits<8>>) -> !ac.bits<8>
    sac.method @step(%delta: !ac.bits<8>)[%target = %state : !ac.state<!ac.bits<8>>] attributes {argument_names = ["delta"], occurrence = {expansion = [], site = {ast_path = [], definition = @surface.design.Counter}}} -> (!ac.bits<8>) {
      %yes = "ac.bits.constant"() <{value = #ac.math_int<1>}> : () -> !ac.bits<1>
      sac.store %target, %delta : (!ac.state<!ac.bits<8>>, !ac.bits<8>) -> ()
      sac.effect assert %yes : !ac.bits<1>
      sac.yield %delta : !ac.bits<8>
    }
    sac.yield %old : !ac.bits<8>
  }
}
)sac", &context);
  ASSERT_TRUE(unit);
  auto *state = find(*unit, "sac.state");
  auto *read = find(*unit, "sac.load");
  auto *write = find(*unit, "sac.store");
  auto *check = find(*unit, "sac.effect");
  EXPECT_TRUE((hasEffect<mlir::MemoryEffects::Allocate>(state, "source.state")));
  EXPECT_TRUE((hasEffect<mlir::MemoryEffects::Read>(state, "source.state")));
  EXPECT_FALSE(mlir::isMemoryEffectFree(state));
  EXPECT_FALSE(mlir::isSpeculatable(state));
  EXPECT_TRUE((hasEffect<mlir::MemoryEffects::Read>(read, "source.state")));
  EXPECT_FALSE((hasEffect<mlir::MemoryEffects::Write>(read, "source.state")));
  EXPECT_TRUE((hasEffect<mlir::MemoryEffects::Write>(write, "source.state")));
  EXPECT_FALSE((hasEffect<mlir::MemoryEffects::Write>(write, "source.check")));
  EXPECT_TRUE((hasEffect<mlir::MemoryEffects::Write>(check, "source.check")));
  EXPECT_FALSE((hasEffect<mlir::MemoryEffects::Write>(check, "source.state")));
  retained(write);
  retained(check);
  auto *predicate = find(*unit, "ac.bits.constant", 1);
  write->setOperand(1, predicate->getResult(0));
  reject(*unit, "whole-state store must have the state payload type");
}

TEST_F(TransactionEffectsTest, CallsAndTransactionsRetainConservativeEffects) {
  context.loadDialect<sac::SACDialect>();
  auto unit = mlir::parseSourceString<mlir::ModuleOp>(R"sac(
module {
  sac.module @surface.design.Top(%input: !ac.bits<8>) -> () attributes {domains = ["default"], input_names = ["input"], output_names = [], parameters = [], root_kind = "module", source_owner = {package = "surface", path = "design.py"}} {
    sac.method @read(%delta: !ac.bits<8>) attributes {argument_names = ["delta"], occurrence = {expansion = [], site = {ast_path = [], definition = @surface.design.Top}}} -> (!ac.bits<8>) {
      sac.yield %delta : !ac.bits<8>
    }
    sac.rule @tick() [%capture = %input : !ac.bits<8>] -> () {
      %unused = sac.call self["read"](%capture) : (!ac.bits<8>) -> (!ac.bits<8>)
      sac.yield
    }
    sac.yield
  }
}
)sac", &context);
  ASSERT_TRUE(unit);
  auto *call = find(*unit, "sac.call");
  ASSERT_TRUE(call->use_empty());
  for (auto *op : {call, find(*unit, "sac.rule")}) {
    EXPECT_TRUE((hasEffect<mlir::MemoryEffects::Read>(op, "source.state")));
    EXPECT_TRUE((hasEffect<mlir::MemoryEffects::Write>(op, "source.state")));
    EXPECT_TRUE((hasEffect<mlir::MemoryEffects::Write>(op, "source.check")));
    EXPECT_TRUE(
        (hasEffect<mlir::MemoryEffects::Write>(op, "source.observation")));
    retained(op);
  }
}

TEST_F(TransactionEffectsTest, MethodParameterNamesMatchTheDeclaredABI) {
  for (auto names : {builder.getStrArrayAttr({"left"}),
                     builder.getStrArrayAttr({"left", "left"}),
                     builder.getArrayAttr({builder.getStringAttr("left"),
                                           builder.getUnitAttr()})}) {
    auto file = parseMethods();
    ASSERT_TRUE(file);
    find(*file, "sac.method")->setAttr("argument_names", names);
    diagnostics.clear();
    reject(*file, "Method argument names");
  }
}

TEST_F(TransactionEffectsTest, GuardAndBodyMustMatchExplicitArgumentsAndCaptures) {
  for (unsigned region : {0u, 1u}) {
    auto file = parseMethods();
    ASSERT_TRUE(file);
    auto *method = find(*file, "sac.method");
    auto &entry = method->getRegion(region).front();
    entry.addArgument(entry.getArgument(0).getType(), method->getLoc());
    diagnostics.clear();
    reject(*file, region == 0 ? "body arguments must be"
                              : "guard entry arguments must match");
  }
}

TEST_F(TransactionEffectsTest, MethodCannotOverrideRuleOrdering) {
  auto file = parseMethods();
  ASSERT_TRUE(file);
  find(*file, "sac.method")->setAttr("ac.after", builder.getUnitAttr());
  reject(*file, "determined by the calling Rule");
}

TEST_F(TransactionEffectsTest, NativeStructuredIRCannotEnterTheHardwareEmitter) {
  auto file = parseMethods();
  ASSERT_TRUE(file);
  EXPECT_TRUE(mlir::failed(verifyHardwarePackage(*file)));
}

} // namespace
} // namespace acir::ac
