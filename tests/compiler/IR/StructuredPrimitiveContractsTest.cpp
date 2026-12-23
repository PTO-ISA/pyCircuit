#ifndef PYCIRCUIT_TEST_REPO_ROOT
#define PYCIRCUIT_TEST_REPO_ROOT "/root/pycircuit-review-9215.A7k2Qx/source"
#endif
// Independent primitive and instance binding contracts of the hardware
// analysis.
//
// The deleted tests pinned these diagnostics on the retired source-stage
// representation (QueueContractsTest.cpp, TransactionSurfaceTiersTest.cpp).
// The checks still exist in compiler/lib/Dialect/ACIR/HardwareAnalysis.cpp;
// this file pins them on the Structured final fixture, on primitives built as
// the builtin catalog declares them, and on checked Table reads.
#include "pycircuit/Dialect/ACIR/ACIRDialect.h"
#include "pycircuit/Dialect/ACIR/ACIROps.h"
#include "pycircuit/Dialect/ACIR/HardwareAnalysis.h"
#include "pycircuit/Dialect/ACIR/HWIRPackageValidation.h"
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
#include <filesystem>
#include <functional>
#include <iterator>
#include <string>
#include <vector>

namespace {
namespace ac = acir::ac;
using namespace mlir;

// A final FIFO leaf and the family that collects it.
constexpr llvm::StringLiteral kFixturePath =
    "tests/system/fixtures/source_system/queue_geometry_final.mlir";
constexpr llvm::StringLiteral kFifo = "queues.fixture.Fifo";
constexpr llvm::StringLiteral kFamily = "queues.fixture.Family";

llvm::APSInt unsignedNumber(uint64_t value) {
  return llvm::APSInt::getUnsigned(value);
}

class StructuredPrimitiveContractsTest : public ::testing::Test {
protected:
  // How one instance is examined.
  //   Bind:   HardwareAnalysis::bindInstance, the binding alone.
  //   Verify: HardwareAnalysis::verifyInstance: occurrence binding followed
  //           by the primitive and signature contracts.
  enum class Entry { Bind, Verify };

  // One private clone of the fixture; additions never leak between cases.
  struct Case {
    explicit Case(MLIRContext *context) : builder(context) {}
    OwningOpRef<mlir::ModuleOp> owned;
    mlir::ModuleOp package;
    ac::ModuleOp leaf;       // queues.fixture.Fifo
    ac::ModuleOp family;     // queues.fixture.Family
    ac::InstanceOp queue;    // Fifo's canonical FIFO instance
    ac::CollectionOp lanes;  // Family's collection of Fifo
    ac::InstanceOp extra;    // the instance a test adds
    ac::StaticExprAttr one;  // the fixture's #one literal (valid provenance)
    OpBuilder builder;
  };
  struct Mutation {
    std::string label;
    std::string expected;
    std::function<void(Case &)> apply;
  };
  using Prepare = std::function<void(Case &)>;
  using Pick = Operation *(*)(Case &);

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
    current.owned = cast<mlir::ModuleOp>(reference->clone());
    current.package = *current.owned;
    Operation *leaf =
        SymbolTable::lookupSymbolIn(current.package, kFifo.str());
    Operation *family =
        SymbolTable::lookupSymbolIn(current.package, kFamily.str());
    ASSERT_NE(leaf, nullptr);
    ASSERT_NE(family, nullptr);
    ASSERT_TRUE(isa<ac::ModuleOp>(leaf));
    ASSERT_TRUE(isa<ac::ModuleOp>(family));
    current.leaf = cast<ac::ModuleOp>(leaf);
    current.family = cast<ac::ModuleOp>(family);
    auto instances = current.leaf.getBody().front().getOps<ac::InstanceOp>();
    ASSERT_EQ(std::distance(instances.begin(), instances.end()), 1);
    current.queue = *instances.begin();
    ASSERT_TRUE(ac::isQueueInstance(current.queue));
    auto collections =
        current.family.getBody().front().getOps<ac::CollectionOp>();
    ASSERT_EQ(std::distance(collections.begin(), collections.end()), 1);
    current.lanes = *collections.begin();
    current.one = cast<ac::StaticExprAttr>(current.queue.getParameters()[0]);
  }

  static Operation *lanesOf(Case &current) { return current.lanes; }
  static Operation *queueOf(Case &current) { return current.queue; }
  static Operation *extraOf(Case &current) { return current.extra; }

  // Integer-literal StaticExpr reusing the fixture's own source provenance.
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
                           builder.getNamedAttr(
                               "kind", builder.getStringAttr("bool")),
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
  static Type bitsOf(ac::StaticExprAttr width) {
    return ac::BitsType::get(width.getContext(), width);
  }
  static Type bits(Case &current, uint64_t width) {
    return bitsOf(literal(current, unsignedNumber(width)));
  }
  static Type tableOf(Case &current, uint64_t extent, Type element) {
    MLIRContext *context = current.queue.getContext();
    return ac::TableType::get(
        context,
        ArrayAttr::get(context, {literal(current, unsignedNumber(extent))}),
        element);
  }
  static DictionaryAttr occurrence(Builder &builder, llvm::StringRef owner) {
    return builder.getDictionaryAttr({
        builder.getNamedAttr(
            "site",
            builder.getDictionaryAttr({
                builder.getNamedAttr(
                    "definition",
                    FlatSymbolRefAttr::get(builder.getContext(), owner)),
                builder.getNamedAttr("ast_path", builder.getArrayAttr({})),
            })),
        builder.getNamedAttr("expansion", builder.getArrayAttr({})),
    });
  }
  static Value makeOp(Case &current, llvm::StringRef name,
                      ValueRange operands, Type result,
                      ArrayRef<NamedAttribute> attributes = {}) {
    OperationState state(current.builder.getUnknownLoc(), name);
    state.addOperands(operands);
    state.addTypes({result});
    state.addAttributes(attributes);
    return current.builder.create(state)->getResult(0);
  }

  // Appends a module whose body is one instance of `callee`, fed by the
  // module's own arguments and yielding all of the instance's results.
  void addLeaf(Case &current, llvm::StringRef name, llvm::StringRef callee,
               ArrayRef<Type> inputs, ArrayRef<Type> results,
               ArrayAttr parameters, ArrayAttr typeArguments) {
    Builder names(&context);
    SmallVector<Attribute> inputNames, outputNames;
    for (auto [index, type] : llvm::enumerate(inputs)) {
      (void)type;
      inputNames.push_back(names.getStringAttr("in" + std::to_string(index)));
    }
    for (auto [index, type] : llvm::enumerate(results)) {
      (void)type;
      outputNames.push_back(
          names.getStringAttr("out" + std::to_string(index)));
    }
    current.builder.setInsertionPointToEnd(current.package.getBody());
    OperationState state(current.builder.getUnknownLoc(),
                         ac::ModuleOp::getOperationName());
    state.addAttributes({
        names.getNamedAttr("sym_name", names.getStringAttr(name)),
        names.getNamedAttr(
            "source_owner",
            current.family->getAttr("source_owner")),
        names.getNamedAttr("parameters", names.getArrayAttr({})),
        names.getNamedAttr("type_parameters", names.getArrayAttr({})),
        names.getNamedAttr("input_names", names.getArrayAttr(inputNames)),
        names.getNamedAttr("output_names",
                           names.getArrayAttr(outputNames)),
        names.getNamedAttr(
            "function_type",
            TypeAttr::get(names.getFunctionType(inputs, results))),
    });
    state.addRegion();
    auto module = cast<ac::ModuleOp>(current.builder.create(state));
    auto *body = new Block;
    module.getBody().push_back(body);
    for (Type type : inputs)
      body->addArgument(type, current.builder.getUnknownLoc());
    current.builder.setInsertionPointToEnd(body);
    OperationState instance(current.builder.getUnknownLoc(),
                            ac::InstanceOp::getOperationName());
    SmallVector<Value> arguments(body->getArguments().begin(),
                                 body->getArguments().end());
    instance.addOperands(arguments);
    instance.addTypes(results);
    instance.addAttributes({
        names.getNamedAttr("instance_name", names.getStringAttr("leaf")),
        names.getNamedAttr("callee",
                           FlatSymbolRefAttr::get(&context, callee)),
        names.getNamedAttr("parameters", parameters),
        names.getNamedAttr("type_arguments", typeArguments),
        names.getNamedAttr("occurrence", occurrence(names, name)),
    });
    current.extra = cast<ac::InstanceOp>(current.builder.create(instance));
    OperationState yield(current.builder.getUnknownLoc(),
                         ac::YieldOp::getOperationName());
    yield.addOperands(current.extra->getResults());
    current.builder.create(yield);
  }

  struct Primitive {
    ac::ModuleImportOp imported;
  };

  // Appends the trusted primitive `kind` ("dffe" storage, "sync_mem" memory)
  // with the signature the builtin catalog declares, and one module holding a
  // single instance of it whose payload type argument is `payload`.
  Primitive addPrimitive(Case &current, llvm::StringRef kind, Type payload) {
    Type bit = bits(current, 1);
    std::string symbol = "pycircuit.__builtins__." + kind.str();
    auto token = ac::TypeParamType::get(
        &context, FlatSymbolRefAttr::get(&context, symbol),
        current.builder.getStringAttr("T"));
    SmallVector<Type> inputs, results, instanceInputs, instanceResults;
    SmallVector<Attribute> formals, actuals, summary;
    SmallVector<StringRef> inputNames, outputNames;
    if (kind == "dffe") {
      inputs = {bit, bit, bit, token, token};
      results = {token};
      inputNames = {"clk", "rst", "en", "d", "init"};
      outputNames = {"q"};
      instanceInputs = {bit, bit, bit, payload, payload};
      instanceResults = {payload};
    } else {
      // The catalog sizes the address pins by its ADDR_WIDTH formal.
      Type formalAddress =
          bitsOf(formalReference(current, symbol, "ADDR_WIDTH"));
      inputs = {bit,           bit, bit, formalAddress,
                bit,           formalAddress, token, bit};
      results = {token, bit};
      inputNames = {"clk",    "rst",  "ren",   "raddr", "wvalid",
                    "waddr", "wdata", "wstrb"};
      outputNames = {"rdata", "rlive"};
      for (llvm::StringRef name : {"ADDR_WIDTH", "DEPTH"}) {
        formals.push_back(ac::getStaticParameterAttr(current.builder, name));
        actuals.push_back(
            literal(current, unsignedNumber(name == "ADDR_WIDTH" ? 64 : 1024)));
      }
      Type address = bits(current, 64);
      instanceInputs = {bit, bit, bit, address, bit, address, payload, bit};
      instanceResults = {payload, bit};
    }
    Builder names(&context);
    current.builder.setInsertionPointToEnd(current.package.getBody());
    for (unsigned index = 0; index < results.size(); ++index)
      summary.push_back(
          ac::getOutputDependencyAttr(current.builder, index, {}));
    OperationState declaration(current.builder.getUnknownLoc(),
                               ac::ModuleImportOp::getOperationName());
    declaration.addAttributes({
        names.getNamedAttr("sym_name", names.getStringAttr(symbol)),
        names.getNamedAttr("primitive_kind", names.getStringAttr(kind)),
        names.getNamedAttr("semantic_kind", names.getStringAttr("hardware")),
        names.getNamedAttr(
            "source_owner",
            names.getDictionaryAttr({
                names.getNamedAttr("package",
                                   names.getStringAttr("pycircuit")),
                names.getNamedAttr("path",
                                   names.getStringAttr("__builtins__.py")),
            })),
        names.getNamedAttr("parameters", names.getArrayAttr(formals)),
        names.getNamedAttr("type_parameters", names.getStrArrayAttr({"T"})),
        names.getNamedAttr(
            "function_type",
            TypeAttr::get(names.getFunctionType(inputs, results))),
        names.getNamedAttr("input_names", names.getStrArrayAttr(inputNames)),
        names.getNamedAttr("output_names",
                           names.getStrArrayAttr(outputNames)),
        names.getNamedAttr("dependency_summary",
                           names.getArrayAttr(summary)),
    });
    auto imported =
        cast<ac::ModuleImportOp>(current.builder.create(declaration));
    addLeaf(current, "probe." + kind.str(), symbol, instanceInputs,
            instanceResults, names.getArrayAttr(actuals),
            names.getArrayAttr({TypeAttr::get(payload)}));
    return {imported};
  }

  // Appends a module reading one byte of a rank-one Table of `extent` bytes.
  // Its second argument is the rawWidth-bit source the index is derived from.
  ac::TableReadOp addReader(Case &current, llvm::StringRef name,
                            uint64_t extent, uint64_t rawWidth,
                            llvm::function_ref<Value(Case &, Block &)> make) {
    Type byte = bits(current, 8);
    Type bank = tableOf(current, extent, byte);
    Type raw = bits(current, rawWidth);
    Builder names(&context);
    current.builder.setInsertionPointToEnd(current.package.getBody());
    OperationState state(current.builder.getUnknownLoc(),
                         ac::ModuleOp::getOperationName());
    state.addAttributes({
        names.getNamedAttr("sym_name", names.getStringAttr(name)),
        names.getNamedAttr(
            "source_owner",
            current.family->getAttr("source_owner")),
        names.getNamedAttr("parameters", names.getArrayAttr({})),
        names.getNamedAttr("type_parameters", names.getArrayAttr({})),
        names.getNamedAttr(
            "input_names",
            names.getStrArrayAttr({"bank", "raw"})),
        names.getNamedAttr("output_names", names.getStrArrayAttr({"value"})),
        names.getNamedAttr(
            "function_type",
            TypeAttr::get(names.getFunctionType({bank, raw}, {byte}))),
    });
    state.addRegion();
    auto module = cast<ac::ModuleOp>(current.builder.create(state));
    auto *body = new Block;
    module.getBody().push_back(body);
    body->addArgument(bank, current.builder.getUnknownLoc());
    body->addArgument(raw, current.builder.getUnknownLoc());
    current.builder.setInsertionPointToEnd(body);
    Value index = make(current, *body);
    OperationState read(current.builder.getUnknownLoc(),
                        ac::TableReadOp::getOperationName());
    read.addOperands({body->getArgument(0), index});
    read.addTypes({byte});
    auto tableRead = cast<ac::TableReadOp>(current.builder.create(read));
    OperationState yield(current.builder.getUnknownLoc(),
                         ac::YieldOp::getOperationName());
    yield.addOperands({tableRead->getResult(0)});
    current.builder.create(yield);
    return tableRead;
  }
  // Index derivations for the reader module.
  static Value constantAt(Case &current, uint64_t value, uint64_t width) {
    return makeOp(current, ac::BitsConstantOp::getOperationName(), {},
                  bits(current, width),
                  {current.builder.getNamedAttr(
                      "value", literal(current, unsignedNumber(value)))});
  }
  static Value resizeTo(Case &current, Value input, llvm::StringRef mode,
                        uint64_t width) {
    return makeOp(current, ac::BitsResizeOp::getOperationName(), {input},
                  bits(current, width),
                  {current.builder.getNamedAttr(
                      "mode", current.builder.getStringAttr(mode))});
  }
  static Value binaryWith(Case &current, Value input, llvm::StringRef opcode,
                          uint64_t operand) {
    Value other = constantAt(current, operand, 8);
    return makeOp(current, ac::BitsBinaryOp::getOperationName(), {input, other},
                  bits(current, 8),
                  {current.builder.getNamedAttr(
                      "opcode", current.builder.getStringAttr(opcode))});
  }
  static Value extractAt(Case &current, Value input, uint64_t low,
                         uint64_t width) {
    return makeOp(current, ac::BitsExtractOp::getOperationName(), {input},
                  bits(current, width),
                  {current.builder.getNamedAttr(
                      "low", literal(current, unsignedNumber(low)))});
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
  static FailureOr<ac::HardwareBindings>
  bind(ac::HardwareAnalysis &analysis, Operation *instance,
       const ac::HardwareBindings &parent) {
    return isa<ac::InstanceOp>(instance)
               ? analysis.bindInstance(cast<ac::InstanceOp>(instance), parent)
               : analysis.bindInstance(cast<ac::CollectionOp>(instance),
                                       parent);
  }
  static LogicalResult verifyInstance(ac::HardwareAnalysis &analysis,
                                      Operation *instance,
                                      const ac::HardwareBindings &parent) {
    return isa<ac::InstanceOp>(instance)
               ? analysis.verifyInstance(cast<ac::InstanceOp>(instance),
                                         parent)
               : analysis.verifyInstance(cast<ac::CollectionOp>(instance),
                                         parent);
  }
  LogicalResult run(Case &current, Entry entry, Pick pick) {
    ac::HardwareBindings parent;
    ac::HardwareAnalysis analysis(current.package);
    return capture([&]() -> LogicalResult {
      if (entry == Entry::Bind)
        return success(succeeded(
            bind(analysis, pick(current), parent)));
      return verifyInstance(analysis, pick(current), parent);
    });
  }
  void expectAccepted(llvm::StringRef label, Case &current, Entry entry,
                      Pick pick) {
    LogicalResult result = run(current, entry, pick);
    EXPECT_TRUE(succeeded(result))
        << label.str() << ": unexpectedly rejected with\n"
        << diagnostics;
  }
  void expectRejected(llvm::StringRef label, llvm::StringRef expected,
                      Case &current, Entry entry, Pick pick) {
    LogicalResult result = run(current, entry, pick);
    // Both halves matter: a later check may reject for a different reason.
    EXPECT_TRUE(failed(result))
        << label.str() << ": verification unexpectedly succeeded";
    EXPECT_NE(diagnostics.find(expected.str()), std::string::npos)
        << label.str() << ": expected '" << expected.str()
        << "' in the diagnostics";
  }
  // One contract on the instance `pick` selects. Control first: `prepare`
  // alone on a fresh clone must pass `entry`; then every mutation on top of it
  // must fail with its exact text.
  void pins(Entry entry, Pick pick, ArrayRef<Mutation> mutations,
            const Prepare &prepare = {}) {
    Case control(&context);
    ASSERT_NO_FATAL_FAILURE(open(control));
    if (prepare)
      prepare(control);
    expectAccepted("control: prepared fixture", control, entry, pick);
    for (const Mutation &mutation : mutations) {
      SCOPED_TRACE(mutation.label);
      Case current(&context);
      ASSERT_NO_FATAL_FAILURE(open(current));
      if (prepare)
        prepare(current);
      mutation.apply(current);
      expectRejected(mutation.label, mutation.expected, current, entry, pick);
    }
  }
  // Every entry through which a checked Table read is proven. The native
  // op verifiers keep grammar only; the final package entry and the three
  // analysis entries rerun the range proof.
  LogicalResult examine(Case &current, ac::TableReadOp read, unsigned entry) {
    ac::HardwareBindings bindings;
    bindings.owner = read->getParentOfType<ac::ModuleOp>();
    ac::HardwareAnalysis analysis(current.package);
    return capture([&]() -> LogicalResult {
      switch (entry) {
      case 0:
        return ac::verifyHardwarePackage(current.package);
      case 1:
        return analysis.verifyCollectionOperation(read, bindings,
                                                  /*requireResolved=*/true);
      case 2:
        return analysis.verifyResolvedOperation(read, bindings);
      case 3:
        return analysis.verifySourceIndex(
            read.getIndex(), cast<ac::TableType>(read.getInput().getType()),
            bindings, read);
      }
      return success();
    });
  }
};

// ------------------------------------------------------------ static actuals

TEST_F(StructuredPrimitiveContractsTest, InstanceParameterArityMismatch) {
  // The family collection instantiates a callee without any formals, the
  // queue's callee declares two integer formals and one type formal.
  const Mutation onCollection[] = {
      {"a static actual for a callee without integer formals",
       "instance parameter arity mismatch",
       [](Case &c) {
         c.lanes->setAttr("parameters",
                          c.builder.getArrayAttr({c.one}));
       }},
      {"a type actual for a callee without type formals",
       "instance parameter arity mismatch",
       [](Case &c) {
         c.lanes->setAttr(
             "type_arguments",
             c.builder.getArrayAttr({TypeAttr::get(bits(c, 1))}));
       }},
  };
  const Mutation onQueue[] = {
      {"three static actuals for two formals",
       "instance parameter arity mismatch",
       [](Case &c) {
         auto actuals = c.queue.getParameters();
         c.queue->setAttr(
             "parameters",
             c.builder.getArrayAttr({actuals[0], actuals[1], actuals[1]}));
       }},
      {"two type actuals for one formal",
       "instance parameter arity mismatch",
       [](Case &c) {
         c.queue->setAttr(
             "type_arguments",
             c.builder.getArrayAttr(
                 {TypeAttr::get(bits(c, 1)), TypeAttr::get(bits(c, 1))}));
       }},
  };
  for (Entry entry : {Entry::Bind, Entry::Verify}) {
    SCOPED_TRACE(static_cast<int>(entry));
    pins(entry, lanesOf, onCollection);
    pins(entry, queueOf, onQueue);
  }
}

TEST_F(StructuredPrimitiveContractsTest,
       IntegerFormalRequiresMathematicalInteger) {
  const Mutation onQueue[] = {
      {"DEPTH = Boolean literal",
       "integer formal requires mathematical integer",
       [](Case &c) {
         c.queue->setAttr("parameters",
                          c.builder.getArrayAttr(
                              {boolean(c, true), c.queue.getParameters()[1]}));
       }},
      {"AVAILABILITY_LATENCY = Boolean literal",
       "integer formal requires mathematical integer",
       [](Case &c) {
         c.queue->setAttr("parameters",
                          c.builder.getArrayAttr(
                              {c.queue.getParameters()[0], boolean(c, false)}));
       }},
  };
  for (Entry entry : {Entry::Bind, Entry::Verify})
    pins(entry, queueOf, onQueue);

  // An ordinary module formal is bound by the same rule.
  const Prepare declaresFormal = [](Case &c) {
    c.leaf->setAttr(
        "parameters",
        c.builder.getArrayAttr({ac::getStaticParameterAttr(
            c.builder, "N", literal(c, unsignedNumber(4)))}));
  };
  const Mutation onCollection[] = {
      {"collection supplies a Boolean literal for formal N",
       "integer formal requires mathematical integer",
       [](Case &c) {
         c.lanes->setAttr("parameters",
                          c.builder.getArrayAttr({boolean(c, false)}));
       }},
  };
  for (Entry entry : {Entry::Bind, Entry::Verify})
    pins(entry, lanesOf, onCollection, declaresFormal);
}

// ------------------------------------------------- primitive payload binding

TEST_F(StructuredPrimitiveContractsTest,
       StorageAndMemoryPrimitivesRequireAScalarPayloadBinding) {
  constexpr llvm::StringLiteral message =
      "storage and memory primitives require a scalar payload binding";
  for (llvm::StringRef kind : {"dffe", "sync_mem"}) {
    SCOPED_TRACE(kind.str());
    {
      // Control: the declared primitive is a schema-valid trusted builtin,
      // passes native verification and the final package entry, and accepts
      // a scalar payload.
      Case current(&context);
      ASSERT_NO_FATAL_FAILURE(open(current));
      Primitive primitive =
          addPrimitive(current, kind, bits(current, 8));
      ac::HardwareAnalysis analysis(current.package);
      EXPECT_TRUE(succeeded(
                      capture([&] { return mlir::verify(current.package); })))
          << diagnostics;
      EXPECT_TRUE(succeeded(capture(
                      [&] { return analysis.verifyImport(primitive.imported); })))
          << diagnostics;
      expectAccepted("scalar payload", current, Entry::Bind, extraOf);
      expectAccepted("scalar payload", current, Entry::Verify, extraOf);
      EXPECT_TRUE(succeeded(capture(
                      [&] { return ac::verifyHardwarePackage(current.package); })))
          << diagnostics;
    }
    {
      // A whole Table as the type actual.
      Case current(&context);
      ASSERT_NO_FATAL_FAILURE(open(current));
      addPrimitive(current, kind, tableOf(current, 5, bits(current, 1)));
      expectRejected("Table payload", message, current, Entry::Verify,
                     extraOf);
      // The binding itself accepts the aggregate; only the primitive contract
      // refuses it.
      expectAccepted("Table payload", current, Entry::Bind, extraOf);
      // The final package entry reports the same text.
      LogicalResult result =
          capture([&] { return ac::verifyHardwarePackage(current.package); });
      EXPECT_TRUE(failed(result));
      EXPECT_NE(diagnostics.find(message.str()), std::string::npos)
          << diagnostics;
    }
  }
}

// ------------------------------------------------------- checked Table reads

TEST_F(StructuredPrimitiveContractsTest,
       CheckedTableIndexRangeIsProvenWithinTheBoundExtent) {
  constexpr llvm::StringLiteral message =
      "checked Table index complete unsigned range is not proven within bound "
      "extent";
  const auto argument = [](Case &, Block &body) { return body.getArgument(1); };
  struct Reader {
    std::string label;
    uint64_t extent;
    uint64_t rawWidth;
    std::string expected; // empty: every entry must accept the read
    std::function<Value(Case &, Block &)> make;
  };
  const Reader readers[] = {
      {"3-bit argument into eight bytes", 8, 3, "", argument},
      {"constant 7 into eight bytes", 8, 3, "",
       [](Case &c, Block &) { return constantAt(c, 7, 3); }},
      {"truncating an 8-bit value to three bits", 8, 8, "",
       [](Case &c, Block &body) {
         return resizeTo(c, body.getArgument(1), "trunc", 3);
       }},
      {"zero-extending a 3-bit value to four bits", 8, 3, "",
       [](Case &c, Block &body) {
         return resizeTo(c, body.getArgument(1), "zext", 4);
       }},
      {"masking an 8-bit value with 7", 8, 8, "",
       [](Case &c, Block &body) {
         return binaryWith(c, body.getArgument(1), "and", 7);
       }},
      {"dividing an 8-bit value by 32", 8, 8, "",
       [](Case &c, Block &body) {
         return binaryWith(c, body.getArgument(1), "udiv", 32);
       }},
      {"extracting bits 5..7 of an 8-bit value", 8, 8, "",
       [](Case &c, Block &body) {
         return extractAt(c, body.getArgument(1), 5, 3);
       }},
      {"4-bit argument into eight bytes", 8, 4, message.str(), argument},
      {"constant 8 into eight bytes", 8, 4, message.str(),
       [](Case &c, Block &) { return constantAt(c, 8, 4); }},
      {"truncating an 8-bit value to four bits", 8, 8, message.str(),
       [](Case &c, Block &body) {
         return resizeTo(c, body.getArgument(1), "trunc", 4);
       }},
      {"masking an 8-bit value with 15", 8, 8, message.str(),
       [](Case &c, Block &body) {
         return binaryWith(c, body.getArgument(1), "and", 15);
       }},
      {"3-bit argument into five bytes", 5, 3, message.str(), argument},
  };
  for (const Reader &reader : readers) {
    SCOPED_TRACE(reader.label);
    Case current(&context);
    ASSERT_NO_FATAL_FAILURE(open(current));
    ac::TableReadOp read =
        addReader(current, "probe.Reader", reader.extent, reader.rawWidth,
                  reader.make);
    for (unsigned entry = 0; entry != 4; ++entry) {
      SCOPED_TRACE(entry);
      LogicalResult result = examine(current, read, entry);
      // Both halves matter for a rejection.
      EXPECT_EQ(failed(result), !reader.expected.empty())
          << "unexpected outcome for this read";
      if (!reader.expected.empty())
        EXPECT_NE(diagnostics.find(message.str()), std::string::npos)
            << diagnostics;
    }
  }
}

// ------------------------------------------- contracts around the binding

TEST_F(StructuredPrimitiveContractsTest,
       RootOnlySystemCannotBeAnInstanceCallee) {
  const Mutation cases[] = {
      {"callee carrying ac.root_kind",
       "source system is root-only and cannot be an instance callee",
       [](Case &c) {
         c.leaf->setAttr("ac.root_kind", c.builder.getStringAttr("system"));
       }},
  };
  for (Entry entry : {Entry::Bind, Entry::Verify})
    pins(entry, lanesOf, cases);
}

TEST_F(StructuredPrimitiveContractsTest, InstanceSignatureArityMismatch) {
  // A complete ordinary instance of the FIFO leaf.
  const Prepare wired = [&](Case &c) {
    Type bit = bits(c, 1);
    addLeaf(c, "probe.Wired", kFifo.str(), {bit, bit, bit, bit, bit},
            {bit, bit, bit, bit}, c.builder.getArrayAttr({}),
            c.builder.getArrayAttr({}));
  };
  const Mutation cases[] = {
      {"one input dropped", "instance signature arity mismatch",
       [](Case &c) {
         SmallVector<Value> operands(c.extra->getOperands().begin(),
                                     c.extra->getOperands().end());
         operands.pop_back();
         c.extra->setOperands(operands);
       }},
  };
  pins(Entry::Verify, extraOf, cases, wired);
}

TEST_F(StructuredPrimitiveContractsTest,
       InstanceWireTypeMustMatchTheBoundCalleeSignature) {
  const Mutation cases[] = {
      {"family argument carrying two-bit elements",
       "instance wire type does not match bound callee signature",
       [](Case &c) {
         c.family.getBody().front().getArgument(0).setType(
             tableOf(c, 5, bits(c, 2)));
       }},
  };
  pins(Entry::Verify, lanesOf, cases);
}
} // namespace
