// Check symbolic collection facts and resolved instance bindings through their
// shared validation entry points, independently of source unit serialization.
#include "pycircuit/Dialect/ACIR/ACIRDialect.h"
#include "pycircuit/Dialect/ACIR/HardwareAnalysis.h"
#include "mlir/IR/Diagnostics.h"
#include "mlir/IR/Verifier.h"
#include "mlir/Parser/Parser.h"
#include "llvm/Support/raw_ostream.h"
#include "gtest/gtest.h"

#include <iterator>
#include <string>

namespace {
namespace ac = acir::ac;
using namespace mlir;

const char *types = R"mlir(
#w2 = #ac.static_expr<{kind = "literal", location = {path = "unit.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}, origin = {site = {definition = @unit.Top, ast_path = []}, expansion = []}, value = {kind = "integer", value = #ac.math_int<2>}}>
#w3 = #ac.static_expr<{kind = "literal", location = {path = "unit.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}, origin = {site = {definition = @unit.Top, ast_path = []}, expansion = []}, value = {kind = "integer", value = #ac.math_int<3>}}>
#w8 = #ac.static_expr<{kind = "literal", location = {path = "unit.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}, origin = {site = {definition = @unit.Generic, ast_path = []}, expansion = []}, value = {kind = "integer", value = #ac.math_int<8>}}>
#one = #ac.static_expr<{kind = "literal", location = {path = "unit.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}, origin = {site = {definition = @unit.Top, ast_path = []}, expansion = []}, value = {kind = "integer", value = #ac.math_int<1>}}>
#n = #ac.static_expr<{kind = "reference", location = {path = "unit.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}, origin = {site = {definition = @unit.Generic, ast_path = []}, expansion = []}, ref = {kind = "parameter", owner = @unit.Generic, name = "N"}}>
#three = #ac.static_expr<{kind = "literal", location = {path = "unit.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}, origin = {site = {definition = @unit.Top, ast_path = []}, expansion = []}, value = {kind = "integer", value = #ac.math_int<3>}}>
!b8 = !ac.bits<#w8>
!lanes = !ac.table<[#n], !b8>
!two = !ac.table<[#w2], !b8>
!three_lanes = !ac.table<[#w3], !b8>
)mlir";

std::string generic() {
  std::string parameters = "[{name = \"N\", type = !ac.math_int}]";
  return "\"ac.module\"() ({\n"
         "^bb0(%x: !b8):\n"
         "    %lanes = \"ac.table.splat\"(%x) {shape = [#n]} : (!b8) -> !lanes\n"
         "    \"ac.yield\"(%lanes) : (!lanes) -> ()\n"
         "  }) {sym_name = \"unit.Generic\", source_owner = {package = \"\", "
         "path = \"unit.py\"}, parameters = " +
         parameters +
         ", type_parameters = [], function_type = (!b8) -> !lanes, "
         "input_names = [\"x\"], output_names = [\"lanes\"]} : () -> ()\n";
}

std::string top(bool illegalBinding) {
  // The actual binding supplies N = 3; the illegal variant declares the
  // two-lane wire type, so the binding tier rejects the instance wire
  // against the bound callee signature.
  std::string resultType = illegalBinding ? "!two" : "!three_lanes";
  return "\"ac.module\"() ({\n"
         "^bb0():\n"
         "    %one = \"ac.bits.constant\"() {value = #one} : () -> !b8\n"
         "    %lanes = \"ac.instance\"(%one) {instance_name = \"g\", callee = "
         "@unit.Generic, parameters = [#three], type_arguments = [], "
         "occurrence = {site = {definition = @unit.Top, ast_path = []}, "
         "expansion = []}} : (!b8) -> " +
         resultType +
         "\n    \"ac.yield\"(%lanes) : (" + resultType + ") -> ()\n"
         "  }) {sym_name = \"unit.Top\", source_owner = {package = \"\", path "
         "= \"unit.py\"}, parameters = [], type_parameters = [], "
         "function_type = () -> " + resultType +
         ", input_names = [], output_names = [\"lanes\"]} : () -> ()\n";
}

class SourceSymbolicBoundaryTest : public ::testing::Test {
protected:
  MLIRContext context;
  std::string diagnostics;
  void SetUp() override { context.loadDialect<ac::ACIRDialect>(); }
  OwningOpRef<mlir::ModuleOp> parse(StringRef content) {
    return parseSourceString<mlir::ModuleOp>(
        std::string(types) + "module {\n" + content.str() + "\n}", &context);
  }

  LogicalResult verifyTemplate(mlir::ModuleOp package) {
    ac::HardwareAnalysis analysis(package);
    auto generic = *package.getOps<ac::ModuleOp>().begin();
    ac::HardwareBindings bindings;
    bindings.owner = generic;
    auto table = *generic.getBody().front().getOps<ac::TableSplatOp>().begin();
    return analysis.verifyCollectionOperation(table, bindings);
  }

  LogicalResult verifyBinding(mlir::ModuleOp package) {
    ac::HardwareAnalysis analysis(package);
    auto top = *std::next(package.getOps<ac::ModuleOp>().begin());
    ac::HardwareBindings bindings;
    bindings.owner = top;
    auto instance = *top.getBody().front().getOps<ac::InstanceOp>().begin();
    return analysis.verifyInstance(instance, bindings);
  }
};

TEST_F(SourceSymbolicBoundaryTest,
       SymbolicTemplatePassesTheValueCheckWithDeferredObligations) {
  diagnostics.clear();
  mlir::ScopedDiagnosticHandler handler(&context, [&](Diagnostic &error) {
    llvm::raw_string_ostream stream(diagnostics);
    error.print(stream);
    return success();
  });
  auto unit = parse(generic());
  ASSERT_TRUE(unit) << diagnostics;
  ASSERT_TRUE(succeeded(mlir::verify(*unit))) << diagnostics;
  EXPECT_TRUE(succeeded(verifyTemplate(*unit))) << diagnostics;
}

TEST_F(SourceSymbolicBoundaryTest,
       MatchingActualBindingIsAcceptedThroughTheBindingTier) {
  diagnostics.clear();
  mlir::ScopedDiagnosticHandler handler(&context, [&](Diagnostic &error) {
    llvm::raw_string_ostream stream(diagnostics);
    error.print(stream);
    return success();
  });
  // The matching three-lane wire type under the N = 3 binding clears the
  // same binding tier that rejects the disagreeing variant.
  auto unit = parse(generic() + top(/*illegalBinding=*/false));
  ASSERT_TRUE(unit) << diagnostics;
  ASSERT_TRUE(succeeded(mlir::verify(*unit))) << diagnostics;
  ASSERT_TRUE(succeeded(verifyTemplate(*unit))) << diagnostics;
  EXPECT_TRUE(succeeded(verifyBinding(*unit))) << diagnostics;
}

TEST_F(SourceSymbolicBoundaryTest,
       MismatchedActualBindingIsRejectedAtTheResolvingTier) {
  diagnostics.clear();
  mlir::ScopedDiagnosticHandler handler(&context, [&](Diagnostic &error) {
    llvm::raw_string_ostream stream(diagnostics);
    error.print(stream);
    return success();
  });
  auto unit = parse(generic() + top(/*illegalBinding=*/true));
  ASSERT_TRUE(unit) << diagnostics;
  ASSERT_TRUE(succeeded(mlir::verify(*unit))) << diagnostics;
  ASSERT_TRUE(succeeded(verifyTemplate(*unit))) << diagnostics;
  // The stored wire type disagrees with the callee signature at N = 3.
  EXPECT_TRUE(failed(verifyBinding(*unit)));
  EXPECT_NE(diagnostics.find("instance wire type does not match bound "
                             "callee signature"),
            std::string::npos)
      << diagnostics;
}

} // namespace
