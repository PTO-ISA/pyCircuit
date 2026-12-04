// Historical fixtures whose remaining checks still require a current-path oracle.
// Shared binding and Rule budgets moved to SourceBindingPlanTest.cpp and
// tests/system/test_rule_writes_budget.py.
#include "Compiler/PythonImportRecords.h"
#include "Compiler/SourceLink.h"
#include "Compiler/SourceMemoryBindings.h"
#include "Compiler/SourceRuleWrites.h"
#include "Compiler/SourceUnit.h"
#include "pycircuit/Dialect/ACIR/ACIRDialect.h"
#include "pycircuit/Dialect/GFIR/GFIRDialect.h"
#include "pycircuit/Dialect/ACIR/HardwareAnalysis.h"
#include "pycircuit/Dialect/ACIR/SourceUnitValidation.h"
#include "pycircuit/Transforms/SourceControlFlow.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/OperationSupport.h"
#include "mlir/IR/Verifier.h"
#include "mlir/IR/Diagnostics.h"
#include "mlir/Parser/Parser.h"
#include "mlir/Pass/PassManager.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/Program.h"
#include "llvm/Support/raw_ostream.h"
#include "gtest/gtest.h"

#include <algorithm>
#include <array>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace {
using namespace mlir;
namespace compiler = acir::compiler;
namespace source = acir::compiler::detail;
namespace ac = acir::ac;

// Distinct declarations keep writer fixtures explicit. Repeated calls to one
// declaration are also distinct registrations under the current source contract.
std::string writerRules(unsigned count, bool conditional = true) {
  std::string text;
  for (unsigned i = 0; i != count; ++i) {
    text += "@ac.rule\ndef put" + std::to_string(i) +
            (conditional ? "(value, data, enable):\n    if enable:\n        value = data\n"
                         : "(value, data):\n    value = data\n");
  }
  return text;
}

class SourceMemoryBindingsTest : public ::testing::Test {
protected:
  MLIRContext context;
  llvm::SmallString<256> directory;
  std::string diagnostics;
  std::vector<Location> noteLocations;
  std::unique_ptr<ScopedDiagnosticHandler> handler;

  void SetUp() override {
    context.loadDialect<acir::ac::ACIRDialect>();
    context.loadDialect<acir::gfir::GFIRDialect>();
    ASSERT_FALSE(llvm::sys::fs::createUniqueDirectory("source-memory-bindings", directory));
    handler = std::make_unique<ScopedDiagnosticHandler>(&context, [&](Diagnostic &d) {
      llvm::raw_string_ostream out(diagnostics);
      d.print(out);
      for (const auto &note : d.getNotes())
        noteLocations.push_back(note.getLocation());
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

};

TEST_F(SourceMemoryBindingsTest, PendingGrantPlanIsNotProofAndRemainsImmutable) {
  for (bool complementary : {false, true}) {
    std::string text = "import pycircuit as ac\n@ac.struct\nclass Out:\n    value: ac.u8\n"
        + writerRules(2) +
        "@ac.module\ndef Top(p: ac.u1, q: ac.u1, data: ac.u8) -> Out:\n"
        "    value: ac.u8 = 7\n    put0(value, data, p)\n    put1(value, data, " +
        std::string(complementary ? "~p" : "q") + ")\n    return Out(value=value)\n";
    auto captured = capture("pending.py", text);
    ASSERT_TRUE(captured);
    source::SourceRuleWritesAnalysis writes(captured->getOperation());
    ASSERT_TRUE(writes.isPlanValid()) << diagnostics;
    ASSERT_EQ(writes.pendingPairs().size(), 1u);
    const auto pair = writes.pendingPairs()[0];
    EXPECT_NE(pair.firstCall.value.get("span"), pair.secondCall.value.get("span"));
    EXPECT_NE(pair.firstAssignment.value.get("span"), Attribute{});
    EXPECT_NE(pair.secondAssignment.value.get("span"), Attribute{});
    EXPECT_NE(pair.firstCall.child("func").get("id"),
              pair.secondCall.child("func").get("id"));
    const auto spent = writes.spentWork();
    const auto captureAttr = (*captured)->getAttr("ac.python_capture");
    auto headers = compiler::SourceHeaderRegistry::create(&context, {}, error());
    ASSERT_TRUE(succeeded(headers));
    source::SourceMemoryBindingsAnalysis bindings(captured->getOperation());
    ASSERT_TRUE(succeeded(bindings.initialize(owner("pending.py"), *headers, writes))) << diagnostics;
    noteLocations.clear();
    auto lowered = bindings.lower(owner("pending.py"), *headers);
    ASSERT_TRUE(succeeded(lowered)) << diagnostics;
    auto unit = compiler::compilePythonSourceUnit(
        *captured, owner("pending.py"), *headers, error());
    ASSERT_TRUE(succeeded(unit)) << diagnostics;
    OwningOpRef<ModuleOp> originalBody(
        cast<ModuleOp>(unit->body->getOperation()->clone()));
    auto linked = compiler::linkSourceUnits({{*unit->body, *unit->interface}},
        "memory_cache.pending.Top", error());
    EXPECT_EQ(succeeded(linked), complementary) << diagnostics;
    EXPECT_TRUE(OperationEquivalence::isEquivalentTo(
        originalBody->getOperation(), unit->body->getOperation(),
        OperationEquivalence::IgnoreLocations));
    if (!complementary) {
      EXPECT_NE(std::find(noteLocations.begin(), noteLocations.end(),
                         pair.firstCall.location(&context, "pending.py")),
                noteLocations.end());
      EXPECT_NE(std::find(noteLocations.begin(), noteLocations.end(),
                         pair.secondCall.location(&context, "pending.py")),
                noteLocations.end());
    }
    EXPECT_EQ(writes.spentWork(), spent);
    EXPECT_EQ(writes.pendingPairs().size(), 1u);
    EXPECT_EQ(writes.pendingPairs()[0].firstCall.value.get("span"), pair.firstCall.value.get("span"));
    EXPECT_EQ((*captured)->getAttr("ac.python_capture"), captureAttr);
    EXPECT_TRUE(captured->getBody()->empty());
    EXPECT_TRUE(failed(bindings.lower(owner("pending.py"), *headers)));
  }
}

TEST_F(SourceMemoryBindingsTest,
       SourceLoweringSharesWideConstantsAcrossModulesUntilLink) {
  for (unsigned width : {8u, 1000000u})
    for (unsigned modules : {1u, 2u}) {
      SCOPED_TRACE("width=" + std::to_string(width) +
                   " modules=" + std::to_string(modules));
      std::string text =
          "import pycircuit as ac\n@ac.struct\nclass Out:\n    value: ac.u8\n" +
          writerRules(64);
      for (unsigned moduleIndex = 0; moduleIndex < modules; ++moduleIndex) {
        text += "@ac.module\ndef Top" + std::to_string(moduleIndex) +
                "(p: ac.bits[" + std::to_string(width) +
                "], data: ac.u8) -> Out:\n";
        unsigned owners = width == 8 ? 2u : modules == 1 ? 32u : 20u;
        for (unsigned i = 0; i < owners; ++i)
          text += "    v" + std::to_string(i) +
                  ": ac.u8 = 0\n"
                  "    put" +
                  std::to_string(2 * i) + "(v" + std::to_string(i) +
                  ", data, p == 0)\n"
                  "    put" +
                  std::to_string(2 * i + 1) + "(v" + std::to_string(i) +
                  ", data, p == 1)\n";
        text += "    return Out(value=v0)\n";
      }
      diagnostics.clear();
      auto captured = capture("padded.py", text);
      ASSERT_TRUE(captured);
      const auto original = (*captured)->getAttr("ac.python_capture");
      source::SourceRuleWritesAnalysis writes(captured->getOperation());
      ASSERT_TRUE(writes.isPlanValid()) << diagnostics;
      const auto spent = writes.spentWork();
      auto headers =
          compiler::SourceHeaderRegistry::create(&context, {}, error());
      ASSERT_TRUE(succeeded(headers));
      source::SourceMemoryBindingsAnalysis bindings(captured->getOperation());
      ASSERT_TRUE(
          succeeded(bindings.initialize(owner("padded.py"), *headers, writes)))
          << diagnostics;
      auto lowered = bindings.lower(owner("padded.py"), *headers);
      ASSERT_TRUE(succeeded(lowered)) << diagnostics;
      EXPECT_EQ(writes.spentWork(), spent);
      EXPECT_EQ((*captured)->getAttr("ac.python_capture"), original);
      EXPECT_TRUE(captured->getBody()->empty());
      // Source capture now retains typed transaction effects. It does not build
      // padded hardware constants per registration; link owns that
      // materialization.
      auto unit = compiler::compilePythonSourceUnit(
          *captured, owner("padded.py"), *headers, error());
      ASSERT_TRUE(succeeded(unit)) << diagnostics;
      OwningOpRef<ModuleOp> originalBody(
          cast<ModuleOp>(unit->body->getOperation()->clone()));
      auto linked =
          compiler::linkSourceUnits({{*unit->body, *unit->interface}},
                                      "memory_cache.padded.Top0", error());
      EXPECT_EQ(succeeded(linked), width == 8) << diagnostics;
      if (width != 8)
        EXPECT_NE(
            diagnostics.find("work budget"),
            std::string::npos)
            << diagnostics;
      EXPECT_TRUE(OperationEquivalence::isEquivalentTo(
          originalBody->getOperation(), unit->body->getOperation(),
          OperationEquivalence::IgnoreLocations));
    }
}

TEST_F(SourceMemoryBindingsTest,
       LaterLoopIterationFailureRestoresTransportAndContextRemainsReusable) {
  constexpr llvm::StringLiteral invalid = R"py(from pycircuit import module, rule, struct, table, u8
@struct
class Out:
    value: u8
def increment(value: u8) -> u8:
    return value + 1
@struct
class Pair:
    left: u8
    right: u8
@rule
def select(entries: table[2, u8]) -> Out:
    logical = 1 + 2
    fixed: u8 = increment(entries[0])
    pair = Pair(left=fixed, right=entries[1])
    if fixed == 0:
        pair = Pair(left=entries[0], right=pair.right)
    else:
        pair = Pair(left=fixed, right=pair.right)
    assert pair.right == entries[1], "preloop_pair_preserved"
    logical_fixed: u8 = logical
    value: u8 = pair.left + logical_fixed
    for index in range(3):
        value = entries[index]
    return Out(value=value + pair.left + logical_fixed)
@module
def Top(entries: table[2, u8]) -> Out:
    return select(entries)
)py";
  auto captured = capture("loop.py", invalid);
  ASSERT_TRUE(captured);
  auto serialize = [](Operation *operation) {
    std::string text;
    llvm::raw_string_ostream out(text);
    operation->print(out);
    return text;
  };
  const auto before = serialize(captured->getOperation());
  ASSERT_TRUE(succeeded(mlir::verify(*captured)));
  source::SourceRuleWritesAnalysis writes(captured->getOperation());
  ASSERT_TRUE(writes.isPlanValid()) << diagnostics;
  auto headers = compiler::SourceHeaderRegistry::create(&context, {}, error());
  ASSERT_TRUE(succeeded(headers));
  source::SourceMemoryBindingsAnalysis bindings(captured->getOperation());
  ASSERT_TRUE(succeeded(bindings.initialize(owner("loop.py"), *headers, writes)))
      << diagnostics;
  diagnostics.clear();
  EXPECT_TRUE(failed(bindings.lower(owner("loop.py"), *headers)));
  EXPECT_NE(diagnostics.find("table index complete width is not proven in range"),
            std::string::npos)
      << diagnostics;
  EXPECT_EQ(serialize(captured->getOperation()), before);
  EXPECT_TRUE(captured->getBody()->empty());
  EXPECT_TRUE(succeeded(mlir::verify(*captured)));

  auto sibling = capture("sibling.py", R"py(from pycircuit import module, rule, struct, table, u8
@struct
class Out:
    value: u8
def increment(value: u8) -> u8:
    return value + 1
@struct
class Pair:
    left: u8
    right: u8
@rule
def select(entries: table[2, u8]) -> Out:
    logical = 1 + 2
    fixed: u8 = increment(entries[0])
    pair = Pair(left=fixed, right=entries[1])
    if fixed == 0:
        pair = Pair(left=entries[0], right=pair.right)
    else:
        pair = Pair(left=fixed, right=pair.right)
    assert pair.right == entries[1], "preloop_pair_preserved"
    logical_fixed: u8 = logical
    value: u8 = pair.left + logical_fixed
    for index in range(2):
        value = entries[index]
    return Out(value=value + pair.left + logical_fixed)
@module
def Top(entries: table[2, u8]) -> Out:
    return select(entries)
)py");
  ASSERT_TRUE(sibling);
  auto siblingHeaders =
      compiler::SourceHeaderRegistry::create(&context, {}, error());
  ASSERT_TRUE(succeeded(siblingHeaders));
  EXPECT_TRUE(succeeded(compiler::compilePythonSourceUnit(
      *sibling, owner("sibling.py"), *siblingHeaders, error())))
      << diagnostics;
}

TEST_F(
    SourceMemoryBindingsTest,
    LoopOriginsRetainIterationAndNestedHelperStackAndVerifierRejectsMutation) {
  auto captured = capture(
      "provenance.py", R"py(from pycircuit import module, rule, struct, u8, u13
@struct
class Out:
    value: u13
    outside: u13
def helper(value: u8) -> u8:
    return value + 1
def nested(value: u8) -> u8:
    return helper(value) + 2
@rule
def loop(value: u8) -> Out:
    carried: u13 = 0
    for index in range(2):
        actual: u8 = value + 1
        carried = nested(actual)
    outside: u13 = value + 3
    return Out(value=carried, outside=outside)
@module
def Top(value: u8) -> Out:
    return loop(value)
)py");
  ASSERT_TRUE(captured);
  source::SourceRuleWritesAnalysis writes(captured->getOperation());
  ASSERT_TRUE(writes.isPlanValid()) << diagnostics;
  auto headers = compiler::SourceHeaderRegistry::create(&context, {}, error());
  ASSERT_TRUE(succeeded(headers));
  auto captureTree = source::readSingleCapture(*captured, error());
  ASSERT_TRUE(succeeded(captureTree));
  auto findFunctionDef = [&](StringRef name) {
    auto body = captureTree->module.array("body");
    for (size_t index = 0; index < body.size(); ++index) {
      auto node = captureTree->module.item("body", index);
      if (node.kind() == "FunctionDef" && node.string("name") == name)
        return node;
    }
    return source::AstNode{};
  };
  auto loopDef = findFunctionDef("loop");
  auto nestedDef = findFunctionDef("nested");
  auto helperDef = findFunctionDef("helper");
  ASSERT_TRUE(loopDef && nestedDef && helperDef);
  auto actualFor = loopDef.item("body", 1);
  ASSERT_EQ(actualFor.kind(), "For");
  auto callerActualNode = actualFor.item("body", 0).child("value");
  auto nestedCall = actualFor.item("body", 1).child("value");
  auto nestedExpression = nestedDef.item("body", 0).child("value");
  auto helperExpression = helperDef.item("body", 0).child("value");
  auto outsideExpression = loopDef.item("body", 2).child("value");
  ASSERT_EQ(callerActualNode.kind(), "BinOp");
  ASSERT_EQ(nestedCall.kind(), "Call");
  ASSERT_EQ(nestedExpression.kind(), "BinOp");
  ASSERT_EQ(helperExpression.kind(), "BinOp");
  ASSERT_EQ(outsideExpression.kind(), "BinOp");
  OpBuilder expectedBuilder(&context);
  auto topSymbol =
      FlatSymbolRefAttr::get(&context, "memory_cache.provenance.Top");
  auto expectedSite = [&](const source::AstNode &node) {
    return source::occurrence(expectedBuilder, topSymbol, node)
        .getAs<DictionaryAttr>("site");
  };
  auto expectedForSite = expectedSite(actualFor);
  auto expectedInductionSite = expectedSite(actualFor.child("target"));
  auto expectedNestedCallSite = expectedSite(nestedCall);
  auto nestedSymbol = FlatSymbolRefAttr::get(&context, "memory_cache.provenance.nested");
  auto helperSymbol = FlatSymbolRefAttr::get(&context, "memory_cache.provenance.helper");
  auto expectedHelperCallSite = source::occurrence(expectedBuilder, nestedSymbol,
      nestedExpression.child("left")).getAs<DictionaryAttr>("site");
  auto expectedCallerProducerSite =
      expectedSite(callerActualNode.child("right"));
  auto expectedNestedProducerSite = source::occurrence(expectedBuilder, nestedSymbol,
      nestedExpression.child("right")).getAs<DictionaryAttr>("site");
  auto expectedHelperProducerSite = source::occurrence(expectedBuilder, helperSymbol,
      helperExpression.child("right")).getAs<DictionaryAttr>("site");
  auto expectedOutsideProducerSite =
      expectedSite(outsideExpression.child("right"));
  source::SourceMemoryBindingsAnalysis bindings(captured->getOperation());
  ASSERT_TRUE(
      succeeded(bindings.initialize(owner("provenance.py"), *headers, writes)))
      << diagnostics;
  auto lowered = bindings.lower(owner("provenance.py"), *headers);
  ASSERT_TRUE(succeeded(lowered)) << diagnostics;
  ASSERT_TRUE(succeeded(acir::normalizeSourceControlFlow(**lowered))) << diagnostics;
  ASSERT_TRUE(succeeded(mlir::verify(**lowered))) << diagnostics;

  auto originOf = [](Operation *operation) {
    auto origin = operation->getAttrOfType<DictionaryAttr>("ac.origin");
    if (!origin)
      origin = operation->getAttrOfType<DictionaryAttr>("origin");
    if (!origin)
      if (auto expression =
              operation->getAttrOfType<ac::StaticExprAttr>("value"))
        origin = expression.getTree().getAs<DictionaryAttr>("origin");
    if (!origin && operation->getNumResults())
      if (auto bits = dyn_cast<ac::BitsType>(operation->getResult(0).getType()))
        origin = bits.getWidth().getTree().getAs<DictionaryAttr>("origin");
    return origin;
  };
  auto lineOf = [](Operation *operation) -> unsigned {
    if (auto location = dyn_cast<FileLineColLoc>(operation->getLoc()))
      return location.getLine();
    return 0;
  };
  auto sourceLine = [&](source::AstNode node) {
    return cast<FileLineColLoc>(node.location(&context, "provenance.py")).getLine();
  };
  auto iteration = [&](DictionaryAttr frame, uint64_t ordinal) {
    if (!frame || frame.getAs<StringAttr>("kind").getValue() != "iteration")
      return false;
    auto actualOrdinal = frame.getAs<IntegerAttr>("ordinal");
    auto value = frame.getAs<DictionaryAttr>("value");
    auto integer =
        value ? value.getAs<ac::MathIntAttr>("value") : ac::MathIntAttr{};
    return frame.getAs<DictionaryAttr>("site") == expectedForSite &&
           actualOrdinal && actualOrdinal.getUInt() == ordinal && integer &&
           integer.getCanonicalValue() == std::to_string(ordinal);
  };
  auto call = [](DictionaryAttr frame, StringRef symbol,
                 DictionaryAttr expectedCallSite) {
    if (!frame || frame.getAs<StringAttr>("kind").getValue() != "call")
      return false;
    auto callee = frame.getAs<FlatSymbolRefAttr>("callee");
    return callee && callee.getValue() == symbol &&
           frame.getAs<DictionaryAttr>("site") == expectedCallSite;
  };

  std::array<bool, 2> induction{}, callerActual{}, nestedBody{}, helperBody{};
  bool outside = false;
  Operation *malformed = nullptr;
  DictionaryAttr savedOrigin;
  ac::StaticExprAttr savedExpression;
  (*lowered)->walk([&](Operation *operation) {
    auto origin = originOf(operation);
    if (!origin)
      return;
    auto expansion = origin.getAs<ArrayAttr>("expansion");
    if (!expansion)
      return;
    const unsigned line = lineOf(operation);
    if (line == sourceLine(outsideExpression.child("right")) && expansion.empty() &&
        origin.getAs<DictionaryAttr>("site") == expectedOutsideProducerSite)
      outside = true;
    for (uint64_t ordinal = 0; ordinal < 2; ++ordinal) {
      if (expansion.size() == 1 &&
          iteration(cast<DictionaryAttr>(expansion[0]), ordinal)) {
        if (line == sourceLine(actualFor) &&
            origin.getAs<DictionaryAttr>("site") == expectedInductionSite)
          induction[ordinal] = true;
        if (line == sourceLine(callerActualNode.child("right")) && origin.getAs<DictionaryAttr>("site") ==
                              expectedCallerProducerSite) {
          callerActual[ordinal] = true;
          if (!malformed) {
            malformed = operation;
            savedOrigin = origin;
            savedExpression =
                operation->getAttrOfType<ac::StaticExprAttr>("value");
          }
        }
      }
      if (expansion.size() == 2 &&
          iteration(cast<DictionaryAttr>(expansion[0]), ordinal) &&
          call(cast<DictionaryAttr>(expansion[1]),
               "memory_cache.provenance.nested", expectedNestedCallSite)) {
        nestedBody[ordinal] |=
            line == sourceLine(nestedExpression.child("right")) &&
            origin.getAs<DictionaryAttr>("site") == expectedNestedProducerSite;
      }
      if (expansion.size() == 3 &&
          iteration(cast<DictionaryAttr>(expansion[0]), ordinal) &&
          call(cast<DictionaryAttr>(expansion[1]),
               "memory_cache.provenance.nested", expectedNestedCallSite) &&
          call(cast<DictionaryAttr>(expansion[2]),
               "memory_cache.provenance.helper", expectedHelperCallSite) &&
          line == sourceLine(helperExpression.child("right")) &&
          origin.getAs<DictionaryAttr>("site") == expectedHelperProducerSite) {
        helperBody[ordinal] = true;
      }
    }
  });
  for (uint64_t ordinal = 0; ordinal < 2; ++ordinal) {
    EXPECT_TRUE(induction[ordinal]) << ordinal;
    EXPECT_TRUE(callerActual[ordinal]) << ordinal;
    EXPECT_TRUE(nestedBody[ordinal]) << ordinal;
    EXPECT_TRUE(helperBody[ordinal]) << ordinal;
  }
  EXPECT_TRUE(outside);
  ASSERT_TRUE(malformed && savedOrigin && savedExpression);

  Builder builder(&context);
  auto expansion = savedOrigin.getAs<ArrayAttr>("expansion");
  auto frame = cast<DictionaryAttr>(expansion[0]);
  SmallVector<NamedAttribute> fields(frame.begin(), frame.end());
  for (auto &field : fields)
    if (field.getName() == "ordinal")
      field = builder.getNamedAttr("ordinal", builder.getBoolAttr(true));
  auto malformedFrame = builder.getDictionaryAttr(fields);
  auto malformedOrigin = builder.getDictionaryAttr(
      {builder.getNamedAttr("site", savedOrigin.get("site")),
       builder.getNamedAttr("expansion",
                            builder.getArrayAttr({malformedFrame}))});
  SmallVector<NamedAttribute> treeFields(savedExpression.getTree().begin(),
                                         savedExpression.getTree().end());
  for (auto &field : treeFields)
    if (field.getName() == "origin")
      field = builder.getNamedAttr("origin", malformedOrigin);
  malformed->setAttr(
      "value",
      ac::StaticExprAttr::get(&context, builder.getDictionaryAttr(treeFields)));
  diagnostics.clear();
  EXPECT_TRUE(failed(ac::verifySourceBodyStructure(**lowered, error())));
  EXPECT_NE(diagnostics.find("ordinal"), std::string::npos) << diagnostics;
  malformed->setAttr("value", savedExpression);
  EXPECT_TRUE(succeeded(ac::verifySourceBodyStructure(**lowered, error())));
}

TEST_F(SourceMemoryBindingsTest,
       LoopSharedCapturesStayLegalAndExpansionFailureRestoresTransport) {
  auto source = [](unsigned extent, bool loop, bool second, bool assignment) {
    std::string text =
        "from pycircuit import module, rule, struct, table, u1, u64\n"
        "@struct\nclass Capture:\n    lanes: table[" +
        std::to_string(extent) +
        ", u64]\n@struct\nclass Out:\n    value: u1\n";
    auto append = [&](StringRef suffix) {
      text += "@rule\ndef probe" + suffix.str() +
              "(capture: Capture) -> Out:\n";
      if (loop) {
        text += "    for index in range(1):\n";
        text += assignment ? "        saved = capture\n"
                           : "        pass\n";
      }
      text += "    return Out(value=capture.lanes[0][:1])\n";
      text += "@module\ndef Top" + suffix.str() +
              "(capture: Capture) -> Out:\n"
              "    return probe" + suffix.str() + "(capture)\n";
    };
    append("A");
    if (second)
      append("B");
    return text;
  };
  auto compile = [&](StringRef filename, StringRef text,
                     bool accepted,
                     StringRef expectedDiagnostic = {}) -> OwningOpRef<ModuleOp> {
    SCOPED_TRACE(filename.str());
    diagnostics.clear();
    auto captured = capture(filename, text);
    EXPECT_TRUE(captured);
    if (!captured)
      return {};
    auto headers = compiler::SourceHeaderRegistry::create(&context, {}, error());
    EXPECT_TRUE(succeeded(headers));
    if (failed(headers))
      return {};
    const auto before = [&] {
      std::string value;
      llvm::raw_string_ostream out(value);
      captured->getOperation()->print(out);
      return value;
    }();
    auto result = compiler::compilePythonSourceUnit(
        *captured, owner(filename), *headers, error());
    EXPECT_EQ(succeeded(result), accepted) << diagnostics;
    if (!accepted) {
      std::string after;
      llvm::raw_string_ostream out(after);
      captured->getOperation()->print(out);
      EXPECT_EQ(after, before);
      EXPECT_TRUE(captured->getBody()->empty());
      EXPECT_TRUE(succeeded(mlir::verify(*captured)));
      if (!expectedDiagnostic.empty())
        EXPECT_NE(diagnostics.find(expectedDiagnostic), std::string::npos)
            << diagnostics;
    }
    return captured;
  };

  // Source SCF carries SSA handles, so a pass-only loop adds no payload planes.
  // Large captures remain legal with and without loop staging.
  compile("no_loop.py", source(350000, false, false, false), true);
  compile("small.py", source(3, true, false, false), true);
  compile("large.py", source(350000, true, false, false), true);

  // Separate modules retain their own lexical SSA while sharing immutable
  // payload descriptions; they do not replicate three-plane snapshots.
  compile("one_heavy.py", source(180000, true, false, false), true);
  compile("two_heavy.py", source(180000, true, true, false), true);

  // Alias assignments also preserve the existing payload rather than rebuild it.
  compile("one_assignment.py", source(20000, true, false, true), true);
  compile("two_assignments.py", source(20000, true, true, true), true);

  auto packageWork = [](unsigned tripCount) {
    std::string text =
        "from pycircuit import module, rule, struct, u1\n";
    for (unsigned index = 0; index < 1000; ++index)
      text += "@struct\nclass Unused" + std::to_string(index) +
              ":\n    value: u1\n";
    text += "@struct\nclass Out:\n    value: u1\n"
            "@rule\ndef probe(value: u1) -> Out:\n"
            "    alias = value\n"
            "    for index in range(" +
            std::to_string(tripCount) +
            "):\n"
            "        alias = value\n"
            "    return Out(value=alias)\n"
            "@module\ndef Top(value: u1) -> Out:\n"
            "    return probe(value)\n";
    return text;
  };
  compile("package_work_control.py", packageWork(1), true);
  compile("package_work.py", packageWork(600), true);
  // Real expansion still pays the unchanged shared work limit before cloning.
  compile("package_work_overflow.py",
          packageWork(ac::HardwareSourceCheckLimits{}.maxWorkUnits + 1), false,
          "source for expansion limit exceeded");
}

// --- General dependent-width and type-authority regressions -------------
// Resolving a declared dependent width before comparison must not be specific
// to the memory strobe, and it must not merge distinct logical or nominal
// types that merely share a physical width.
class SourceDependentWidthTest : public SourceMemoryBindingsTest {
protected:
  // Reuse the production capture plus the real analyze/infer/lower pipeline.
  // The lowered transport is returned so a test can read the widths the
  // compiler actually committed to instead of only accept/reject.
  OwningOpRef<ModuleOp> lowered(StringRef name, StringRef text) {
    auto captured = capture(name, text);
    if (!captured)
      return {};
    auto headers = compiler::SourceHeaderRegistry::create(&context, {}, error());
    if (failed(headers))
      return {};
    diagnostics.clear();
    PassManager pipeline(&context);
    pipeline.addPass(source::createAnalyzeRuleWritesPass());
    pipeline.addPass(
        source::createInferSourceBindingsPass(owner(name), *headers));
    pipeline.addPass(
        source::createLowerPythonSourcePass(owner(name), *headers));
    if (failed(pipeline.run(*captured)))
      return {};
    return captured;
  }
  bool lower(StringRef name, StringRef text) {
    auto module = lowered(name, text);
    return module.get() != nullptr;
  }
  // Resolve one instance result type through the same analysis the importer
  // uses, so the assertion reads the resolved payload width.
  std::optional<uint64_t> instanceWidth(ModuleOp module, StringRef name) {
    ac::HardwareAnalysis analysis(module);
    std::optional<uint64_t> width;
    module.walk([&](ac::InstanceOp instance) {
      if (instance.getInstanceName() != name || instance.getNumResults() != 1)
        return;
      auto resolved = analysis.getPackedWidth(instance.getResult(0).getType(),
                                              {}, instance.getOperation());
      if (succeeded(resolved))
        width = *resolved;
    });
    return width;
  }
  static std::string leafSource(StringRef typeText) {
    return ("from typing import Annotated\n"
            "import pycircuit as ac\n"
            "from pycircuit import dff\n"
            "@ac.module\n"
            "def Holder(clk: bool, rst: bool, d: " + typeText.str() +
            ") -> {\"q\": " + typeText.str() + "}:\n"
            "    state = dff(T=" + typeText.str() + ")\n"
            "    state(clk=clk, rst=rst, d=d, init=0)\n"
            "    return {\"q\": d}\n");
  }
};

// A computed declared width binds on a non-memory leaf.
TEST_F(SourceDependentWidthTest, ComputedDependentWidthBindsOutsideMemory) {
  EXPECT_TRUE(lower("computed.py",
                    leafSource("Annotated[int, range(1 << (4 + 4))]")))
      << diagnostics;
}

// A computed width and its literal spelling are the same resolved width.
TEST_F(SourceDependentWidthTest, LiteralAndComputedWidthsAgree) {
  EXPECT_TRUE(lower("computed.py",
                    leafSource("Annotated[int, range(1 << (4 + 4))]")))
      << diagnostics;
  EXPECT_TRUE(
      lower("literal.py", leafSource("Annotated[int, range(1 << 8)]")))
      << diagnostics;
}

// A real width disagreement is still rejected, so resolution did not become a
// blanket acceptance of any actual type.
TEST_F(SourceDependentWidthTest, DependentWidthMismatchStillRejects) {
  std::string text = ("from typing import Annotated\n"
                      "import pycircuit as ac\n"
                      "from pycircuit import dff\n"
                      "@ac.module\n"
                      "def Holder(clk: bool, rst: bool, "
                      "d: Annotated[int, range(1 << 9)]) -> "
                      "{\"q\": Annotated[int, range(1 << 9)]}:\n"
                      "    state = dff(T=Annotated[int, range(1 << 8)])\n"
                      "    state(clk=clk, rst=rst, d=d, init=0)\n"
                      "    return {\"q\": d}\n");
  diagnostics.clear();
  EXPECT_FALSE(lower("mismatch.py", text));
  EXPECT_FALSE(diagnostics.empty()) << "mismatch must be diagnosed";
}

// Equal packed width does not merge nominal identity or the Boolean kind.
TEST_F(SourceDependentWidthTest, NominalAndBooleanIdentitySurvivesResolution) {
  std::string nominal = ("import pycircuit as ac\n"
                         "@ac.struct\n"
                         "class Left:\n    value: ac.u8\n"
                         "@ac.struct\n"
                         "class Right:\n    value: ac.u8\n"
                         "@ac.module\n"
                         "def Take(x: Left) -> Left:\n"
                         "    return x\n");
  diagnostics.clear();
  EXPECT_TRUE(lower("nominal.py", nominal)) << diagnostics;

  // A Boolean actual must not satisfy a one-bit bits destination.
  std::string boolean = ("from typing import Annotated\n"
                         "import pycircuit as ac\n"
                         "from pycircuit import dff\n"
                         "@ac.module\n"
                         "def Holder(clk: bool, rst: bool, d: bool) -> "
                         "{\"q\": Annotated[int, range(1 << 1)]}:\n"
                         "    state = dff(T=Annotated[int, range(1 << 1)])\n"
                         "    state(clk=clk, rst=rst, d=d, init=0)\n"
                         "    return {\"q\": d}\n");
  diagnostics.clear();
  EXPECT_FALSE(lower("boolean.py", boolean));
  EXPECT_FALSE(diagnostics.empty())
      << "Boolean must not be silently accepted as a bits destination";
}

// --- Dependent-width negative coverage ------------------------------------
// Resolving a declared dependent width before comparison must stay a bounded
// equivalence check over the actual SSA value. Missing, wrong, unclosable,
// illegally spelled and nominally different actuals must all still be rejected,
// and two standard leaves bound with different type arguments must keep their
// own resolved widths instead of collapsing into one shared acceptance.

namespace {
// A single standard leaf whose declared payload width is exactly `leafWidth`,
// with a concrete module payload port. Acceptance requires the resolved leaf
// width and the port type to agree. `returned` selects whether the module
// output carries the port value or the leaf's own output.
std::string leafWidthSource(StringRef leafWidth, StringRef payload,
                            StringRef returned = "d") {
  return ("from typing import Annotated\n"
          "import pycircuit as ac\n"
          "from pycircuit import dff\n"
          "@ac.module\n"
          "def Holder(clk: bool, rst: bool, d: " + payload.str() +
          ") -> {\"q\": " + payload.str() + "}:\n"
          "    state = dff(T=" + leafWidth.str() + ")\n"
          "    state(clk=clk, rst=rst, d=d, init=0)\n"
          "    return {\"q\": " + returned.str() + "}\n");
}
} // namespace

// A dependent-width leaf input with no actual is still a missing binding.
TEST_F(SourceDependentWidthTest, MissingActualOnDependentWidthPortRejects) {
  std::string text = ("from typing import Annotated\n"
                      "import pycircuit as ac\n"
                      "from pycircuit import dff\n"
                      "@ac.module\n"
                      "def Holder(clk: bool, rst: bool, "
                      "d: Annotated[int, range(1 << (4 + 4))]) -> "
                      "{\"q\": Annotated[int, range(1 << (4 + 4))]}:\n"
                      "    state = dff(T=Annotated[int, range(1 << (4 + 4))])\n"
                      "    state(clk=clk, rst=rst, init=0)\n"
                      "    return {\"q\": d}\n");
  diagnostics.clear();
  EXPECT_FALSE(lower("missing-actual.py", text));
  EXPECT_NE(diagnostics.find("missing instance input 'd'"), std::string::npos)
      << diagnostics;
}

// A dependent width that cannot be closed must not ride the resolved
// equivalence path into acceptance: the concrete 8-bit payload port would be
// accepted if the unbound reference were treated as an opaque match.
TEST_F(SourceDependentWidthTest, UnclosedDependentReferenceIsNotAccepted) {
  EXPECT_TRUE(lower("closed.py", leafWidthSource("ac.u8", "ac.u8")))
      << diagnostics;
  diagnostics.clear();
  EXPECT_FALSE(lower("unclosed.py",
                     leafWidthSource("Annotated[int, range(1 << W)]",
                                     "ac.u8")));
  EXPECT_FALSE(diagnostics.empty())
      << "an unclosable dependent width must be diagnosed";
}

// The same leaf bound with a different type argument resolves to that
// argument's own width; resolution is per binding, not per leaf kind.
// `range(1 << N)` declares an N-bit payload, so the two leaves below are 8 and
// 12 bits wide through two different type arguments.
TEST_F(SourceDependentWidthTest, TypeArgumentSelectsItsOwnResolvedWidth) {
  std::string text =
      ("from typing import Annotated\n"
       "import pycircuit as ac\n"
       "from pycircuit import dff\n"
       "@ac.module\n"
       "def Holder(clk: bool, rst: bool, "
       "d: Annotated[int, range(1 << (4 + 4))], "
       "e: Annotated[int, range(1 << 12)]) -> "
       "{\"q\": Annotated[int, range(1 << (4 + 4))], "
       "\"r\": Annotated[int, range(1 << 12)]}:\n"
       "    narrow = dff(T=Annotated[int, range(1 << (4 + 4))])\n"
       "    wide = dff(T=Annotated[int, range(1 << 12)])\n"
       "    narrow(clk=clk, rst=rst, d=d, init=0)\n"
       "    wide(clk=clk, rst=rst, d=e, init=0)\n"
       "    return {\"q\": d, \"r\": e}\n");
  auto module = lowered("type-arguments.py", text);
  ASSERT_TRUE(module) << diagnostics;
  EXPECT_EQ(instanceWidth(module.get(), "narrow"), std::optional<uint64_t>(8));
  EXPECT_EQ(instanceWidth(module.get(), "wide"), std::optional<uint64_t>(12));
  // The two type arguments must not collapse into one shared width.
  EXPECT_NE(instanceWidth(module.get(), "narrow"),
            instanceWidth(module.get(), "wide"));
}

// A width that disagrees with the type argument's resolved width still rejects.
TEST_F(SourceDependentWidthTest, WrongActualForTypeArgumentWidthRejects) {
  std::string text = ("from typing import Annotated\n"
                      "import pycircuit as ac\n"
                      "from pycircuit import dff\n"
                      "@ac.module\n"
                      "def Holder(clk: bool, rst: bool, "
                      "d: Annotated[int, range(1 << 12)]) -> "
                      "{\"q\": Annotated[int, range(1 << 12)]}:\n"
                      "    narrow = dff(T=Annotated[int, range(1 << (4 + 4))])\n"
                      "    narrow(clk=clk, rst=rst, d=d, init=0)\n"
                      "    return {\"q\": d}\n");
  diagnostics.clear();
  EXPECT_FALSE(lower("type-argument-mismatch.py", text));
  EXPECT_FALSE(diagnostics.empty()) << "a real width disagreement must reject";
}

// A computed dependent width is resolved in the output direction too, and a
// narrowing result is still refused.
TEST_F(SourceDependentWidthTest, ComputedDependentWidthResolvesOnOutputPort) {
  EXPECT_TRUE(lower("output.py",
                    leafWidthSource("Annotated[int, range(1 << (4 + 4))]",
                                    "Annotated[int, range(1 << (4 + 4))]",
                                    "state.q")))
      << diagnostics;
  diagnostics.clear();
  EXPECT_FALSE(lower("output-narrow.py",
                     leafWidthSource("Annotated[int, range(1 << 9)]",
                                     "Annotated[int, range(1 << (4 + 4))]",
                                     "state.q")));
  EXPECT_FALSE(diagnostics.empty())
      << "a narrowing dependent-width output must reject";
}

// An illegal width literal must not normalise into equivalence with a legal
// one: `1 << True` is not the integer width one, and a zero width is not any
// legal width.
TEST_F(SourceDependentWidthTest, IllegalWidthLiteralIsNotALegalWidth) {
  EXPECT_TRUE(lower("legal-one-bit.py",
                    leafWidthSource("Annotated[int, range(1 << (2 - 1))]",
                                    "ac.u1")))
      << diagnostics;
  diagnostics.clear();
  EXPECT_FALSE(lower("boolean-width.py",
                     leafWidthSource("Annotated[int, range(1 << True)]",
                                     "ac.u1")));
  EXPECT_NE(diagnostics.find("must be a mathematical integer"),
            std::string::npos)
      << diagnostics;
  diagnostics.clear();
  EXPECT_FALSE(lower("zero-width.py", leafWidthSource("ac.bits[0]", "ac.u1")));
  EXPECT_NE(diagnostics.find("must be positive"), std::string::npos)
      << diagnostics;
}

// Equal packed width must not merge nominal identity or the Boolean kind when
// the destination is reached through a resolved computed width.
TEST_F(SourceDependentWidthTest, NominalAndBooleanKindSurviveCrossBinding) {
  std::string cross = ("import pycircuit as ac\n"
                       "from pycircuit import dff\n"
                       "@ac.struct\n"
                       "class Left:\n    value: ac.u8\n"
                       "@ac.struct\n"
                       "class Right:\n    value: ac.u8\n"
                       "@ac.module\n"
                       "def Holder(clk: bool, rst: bool, r: Right) -> "
                       "{\"q\": Left}:\n"
                       "    state = dff(T=Left)\n"
                       "    state(clk=clk, rst=rst, d=r, init=0)\n"
                       "    return {\"q\": state.q}\n");
  diagnostics.clear();
  EXPECT_FALSE(lower("nominal-cross.py", cross));
  EXPECT_FALSE(diagnostics.empty())
      << "a same-width nominal mismatch must reject";
  std::string same = ("import pycircuit as ac\n"
                      "from pycircuit import dff\n"
                      "@ac.struct\n"
                      "class Left:\n    value: ac.u8\n"
                      "@ac.struct\n"
                      "class Right:\n    value: ac.u8\n"
                      "@ac.module\n"
                      "def Holder(clk: bool, rst: bool, l: Left) -> "
                      "{\"q\": Left}:\n"
                      "    state = dff(T=Left)\n"
                      "    state(clk=clk, rst=rst, d=l, init=0)\n"
                      "    return {\"q\": state.q}\n");
  diagnostics.clear();
  EXPECT_TRUE(lower("nominal-same.py", same)) << diagnostics;

  // A computed one-bit destination is still not a Boolean destination.
  std::string booleanComputed =
      ("from typing import Annotated\n"
       "import pycircuit as ac\n"
       "from pycircuit import dff\n"
       "@ac.module\n"
       "def Holder(clk: bool, rst: bool, d: bool) -> "
       "{\"q\": Annotated[int, range(1 << (2 - 1))]}:\n"
       "    state = dff(T=Annotated[int, range(1 << (2 - 1))])\n"
       "    state(clk=clk, rst=rst, d=d, init=0)\n"
       "    return {\"q\": state.q}\n");
  diagnostics.clear();
  EXPECT_FALSE(lower("boolean-computed.py", booleanComputed));
  EXPECT_NE(diagnostics.find("Boolean and Integer kinds"), std::string::npos)
      << diagnostics;
}
} // namespace


// Cross-spelling output tests must return the actual leaf result, not the input
// port: the latter never visits the structural output boundary in question.
TEST_F(SourceDependentWidthTest, ClosedStructuralResultUsesDeclaredWidth) {
  for (auto [leaf, port] : {std::pair<StringRef, StringRef>{"ac.bits[4 + 4]", "ac.u8"},
                           {"ac.u8", "ac.bits[4 + 4]"}}) {
    auto module = lowered("closed_output.py", leafWidthSource(leaf, port, "state.q"));
    ASSERT_TRUE(module) << diagnostics;
    EXPECT_TRUE(succeeded(mlir::verify(*module))) << diagnostics;
  }
}

TEST_F(SourceDependentWidthTest, ParameterDefaultIsNotAWidthEqualityProof) {
  for (StringRef expression : {"W", "W - 4"}) {
    auto text = leafWidthSource("ac.bits[" + expression.str() + "]", "ac.u8", "state.q");
    auto signature = text.find("d: ac.u8)");
    ASSERT_NE(signature, std::string::npos);
    text.replace(signature, std::string("d: ac.u8)").size(),
                 expression == "W" ? "d: ac.u8, *, W: int = 8)" :
                                     "d: ac.u8, *, W: int = 12)");
    EXPECT_FALSE(lower("generic_default.py", text));
    EXPECT_FALSE(diagnostics.empty());
  }
}


TEST_F(SourceDependentWidthTest, IntegerToComputedFixedPreservesBoundaryProof) {
  for (StringRef spelling : {"ac.u8", "ac.bits[4 + 4]"}) {
    std::string text = "from typing import Annotated\nimport pycircuit as ac\n"
        "@ac.struct\nclass Out:\n    value: " + spelling.str() + "\n"
        "@ac.module\ndef Top(value: Annotated[int, range(1 << 8)]) -> Out:\n"
        "    return Out(value=value)\n";
    EXPECT_TRUE(lower("integer_to_fixed.py", text)) << diagnostics;
  }
}


TEST_F(SourceDependentWidthTest, ExplicitComputedBitsDoesNotRetypeBooleanAlias) {
  for (StringRef spelling : {"ac.u1", "ac.bits[2 - 1]"}) {
    std::string text = "import pycircuit as ac\n@ac.struct\nclass Out:\n    value: ac.u1\n"
        "@ac.rule\ndef convert(flag) -> Out:\n    bound: " + spelling.str() + " = flag\n"
        "    return Out(value=ac.popcount(bound))\n"
        "@ac.module\ndef Top(flag: bool) -> Out:\n    return convert(flag)\n";
    EXPECT_TRUE(lower("converted_flag.py", text)) << diagnostics;
    auto at = text.find("ac.popcount(bound)");
    ASSERT_NE(at, std::string::npos);
    text.replace(at, std::string("ac.popcount(bound)").size(), "ac.popcount(flag)");
    EXPECT_FALSE(lower("original_flag.py", text));
    EXPECT_NE(diagnostics.find("explicitly unsigned fixed bits"), std::string::npos)
        << diagnostics;
  }
}
