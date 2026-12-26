// Restored native pins for two static-evaluation and resource contracts of
// the final stage that lost their native coverage when the routed transaction
// chain was retired:
//
//   * a static `select` demands a boolean condition
//     (HardwarePackedWidth.cpp, evaluated through HardwareAnalysis),
//   * two Memory proposals for the same physical port must be proved
//     mutually exclusive, whatever their source order or Rules
//     (HardwareMemoryResources.inc).
//
// The Memory cases lower a small GFIR design with the production
// materializer, prove that the untouched final package passes the stage
// verifiers, then change exactly one fact and require the owning diagnostic.
#include "Dialect/ACIR/HardwareSampledAdmission.h"
#include "Dialect/ACIR/HardwareQueueResources.h"
#include "Dialect/ACIR/SourceCheckBudget.h"
#include "pycircuit/Conversion/GFIRToHWIR.h"
#include "pycircuit/Dialect/ACIR/ACIRDialect.h"
#include "pycircuit/Dialect/ACIR/ACIROps.h"
#include "pycircuit/Dialect/ACIR/HardwareAnalysis.h"
#include "pycircuit/Dialect/ACIR/HWIRPackageValidation.h"
#include "pycircuit/Dialect/GFIR/GFIRDialect.h"

#include "mlir/IR/Builders.h"
#include "mlir/IR/Diagnostics.h"
#include "mlir/IR/SymbolTable.h"
#include "mlir/IR/Verifier.h"
#include "mlir/Parser/Parser.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Support/raw_ostream.h"
#include "gtest/gtest.h"

#include <string>

namespace {
namespace ac = acir::ac;
namespace detail = acir::ac::detail;
using namespace mlir;

// A clocked lane below a System root; its rule requests one Memory port from
// the two arms of a branch, so the lowered transaction carries two proposals
// for the same physical port.
constexpr llvm::StringLiteral kLaneHead = R"gfir(!b = !ac.bits<1>
!b2 = !ac.bits<2>
#owner = {package = "checks", path = "lane.py"}
#site = {site = {definition = @top.Top, ast_path = []}, expansion = []}
#span = {path = "lane.py", line = 2 : i64, column = 1 : i64, end_line = 2 : i64, end_column = 2 : i64}
module attributes {gfir.contract = 1 : i64, ac.source_units = [#owner]} {
  gfir.primitive @Mem native "memory" version 1 {access = "transaction", depth = 4 : i64, element = !ac.bits<8>, kind = "sync_mem"}
  gfir.module @lane.Lane(%clock: !b, %reset: !b) -> ()
      attributes {source_owner = #owner, input_names = ["clock", "reset"], output_names = [], domains = ["default"]} {
    gfir.instance @memory of @Mem
)gfir";
constexpr llvm::StringLiteral kLaneTail = R"gfir(    gfir.yield
  }
  gfir.module @top.Top(%clk: !b, %rst: !b) -> ()
      attributes {source_owner = #owner, input_names = ["clock", "reset"], output_names = [], domains = ["default"]} {
    gfir.instance @lane of @lane.Lane {domains = {default = "default"}}
    gfir.call @lane(%clk, %rst) : (!b, !b) -> ()
    gfir.yield
  }
  gfir.root @top.Top kind "system" {
    domains = [{name = "default", edge = "rising", clock = {input = 0 : i64}, reset = {input = 1 : i64}}],
    system_samples = {inputs = [0 : i32, 1 : i32], rows = ["10"], origin = #site, location = #span}
  }
}
)gfir";
constexpr llvm::StringLiteral kBranchedRequests = R"gfir(    %low = "ac.bits.constant4"() {pattern = "0"} : () -> !b
    gfir.var @phase init %low : !b
    gfir.rule @valid(%clock = %clock : !b, %reset = %reset : !b) -> () {
      %now = gfir.read @phase : !b
      gfir.if %now : !b -> () {
        %first = "ac.bits.constant"() <{value = #ac.math_int<0>}> : () -> !b2
        gfir.call @memory["request0"](%first) : (!b2) -> ()
        gfir.yield
      } else {
        %second = "ac.bits.constant"() <{value = #ac.math_int<1>}> : () -> !b2
        gfir.call @memory["request0"](%second) : (!b2) -> ()
        gfir.yield
      }
      %one = "ac.bits.constant4"() {pattern = "1"} : () -> !b
      %next = "ac.bits.binary"(%now, %one) {opcode = "xor"} : (!b, !b) -> !b
      gfir.write @phase, %next : !b
      gfir.yield
    }
)gfir";

constexpr uint64_t kBudget = 1u << 22;

// Shared capture convention of the kept Hardware* tests: every verifier runs
// under a scoped handler that renders each diagnostic into one buffer.
class StructuredLoweredPackageTest : public ::testing::Test {
protected:
  MLIRContext context;
  OpBuilder b{&context};
  OwningOpRef<mlir::ModuleOp> package;
  std::string diagnostics;

  void SetUp() override {
    context.loadDialect<ac::ACIRDialect, acir::gfir::GFIRDialect>();
  }
  template <typename Function> auto capture(Function fn) {
    diagnostics.clear();
    ScopedDiagnosticHandler handler(&context, [&](Diagnostic &diagnostic) {
      llvm::raw_string_ostream out(diagnostics);
      diagnostic.print(out);
      diagnostics += '\n';
      return success();
    });
    return fn();
  }
  // Lower GFIR exactly as `pycircuit-opt --gfir-to-hwir` does. The
  // returned candidate already passed native and common HWIR verification.
  OwningOpRef<mlir::ModuleOp> lower(StringRef text) {
    return capture([&]() -> OwningOpRef<mlir::ModuleOp> {
      auto source = parseSourceString<mlir::ModuleOp>(text.str(), &context);
      if (!source)
        return {};
      auto candidate = acir::detail::materializeStructuredHardware(*source);
      if (failed(candidate))
        return {};
      return std::move(*candidate);
    });
  }
  ac::ModuleOp definition(StringRef name) {
    return cast<ac::ModuleOp>(SymbolTable::lookupSymbolIn(*package, name));
  }
  // The entry point the pipeline uses for one final package.
  LogicalResult packageCheck() {
    return capture([&] { return ac::verifyHardwarePackage(*package); });
  }
  void expectPass(LogicalResult result) {
    ASSERT_TRUE(succeeded(result)) << diagnostics;
  }
  // A negative case is only meaningful when the verifier fails and says why.
  void expectRejected(LogicalResult result, StringRef message) {
    ASSERT_TRUE(failed(result))
        << "expected the rejection '" << message.str() << "'";
    ASSERT_NE(diagnostics.find(message.str()), std::string::npos)
        << diagnostics;
  }
};

// The shared static evaluator resolves a `select` only through its boolean
// condition. The owning module declares the unbound integer formal D that the
// untaken arm refers to.
class StructuredWidthContractsTest : public StructuredLoweredPackageTest {
protected:
  ac::ModuleOp module;

  void SetUp() override {
    StructuredLoweredPackageTest::SetUp();
    package = capture([&] {
      return parseSourceString<mlir::ModuleOp>(R"final(
module attributes {ac.stage = "final"} {
  "ac.module"() ({
    "ac.yield"() : () -> ()
  }) {sym_name = "Static", source_owner = {package = "", path = "static.py"}, parameters = [{name = "D", type = !ac.math_int}], type_parameters = [], function_type = () -> (), input_names = [], output_names = []} : () -> ()
}
)final",
                                     &context);
    });
    ASSERT_TRUE(package) << diagnostics;
    module = definition("Static");
  }
  ac::StaticExprAttr expression(StringRef kind,
                                ArrayRef<NamedAttribute> fields) {
    auto origin = b.getDictionaryAttr({
        b.getNamedAttr("site", b.getDictionaryAttr({
            b.getNamedAttr("definition", FlatSymbolRefAttr::get(module.getSymNameAttr())),
            b.getNamedAttr("ast_path", b.getArrayAttr({}))})),
        b.getNamedAttr("expansion", b.getArrayAttr({}))});
    auto location = b.getDictionaryAttr({
        b.getNamedAttr("path", b.getStringAttr("static.py")),
        b.getNamedAttr("line", b.getI64IntegerAttr(1)),
        b.getNamedAttr("column", b.getI64IntegerAttr(1)),
        b.getNamedAttr("end_line", b.getI64IntegerAttr(1)),
        b.getNamedAttr("end_column", b.getI64IntegerAttr(2))});
    NamedAttrList tree;
    tree.append("kind", b.getStringAttr(kind));
    tree.append("origin", origin);
    tree.append("location", location);
    for (auto field : fields)
      tree.append(field);
    return ac::StaticExprAttr::get(&context, tree.getDictionary(&context));
  }
  ac::StaticExprAttr integer(uint64_t value) {
    return expression("literal", {b.getNamedAttr("value", b.getDictionaryAttr({
        b.getNamedAttr("kind", b.getStringAttr("integer")),
        b.getNamedAttr("value", ac::MathIntAttr::get(
            &context, llvm::APSInt(llvm::APInt(32, value), false)))}))});
  }
  ac::StaticExprAttr boolean(bool value) {
    return expression("literal", {b.getNamedAttr("value", b.getDictionaryAttr({
        b.getNamedAttr("kind", b.getStringAttr("bool")),
        b.getNamedAttr("value", b.getBoolAttr(value))}))});
  }
  ac::StaticExprAttr select(Attribute condition, Attribute yes, Attribute no) {
    return expression("select", {b.getNamedAttr("condition", condition),
                                 b.getNamedAttr("yes", yes),
                                 b.getNamedAttr("no", no)});
  }
  // The unbound integer formal D of the owning module.
  ac::StaticExprAttr unbound() {
    return expression("reference", {b.getNamedAttr("ref", b.getDictionaryAttr({
        b.getNamedAttr("kind", b.getStringAttr("parameter")),
        b.getNamedAttr("owner", FlatSymbolRefAttr::get(module.getSymNameAttr())),
        b.getNamedAttr("name", b.getStringAttr("D"))}))});
  }
  FailureOr<Attribute> evaluate(ac::StaticExprAttr value) {
    ac::HardwareAnalysis analysis(*package);
    ac::HardwareBindings bindings;
    bindings.owner = module;
    return capture([&] { return analysis.evaluateStatic(value, bindings, module); });
  }
};

// A boolean condition selects exactly one arm; an unbound untaken arm is
// never demanded. Any other condition kind has no selected arm and is refused
// by its own diagnostic rather than reported as unresolved.
TEST_F(StructuredWidthContractsTest, StaticSelectRequiresABooleanCondition) {
  // Control: the fixture is legal final IR and both boolean arms evaluate.
  expectPass(capture([&] { return mlir::verify(*package); }));
  for (bool condition : {true, false}) {
    auto chosen = condition ? select(boolean(true), integer(3), unbound())
                            : select(boolean(false), unbound(), integer(3));
    auto value = evaluate(chosen);
    ASSERT_TRUE(succeeded(value)) << diagnostics;
    EXPECT_EQ(cast<ac::MathIntAttr>(*value).getCanonicalValue(), "3");
  }

  // Both entry points must reject an invalid demanded condition.
  auto invalid = select(integer(1), integer(3), unbound());
  ac::HardwareAnalysis analysis(*package);
  ac::HardwareBindings bindings;
  bindings.owner = module;
  EXPECT_TRUE(failed(capture([&] {
    return analysis.tryEvaluateStatic(invalid, bindings, module);
  })));
  auto value = evaluate(invalid);
  ASSERT_TRUE(failed(value));
  ASSERT_NE(diagnostics.find("static select requires bool condition"),
            std::string::npos)
      << diagnostics;
}

TEST_F(StructuredWidthContractsTest, OptionalAndRequiredStaticQueries) {
  ac::HardwareAnalysis analysis(*package);
  ac::HardwareBindings bindings;
  bindings.owner = module;
  auto d = unbound();
  auto values = b.getDictionaryAttr({
      b.getNamedAttr("shape", b.getArrayAttr({d, integer(4)}))});
  auto open = analysis.areStaticsResolved(values, bindings, module);
  ASSERT_TRUE(succeeded(open));
  EXPECT_FALSE(*open);
  EXPECT_TRUE(failed(capture([&] {
    return analysis.evaluateStatic(d, bindings, module);
  })));
  auto known = analysis.tryEvaluateStatic(boolean(false), bindings, module);
  ASSERT_TRUE(succeeded(known) && known->isResolved());
  EXPECT_EQ(known->value, b.getBoolAttr(false));
  bindings.integers["D"] = integer(8);
  auto closed = analysis.areStaticsResolved(values, bindings, module);
  ASSERT_TRUE(succeeded(closed));
  EXPECT_TRUE(*closed);
  auto result = analysis.evaluateStatic(d, bindings, module);
  ASSERT_TRUE(succeeded(result));
  EXPECT_EQ(cast<ac::MathIntAttr>(*result).getCanonicalValue(), "8");
}

class StructuredMemoryPortContractsTest : public StructuredLoweredPackageTest {
protected:
  void lowerLane() {
    package = lower(kLaneHead.str() + kBranchedRequests.str() +
                    kLaneTail.str());
    ASSERT_TRUE(package) << diagnostics;
  }
  ac::RuleOp laneRule() {
    return *definition("lane.Lane").getBody().front().getOps<ac::RuleOp>().begin();
  }
  LogicalResult admission(ac::RuleOp rule) {
    ac::HardwareAnalysis analysis(*package);
    ac::HardwareBindings bindings;
    bindings.owner = rule->getParentOp();
    detail::SourceCheckBudget budget({kBudget});
    detail::SampledAdmissionValidation validation(analysis, budget);
    return capture(
        [&] { return success(succeeded(validation.verify(rule, bindings))); });
  }
  // The physical routing closure, entered from the allocating definition and
  // from the root occurrence above it.
  LogicalResult wiring(StringRef entry) {
    ac::HardwareAnalysis analysis(*package);
    ac::HardwareBindings bindings;
    bindings.owner = definition(entry);
    detail::SourceCheckBudget budget({kBudget});
    return capture([&] {
      SmallVector<std::pair<ac::ModuleOp, ac::HardwareBindings>> scopes;
      scopes.emplace_back(definition(entry), bindings);
      return detail::verifyQueueResourceWiring(analysis, scopes, budget);
    });
  }
  static DictionaryAttr sampledRow(Operation *rule) {
    return rule->getAttrOfType<DictionaryAttr>("ac.sampled_admission");
  }
  static unsigned resultIndex(DictionaryAttr proposal, StringRef field) {
    return cast<IntegerAttr>(proposal.get(field)).getInt();
  }
  // The raw path of memory proposal `index` is the enable the source arm
  // requests its port with: `prefix AND selector test`.
  ac::BitsBinaryOp rawPath(ac::RuleOp rule, unsigned index) {
    auto yielded = cast<ac::YieldOp>(rule.getBody().front().back());
    auto proposal = cast<DictionaryAttr>(
        sampledRow(rule).getAs<ArrayAttr>("memory_proposals")[index]);
    return cast<ac::BitsBinaryOp>(
        yielded->getOperand(resultIndex(proposal, "raw_path")).getDefiningOp());
  }
};

// Each branch of the lane rule requests port 0. The untouched transaction
// proves the two arms mutually exclusive, so one physical port serves both.
// Once both raw paths demand the same selector the proposals may fire
// together and the physical routing closure refuses the shared port.
TEST_F(StructuredMemoryPortContractsTest,
       SimultaneousProposalsOnOneMemoryPortConflict) {
  lowerLane();
  auto rule = laneRule();
  ASSERT_EQ(sampledRow(rule).getAs<ArrayAttr>("memory_proposals").size(), 2u);
  // Control.
  expectPass(admission(rule));
  expectPass(wiring("lane.Lane"));
  expectPass(wiring("top.Top"));
  expectPass(packageCheck());

  // The second arm tests the negated copy of the first arm's selector.
  auto positive = rawPath(rule, 0), negative = rawPath(rule, 1);
  auto taken = positive.getLhs().getDefiningOp<ac::BitsBinaryOp>();
  auto skipped = negative.getLhs().getDefiningOp<ac::BitsBinaryOp>();
  ASSERT_TRUE(taken && skipped);
  auto negation = skipped.getRhs().getDefiningOp<ac::BitsUnaryOp>();
  ASSERT_TRUE(negation);
  ASSERT_EQ(negation.getOpcode(), "not");
  ASSERT_EQ(negation.getInput(), taken.getRhs());

  // Mutation: the else arm requests the port under the then arm's selector.
  skipped->setOperand(1, taken.getRhs());
  constexpr llvm::StringLiteral conflict =
      "Memory port conflict: potentially simultaneous actual-instance proposals";
  expectRejected(wiring("lane.Lane"), conflict);
  expectRejected(wiring("top.Top"), conflict);
  expectRejected(packageCheck(), conflict);

  skipped->setOperand(1, negation.getResult());
  expectPass(wiring("lane.Lane"));
  expectPass(wiring("top.Top"));
  expectPass(packageCheck());
}

} // namespace
