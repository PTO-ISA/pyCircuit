#include "Compiler/PythonImportRecords.h"
#include "Compiler/SourceMemoryBindings.h"
#include "Compiler/SourceRuleWrites.h"
#include "Compiler/StructuredSource.h"
#include "pycircuit/Dialect/ACIR/ACIRDialect.h"
#include "pycircuit/Dialect/ACIR/ACIROps.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/Diagnostics.h"
#include "mlir/IR/OperationSupport.h"
#include "mlir/Parser/Parser.h"
#include "mlir/Pass/PassManager.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/Program.h"
#include "llvm/Support/raw_ostream.h"
#include "gtest/gtest.h"

#include <array>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {
using namespace mlir;
namespace compiler = acir::compiler;
namespace source = acir::compiler::detail;

constexpr llvm::StringLiteral memorySource = R"py(import pycircuit as ac
@ac.struct
class Read:
    value: ac.u13
@ac.module
def Memory(ren: ac.u1, raddr: ac.u2, wvalid: ac.u1,
           waddr: ac.u2, wdata: ac.u13, wstrb: ac.u2) -> Read:
    value = ac.sync_mem[ac.u13](ren, raddr, wvalid, waddr, wdata, wstrb, depth=3)
    return Read(value=value)
)py";
constexpr llvm::StringLiteral consumerSource = R"py(import pycircuit as ac
from memory_cache.provider import Payload
@ac.module
def Memory(ren: ac.u1, raddr: ac.u2, wvalid: ac.u1,
           waddr: ac.u2, wdata: Payload, wstrb: ac.u2) -> Payload:
    value = ac.sync_mem[Payload](ren, raddr, wvalid, waddr, wdata, wstrb, depth=3)
    return value
)py";

// Distinct declarations keep writer fixtures explicit. Repeated calls to one
// declaration are also distinct registrations under the current source contract.
std::string writerRules(unsigned count) {
  std::string text;
  for (unsigned i = 0; i != count; ++i) {
    text += "@ac.rule\ndef put" + std::to_string(i) +
            "(value, data, enable):\n    if enable:\n        value = data\n";
  }
  return text;
}

class SourceBindingPlanTest : public ::testing::Test {
protected:
  MLIRContext context;
  llvm::SmallString<256> directory;
  std::string diagnostics;
  std::unique_ptr<ScopedDiagnosticHandler> handler;

  void SetUp() override {
    context.loadDialect<acir::ac::ACIRDialect>();
    ASSERT_FALSE(llvm::sys::fs::createUniqueDirectory("source-binding-plan", directory));
    handler = std::make_unique<ScopedDiagnosticHandler>(&context, [&](Diagnostic &d) {
      llvm::raw_string_ostream out(diagnostics);
      d.print(out);
      return success();
    });
  }
  void TearDown() override {
    if (!directory.empty())
      llvm::sys::fs::remove_directories(directory);
  }
  std::string child(StringRef name) const {
    llvm::SmallString<256> path(directory);
    llvm::sys::path::append(path, name);
    return path.str().str();
  }
  DictionaryAttr owner(StringRef path = "memory.py", StringRef package = "memory_cache") {
    Builder b(&context);
    return b.getDictionaryAttr({b.getNamedAttr("package", b.getStringAttr(package)),
                                b.getNamedAttr("path", b.getStringAttr(path))});
  }
  auto error() { return [&] { return emitError(UnknownLoc::get(&context)); }; }

  acir::ac::SourceRuleOp findRule(ModuleOp unit, StringRef name) {
    acir::ac::SourceRuleOp found;
    unit.walk([&](acir::ac::SourceRuleOp rule) {
      if (rule.getSymName() == name) {
        EXPECT_FALSE(found);
        found = rule;
      }
    });
    return found;
  }

  // Reuse the production capture APIs and the established ExecuteAndWait idiom
  // from EnumSourceUnitAuthorityTest. No handwritten AST or extra test runner.
  OwningOpRef<ModuleOp> capture(StringRef filename, StringRef text) {
    const auto path = child(filename), transport = path + ".capture.mlir";
    std::error_code ec;
    {
      llvm::raw_fd_ostream out(path, ec);
      EXPECT_FALSE(ec);
      if (ec)
        return {};
      out << text;
    }
    static constexpr llvm::StringLiteral script = R"py(
import sys
from pathlib import Path
repo, source, root, output = map(Path, sys.argv[1:])
sys.path.insert(0, str(repo / "python"))
from pycircuit._source_capture import _capture_source_file
from pycircuit._source_transport import _emit_source_transport
output.write_text(_emit_source_transport(_capture_source_file(source, source_root=root)), encoding="utf-8")
)py";
    std::vector<std::string> owned{PYCIRCUIT_TEST_PYTHON, "-c", script.str(),
        PYCIRCUIT_TEST_REPO_ROOT, path, directory.str().str(), transport};
    SmallVector<StringRef> args;
    for (const auto &value : owned)
      args.push_back(value);
    const auto log = path + ".capture.log";
    const std::array<std::optional<StringRef>, 3> redirects{std::nullopt, log, log};
    int status = llvm::sys::ExecuteAndWait(PYCIRCUIT_TEST_PYTHON, args, std::nullopt, redirects);
    auto output = llvm::MemoryBuffer::getFile(log);
    EXPECT_EQ(status, 0) << (output ? output.get()->getBuffer().str() : log);
    if (status)
      return {};
    return parseSourceFile<ModuleOp>(transport, &context);
  }

  FailureOr<compiler::SourceUnitArtifacts> provider(unsigned width) {
    auto captured = capture("provider.py", "import pycircuit as ac\n@ac.struct\n"
        "class Payload:\n    value: ac.bits[" + std::to_string(width) + "]\n");
    if (!captured)
      return failure();
    auto headers = compiler::SourceHeaderRegistry::create(&context, {}, error());
    if (failed(headers))
      return failure();
    return compiler::compileStructuredPythonSourceUnit(*captured, owner("provider.py"), *headers, error());
  }
};

TEST_F(SourceBindingPlanTest, PipelineRequiresTheSamePreparedPlan) {
  for (unsigned mode = 0; mode < 3; ++mode) {
    auto captured = capture("memory.py", memorySource);
    ASSERT_TRUE(captured);
    auto headers = compiler::SourceHeaderRegistry::create(&context, {}, error());
    ASSERT_TRUE(succeeded(headers));
    diagnostics.clear();
    PassManager pipeline(&context);
    pipeline.addPass(source::createAnalyzeRuleWritesPass());
    if (mode != 1) {
      pipeline.addPass(source::createInferSourceBindingsPass(owner(), *headers));
      if (mode == 0)
        pipeline.addPass(source::createInferSourceBindingsPass(owner(), *headers));
    }
    pipeline.addPass(source::createLowerPythonSourcePass(
        owner("memory.py", mode == 2 ? "different_owner" : "memory_cache"), *headers));
    EXPECT_EQ(succeeded(pipeline.run(*captured)), mode == 0) << diagnostics;
    if (mode != 0)
      EXPECT_NE(diagnostics.find("binding"), std::string::npos) << diagnostics;
  }
}

TEST_F(SourceBindingPlanTest,
       OrderedDataBindingLeavesOnlyTheExactLaterRegistrationAndOwnerWrite) {
  auto captured = capture("ordered.py", R"py(import pycircuit as ac
@ac.struct
class Packet:
    value: ac.u8
@ac.module
def Top(seed: ac.u8) -> Packet:
    count: ac.u8 = 0
    packet = Packet(value=seed)
    saved = packet
    field = packet.value
    @ac.rule
    def check(value=count):
        value = value + field
    return saved
)py");
  ASSERT_TRUE(captured);
  auto tree = source::readSingleCapture(*captured, error());
  ASSERT_TRUE(succeeded(tree));
  auto module = tree->module.item("body", 2);
  ASSERT_EQ(module.string("name"), "Top");
  auto data = module.item("body", 1).child("value");
  auto declaration = module.item("body", 4);
  auto registration = declaration;
  ASSERT_EQ(declaration.string("name"), "check");
  source::SourceRuleWritesAnalysis writes(captured->getOperation());
  ASSERT_TRUE(writes.isPlanValid()) << diagnostics;
  auto ordinary = writes.lookup(module, data, [](uint64_t) { return true; });
  ASSERT_TRUE(succeeded(ordinary));
  EXPECT_EQ(*ordinary, nullptr);
  auto located =
      writes.lookup(module, registration, [](uint64_t) { return true; });
  ASSERT_TRUE(succeeded(located));
  auto *plan = *located;
  ASSERT_NE(plan, nullptr);
  EXPECT_EQ(plan->module.value, module.value);
  EXPECT_EQ(plan->occurrence.value, registration.value);
  EXPECT_EQ(plan->rule.value, declaration.value);
  ASSERT_EQ(plan->writes.size(), 1u);
  EXPECT_EQ(plan->writes[0].formal, "value");
  EXPECT_EQ(plan->writes[0].owner.value, module.item("body", 0).value);
  ASSERT_EQ(plan->writes[0].paths.size(), 1u);
  EXPECT_TRUE(plan->writes[0].paths[0].selectors.empty());
  EXPECT_TRUE(writes.pendingPairs().empty());
}

TEST_F(SourceBindingPlanTest,
       RulePlanLookupBudgetRefusalIsNotAMissingRegistration) {
  auto captured = capture("ordered_lookup.py", R"py(import pycircuit as ac
@ac.struct
class Packet:
    value: ac.u8
@ac.module
def Top(seed: ac.u8) -> Packet:
    packet = Packet(value=seed)
    saved = packet
    @ac.rule
    def check():
        pass
    return saved
)py");
  ASSERT_TRUE(captured);
  auto tree = source::readSingleCapture(*captured, error());
  ASSERT_TRUE(succeeded(tree));
  auto module = tree->module.item("body", 2);
  auto data = module.item("body", 0).child("value");
  auto registration = module.item("body", 2);
  source::SourceRuleWritesAnalysis writes(captured->getOperation());
  ASSERT_TRUE(writes.isPlanValid()) << diagnostics;
  for (auto use : {data, registration}) {
    uint64_t required = 0;
    auto result = writes.lookup(module, use, [&](uint64_t units) {
      required += units;
      return true;
    });
    ASSERT_TRUE(succeeded(result));
    EXPECT_EQ(*result == nullptr, use.value == data.value);
    ASSERT_GT(required, 0u);
    for (uint64_t limit : {uint64_t(0), required / 2, required - 1}) {
      uint64_t spent = 0;
      auto rejected = writes.lookup(module, use, [&](uint64_t units) {
        if (units > limit - spent)
          return false;
        spent += units;
        return true;
      });
      EXPECT_TRUE(failed(rejected))
          << "exhaustion must not become a successful null plan";
      EXPECT_LE(spent, limit);
    }
  }
  auto retry =
      writes.lookup(module, registration, [](uint64_t) { return true; });
  ASSERT_TRUE(succeeded(retry));
  ASSERT_NE(*retry, nullptr);
  EXPECT_EQ((*retry)->rule.value, module.item("body", 2).value);
}

TEST_F(SourceBindingPlanTest,
       GlobalTemplateRegistrationsRemainDistinctAfterEarlierData) {
  for (StringRef calls :
       {StringRef(""), StringRef("    put(count)\n    put(count)\n")}) {
    auto captured =
        capture("ordered_counts.py", std::string(R"py(import pycircuit as ac
@ac.struct
class Packet:
    value: ac.u8
@ac.rule
def put(value):
    value = value + 1
@ac.module
def Top(seed: ac.u8) -> Packet:
    count: ac.u8 = 0
    packet = Packet(value=seed)
)py") + calls.str() + "    return Packet(value=count)\n");
    ASSERT_TRUE(captured);
    diagnostics.clear();
    source::SourceRuleWritesAnalysis writes(captured->getOperation());
    ASSERT_TRUE(writes.isPlanValid()) << diagnostics;
    EXPECT_EQ(writes.pendingPairs().size(), calls.empty() ? 0u : 1u);
    if (!calls.empty()) {
      const auto &pair = writes.pendingPairs().front();
      EXPECT_NE(pair.firstCall.value.get("span"), pair.secondCall.value.get("span"));
    }
  }
}

TEST_F(SourceBindingPlanTest,
       ExactRuleRegistrationCannotBeRedirectedToAnotherDeclaration) {
  OwningOpRef<ModuleOp> baseline;
  for (bool forged : {false, true}) {
    auto captured = capture("ordered_plan.py", R"py(import pycircuit as ac
@ac.struct
class Packet:
    value: ac.u8
@ac.module
def Top(seed: ac.u8) -> Packet:
    count: ac.u8 = 0
    other_count: ac.u8 = 0
    packet = Packet(value=seed)
    saved = packet
    @ac.rule
    def check(value=count):
        value = value + saved.value
    @ac.rule
    def other(value=other_count):
        value = value + 1
    return Packet(value=count)
)py");
    ASSERT_TRUE(captured);
    auto tree = source::readSingleCapture(*captured, error());
    ASSERT_TRUE(succeeded(tree));
    auto module = tree->module.item("body", 2);
    auto registration = module.item("body", 4);
    source::SourceRuleWritesAnalysis writes(captured->getOperation());
    ASSERT_TRUE(writes.isPlanValid()) << diagnostics;
    auto located =
        writes.lookup(module, registration, [](uint64_t) { return true; });
    ASSERT_TRUE(succeeded(located));
    auto *plan = *located;
    ASSERT_NE(plan, nullptr);
    EXPECT_EQ(plan->rule.value, module.item("body", 4).value);
    if (forged)
      const_cast<source::SourceRuleCallPlan *>(plan)->rule =
          module.item("body", 5);
    auto headers =
        compiler::SourceHeaderRegistry::create(&context, {}, error());
    ASSERT_TRUE(succeeded(headers));
    source::SourceMemoryBindingsAnalysis bindings(captured->getOperation());
    auto sourceOwner = owner("ordered_plan.py");
    diagnostics.clear();
    ASSERT_TRUE(succeeded(bindings.initialize(sourceOwner, *headers, writes)))
        << diagnostics;
    auto lowered = bindings.lower(sourceOwner, *headers);
    ASSERT_TRUE(succeeded(lowered)) << diagnostics;
    if (!forged) {
      auto check = findRule(**lowered, "check");
      auto other = findRule(**lowered, "other");
      ASSERT_TRUE(check && other);
      ASSERT_FALSE(check.getCaptures().empty());
      ASSERT_FALSE(other.getCaptures().empty());
      auto checkOwner =
          check.getCaptures().front().getDefiningOp<acir::ac::SourceStateOp>();
      auto otherOwner =
          other.getCaptures().front().getDefiningOp<acir::ac::SourceStateOp>();
      ASSERT_TRUE(checkOwner && otherOwner);
      EXPECT_EQ(checkOwner.getSymName(), "count");
      EXPECT_EQ(otherOwner.getSymName(), "other_count");
      baseline = std::move(*lowered);
    } else {
      EXPECT_TRUE(OperationEquivalence::isEquivalentTo(
          baseline->getOperation(), (*lowered)->getOperation(),
          OperationEquivalence::IgnoreLocations));
    }
  }
}

TEST_F(SourceBindingPlanTest,
       AutonomousPlanUsesRealDeclarationAndExactDefaultExpressionSites) {
  auto captured = capture("automatic_plan.py", R"py(import pycircuit as ac
@ac.module
def Top(delta: ac.u8) -> tuple[ac.u8, ac.u8]:
    count: ac.u8 = 5
    saved = count
    @ac.rule
    def update(target=count, amount=delta) -> ac.u8:
        target = target + amount
        return target
    @ac.rule
    def snapshot(value=saved) -> ac.u8:
        value = value + 2
        return value
    return update, snapshot
)py");
  ASSERT_TRUE(captured);
  auto tree = source::readSingleCapture(*captured, error());
  ASSERT_TRUE(succeeded(tree));
  auto module = tree->module.item("body", 1);
  auto declaration = module.item("body", 2);
  auto snapshot = module.item("body", 3);
  ASSERT_EQ(declaration.kind(), "FunctionDef");
  source::SourceRuleWritesAnalysis writes(captured->getOperation());
  ASSERT_TRUE(writes.isPlanValid()) << diagnostics;
  auto located = writes.lookup(module, declaration, [](uint64_t) { return true; });
  ASSERT_TRUE(succeeded(located));
  ASSERT_NE(*located, nullptr);
  const auto &plan = **located;
  EXPECT_EQ(plan.kind, source::SourceRuleCallPlan::Kind::LocalDeclaration);
  EXPECT_EQ(plan.module.value, module.value);
  EXPECT_EQ(plan.occurrence.value, declaration.value);
  EXPECT_EQ(plan.rule.value, declaration.value);
  EXPECT_EQ(plan.statement.value, declaration.value);
  ASSERT_EQ(plan.bindings.size(), 2u);
  for (unsigned ordinal = 0; ordinal != 2; ++ordinal) {
    EXPECT_EQ(plan.bindings[ordinal].ordinal, ordinal);
    EXPECT_EQ(plan.bindings[ordinal].expression.value,
              declaration.child("args").item("defaults", ordinal).value);
    EXPECT_EQ(plan.bindings[ordinal].expression.kind(), "Name");
  }
  ASSERT_EQ(plan.writes.size(), 1u);
  EXPECT_EQ(plan.writes[0].formal, "target");
  EXPECT_EQ(plan.writes[0].owner.value, module.item("body", 0).value);
  auto saved = writes.lookup(module, snapshot, [](uint64_t) { return true; });
  ASSERT_TRUE(succeeded(saved));
  ASSERT_NE(*saved, nullptr);
  ASSERT_EQ((*saved)->bindings.size(), 1u);
  EXPECT_EQ((*saved)->bindings[0].expression.value,
            snapshot.child("args").item("defaults", 0).value);
  EXPECT_TRUE((*saved)->writes.empty());
  EXPECT_TRUE(writes.pendingPairs().empty());
}

TEST_F(SourceBindingPlanTest,
       AutonomousPreparedPlanCannotSubstituteDeclarationOrDefaultBinding) {
  OwningOpRef<ModuleOp> baseline;
  for (unsigned mutation = 0; mutation != 5; ++mutation) {
    SCOPED_TRACE(mutation);
    auto captured = capture("automatic_plan_mutation.py", R"py(import pycircuit as ac
@ac.module
def Top(delta: ac.u8) -> ac.u8:
    count: ac.u8 = 5
    other: ac.u8 = 11
    @ac.rule
    def update(target=count, amount=delta) -> ac.u8:
        target = target + amount
        return target
    @ac.rule
    def inspect(value=other) -> None:
        ac.log("info", "other", value)
    return update
)py");
    ASSERT_TRUE(captured);
    auto tree = source::readSingleCapture(*captured, error());
    ASSERT_TRUE(succeeded(tree));
    auto module = tree->module.item("body", 1);
    auto declaration = module.item("body", 2);
    auto other = module.item("body", 3);
    source::SourceRuleWritesAnalysis writes(captured->getOperation());
    ASSERT_TRUE(writes.isPlanValid()) << diagnostics;
    auto located = writes.lookup(module, declaration, [](uint64_t) { return true; });
    ASSERT_TRUE(succeeded(located));
    ASSERT_NE(*located, nullptr);
    auto *plan = const_cast<source::SourceRuleCallPlan *>(*located);
    ASSERT_EQ(plan->bindings.size(), 2u);
    if (mutation == 1)
      plan->rule = other;
    if (mutation == 2)
      plan->occurrence = other;
    if (mutation == 3)
      plan->bindings[0].expression = other.child("args").item("defaults", 0);
    if (mutation == 4)
      plan->bindings[0].ordinal = 1;
    auto headers = compiler::SourceHeaderRegistry::create(&context, {}, error());
    ASSERT_TRUE(succeeded(headers));
    source::SourceMemoryBindingsAnalysis bindings(captured->getOperation());
    auto sourceOwner = owner("automatic_plan_mutation.py");
    diagnostics.clear();
    ASSERT_TRUE(succeeded(bindings.initialize(sourceOwner, *headers, writes)))
        << diagnostics;
    auto lowered = bindings.lower(sourceOwner, *headers);
    ASSERT_TRUE(succeeded(lowered)) << diagnostics;
    if (mutation == 0) {
      auto rule = findRule(**lowered, "update");
      ASSERT_TRUE(rule);
      ASSERT_GE(rule.getCaptures().size(), 2u);
      auto state = rule.getCaptures()[0].getDefiningOp<acir::ac::SourceStateOp>();
      ASSERT_TRUE(state);
      EXPECT_EQ(state.getSymName(), "count");
      auto delta = dyn_cast<BlockArgument>(rule.getCaptures()[1]);
      ASSERT_TRUE(delta);
      EXPECT_EQ(delta.getOwner()->getParentOp(), rule->getParentOp());
      EXPECT_EQ(delta.getArgNumber(), 0u);
      auto stores = rule.getBody().front().getOps<acir::ac::SourceStoreOp>();
      ASSERT_FALSE(stores.empty());
      EXPECT_EQ((*stores.begin()).getState(),
                rule.getBody().front().getArgument(0));
      baseline = std::move(*lowered);
    } else {
      // Source ACIR takes autonomous declarations and defaults from the captured AST.
      // An edit to the separate write analysis must not affect any emitted IR.
      EXPECT_TRUE(OperationEquivalence::isEquivalentTo(
          baseline->getOperation(), (*lowered)->getOperation(),
          OperationEquivalence::IgnoreLocations));
    }
  }
}

TEST_F(SourceBindingPlanTest, SourceOwnerPathMustMatchCapture) {
  auto captured = capture("memory.py", memorySource);
  ASSERT_TRUE(captured);
  auto headers = compiler::SourceHeaderRegistry::create(&context, {}, error());
  ASSERT_TRUE(succeeded(headers));
  source::SourceRuleWritesAnalysis writes(captured->getOperation());
  source::SourceMemoryBindingsAnalysis analysis(captured->getOperation());
  EXPECT_TRUE(failed(analysis.initialize(owner("other.py"), *headers, writes)));
  EXPECT_NE(diagnostics.find("captured source path"), std::string::npos) << diagnostics;
}

TEST_F(SourceBindingPlanTest, ChangedCaptureAndRepeatedConsumptionReject) {
  for (bool changeCapture : {false, true}) {
    auto captured = capture("memory.py", memorySource);
    ASSERT_TRUE(captured);
    auto headers = compiler::SourceHeaderRegistry::create(&context, {}, error());
    ASSERT_TRUE(succeeded(headers));
    source::SourceRuleWritesAnalysis writes(captured->getOperation());
    source::SourceMemoryBindingsAnalysis analysis(captured->getOperation());
    ASSERT_TRUE(succeeded(analysis.initialize(owner(), *headers, writes))) << diagnostics;

    EXPECT_TRUE(captured->getBody()->empty());
    if (changeCapture) {
      Builder b(&context);
      (*captured)->setAttr("ac.python_capture", b.getArrayAttr({}));
      EXPECT_TRUE(failed(analysis.initialize(owner(), *headers, writes)));
      EXPECT_TRUE(failed(analysis.lower(owner(), *headers)));
    } else {
      auto lowered = analysis.lower(owner(), *headers);
      ASSERT_TRUE(succeeded(lowered)) << diagnostics;
      EXPECT_TRUE(failed(analysis.lower(owner(), *headers)));
    }
  }
}

TEST_F(SourceBindingPlanTest, HeaderStorageOutlivesOriginalRegistryAndProvider) {
  auto captured = capture("memory.py", consumerSource);
  ASSERT_TRUE(captured);
  source::SourceRuleWritesAnalysis writes(captured->getOperation());
  source::SourceMemoryBindingsAnalysis analysis(captured->getOperation());
  std::string serialized;
  {
    auto original = provider(13);
    ASSERT_TRUE(succeeded(original)) << diagnostics;
    auto headers = compiler::SourceHeaderRegistry::create(&context, {*original->interface}, error());
    ASSERT_TRUE(succeeded(headers)) << diagnostics;
    ASSERT_TRUE(succeeded(analysis.initialize(owner(), *headers, writes))) << diagnostics;
    llvm::raw_string_ostream out(serialized);
    original->interface->print(out);
  }
  // Original operations and registry are destroyed; only the analysis's owned
  // declarations remain. An equivalent fresh registry is accepted by content.
  auto reloaded = parseSourceString<ModuleOp>(serialized, &context);
  ASSERT_TRUE(reloaded);
  (*reloaded)->setLoc(FileLineColLoc::get(&context, "relocated-interface.ac", 9, 3));
  auto replacement = compiler::SourceHeaderRegistry::create(&context, {*reloaded}, error());
  ASSERT_TRUE(succeeded(replacement)) << diagnostics;
  ASSERT_TRUE(succeeded(analysis.initialize(owner(), *replacement, writes))) << diagnostics;

  auto lowered = analysis.lower(owner(), *replacement);
  EXPECT_TRUE(succeeded(lowered)) << diagnostics;
}

TEST_F(SourceBindingPlanTest, ChangedValidHeaderContentRejectsAtBothBoundaries) {
  auto narrow = provider(8), original = provider(13);
  ASSERT_TRUE(succeeded(narrow) && succeeded(original)) << diagnostics;
  auto first = compiler::SourceHeaderRegistry::create(&context, {*original->interface}, error());
  auto changed = compiler::SourceHeaderRegistry::create(&context, {*narrow->interface}, error());
  ASSERT_TRUE(succeeded(first) && succeeded(changed)) << diagnostics;
  auto captured = capture("memory.py", consumerSource);
  ASSERT_TRUE(captured);
  source::SourceRuleWritesAnalysis writes(captured->getOperation());
  source::SourceMemoryBindingsAnalysis analysis(captured->getOperation());
  ASSERT_TRUE(succeeded(analysis.initialize(owner(), *first, writes))) << diagnostics;
  EXPECT_TRUE(failed(analysis.initialize(owner(), *changed, writes)));
  EXPECT_NE(diagnostics.find("input identity changed"), std::string::npos) << diagnostics;
  diagnostics.clear();
  EXPECT_TRUE(failed(analysis.lower(owner(), *changed)));
  EXPECT_NE(diagnostics.find("unchanged binding plan"), std::string::npos) << diagnostics;
}

TEST_F(SourceBindingPlanTest, InferenceStopsBeforeRuntimeBodyLowering) {
  std::string text = memorySource.str();
  const auto position = text.find("    return Read");
  ASSERT_NE(position, std::string::npos);
  text.insert(position, "    unused = unsupported_runtime_expression(value)\n");
  auto captured = capture("memory.py", text);
  ASSERT_TRUE(captured);
  auto headers = compiler::SourceHeaderRegistry::create(&context, {}, error());
  ASSERT_TRUE(succeeded(headers));
  source::SourceRuleWritesAnalysis writes(captured->getOperation());
  source::SourceMemoryBindingsAnalysis analysis(captured->getOperation());
  ASSERT_TRUE(succeeded(analysis.initialize(owner(), *headers, writes))) << diagnostics;

  EXPECT_TRUE(captured->getBody()->empty());
  EXPECT_TRUE(failed(analysis.lower(owner(), *headers)));
}

TEST_F(SourceBindingPlanTest, PendingEndpointsSurviveGrowingRegistrationStorage) {
  // Multiple owners and calls grow both storage vectors. Each pair must keep
  // the exact owner/call occurrences rather than borrow invalidated pointers.
  std::string text = "import pycircuit as ac\n@ac.struct\nclass Out:\n    value: ac.u8\n"
      + writerRules(80) +
      "@ac.module\ndef Top(p: ac.u1, data: ac.u8) -> Out:\n";
  for (unsigned i = 0; i < 40; ++i)
    text += "    v" + std::to_string(i) + ": ac.u8 = 0\n";
  for (unsigned i = 0; i < 40; ++i)
    text += "    put" + std::to_string(i) + "(v" + std::to_string(i) + ", data, p)\n";
  for (unsigned i = 0; i < 40; ++i)
    text += "    put" + std::to_string(i + 40) + "(v" + std::to_string(i) + ", data, ~p)\n";
  text += "    return Out(value=v39)\n";
  auto captured = capture("growing.py", text);
  ASSERT_TRUE(captured);
  source::SourceRuleWritesAnalysis writes(captured->getOperation());
  ASSERT_TRUE(writes.isPlanValid()) << diagnostics;
  ASSERT_EQ(writes.pendingPairs().size(), 40u);
  for (unsigned i = 0; i < 40; ++i) {
    const auto &pair = writes.pendingPairs()[i];
    EXPECT_EQ(pair.owner.child("target").get("id"),
              StringAttr::get(&context, "v" + std::to_string(i)));
    EXPECT_NE(pair.firstCall.value.get("span"), pair.secondCall.value.get("span"));
  }
}

} // namespace
