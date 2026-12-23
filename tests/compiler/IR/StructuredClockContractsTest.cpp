// Restored native pins for three final-stage clock-domain contracts that lost
// their GTest coverage when the routed transaction chain was retired:
//
//   * the transaction-wide reset mask must be a well-formed inactive-reset
//     conjunction (HardwareAnalysisValidation.cpp),
//   * every resource proposal must stay under that mask
//     (HardwareQueueProposalProof.inc),
//   * a CDC endpoint transaction must keep the edge of its FIFO resource
//     (HardwareCDC.cpp).
//
// Each case lowers a small GFIR design with the production
// materializer, proves that the untouched final package passes the stage
// verifiers, then changes exactly one fact and requires the owning diagnostic
// from the same entry points.
#include "Dialect/ACIR/HardwareSampledAdmission.h"
#include "Dialect/ACIR/SourceCheckBudget.h"
#include "pycircuit/Conversion/GFIRToHWIR.h"
#include "pycircuit/Dialect/ACIR/ACIRDialect.h"
#include "pycircuit/Dialect/ACIR/ACIROps.h"
#include "pycircuit/Dialect/ACIR/HardwareCDC.h"
#include "pycircuit/Dialect/ACIR/HardwareAnalysis.h"
#include "pycircuit/Dialect/ACIR/HWIRPackageValidation.h"
#include "pycircuit/Dialect/GFIR/GFIRDialect.h"

#include "mlir/IR/Builders.h"
#include "mlir/IR/Diagnostics.h"
#include "mlir/IR/SymbolTable.h"
#include "mlir/Parser/Parser.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Support/raw_ostream.h"
#include "gtest/gtest.h"

#include <filesystem>
#include <string>

namespace {
namespace ac = acir::ac;
namespace detail = acir::ac::detail;
using namespace mlir;

// A clocked lane below a System root. The lane rule captures the clock and the
// reset, so its lowered transaction carries a common reset mask, and its single
// Memory request is a resource proposal that has to remain under that mask.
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
constexpr llvm::StringLiteral kSingleRequest = R"gfir(    gfir.rule @valid(%clock = %clock : !b, %reset = %reset : !b) -> () {
      %address = "ac.bits.constant"() <{value = #ac.math_int<0>}> : () -> !b2
      gfir.call @memory["request0"](%address) : (!b2) -> ()
      gfir.yield
    }
)gfir";

constexpr uint64_t kBudget = 1u << 22;

class StructuredClockContractsTest : public ::testing::Test {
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
  void lowerLane(StringRef ruleBody) {
    package = lower(kLaneHead.str() + ruleBody.str() + kLaneTail.str());
    ASSERT_TRUE(package) << diagnostics;
  }
  ac::ModuleOp lane() {
    return cast<ac::ModuleOp>(SymbolTable::lookupSymbolIn(*package, "lane.Lane"));
  }
  ac::RuleOp laneRule() {
    return *lane().getBody().front().getOps<ac::RuleOp>().begin();
  }
  // The entry points the pipeline uses for one final package.
  LogicalResult packageCheck() {
    return capture([&] { return ac::verifyHardwarePackage(*package); });
  }
  LogicalResult resetMask(ac::RuleOp rule) {
    return capture(
        [&] { return success(succeeded(ac::getVerifiedTransactionResetMask(rule))); });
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
  static DictionaryAttr sampledRow(Operation *rule) {
    return rule->getAttrOfType<DictionaryAttr>("ac.sampled_admission");
  }
  static void setSampledField(Operation *rule, StringRef field, Attribute value) {
    NamedAttrList metadata(sampledRow(rule));
    metadata.set(field, value);
    rule->setAttr("ac.sampled_admission", metadata.getDictionary(rule->getContext()));
  }
  // The lane transaction samples exactly one active-high reset.
  void setResetPolarity(StringRef polarity) {
    Operation *rule = laneRule();
    NamedAttrList metadata(sampledRow(rule));
    SmallVector<Attribute> resets;
    for (Attribute raw : cast<ArrayAttr>(metadata.get("resets"))) {
      NamedAttrList reset(cast<DictionaryAttr>(raw));
      reset.set("polarity", b.getStringAttr(polarity));
      resets.push_back(reset.getDictionary(&context));
    }
    metadata.set("resets", b.getArrayAttr(resets));
    rule->setAttr("ac.sampled_admission", metadata.getDictionary(&context));
  }
  static ac::YieldOp yieldOf(ac::RuleOp rule) {
    return cast<ac::YieldOp>(rule.getBody().front().back());
  }
  // The committed path of memory proposal `index`: the rule result that the
  // sampled row names in `path`.
  Value memoryProposalPath(ac::RuleOp rule, unsigned index) {
    auto proposal = cast<DictionaryAttr>(
        sampledRow(rule).getAs<ArrayAttr>("memory_proposals")[index]);
    return yieldOf(rule)->getOperand(
        cast<IntegerAttr>(proposal.get("path")).getInt());
  }
};

// The lowered lane transaction carries `reset_masked = true`. A row that
// claims an active-low reset while the mask still negates the active-high
// reset test, or a fire that is no longer `prefix AND mask`, is not a common
// transaction reset mask.
TEST_F(StructuredClockContractsTest, MalformedCommonResetMaskIsRejected) {
  lowerLane(kSingleRequest);
  auto rule = laneRule();
  auto row = sampledRow(rule);
  ASSERT_NE(row.get("reset_masked"), nullptr);
  ASSERT_EQ(row.getAs<ArrayAttr>("resets").size(), 1u);
  auto polarity = cast<DictionaryAttr>(row.getAs<ArrayAttr>("resets")[0])
                      .getAs<StringAttr>("polarity");
  auto gate = yieldOf(rule)
                  ->getOperand(row.getAs<IntegerAttr>("fire_result").getInt())
                  .getDefiningOp<ac::BitsBinaryOp>();
  ASSERT_TRUE(gate);
  auto opcode = gate->getAttr("opcode");
  // Control: the mask the materializer built satisfies every stage verifier.
  expectPass(resetMask(rule));
  expectPass(admission(rule));
  expectPass(packageCheck());

  // Mutation 1: the declared reset polarity disagrees with the mask leaves.
  setResetPolarity("low");
  expectRejected(resetMask(rule), "invalid common transaction reset mask");
  expectRejected(admission(rule), "invalid common transaction reset mask");
  expectRejected(packageCheck(), "invalid common transaction reset mask");
  setResetPolarity(polarity.getValue());
  expectPass(resetMask(rule));
  expectPass(admission(rule));
  expectPass(packageCheck());

  // Mutation 2: the fire no longer ends in the inactive-reset conjunction.
  gate->setAttr("opcode", b.getStringAttr("or"));
  expectRejected(resetMask(rule), "invalid common transaction reset mask");
  expectRejected(admission(rule), "invalid common transaction reset mask");
  expectRejected(packageCheck(), "invalid common transaction reset mask");
  gate->setAttr("opcode", opcode);
  expectPass(resetMask(rule));
  expectPass(admission(rule));
  expectPass(packageCheck());
}

// The materializer commits each proposal as `enable AND raw path AND mask`.
// A proposal whose committed path is no longer gated by the mask escapes the
// transaction-wide reset and must be refused by the admission proof.
TEST_F(StructuredClockContractsTest,
       ResourceProposalMustRemainUnderTheResetMask) {
  lowerLane(kSingleRequest);
  auto rule = laneRule();
  ASSERT_EQ(sampledRow(rule).getAs<ArrayAttr>("memory_proposals").size(), 1u);
  auto gate =
      cast<ac::BitsBinaryOp>(memoryProposalPath(rule, 0).getDefiningOp());
  auto opcode = gate->getAttr("opcode");
  ASSERT_EQ(cast<StringAttr>(opcode).getValue(), "and");
  // Control.
  expectPass(resetMask(rule));
  expectPass(admission(rule));
  expectPass(packageCheck());

  // Mutation: `enable OR mask` no longer proves that reset blocks the proposal.
  gate->setAttr("opcode", b.getStringAttr("or"));
  expectRejected(admission(rule),
                 "resource proposal omits transaction reset mask");
  expectRejected(packageCheck(),
                 "resource proposal omits transaction reset mask");
  // The mask itself stays well-formed: the rejection belongs to the proposal.
  expectPass(resetMask(rule));

  gate->setAttr("opcode", opcode);
  expectPass(admission(rule));
  expectPass(packageCheck());
}

// The async FIFO fixture lowered through the same materializer the kept
// ACIRCDCComponentProof uses: both endpoint transactions feed the refinement
// witness and keep its write/read edge.
TEST_F(StructuredClockContractsTest,
       CdcEndpointTransactionEdgeMustMatchItsResource) {
  auto path = std::filesystem::path(PYCIRCUIT_TEST_REPO_ROOT) /
              "tests/system/fixtures/state_reset/async_fifo_structured.mlir";
  package = capture([&]() -> OwningOpRef<mlir::ModuleOp> {
    auto source = parseSourceFile<mlir::ModuleOp>(path.string(), &context);
    if (!source)
      return {};
    auto candidate = acir::detail::materializeStructuredHardware(*source);
    if (failed(candidate))
      return {};
    return std::move(*candidate);
  });
  ASSERT_TRUE(package) << diagnostics;

  ac::CDCRefinementOp witness;
  package->walk([&](ac::CDCRefinementOp found) {
    if (found.getLogicalKind() == "async_fifo")
      witness = found;
  });
  ASSERT_TRUE(witness);
  auto component = [&] {
    return capture([&] { return ac::verifyHardwareCDCComponent(witness); });
  };
  auto intents = [&] {
    ac::HardwareAnalysis analysis(*package);
    ac::HardwareBindings bindings;
    bindings.owner = witness->getParentOp();
    return capture(
        [&] { return ac::verifyCDCRefinementIntents(analysis, witness, bindings); });
  };
  // Control: the witness, its intents and the whole package verify.
  expectPass(component());
  expectPass(intents());
  expectPass(packageCheck());

  // The intent operands follow the payload: push, then pop.
  const unsigned intentOperands[] = {
      ac::getCDCRefinementPayloadOperand(witness) + 1,
      ac::getCDCRefinementPayloadOperand(witness) + 2};
  constexpr llvm::StringLiteral resourceEdges[] = {"write_edge", "read_edge"};
  for (auto [operand, resourceEdge] : llvm::zip_equal(intentOperands, resourceEdges)) {
    SCOPED_TRACE(resourceEdge.str());
    auto rule = witness->getOperand(operand).getDefiningOp<ac::RuleOp>();
    ASSERT_TRUE(rule) << "an endpoint intent must be a transaction fire";
    auto row = sampledRow(rule);
    auto edge = row.get("edge");
    // The untouched transaction names the edge of its actual resource.
    ASSERT_EQ(row.getAs<StringAttr>("edge"),
              witness->getAttrOfType<StringAttr>(resourceEdge));
    // Mutation: the transaction claims the opposite edge.
    setSampledField(rule, "edge", b.getStringAttr("negedge"));
    expectRejected(component(), "CDC endpoint transaction clock/edge differs");
    expectRejected(intents(), "CDC endpoint transaction clock/edge differs");
    expectRejected(packageCheck(), "CDC endpoint transaction clock/edge differs");
    setSampledField(rule, "edge", edge);
  }
  expectPass(component());
  expectPass(intents());
  expectPass(packageCheck());
}

} // namespace
