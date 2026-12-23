#ifndef PYCIRCUIT_TEST_REPO_ROOT
#define PYCIRCUIT_TEST_REPO_ROOT "/root/pycircuit-review-9215.A7k2Qx/source"
#endif
// Independent final-IR queue instance contracts.
//
// The deleted tests/compiler/IR/QueueContractsTest.cpp pinned these diagnostics
// on the retired source-stage queue representation. The checks still exist in
// compiler/lib/Dialect/ACIR/QueueBoundChecks.cpp; this file pins each one on the
// Structured final FIFO family fixture, through the entry points the pipeline
// uses: HardwareAnalysis::verifyQueueOperation (called by verifyInstance in
// HardwareAnalysis.cpp and by the dependency walk in
// HardwareAnalysisDependencies.cpp), resolveQueue, and the public queue
// configuration helpers.
#include "pycircuit/Dialect/ACIR/ACIRDialect.h"
#include "pycircuit/Dialect/ACIR/ACIROps.h"
#include "pycircuit/Dialect/ACIR/HardwareAnalysis.h"
#include "pycircuit/Dialect/ACIR/SourceMethodAnalysis.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/BuiltinOps.h"
#include "mlir/IR/Diagnostics.h"
#include "mlir/IR/SymbolTable.h"
#include "mlir/IR/Verifier.h"
#include "mlir/Parser/Parser.h"
#include "llvm/ADT/APSInt.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/Support/raw_ostream.h"
#include "gtest/gtest.h"
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iterator>
#include <string>
#include <vector>

namespace {
namespace ac = acir::ac;
using namespace mlir;

// A final FIFO leaf with its trusted builtin, and the family that collects it.
constexpr llvm::StringLiteral kFixturePath =
    "tests/system/fixtures/source_system/queue_geometry_final.mlir";
constexpr llvm::StringLiteral kFifo = "queues.fixture.Fifo";
constexpr llvm::StringLiteral kFamily = "queues.fixture.Family";
constexpr llvm::StringLiteral kFifoLocal = "pycircuit.__builtins__.fifo_local";

llvm::APSInt unsignedNumber(uint64_t value) {
  return llvm::APSInt::getUnsigned(value);
}
llvm::APSInt negativeNumber(int64_t value) {
  return llvm::APSInt(llvm::APInt(64, static_cast<uint64_t>(value)),
                      /*isUnsigned=*/false);
}
// Values at or beyond 64 bits, spelled exactly.
llvm::APSInt hugeNumber(llvm::StringRef decimal) {
  return llvm::APSInt(llvm::APInt(160, decimal, 10), /*isUnsigned=*/true);
}

class StructuredQueueContractsTest : public ::testing::Test {
protected:
  // Entry points through which the pipeline reaches the queue contracts.
  //   Queue:        HardwareAnalysis::verifyQueueOperation, unresolved form.
  //   Resolved:     HardwareAnalysis::resolveQueue.
  //   Instance:     HardwareAnalysis::verifyInstance (HardwareAnalysis.cpp).
  //   Dependencies: HardwareAnalysis::analyzeModule on the queue's owner
  //                 (HardwareAnalysisDependencies.cpp).
  //   Family:       analyzeModule one level up, through the collection.
  enum class Entry { Queue, Resolved, Instance, Dependencies, Family };

  // One private clone of the fixture; mutations never leak between cases.
  struct Case {
    explicit Case(MLIRContext *context) : builder(context) {}
    OwningOpRef<mlir::ModuleOp> package;
    ac::ModuleOp module;    // queues.fixture.Fifo, the queue's lexical owner
    ac::InstanceOp queue;   // its only instance, named "queue"
    ac::StaticExprAttr one; // the fixture's #one literal (valid provenance)
    OpBuilder builder;
  };
  struct Mutation {
    std::string label;
    std::string expected;
    std::function<void(Case &)> apply;
  };
  using Prepare = std::function<void(Case &)>;
  using Bind = std::function<void(ac::HardwareBindings &, Case &)>;

  MLIRContext context;
  std::string diagnostics;
  OwningOpRef<mlir::ModuleOp> reference;

  void SetUp() override {
    context.loadDialect<ac::ACIRDialect>();
    const std::string path =
        (std::filesystem::path(PYCIRCUIT_TEST_REPO_ROOT) / kFixturePath.str())
            .string();
    reference = parseSourceFile<mlir::ModuleOp>(path, &context);
    ASSERT_TRUE(reference) << "cannot parse " << path;
    EXPECT_TRUE(succeeded(mlir::verify(*reference)));
  }

  void open(Case &current) {
    current.package = cast<mlir::ModuleOp>(reference->clone());
    Operation *leaf =
        SymbolTable::lookupSymbolIn(*current.package, kFifo.str());
    ASSERT_NE(leaf, nullptr);
    ASSERT_TRUE(isa<ac::ModuleOp>(leaf));
    current.module = cast<ac::ModuleOp>(leaf);
    auto instances = current.module.getBody().front().getOps<ac::InstanceOp>();
    ASSERT_EQ(std::distance(instances.begin(), instances.end()), 1);
    current.queue = *instances.begin();
    ASSERT_TRUE(ac::isQueueInstance(current.queue));
    current.one = cast<ac::StaticExprAttr>(current.queue.getParameters()[0]);
    current.builder.setInsertionPoint(current.queue);
  }

  static ac::ModuleOp family(Case &current) {
    return cast<ac::ModuleOp>(
        SymbolTable::lookupSymbolIn(*current.package, kFamily.str()));
  }
  static ac::ModuleImportOp builtin(Case &current) {
    return cast<ac::ModuleImportOp>(
        SymbolTable::lookupSymbolIn(*current.package, kFifoLocal.str()));
  }

  // Integer-literal StaticExpr reusing the fixture's own source provenance
  // (#one's origin and location).
  static ac::StaticExprAttr literal(Case &current,
                                    const llvm::APSInt &value) {
    MLIRContext *context = current.queue.getContext();
    NamedAttrList fields(current.one.getTree());
    NamedAttrList number(current.one.getTree().getAs<DictionaryAttr>("value"));
    number.set("value", ac::MathIntAttr::get(context, value));
    fields.set("value", number.getDictionary(context));
    return ac::StaticExprAttr::get(context, fields.getDictionary(context));
  }
  static ac::StaticExprAttr boolean(Case &current, bool value) {
    MLIRContext *context = current.queue.getContext();
    Builder builder(context);
    NamedAttrList fields(current.one.getTree());
    fields.set("value", builder.getDictionaryAttr({
                           builder.getNamedAttr("kind",
                                                builder.getStringAttr("bool")),
                           builder.getNamedAttr("value",
                                                builder.getBoolAttr(value)),
                       }));
    return ac::StaticExprAttr::get(context, fields.getDictionary(context));
  }
  // A static expression naming integer formal `name` of `owner`.
  static ac::StaticExprAttr formalReference(Case &current,
                                      llvm::StringRef owner,
                                      llvm::StringRef name) {
    MLIRContext *context = current.queue.getContext();
    Builder builder(context);
    NamedAttrList fields(current.one.getTree());
    fields.set("kind", builder.getStringAttr("reference"));
    fields.erase("value");
    fields.set("ref", builder.getDictionaryAttr({
                          builder.getNamedAttr(
                              "kind", builder.getStringAttr("parameter")),
                          builder.getNamedAttr(
                              "owner", FlatSymbolRefAttr::get(context, owner)),
                          builder.getNamedAttr("name",
                                               builder.getStringAttr(name)),
                      }));
    return ac::StaticExprAttr::get(context, fields.getDictionary(context));
  }
  // A literal tree with neither origin nor location, as the fixture itself
  // spells its table extent #five.
  static DictionaryAttr bareLiteral(MLIRContext *context, uint64_t value) {
    Builder builder(context);
    return builder.getDictionaryAttr({
        builder.getNamedAttr("kind", builder.getStringAttr("literal")),
        builder.getNamedAttr(
            "value", builder.getDictionaryAttr({
                         builder.getNamedAttr(
                             "kind", builder.getStringAttr("integer")),
                         builder.getNamedAttr(
                             "value",
                             ac::MathIntAttr::get(context,
                                                  unsignedNumber(value))),
                     })),
    });
  }
  static Type bits(Case &current, uint64_t width) {
    return ac::BitsType::get(current.queue.getContext(),
                             literal(current, unsignedNumber(width)));
  }
  static Type tableOf(Case &current, uint64_t extent, Type element) {
    MLIRContext *context = current.queue.getContext();
    return ac::TableType::get(
        context,
        ArrayAttr::get(context, {literal(current, unsignedNumber(extent))}),
        element);
  }
  static void setGeometry(Case &current, ac::StaticExprAttr depth,
                          ac::StaticExprAttr latency) {
    current.queue->setAttr("parameters",
                           current.builder.getArrayAttr({depth, latency}));
  }
  static void setDepth(Case &current, ac::StaticExprAttr depth) {
    setGeometry(current, depth,
                cast<ac::StaticExprAttr>(current.queue.getParameters()[1]));
  }
  // The owner's signature follows its block arguments and yield operands.
  static void updateSignature(ac::ModuleOp module) {
    Builder builder(module.getContext());
    auto &block = module.getBody().front();
    SmallVector<Type> results;
    for (Value value : cast<ac::YieldOp>(block.back()).getValues())
      results.push_back(value.getType());
    module->setAttr(
        "function_type",
        TypeAttr::get(builder.getFunctionType(block.getArgumentTypes(),
                                              results)));
  }
  // A constant of `type` inserted immediately before the queue.
  static Value constantBefore(Case &current, uint64_t value, Type type) {
    OperationState state(current.builder.getUnknownLoc(),
                         ac::BitsConstantOp::getOperationName());
    state.addTypes({type});
    state.addAttribute("value", literal(current, unsignedNumber(value)));
    current.builder.setInsertionPoint(current.queue);
    return current.builder.create(state)->getResult(0);
  }
  // The in_data / data payload becomes an n-bit scalar in pins and type
  // argument alike.
  static void setPayloadWidth(Case &current, uint64_t width) {
    Type payload = bits(current, width);
    current.module.getBody().front().getArgument(1).setType(payload);
    current.queue.getResult(2).setType(payload);
    current.queue->setAttr(
        "type_arguments",
        current.builder.getArrayAttr({TypeAttr::get(payload)}));
    updateSignature(current.module);
  }
  // The owner declares type formal `name` and the queue forwards it.
  static void makeGeneric(Case &current, llvm::StringRef name) {
    auto formal = ac::TypeParamType::get(
        current.queue.getContext(),
        FlatSymbolRefAttr::get(current.module.getSymNameAttr()),
        current.builder.getStringAttr(name));
    current.module->setAttr(
        "type_parameters",
        current.builder.getArrayAttr({current.builder.getStringAttr(name)}));
    current.module.getBody().front().getArgument(1).setType(formal);
    current.queue.getResult(2).setType(formal);
    current.queue->setAttr(
        "type_arguments",
        current.builder.getArrayAttr({TypeAttr::get(formal)}));
    updateSignature(current.module);
  }
  // Source-stage queue ownership annotations. No producer stamps them on the
  // final chain any more; checkQueue still validates them before final
  // lowering (ac.stage != "final").
  static void stampSourceStage(Case &current) {
    (*current.package)->setAttr("ac.stage",
                             current.builder.getStringAttr("source"));
  }
  // in_valid (input 2) drives push, out_ready (input 4) drives pop.
  static void stampUnbound(Case &current, llvm::StringRef direction,
                           bool flag = true) {
    current.queue->setAttr("ac.source_unbound_" + direction.str(),
                           current.builder.getBoolAttr(flag));
  }
  static void driveDirection(Case &current, llvm::StringRef direction,
                             uint64_t value) {
    unsigned pin = direction == "push" ? 2 : 4;
    current.queue->setOperand(
        pin, constantBefore(current, value,
                            current.queue.getInputs()[pin].getType()));
  }
  static DictionaryAttr payloadConstraint(Case &current, Type payload) {
    Builder builder(current.queue.getContext());
    return builder.getDictionaryAttr({
        builder.getNamedAttr("kind", builder.getStringAttr("hardware")),
        builder.getNamedAttr("type", TypeAttr::get(payload)),
        builder.getNamedAttr("source_kind",
                             builder.getStringAttr("fixed_bits")),
    });
  }
  static DictionaryAttr domainLessBooleanConstraint(Case &current,
                                                    Type payload) {
    Builder builder(current.queue.getContext());
    return builder.getDictionaryAttr({
        builder.getNamedAttr("kind", builder.getStringAttr("hardware")),
        builder.getNamedAttr("type", TypeAttr::get(payload)),
        builder.getNamedAttr("source_kind", builder.getStringAttr("boolean")),
    });
  }
  // A sibling "ac.collection" named like the queue.
  static void insertCollectionNamedQueue(Case &current) {
    current.builder.setInsertionPoint(current.queue);
    OperationState state(current.builder.getUnknownLoc(),
                         ac::CollectionOp::getOperationName());
    state.addTypes({tableOf(current, 5, bits(current, 1))});
    state.addAttributes({
        current.builder.getNamedAttr(
            "instance_name", current.builder.getStringAttr("queue")),
        current.builder.getNamedAttr(
            "callee",
            FlatSymbolRefAttr::get(current.queue.getContext(), kFifo.str())),
        current.builder.getNamedAttr("parameters",
                                     current.builder.getArrayAttr({})),
        current.builder.getNamedAttr("type_arguments",
                                     current.builder.getArrayAttr({})),
        current.builder.getNamedAttr(
            "shape",
            current.builder.getArrayAttr(
                {literal(current, unsignedNumber(5))})),
        current.builder.getNamedAttr("occurrence", current.queue.getOccurrence()),
    });
    current.builder.create(state);
  }

  template <class Function> LogicalResult capture(Function &&function) {
    diagnostics.clear();
    ScopedDiagnosticHandler handler(&context, [&](Diagnostic &error) {
      llvm::raw_string_ostream stream(diagnostics);
      error.print(stream);
      diagnostics += '\n';
      return success();
    });
    return function();
  }
  // Default bindings belong to the queue's lexical owner, as the pipeline
  // supplies them.
  LogicalResult run(Case &current, Entry entry, ac::HardwareBindings bindings) {
    if (!bindings.owner)
      bindings.owner = current.queue->getParentOp();
    ac::HardwareAnalysis analysis(*current.package);
    return capture([&]() -> LogicalResult {
      switch (entry) {
      case Entry::Queue:
        return analysis.verifyQueueOperation(current.queue, bindings,
                                             /*requireResolved=*/false);
      case Entry::Resolved:
        return success(
            succeeded(analysis.resolveQueue(current.queue, bindings)));
      case Entry::Instance:
        return analysis.verifyInstance(current.queue, bindings);
      case Entry::Dependencies:
        return analysis.analyzeModule(current.module);
      case Entry::Family:
        return analysis.analyzeModule(family(current));
      }
      return success();
    });
  }
  void expectAccepted(llvm::StringRef label, Case &current, Entry entry,
                      const Bind &bind = {}) {
    ac::HardwareBindings bindings;
    if (bind)
      bind(bindings, current);
    LogicalResult result = run(current, entry, bindings);
    EXPECT_TRUE(succeeded(result))
        << label.str() << ": unexpectedly rejected with\n"
        << diagnostics;
  }
  // The same, on a fresh clone carrying `prepare` and nothing else.
  void expectAccepted(llvm::StringRef label, const Prepare &prepare,
                      Entry entry, const Bind &bind = {}) {
    Case current(&context);
    ASSERT_NO_FATAL_FAILURE(open(current));
    if (prepare)
      prepare(current);
    expectAccepted(label, current, entry, bind);
  }
  void expectRejected(llvm::StringRef label, llvm::StringRef expected,
                      Case &current, Entry entry, const Bind &bind = {}) {
    ac::HardwareBindings bindings;
    if (bind)
      bind(bindings, current);
    LogicalResult result = run(current, entry, bindings);
    // Both halves matter: a later check may reject for a different reason.
    EXPECT_TRUE(failed(result))
        << label.str() << ": verification unexpectedly succeeded";
    EXPECT_NE(diagnostics.find(expected.str()), std::string::npos)
        << label.str() << ": expected '" << expected.str() << "' in the diagnostics";
  }
  // One contract. Control first: `prepare` alone on a fresh clone must pass
  // `entry`; then every mutation on top of it must fail with its exact text.
  void pins(Entry entry, ArrayRef<Mutation> mutations,
            const Prepare &prepare = {}, const Bind &bind = {}) {
    Case control(&context);
    ASSERT_NO_FATAL_FAILURE(open(control));
    if (prepare)
      prepare(control);
    expectAccepted("control: prepared fixture", control, entry, bind);
    for (const Mutation &mutation : mutations) {
      SCOPED_TRACE(mutation.label);
      Case current(&context);
      ASSERT_NO_FATAL_FAILURE(open(current));
      if (prepare)
        prepare(current);
      mutation.apply(current);
      expectRejected(mutation.label, mutation.expected, current, entry, bind);
    }
  }
  void expectFixtureAccepted(Entry entry) {
    expectAccepted("control: unmodified fixture", Prepare{}, entry);
  }
};

// ---------------------------------------------------------------- controls

TEST_F(StructuredQueueContractsTest, UnmodifiedFixtureResolvesItsConfiguration) {
  Case current(&context);
  ASSERT_NO_FATAL_FAILURE(open(current));
  for (Entry entry :
       {Entry::Queue, Entry::Resolved, Entry::Instance, Entry::Dependencies,
        Entry::Family})
    expectAccepted("unmodified fixture", current, entry);
  EXPECT_TRUE(diagnostics.empty()) << diagnostics;
  EXPECT_EQ(current.queue.getInstanceNameAttr().getValue(), "queue");

  ac::HardwareBindings bindings;
  bindings.owner = current.module;
  ac::HardwareAnalysis analysis(*current.package);
  auto config = analysis.resolveQueue(current.queue, bindings);
  ASSERT_TRUE(succeeded(config));
  EXPECT_EQ(config->depth, 1u);
  EXPECT_EQ(config->pointerWidth, 1u);
  EXPECT_EQ(config->countWidth, 1u);
  EXPECT_EQ(config->packedWidth, 1u);
  EXPECT_EQ(config->storageBitCount, 1u);
  EXPECT_EQ(config->availabilityLatency, 1u);
  EXPECT_EQ(config->timestampWidth, 0u);
  EXPECT_EQ(config->timingStorageBitCount, 0u);
  EXPECT_EQ(config->headReadLatency, 0u);
  EXPECT_FALSE(config->emptyFlow);
  EXPECT_EQ(config->readyPolicy, ac::QueueReadyPolicy::LocalOccupancy);
  EXPECT_EQ(config->readDuringWrite, current.builder.getStringAttr("old"));
  EXPECT_EQ(config->resetPolicy,
            current.builder.getStringAttr("sync_high_empty"));
  EXPECT_EQ(config->emptyData, current.builder.getStringAttr("zero"));
  EXPECT_EQ(config->tokenCardinality, 1u);
  EXPECT_TRUE(config->tokenShape.empty());
  EXPECT_TRUE(ac::areEquivalentHardwareTypes(
      config->payloadType, current.queue.getInputs()[3].getType()));

  // Delayed availability adds timing storage only: bit_width(L - 1) per slot
  // plus the timestamp, pointer and count planes.
  setGeometry(current, literal(current, unsignedNumber(5)),
              literal(current, unsignedNumber(3)));
  config = analysis.resolveQueue(current.queue, bindings);
  ASSERT_TRUE(succeeded(config));
  EXPECT_EQ(config->depth, 5u);
  EXPECT_EQ(config->pointerWidth, 3u);
  EXPECT_EQ(config->countWidth, 3u);
  EXPECT_EQ(config->packedWidth, 1u);
  EXPECT_EQ(config->storageBitCount, 5u);
  EXPECT_EQ(config->availabilityLatency, 3u);
  EXPECT_EQ(config->timestampWidth, 2u);
  EXPECT_EQ(config->timingStorageBitCount, 18u);
}

// ------------------------------------------------- placement and ownership

TEST_F(StructuredQueueContractsTest, QueueRequiresDirectModulePlacement) {
  const Mutation cases[] = {
      {"module body holding a second block",
       "queue requires direct module placement",
       [](Case &c) { c.module.getBody().push_back(new Block); }},
  };
  for (Entry entry : {Entry::Queue, Entry::Instance, Entry::Dependencies})
    pins(entry, cases);
}

TEST_F(StructuredQueueContractsTest, QueueRequiresANamedLexicalModuleOwner) {
  const Mutation cases[] = {
      {"owner sym_name emptied",
       "queue requires a named lexical module owner",
       [](Case &c) {
         c.module->setAttr("sym_name", c.builder.getStringAttr(""));
       }},
      {"owner sym_name removed",
       "queue requires a named lexical module owner",
       [](Case &c) { c.module->removeAttr("sym_name"); }},
  };
  for (Entry entry : {Entry::Queue, Entry::Instance, Entry::Dependencies})
    pins(entry, cases);
}

TEST_F(StructuredQueueContractsTest, QueueBindingsMustBelongToItsOwningModule) {
  struct Owner {
    const char *label;
    Bind bind;
  };
  const Owner owners[] = {
      {"bindings owned by queues.fixture.Family",
       [](ac::HardwareBindings &b, Case &c) { b.owner = family(c); }},
      {"bindings owned by the queue operation itself",
       [](ac::HardwareBindings &b, Case &c) { b.owner = c.queue; }},
  };
  for (Entry entry : {Entry::Queue, Entry::Resolved}) {
    SCOPED_TRACE(static_cast<int>(entry));
    expectFixtureAccepted(entry);
    for (const Owner &owner : owners) {
      SCOPED_TRACE(owner.label);
      Case current(&context);
      ASSERT_NO_FATAL_FAILURE(open(current));
      expectRejected(owner.label,
                      "queue bindings must belong to its owning module",
                      current, entry, owner.bind);
    }
  }
}

TEST_F(StructuredQueueContractsTest,
       QueueVerificationRequiresACanonicalFifoInstance) {
  const Mutation cases[] = {
      {"callee redirected to queues.fixture.Family",
       "queue verification requires a canonical FIFO instance",
       [](Case &c) {
         c.queue->setAttr(
             "callee",
             FlatSymbolRefAttr::get(c.queue.getContext(), kFamily.str()));
       }},
  };
  // Only the queue entry reports this text. The instance and dependency
  // entries bind the occurrence first: two static actuals against a callee
  // without formals is an arity mismatch, ahead of any queue-specific check.
  pins(Entry::Queue, cases);
  Case current(&context);
  ASSERT_NO_FATAL_FAILURE(open(current));
  cases[0].apply(current);
  expectRejected("callee redirected to queues.fixture.Family",
                 "instance parameter arity mismatch", current, Entry::Instance);
  expectRejected("callee redirected to queues.fixture.Family",
                 "instance parameter arity mismatch", current,
                 Entry::Dependencies);
}

TEST_F(StructuredQueueContractsTest,
       CanonicalFifoCannotDuplicateRetiredAuthority) {
  std::vector<Mutation> cases;
  for (llvm::StringRef retired :
       {"depth", "ready_policy", "availability_latency", "head_read_latency",
        "empty_flow", "read_during_write", "reset_policy", "empty_data"})
    cases.push_back(
        {retired.str() + " = true",
         "canonical FIFO configuration cannot duplicate retired '" +
             retired.str() + "' queue authority",
         [retired](Case &c) {
           c.queue->setAttr(retired, c.builder.getBoolAttr(true));
         }});
  cases.push_back({"depth = \"4\"",
                   "canonical FIFO configuration cannot duplicate retired "
                   "'depth' queue authority",
                   [](Case &c) {
                     c.queue->setAttr("depth", c.builder.getStringAttr("4"));
                   }});
  for (Entry entry : {Entry::Queue, Entry::Instance, Entry::Dependencies})
    pins(entry, cases);
  // The collection owner's dependency walk reaches the same queue.
  pins(Entry::Family, ArrayRef<Mutation>(cases).take_front(1));
}

TEST_F(StructuredQueueContractsTest, QueueRequiresFiveInputsAndFourOutputs) {
  const Mutation cases[] = {
      {"a sixth input", "queue requires five inputs and four outputs",
       [](Case &c) { c.queue->insertOperands(5, {c.queue.getInputs()[0]}); }},
  };
  // verifyInstance reports the signature arity first.
  for (Entry entry : {Entry::Queue, Entry::Dependencies})
    pins(entry, cases);
}

TEST_F(StructuredQueueContractsTest,
       CanonicalFifoRequiresItsTrustedBuiltinImport) {
  const Mutation cases[] = {
      {"builtin primitive_kind removed",
       "canonical FIFO requires its trusted builtin import",
       [](Case &c) { builtin(c)->removeAttr("primitive_kind"); }},
      {"builtin primitive_kind names fifo_downstream_pop",
       "canonical FIFO requires its trusted builtin import",
       [](Case &c) {
         builtin(c)->setAttr("primitive_kind",
                             c.builder.getStringAttr("fifo_downstream_pop"));
       }},
      {"builtin clock pin widened to two bits",
       "canonical FIFO requires its trusted builtin import",
       [](Case &c) {
         ac::ModuleImportOp imported = builtin(c);
         auto signature = imported.getFunctionType();
         SmallVector<Type> inputs(signature.getInputs()),
             results(signature.getResults());
         inputs[0] = bits(c, 2);
         imported->setAttr(
             "function_type",
             TypeAttr::get(c.builder.getFunctionType(inputs, results)));
       }},
      // Both mutations below would leave payload type T unbound. The import
      // schema check (verifyImport) rejects them before any binding is
      // consulted, which is what keeps
      // "canonical FIFO requires bound payload type T" unreachable.
      {"builtin declares no type formal",
       "canonical FIFO requires its trusted builtin import",
       [](Case &c) {
         builtin(c)->setAttr("type_parameters", c.builder.getArrayAttr({}));
       }},
      {"builtin declares type formal U instead of T",
       "canonical FIFO requires its trusted builtin import",
       [](Case &c) {
         builtin(c)->setAttr("type_parameters",
                             c.builder.getStrArrayAttr({"U"}));
       }},
  };
  pins(Entry::Queue, cases);
}

// ------------------------------------------------------------- names, sites

TEST_F(StructuredQueueContractsTest, QueueRequiresANonemptyInstanceName) {
  const Mutation cases[] = {
      {"instance_name emptied", "queue requires a nonempty instance_name",
       [](Case &c) {
         c.queue->setAttr("instance_name", c.builder.getStringAttr(""));
       }},
      {"instance_name removed", "queue requires a nonempty instance_name",
       [](Case &c) { c.queue->removeAttr("instance_name"); }},
      {"instance_name embeds a NUL byte",
       "queue requires a nonempty instance_name",
       [](Case &c) {
         c.queue->setAttr(
             "instance_name",
             c.builder.getStringAttr(llvm::StringRef("a\0b", 3)));
       }},
  };
  for (Entry entry : {Entry::Queue, Entry::Instance, Entry::Dependencies})
    pins(entry, cases);
}

TEST_F(StructuredQueueContractsTest, InstanceNameMustBeUniqueWithinParent) {
  const Mutation cases[] = {
      {"sibling instance reusing the name",
       "instance_name must be unique within parent",
       [](Case &c) {
         Operation *sibling = c.queue->clone();
         c.builder.setInsertionPointAfter(c.queue);
         c.builder.insert(sibling);
       }},
      {"sibling collection reusing the name",
       "instance_name must be unique within parent",
       [](Case &c) { insertCollectionNamedQueue(c); }},
  };
  for (Entry entry : {Entry::Queue, Entry::Instance, Entry::Dependencies})
    pins(entry, cases);
  // Instances and collections share one name space; another spelling of the
  // name, or an unrelated operation carrying it, does not collide.
  expectAccepted(
      "sibling instance under another name",
      [](Case &c) {
        Operation *sibling = c.queue->clone();
        sibling->setAttr("instance_name", c.builder.getStringAttr("other"));
        c.builder.setInsertionPointAfter(c.queue);
        c.builder.insert(sibling);
      },
      Entry::Queue);
  expectAccepted(
      "unrelated operation carrying the same instance_name",
      [](Case &c) {
        c.builder.setInsertionPoint(c.queue);
        OperationState state(c.builder.getUnknownLoc(),
                             ac::BitsConstantOp::getOperationName());
        state.addTypes({bits(c, 1)});
        state.addAttributes(
            {c.builder.getNamedAttr("value", c.one),
             c.builder.getNamedAttr("instance_name",
                                    c.builder.getStringAttr("queue"))});
        c.builder.create(state);
      },
      Entry::Queue);
}

TEST_F(StructuredQueueContractsTest, QueueOccurrenceRequiresADictionary) {
  const Mutation cases[] = {
      {"occurrence removed", "queue occurrence requires a dictionary",
       [](Case &c) { c.queue->removeAttr("occurrence"); }},
      {"occurrence replaced by a string",
       "queue occurrence requires a dictionary",
       [](Case &c) {
         c.queue->setAttr("occurrence", c.builder.getStringAttr("site"));
       }},
      {"occurrence emptied", "Occurrence must contain exactly 2 fields",
       [](Case &c) {
         c.queue->setAttr("occurrence", c.builder.getDictionaryAttr({}));
       }},
      {"occurrence site names queues.fixture.Family",
       "queue allocation occurrence definition does not match its canonical "
       "symbol",
       [](Case &c) {
         NamedAttrList occurrence(c.queue.getOccurrence());
         NamedAttrList site(
             c.queue.getOccurrence().getAs<DictionaryAttr>("site"));
         site.set("definition",
                  FlatSymbolRefAttr::get(c.queue.getContext(), kFamily.str()));
         occurrence.set("site", site.getDictionary(c.queue.getContext()));
         c.queue->setAttr("occurrence",
                          occurrence.getDictionary(c.queue.getContext()));
       }},
  };
  for (Entry entry : {Entry::Queue, Entry::Instance, Entry::Dependencies})
    pins(entry, cases);
}

// ------------------------------------------------------------- arguments

TEST_F(StructuredQueueContractsTest,
       OmittedQueueArgumentsReportTheMissingBindingFirst) {
  // The final-stage builtin declares no defaults, so the occurrence binding
  // rejects an omitted or non-expression actual before the configuration is
  // derived. That order is what shadows the explicit-argument diagnostic on
  // final packages.
  const Mutation cases[] = {
      {"only DEPTH supplied", "missing required static parameter",
       [](Case &c) {
         c.queue->setAttr(
             "parameters",
             c.builder.getArrayAttr({c.queue.getParameters()[0]}));
       }},
      {"both actuals omitted", "missing required static parameter",
       [](Case &c) {
         c.queue->setAttr("parameters", c.builder.getArrayAttr({}));
       }},
      {"integer attributes instead of expressions",
       "missing required static parameter",
       [](Case &c) {
         c.queue->setAttr(
             "parameters",
             c.builder.getArrayAttr(
                 {c.builder.getI64IntegerAttr(1),
                  c.builder.getI64IntegerAttr(1)}));
       }},
  };
  for (Entry entry : {Entry::Queue, Entry::Instance, Entry::Dependencies})
    pins(entry, cases);
}

TEST_F(StructuredQueueContractsTest,
       CanonicalFifoInstanceRequiresExplicitDepthAndLatencyArguments) {
  // The builtin catalog declares DEPTH = 2 and AVAILABILITY_LATENCY = 1 as
  // defaults, so the occurrence binding tolerates omitted actuals. The
  // configuration derivation still demands both explicitly.
  const Prepare catalogDefaults = [](Case &c) {
    builtin(c)->setAttr(
        "parameters",
        c.builder.getArrayAttr(
            {ac::getStaticParameterAttr(c.builder, "DEPTH",
                                        literal(c, unsignedNumber(2))),
             ac::getStaticParameterAttr(
                 c.builder, "AVAILABILITY_LATENCY",
                 literal(c, unsignedNumber(1)))}));
  };
  {
    // Control: the defaulted import stays a schema-valid trusted builtin.
    Case current(&context);
    ASSERT_NO_FATAL_FAILURE(open(current));
    catalogDefaults(current);
    ac::HardwareAnalysis analysis(*current.package);
    EXPECT_TRUE(succeeded(analysis.verifyImport(builtin(current))));
    expectAccepted("builtin with catalog defaults", current, Entry::Queue);
  }
  const Mutation cases[] = {
      {"only DEPTH supplied",
       "canonical FIFO instance requires explicit DEPTH and "
       "AVAILABILITY_LATENCY arguments",
       [](Case &c) {
         c.queue->setAttr(
             "parameters",
             c.builder.getArrayAttr({c.queue.getParameters()[0]}));
       }},
      {"only AVAILABILITY_LATENCY supplied",
       "canonical FIFO instance requires explicit DEPTH and "
       "AVAILABILITY_LATENCY arguments",
       [](Case &c) {
         c.queue->setAttr(
             "parameters",
             c.builder.getArrayAttr({c.queue.getParameters()[1]}));
       }},
      {"both actuals omitted",
       "canonical FIFO instance requires explicit DEPTH and "
       "AVAILABILITY_LATENCY arguments",
       [](Case &c) {
         c.queue->setAttr("parameters", c.builder.getArrayAttr({}));
       }},
  };
  for (Entry entry : {Entry::Queue, Entry::Instance, Entry::Dependencies})
    pins(entry, cases, catalogDefaults);
}

TEST_F(StructuredQueueContractsTest,
       QueueConfigurationDerivationRequiresCanonicalArguments) {
  Case current(&context);
  ASSERT_NO_FATAL_FAILURE(open(current));
  // Through verifyQueueOperation the occurrence binding rejects these forms
  // first ("missing required static parameter"); the derivation that owns the
  // diagnostics below is public in its own right.
  const auto derive = [&](ArrayAttr parameters) {
    return capture([&] {
      return success(succeeded(ac::getQueueConfiguration(
          current.queue.getCalleeAttr(), parameters, current.queue)));
    });
  };
  const auto expectDerivationRejected = [&](llvm::StringRef label, ArrayAttr parameters,
                                  llvm::StringRef expected) {
    SCOPED_TRACE(label.str());
    LogicalResult result = derive(parameters);
    EXPECT_TRUE(failed(result)) << label.str() << ": unexpectedly derived";
    EXPECT_NE(diagnostics.find(expected.str()), std::string::npos)
        << label.str() << ": expected '" << expected.str() << "' in the diagnostics";
  };

  // Control: the derivation reproduces the implicit configuration of the
  // instance, and the instance overload agrees with the explicit one.
  ArrayAttr pair = current.builder.getArrayAttr({current.one, current.one});
  auto derived =
      ac::getQueueConfiguration(current.queue.getCalleeAttr(), pair, current.queue);
  ASSERT_TRUE(succeeded(derived));
  EXPECT_TRUE(diagnostics.empty()) << diagnostics;
  EXPECT_EQ(derived->getAs<ac::StaticExprAttr>("depth"), current.one);
  EXPECT_EQ(derived->getAs<StringAttr>("ready_policy"),
            current.builder.getStringAttr("local_occupancy"));
  EXPECT_EQ(derived->getAs<BoolAttr>("empty_flow"),
            current.builder.getBoolAttr(false));
  EXPECT_EQ(derived->getAs<StringAttr>("read_during_write"),
            current.builder.getStringAttr("old"));
  EXPECT_EQ(derived->getAs<StringAttr>("reset_policy"),
            current.builder.getStringAttr("sync_high_empty"));
  EXPECT_EQ(derived->getAs<StringAttr>("empty_data"),
            current.builder.getStringAttr("zero"));
  auto fromInstance = ac::getQueueConfiguration(current.queue);
  ASSERT_TRUE(succeeded(fromInstance));
  EXPECT_EQ(*fromInstance, *derived);

  constexpr llvm::StringLiteral explicitArguments =
      "canonical FIFO instance requires explicit DEPTH and "
      "AVAILABILITY_LATENCY arguments";
  expectDerivationRejected("one argument",
                 current.builder.getArrayAttr({current.one}),
                 explicitArguments);
  expectDerivationRejected("no arguments", current.builder.getArrayAttr({}),
                 explicitArguments);
  expectDerivationRejected(
      "three arguments",
      current.builder.getArrayAttr({current.one, current.one, current.one}),
      explicitArguments);
  expectDerivationRejected("absent parameter list", ArrayAttr(), explicitArguments);
  expectDerivationRejected("integer attributes instead of expressions",
                 current.builder.getArrayAttr(
                     {current.builder.getI64IntegerAttr(1),
                      current.builder.getI64IntegerAttr(1)}),
                 "canonical FIFO arguments require StaticExpr values");
  expectDerivationRejected(
      "DEPTH literal without source provenance",
      current.builder.getArrayAttr(
          {ac::StaticExprAttr::get(&context, bareLiteral(&context, 3)),
           current.one}),
      "canonical FIFO DEPTH requires source provenance");

  const auto expectRejectedCallee = [&](llvm::StringRef label,
                                        FlatSymbolRefAttr callee,
                                        llvm::StringRef expected) {
    SCOPED_TRACE(label.str());
    LogicalResult result = capture([&] {
      return success(
          succeeded(ac::getQueueConfiguration(callee, pair, current.queue)));
    });
    EXPECT_TRUE(failed(result)) << label.str() << ": unexpectedly derived";
    EXPECT_NE(diagnostics.find(expected.str()), std::string::npos)
        << label.str() << ": expected '" << expected.str() << "' in the diagnostics";
  };
  expectRejectedCallee("non-FIFO callee",
                       FlatSymbolRefAttr::get(&context, kFamily.str()),
                       "queue configuration requires a canonical FIFO callee");
  expectRejectedCallee("absent callee", FlatSymbolRefAttr(),
                       "queue configuration requires a canonical FIFO callee");
  {
    // The instance overload recognizes canonical FIFOs by their callee.
    Operation *ordinary = current.queue->clone();
    ordinary->setAttr(
        "callee", FlatSymbolRefAttr::get(&context, kFamily.str()));
    LogicalResult result = capture([&] {
      return success(
          succeeded(ac::getQueueConfiguration(cast<ac::InstanceOp>(ordinary))));
    });
    ordinary->destroy();
    EXPECT_TRUE(failed(result));
    EXPECT_NE(diagnostics.find("queue configuration requires a canonical "
                              "FIFO instance"),
              std::string::npos)
        << diagnostics;
  }
}

// ------------------------------------------- source-stage ownership flags

TEST_F(StructuredQueueContractsTest, SourceQueueDirectionFlagRequiresBoolTrue) {
  const Mutation cases[] = {
      {"ac.source_unbound_pop = false",
       "ac.source_unbound_pop requires BoolAttr true",
       [](Case &c) { stampUnbound(c, "pop", false); }},
      {"ac.source_unbound_pop = \"true\"",
       "ac.source_unbound_pop requires BoolAttr true",
       [](Case &c) {
         c.queue->setAttr("ac.source_unbound_pop",
                          c.builder.getStringAttr("true"));
       }},
      {"ac.source_unbound_push = false",
       "ac.source_unbound_push requires BoolAttr true",
       [](Case &c) { stampUnbound(c, "push", false); }},
  };
  pins(Entry::Queue, cases, stampSourceStage);
}

TEST_F(StructuredQueueContractsTest,
       UnboundSourceQueueDirectionRequiresAZeroPlaceholder) {
  const Mutation cases[] = {
      {"pop direction left on its block argument",
       "unbound source queue direction requires a zero placeholder",
       [](Case &c) { stampUnbound(c, "pop"); }},
      {"pop direction driven by constant one",
       "unbound source queue direction requires a zero placeholder",
       [](Case &c) {
         stampUnbound(c, "pop");
         driveDirection(c, "pop", 1);
       }},
      {"push direction left on its block argument",
       "unbound source queue direction requires a zero placeholder",
       [](Case &c) { stampUnbound(c, "push"); }},
      {"push direction driven by constant one",
       "unbound source queue direction requires a zero placeholder",
       [](Case &c) {
         stampUnbound(c, "push");
         driveDirection(c, "push", 1);
       }},
  };
  pins(Entry::Queue, cases, stampSourceStage);
}

TEST_F(StructuredQueueContractsTest,
       SourceQueueRequiresItsDeclaredPayloadConstraint) {
  // A complete source-stage binding: unbound pop direction, zero placeholder
  // and the declared payload constraint.
  const Prepare boundPop = [](Case &c) {
    stampSourceStage(c);
    stampUnbound(c, "pop");
    driveDirection(c, "pop", 0);
    c.queue->setAttr("ac.payload_constraint",
                     payloadConstraint(c, c.queue.getOutputs()[2].getType()));
  };
  const Mutation cases[] = {
      {"bound direction without a constraint",
       "source queue requires its declared payload constraint",
       [](Case &c) { c.queue->removeAttr("ac.payload_constraint"); }},
      {"bound direction with a non-dictionary constraint",
       "source queue requires its declared payload constraint",
       [](Case &c) {
         c.queue->setAttr("ac.payload_constraint",
                          c.builder.getStringAttr("bits"));
       }},
      {"bound direction with a constraint for two bits",
       "source queue requires its declared payload constraint",
       [](Case &c) {
         c.queue->setAttr("ac.payload_constraint",
                          payloadConstraint(c, bits(c, 2)));
       }},
      {"bound direction with a domain-less Boolean constraint",
       "source queue requires its declared payload constraint",
       [](Case &c) {
         c.queue->setAttr(
             "ac.payload_constraint",
             domainLessBooleanConstraint(c, c.queue.getOutputs()[2].getType()));
       }},
      {"constraint alone with a non-dictionary value",
       "source queue requires its declared payload constraint",
       [](Case &c) {
         c.queue->removeAttr("ac.source_unbound_pop");
         c.queue->setAttr("ac.payload_constraint",
                          c.builder.getStringAttr("bits"));
       }},
  };
  pins(Entry::Queue, cases, boundPop);
  // The constraint grammar itself belongs to the shared source-call
  // constraint verifier, which reports ahead of the queue's summary text.
  const Mutation grammar[] = {
      {"constraint type disagrees with the queue payload",
       "queue payload hardware constraint disagrees with its physical type",
       [](Case &c) {
         c.queue->setAttr("ac.payload_constraint",
                          payloadConstraint(c, bits(c, 2)));
       }},
      {"Boolean constraint without its logical domain",
       "queue payload hardware constraint fields or type scope are invalid",
       [](Case &c) {
         c.queue->setAttr(
             "ac.payload_constraint",
             domainLessBooleanConstraint(c, c.queue.getOutputs()[2].getType()));
       }},
  };
  pins(Entry::Queue, grammar, boundPop);
  // A valid constraint needs no unbound direction, and push accepts the same
  // contract as pop.
  expectAccepted(
      "valid constraint without an unbound direction",
      [](Case &c) {
        stampSourceStage(c);
        c.queue->setAttr("ac.payload_constraint",
                         payloadConstraint(c, c.queue.getOutputs()[2].getType()));
      },
      Entry::Queue);
  expectAccepted(
      "valid push binding",
      [](Case &c) {
        stampSourceStage(c);
        stampUnbound(c, "push");
        driveDirection(c, "push", 0);
        c.queue->setAttr("ac.payload_constraint",
                         payloadConstraint(c, c.queue.getOutputs()[2].getType()));
      },
      Entry::Queue);
}

TEST_F(StructuredQueueContractsTest,
       SourceQueueOwnershipAnnotationsCannotSurviveFinalLowering) {
  const Mutation cases[] = {
      {"source-unbound pop direction with zero placeholder and constraint",
       "source queue ownership annotations cannot survive final lowering",
       [](Case &c) {
         stampUnbound(c, "pop");
         driveDirection(c, "pop", 0);
         c.queue->setAttr("ac.payload_constraint",
                          payloadConstraint(c, c.queue.getOutputs()[2].getType()));
       }},
      {"payload constraint alone",
       "source queue ownership annotations cannot survive final lowering",
       [](Case &c) {
         c.queue->setAttr("ac.payload_constraint",
                          payloadConstraint(c, c.queue.getOutputs()[2].getType()));
       }},
  };
  // The unmodified fixture is a final package (ac.stage = "final").
  pins(Entry::Queue, cases);
  // The same annotations are legal before final lowering.
  expectAccepted(
      "the same annotation before final lowering",
      [](Case &c) {
        stampSourceStage(c);
        stampUnbound(c, "pop");
        driveDirection(c, "pop", 0);
        c.queue->setAttr("ac.payload_constraint",
                         payloadConstraint(c, c.queue.getOutputs()[2].getType()));
      },
      Entry::Queue);
}

// ---------------------------------------------------------------- geometry

TEST_F(StructuredQueueContractsTest,
       QueueDepthAndLatencyMustBePositiveAndFitU64) {
  const Mutation cases[] = {
      {"depth = 0", "queue depth must be positive and fit u64",
       [](Case &c) { setDepth(c, literal(c, unsignedNumber(0))); }},
      {"depth = -1", "queue depth must be positive and fit u64",
       [](Case &c) { setDepth(c, literal(c, negativeNumber(-1))); }},
      {"depth = 2^64", "queue depth must be positive and fit u64",
       [](Case &c) {
         setDepth(c, literal(c, hugeNumber("18446744073709551616")));
       }},
      {"availability_latency = 0",
       "queue availability_latency must be positive and fit u64",
       [&](Case &c) {
         setGeometry(c, cast<ac::StaticExprAttr>(c.queue.getParameters()[0]),
                     literal(c, unsignedNumber(0)));
       }},
      {"availability_latency = -1",
       "queue availability_latency must be positive and fit u64",
       [&](Case &c) {
         setGeometry(c, cast<ac::StaticExprAttr>(c.queue.getParameters()[0]),
                     literal(c, negativeNumber(-1)));
       }},
      {"availability_latency = 2^64",
       "queue availability_latency must be positive and fit u64",
       [&](Case &c) {
         setGeometry(c, cast<ac::StaticExprAttr>(c.queue.getParameters()[0]),
                     literal(c, hugeNumber("18446744073709551616")));
       }},
  };
  for (Entry entry : {Entry::Queue, Entry::Resolved, Entry::Dependencies})
    pins(entry, cases);
}

TEST_F(StructuredQueueContractsTest,
       QueueLogicalTimingStorageBitCountOverflowsU64) {
  const Mutation cases[] = {
      {"depth = 2^64-1 with availability_latency = 3",
       "queue logical timing storage bit count overflows u64",
       [](Case &c) {
         setGeometry(c, literal(c, unsignedNumber(UINT64_MAX)),
                     literal(c, unsignedNumber(3)));
       }},
      {"depth = 2^64-1 with availability_latency = 2",
       "queue logical timing storage bit count overflows u64",
       [](Case &c) {
         setGeometry(c, literal(c, unsignedNumber(UINT64_MAX)),
                     literal(c, unsignedNumber(2)));
       }},
  };
  for (Entry entry : {Entry::Queue, Entry::Resolved})
    pins(entry, cases);
  // Latency one stores no timestamps, so the largest depth still fits.
  expectAccepted(
      "depth = 2^64-1 with availability_latency = 1",
      [](Case &c) {
        setGeometry(c, literal(c, unsignedNumber(UINT64_MAX)),
                    literal(c, unsignedNumber(1)));
      },
      Entry::Resolved);
}

TEST_F(StructuredQueueContractsTest, QueueLogicalStorageBitCountOverflowsU64) {
  const Prepare twoBitPayload = [](Case &c) { setPayloadWidth(c, 2); };
  const Mutation cases[] = {
      {"depth = 2^64-1", "queue logical storage bit count overflows u64",
       [](Case &c) { setDepth(c, literal(c, unsignedNumber(UINT64_MAX))); }},
  };
  for (Entry entry : {Entry::Queue, Entry::Resolved})
    pins(entry, cases, twoBitPayload);

  // Payload and timing storage are summed before allocation. Only the
  // unresolved verification reaches that sum for a symbolic payload.
  const Prepare symbolic = [](Case &c) { makeGeneric(c, "T"); };
  const Bind oneBit = [](ac::HardwareBindings &b, Case &c) {
    b.types["T"] = bits(c, 1);
  };
  const Mutation combined[] = {
      {"depth = 2^63 with availability_latency = 2",
       "queue combined logical storage bit count overflows u64",
       [](Case &c) {
         setGeometry(c, literal(c, hugeNumber("9223372036854775808")),
                     literal(c, unsignedNumber(2)));
       }},
  };
  pins(Entry::Queue, combined, symbolic, oneBit);
  expectAccepted(
      "depth = 2^63 with availability_latency = 1",
      [](Case &c) {
        setGeometry(c, literal(c, hugeNumber("9223372036854775808")),
                    literal(c, unsignedNumber(1)));
      },
      Entry::Queue, oneBit);
}

// ----------------------------------------------------------------- pin types

TEST_F(StructuredQueueContractsTest, QueueControlsMustHaveWidthOne) {
  const Mutation cases[] = {
      {"clock input widened to two bits",
       "queue controls must have width one",
       [](Case &c) { c.queue->setOperand(0, constantBefore(c, 0, bits(c, 2))); }},
      {"reset input widened to two bits", "queue controls must have width one",
       [](Case &c) { c.queue->setOperand(1, constantBefore(c, 0, bits(c, 2))); }},
      {"in_valid input widened to two bits",
       "queue controls must have width one",
       [](Case &c) { c.queue->setOperand(2, constantBefore(c, 0, bits(c, 2))); }},
      {"out_ready input widened to two bits",
       "queue controls must have width one",
       [](Case &c) { c.queue->setOperand(4, constantBefore(c, 0, bits(c, 2))); }},
      {"ready output widened to two bits",
       "queue controls must have width one",
       [](Case &c) {
         c.queue.getResult(0).setType(bits(c, 2));
         updateSignature(c.module);
       }},
      {"valid output widened to two bits",
       "queue controls must have width one",
       [](Case &c) {
         c.queue.getResult(1).setType(bits(c, 2));
         updateSignature(c.module);
       }},
      {"local_capacity output widened to two bits",
       "queue controls must have width one",
       [](Case &c) {
         c.queue.getResult(3).setType(bits(c, 2));
         updateSignature(c.module);
       }},
  };
  for (Entry entry : {Entry::Queue, Entry::Dependencies})
    pins(entry, cases);
}

TEST_F(StructuredQueueContractsTest, QueueControlsMustBeBits) {
  const Mutation cases[] = {
      {"clock input replaced by a table", "queue controls must be bits",
       [](Case &c) {
         BlockArgument bank = c.module.getBody().front().addArgument(
             tableOf(c, 5, bits(c, 1)), c.builder.getUnknownLoc());
         c.queue->setOperand(0, bank);
         updateSignature(c.module);
       }},
  };
  for (Entry entry : {Entry::Queue, Entry::Dependencies})
    pins(entry, cases);
}

TEST_F(StructuredQueueContractsTest,
       QueueInputAndOutputPayloadTypesMustMatch) {
  const Mutation cases[] = {
      {"data output widened to two bits",
       "queue input and output payload types must match",
       [](Case &c) {
         c.queue.getResult(2).setType(bits(c, 2));
         updateSignature(c.module);
       }},
      {"in_data input widened to two bits",
       "queue input and output payload types must match",
       [](Case &c) {
         c.module.getBody().front().getArgument(1).setType(bits(c, 2));
         updateSignature(c.module);
       }},
  };
  for (Entry entry : {Entry::Queue, Entry::Dependencies})
    pins(entry, cases);
}

TEST_F(StructuredQueueContractsTest,
       CanonicalFifoPayloadPinsMustMatchBoundT) {
  const Mutation cases[] = {
      {"type argument names two bits",
       "canonical FIFO payload pins must match bound T",
       [](Case &c) {
         c.queue->setAttr(
             "type_arguments",
             c.builder.getArrayAttr({TypeAttr::get(bits(c, 2))}));
       }},
  };
  for (Entry entry : {Entry::Queue, Entry::Resolved, Entry::Dependencies})
    pins(entry, cases);
}

// ------------------------------------------------------------ payload formals

TEST_F(StructuredQueueContractsTest, QueuePayloadRequiresAResolvedFiniteType) {
  const Prepare symbolic = [](Case &c) { makeGeneric(c, "T"); };
  const Bind oneBit = [](ac::HardwareBindings &b, Case &c) {
    b.types["T"] = bits(c, 1);
  };
  const Bind table = [](ac::HardwareBindings &b, Case &c) {
    b.types["T"] = tableOf(c, 5, bits(c, 1));
  };
  // Control: a bound formal resolves, as a scalar or as one Table token.
  for (Entry entry : {Entry::Queue, Entry::Resolved})
    pins(entry, {}, symbolic, oneBit);
  pins(Entry::Resolved, {}, symbolic, table);
  {
    // An unbound formal defers under the unresolved verification and fails
    // closed under resolution.
    Case current(&context);
    ASSERT_NO_FATAL_FAILURE(open(current));
    makeGeneric(current, "T");
    expectAccepted("unbound payload formal", current, Entry::Queue);
    expectRejected("unbound payload formal",
                   "queue payload requires a resolved finite type", current,
                   Entry::Resolved);
  }
  {
    // A Table payload keeps its token geometry.
    Case current(&context);
    ASSERT_NO_FATAL_FAILURE(open(current));
    makeGeneric(current, "T");
    ac::HardwareBindings bindings;
    bindings.owner = current.module;
    bindings.types["T"] = tableOf(current, 5, bits(current, 1));
    ac::HardwareAnalysis analysis(*current.package);
    auto config = analysis.resolveQueue(current.queue, bindings);
    ASSERT_TRUE(succeeded(config));
    EXPECT_EQ(config->packedWidth, 5u);
    EXPECT_EQ(config->storageBitCount, 5u);
    EXPECT_EQ(config->tokenCardinality, 5u);
    ASSERT_EQ(config->tokenShape.size(), 1u);
    EXPECT_EQ(config->tokenShape[0], 5u);
  }
}

TEST_F(StructuredQueueContractsTest,
       QueueStaticSyntaxMustNameAnIntegerFormalOfItsOwningModule) {
  const Mutation cases[] = {
      {"DEPTH names a formal of queues.fixture.Family",
       "hardware static reference must name an integer formal of its owning "
       "module",
       [](Case &c) { setDepth(c, formalReference(c, kFamily.str(), "D")); }},
      {"DEPTH names an undeclared formal of its own module",
       "hardware static reference must name an integer formal of its owning "
       "module",
       [](Case &c) { setDepth(c, formalReference(c, kFifo.str(), "D")); }},
  };
  for (Entry entry : {Entry::Queue, Entry::Resolved, Entry::Dependencies})
    pins(entry, cases);
  // A declared formal is legal syntax: it defers while unbound under the
  // unresolved verification, fails closed under resolution, and resolves once
  // the occurrence binds it.
  const Prepare declared = [](Case &c) {
    c.module->setAttr(
        "parameters",
        c.builder.getArrayAttr({ac::getStaticParameterAttr(c.builder, "D")}));
    setDepth(c, formalReference(c, kFifo.str(), "D"));
  };
  pins(Entry::Queue, {}, declared);
  const Bind boundToThree = [](ac::HardwareBindings &b, Case &c) {
    b.integers["D"] = ac::MathIntAttr::get(c.queue.getContext(),
                                           unsignedNumber(3));
  };
  pins(Entry::Resolved, {}, declared, boundToThree);
  {
    Case current(&context);
    ASSERT_NO_FATAL_FAILURE(open(current));
    declared(current);
    expectRejected("unbound declared formal",
                   "unresolved hardware static expression", current,
                   Entry::Resolved);
    ac::HardwareBindings bindings;
    bindings.owner = current.module;
    boundToThree(bindings, current);
    ac::HardwareAnalysis analysis(*current.package);
    auto config = analysis.resolveQueue(current.queue, bindings);
    ASSERT_TRUE(succeeded(config));
    EXPECT_EQ(config->depth, 3u);
  }
}

// ------------------------------------------------- configuration dictionaries

TEST_F(StructuredQueueContractsTest,
       ForgedQueueConfigurationMustAgreeWithTheDerivedOne) {
  Case current(&context);
  ASSERT_NO_FATAL_FAILURE(open(current));
  auto derived = ac::getQueueConfiguration(current.queue);
  ASSERT_TRUE(succeeded(derived));
  const auto verify = [&](DictionaryAttr config) {
    return capture([&] {
      return ac::verifySourceQueueConfiguration(
          current.module, config, current.queue.getOutputs()[2].getType(),
          current.queue);
    });
  };
  // Control: the derived configuration itself is accepted, silently.
  EXPECT_TRUE(succeeded(verify(*derived))) << diagnostics;
  EXPECT_TRUE(diagnostics.empty()) << diagnostics;

  Builder builder(&context);
  const auto forged = [&](llvm::StringRef label, llvm::StringRef expected,
                          llvm::function_ref<void(NamedAttrList &)> change) {
    SCOPED_TRACE(label.str());
    NamedAttrList fields(*derived);
    change(fields);
    LogicalResult result = verify(fields.getDictionary(&context));
    EXPECT_TRUE(failed(result)) << label.str() << ": unexpectedly accepted";
    EXPECT_NE(diagnostics.find(expected.str()), std::string::npos)
        << label.str() << ": expected '" << expected.str() << "' in the diagnostics";
  };
  forged("ready_policy = x",
         "queue ready_policy must be local_occupancy or downstream_pop",
         [&](NamedAttrList &f) {
           f.set("ready_policy", builder.getStringAttr("x"));
         });
  forged("empty_flow = true", "queue requires empty_flow=false",
         [&](NamedAttrList &f) { f.set("empty_flow", builder.getBoolAttr(true)); });
  forged("read_during_write = new", "queue requires read_during_write='old'",
         [&](NamedAttrList &f) {
           f.set("read_during_write", builder.getStringAttr("new"));
         });
  forged("reset_policy = async",
         "queue requires reset_policy='sync_high_empty'",
         [&](NamedAttrList &f) {
           f.set("reset_policy", builder.getStringAttr("async"));
         });
  forged("empty_data = x", "queue requires empty_data='zero'",
         [&](NamedAttrList &f) {
           f.set("empty_data", builder.getStringAttr("x"));
         });
  forged("head_read_latency = 1", "queue head_read_latency must equal zero",
         [&](NamedAttrList &f) {
           f.set("head_read_latency", literal(current, unsignedNumber(1)));
         });
  forged("head_read_latency = -1",
         "queue head_read_latency must be nonnegative and fit u64",
         [&](NamedAttrList &f) {
           f.set("head_read_latency", literal(current, negativeNumber(-1)));
         });
  forged("head_read_latency = Boolean attribute",
         "queue head_read_latency requires a scoped StaticExpr",
         [&](NamedAttrList &f) {
           f.set("head_read_latency", builder.getBoolAttr(false));
         });
  forged("depth = Boolean attribute",
         "queue depth requires a scoped StaticExpr",
         [&](NamedAttrList &f) { f.set("depth", builder.getBoolAttr(true)); });
  forged("depth = Boolean literal", "queue depth requires an integer",
         [&](NamedAttrList &f) { f.set("depth", boolean(current, true)); });
  forged("depth = 0", "queue depth must be positive and fit u64",
         [&](NamedAttrList &f) {
           f.set("depth", literal(current, unsignedNumber(0)));
         });
  forged("depth = 2^64", "queue depth must be positive and fit u64",
         [&](NamedAttrList &f) {
           f.set("depth",
                 literal(current, hugeNumber("18446744073709551616")));
         });
  forged("availability_latency = Boolean attribute",
         "queue availability_latency requires a scoped StaticExpr",
         [&](NamedAttrList &f) {
           f.set("availability_latency", builder.getBoolAttr(true));
         });
  forged("availability_latency = 0",
         "queue availability_latency must be positive and fit u64",
         [&](NamedAttrList &f) {
           f.set("availability_latency", literal(current, unsignedNumber(0)));
         });
  forged("depth = 2^64-1 with availability_latency = 3",
         "queue logical timing storage bit count overflows u64",
         [&](NamedAttrList &f) {
           f.set("depth", literal(current, unsignedNumber(UINT64_MAX)));
           f.set("availability_latency", literal(current, unsignedNumber(3)));
         });
  forged("depth names another module's formal",
         "hardware static reference must name an integer formal of its owning "
         "module",
         [&](NamedAttrList &f) {
           f.set("depth", formalReference(current, kFamily.str(), "D"));
         });
  forged("field renamed", "queue configuration is missing depth",
         [&](NamedAttrList &f) {
           Attribute depth = f.get("depth");
           f.erase("depth");
           f.set("Depth", depth);
         });
  forged("extra field", "queue configuration has invalid fields",
         [&](NamedAttrList &f) { f.set("extra", builder.getUnitAttr()); });

  const auto expectPayloadRejected = [&](llvm::StringRef label, Type payload,
                                         llvm::StringRef expected) {
    SCOPED_TRACE(label.str());
    LogicalResult result =
        capture([&] { return ac::verifySourceQueueConfiguration(
                         current.module, *derived, payload, current.queue); });
    EXPECT_TRUE(failed(result)) << label.str() << ": unexpectedly accepted";
    EXPECT_NE(diagnostics.find(expected.str()), std::string::npos)
        << label.str() << ": expected '" << expected.str() << "' in the diagnostics";
  };
  expectPayloadRejected("non-hardware payload type", builder.getIntegerType(8),
                        "queue requires finite hardware payload types");
  expectPayloadRejected(
      "payload formal owned by another module",
      ac::TypeParamType::get(&context,
                             FlatSymbolRefAttr::get(&context, kFamily.str()),
                             builder.getStringAttr("T")),
      "wire type parameter must belong to its declaring module");
  {
    SCOPED_TRACE("absent configuration");
    LogicalResult result = capture([&] {
      return ac::verifySourceQueueConfiguration(
          current.module, DictionaryAttr(),
          current.queue.getOutputs()[2].getType(), current.queue);
    });
    EXPECT_TRUE(failed(result));
    EXPECT_NE(diagnostics.find("queue configuration has invalid fields"),
              std::string::npos)
        << diagnostics;
  }
}
} // namespace
