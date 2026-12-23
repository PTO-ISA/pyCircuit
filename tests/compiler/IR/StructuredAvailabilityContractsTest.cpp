// Hardware value availability contracts that the structured final chain still
// enforces. Each case first proves its unmodified fixture, then applies one
// mutation and requires both a failed proof and the exact diagnostic text.
#include "Dialect/ACIR/HardwareValueAvailability.h"
#include "Dialect/ACIR/SourceCheckBudget.h"
#include "mlir/AsmParser/AsmParser.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/Diagnostics.h"
#include "mlir/IR/Verifier.h"
#include "pycircuit/Dialect/ACIR/ACIRDialect.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/Support/raw_ostream.h"
#include "gtest/gtest.h"
#include <functional>
#include <string>

namespace {
namespace ac = acir::ac;
using namespace mlir;

class StructuredAvailabilityContractsTest : public ::testing::Test {
protected:
  MLIRContext context;
  OpBuilder b{&context};
  OwningOpRef<mlir::ModuleOp> package;
  ac::ModuleOp module;
  ac::InstanceOp externInstance;
  ac::CollectionOp collection;
  Value payload, one;
  std::string diagnostics;

  void SetUp() override { context.loadDialect<ac::ACIRDialect>(); }
  NamedAttribute f(StringRef name, Attribute attr) {
    return b.getNamedAttr(name, attr);
  }
  DictionaryAttr d(std::initializer_list<NamedAttribute> fields) {
    return b.getDictionaryAttr(fields);
  }
  ac::StaticExprAttr literal(unsigned value) {
    return cast<ac::StaticExprAttr>(parseAttribute(
        "#ac.static_expr<{kind = \"literal\", value = {kind = \"integer\", "
        "value = #ac.math_int<" +
            std::to_string(value) +
            ">}, origin = {site = {definition = @Root, ast_path = []}, "
            "expansion = []}, "
            "location = {path = \"availability.py\", line = 1 : i64, column = "
            "1 : i64, "
            "end_line = 1 : i64, end_column = 2 : i64}}>",
        &context));
  }
  Type bits(unsigned width) {
    return ac::BitsType::get(&context, literal(width));
  }
  ac::TableType table(unsigned extent, Type element) {
    return ac::TableType::get(&context, b.getArrayAttr({literal(extent)}),
                              element);
  }
  // The origin of a parsed literal is the closed empty path of @Root.
  DictionaryAttr occurrence() {
    return literal(1).getTree().getAs<DictionaryAttr>("origin");
  }
  Operation *op(StringRef name, ValueRange inputs = {}, TypeRange results = {},
                ArrayRef<NamedAttribute> attrs = {}) {
    OperationState state(b.getUnknownLoc(), name);
    state.addOperands(inputs);
    state.addTypes(results);
    state.addAttributes(attrs);
    return b.create(state);
  }
  Value constant(unsigned value, unsigned width = 1) {
    return op(ac::BitsConstantOp::getOperationName(), {}, {bits(width)},
              {f("value", literal(value))})
        ->getResult(0);
  }
  Value splat(Value value, ac::TableType type) {
    return op(ac::TableSplatOp::getOperationName(), {value}, {type},
              {f("shape", type.getShape())})
        ->getResult(0);
  }
  void startPackage() {
    package = mlir::ModuleOp::create(b.getUnknownLoc());
    package->getOperation()->setAttr("ac.stage", b.getStringAttr("final"));
    b.setInsertionPointToEnd(package->getBody());
  }
  // An ordinary hardware import with the closed external contract: every
  // output is available exactly when all inputs are.
  void addExtern() {
    b.setInsertionPointToEnd(package->getBody());
    SmallVector<Attribute> dependencies;
    for (unsigned ordinal : {0u, 1u})
      dependencies.push_back(d({f("port", b.getI64IntegerAttr(ordinal)),
                                f("path", b.getArrayAttr({}))}));
    auto port = d({f("port", b.getI64IntegerAttr(0)),
                   f("path", b.getArrayAttr({}))});
    auto summary = d({f("output", port),
                      f("inputs", b.getArrayAttr(dependencies))});
    op(ac::ModuleImportOp::getOperationName(), {}, {},
       {f("semantic_kind", b.getStringAttr("hardware")),
        f("sym_name", b.getStringAttr("External")),
        f("source_owner",
          d({f("package", b.getStringAttr("")),
             f("path", b.getStringAttr("external.py"))})),
        f("parameters", b.getArrayAttr({})),
        f("type_parameters", b.getArrayAttr({})),
        f("function_type",
           TypeAttr::get(b.getFunctionType({bits(8), bits(8)}, {bits(8)}))),
        f("input_names", b.getStrArrayAttr({"first", "second"})),
        f("output_names", b.getStrArrayAttr({"combined"})),
        f("dependency_summary", b.getArrayAttr({summary})),
        f("ac.external_contract",
          d({f("state", b.getStringAttr("none")),
             f("effects", b.getArrayAttr({})),
             f("latency", b.getI64IntegerAttr(0)),
             f("availability", b.getStringAttr("all_inputs")),
             f("value_domain", b.getStringAttr("four_state")),
             f("failure", b.getStringAttr("none"))}))});
  }
  ac::ModuleOp addDefinition(StringRef symbol, StringRef path,
                             TypeRange inputs, ArrayRef<StringRef> inputNames,
                             TypeRange results,
                             ArrayRef<StringRef> outputNames) {
    b.setInsertionPointToEnd(package->getBody());
    OperationState state(b.getUnknownLoc(), ac::ModuleOp::getOperationName());
    state.addAttributes(
        {f("sym_name", b.getStringAttr(symbol)),
         f("source_owner", d({f("package", b.getStringAttr("")),
                              f("path", b.getStringAttr(path))})),
         f("parameters", b.getArrayAttr({})),
         f("type_parameters", b.getArrayAttr({})),
         f("function_type", TypeAttr::get(b.getFunctionType(inputs, results))),
         f("input_names", b.getStrArrayAttr(inputNames)),
         f("output_names", b.getStrArrayAttr(outputNames))});
    state.addRegion();
    auto definition = cast<ac::ModuleOp>(b.create(state));
    auto *body = new Block;
    definition.getBody().push_back(body);
    for (Type type : inputs)
      body->addArgument(type, b.getUnknownLoc());
    b.setInsertionPointToEnd(body);
    return definition;
  }
  void addSystem(StringRef symbol) {
    b.setInsertionPointToEnd(package->getBody());
    op(ac::SystemOp::getOperationName(), {}, {},
       {f("domain", b.getStringAttr("default")),
        f("entry", d({f("callee", FlatSymbolRefAttr::get(&context, symbol)),
                      f("parameters", b.getArrayAttr({})),
                      f("type_arguments", b.getArrayAttr({}))}))});
  }
  ac::CollectionOp addCollection(StringRef callee, ValueRange inputs,
                                 TypeRange results) {
    return cast<ac::CollectionOp>(
        op(ac::CollectionOp::getOperationName(), inputs, results,
           {f("callee", FlatSymbolRefAttr::get(&context, callee)),
            f("instance_name", b.getStringAttr("family")),
            f("parameters", b.getArrayAttr({})),
            f("type_arguments", b.getArrayAttr({})),
            f("shape", b.getArrayAttr({literal(2)})),
            f("occurrence", occurrence())}));
  }
  // @Root(value) exports @External(value, value). Feeding the instance result
  // back into one input leaves every payload acyclic; only the availability
  // recursion closes the loop.
  void buildExternLoop() {
    startPackage();
    addExtern();
    module = addDefinition("Root", "availability.py", {bits(8)}, {"value"},
                           {bits(8)}, {"result"});
    auto input = module.getBody().front().getArgument(0);
    externInstance = cast<ac::InstanceOp>(
        op(ac::InstanceOp::getOperationName(), {input, input}, {bits(8)},
           {f("callee", FlatSymbolRefAttr::get(&context, "External")),
            f("instance_name", b.getStringAttr("combine")),
            f("parameters", b.getArrayAttr({})),
            f("type_arguments", b.getArrayAttr({})),
            f("occurrence", occurrence())}));
    op(ac::YieldOp::getOperationName(), {externInstance.getResult(0)});
    addSystem("Root");
  }
  // @Root(payload, selected, available): payload is partial and owns the
  // physical companion input `available`.
  void startValidRoot(TypeRange results, ArrayRef<StringRef> outputNames,
                      ArrayRef<int64_t> outputValidity) {
    startPackage();
    module = addDefinition("Root", "availability.py",
                           {bits(8), bits(1), bits(1)},
                           {"payload", "selected", "available"}, results,
                           outputNames);
    module->setAttr(
        "ac.internal_ports",
        d({f("source_inputs", b.getI64IntegerAttr(2)),
           f("source_outputs", b.getI64IntegerAttr(1)),
           f("root_inputs", b.getArrayAttr({b.getI64IntegerAttr(1)}))}));
    module->setAttr(
        "ac.input_validity",
        b.getArrayAttr({b.getI64IntegerAttr(2), b.getI64IntegerAttr(-1)}));
    SmallVector<Attribute> validity;
    for (int64_t companion : outputValidity)
      validity.push_back(b.getI64IntegerAttr(companion));
    module->setAttr("ac.output_validity", b.getArrayAttr(validity));
    payload = module.getBody().front().getArgument(0);
    one = constant(1);
  }
  template <typename Function> auto capture(Function function) {
    diagnostics.clear();
    ScopedDiagnosticHandler handler(&context, [&](Diagnostic &diagnostic) {
      llvm::raw_string_ostream stream(diagnostics);
      diagnostic.print(stream);
      diagnostics += '\n';
      return success();
    });
    return function();
  }
  // A fresh analysis, budget and proof per query: no verdict about an earlier
  // IR state can survive a mutation.
  LogicalResult proves(uint64_t workLimit = 1 << 22) {
    return capture([&] {
      ac::detail::SourceCheckBudget budget({workLimit});
      return ac::detail::verifyHardwareValueAvailability(
          ac::HardwareAnalysis(*package),
          [&](uint64_t units, Operation *site) {
            return budget.debit(units, site);
          });
    });
  }
  LogicalResult verifies() {
    return capture([&] { return mlir::verify(*package); });
  }
  std::string printPackage() {
    std::string text;
    llvm::raw_string_ostream stream(text);
    package->print(stream);
    return text;
  }
  // The unmodified fixture verifies and its proof succeeds.
  void assertControl(uint64_t workLimit = 1 << 22) {
    auto before = printPackage();
    ASSERT_TRUE(succeeded(verifies())) << diagnostics;
    ASSERT_TRUE(succeeded(proves(workLimit))) << diagnostics;
    EXPECT_TRUE(diagnostics.empty()) << diagnostics;
    EXPECT_EQ(before, printPackage());
  }
  // One mutation must fail the proof and report exactly `message` on the
  // `site` operation, without touching the IR.
  void assertRejects(StringRef site, StringRef message,
                     uint64_t workLimit = 1 << 22) {
    auto before = printPackage();
    EXPECT_TRUE(failed(proves(workLimit)))
        << "mutation unexpectedly admitted\n"
        << before;
    EXPECT_NE(diagnostics.find("'" + site.str() + "' op " + message.str() +
                               "\n"),
              std::string::npos)
        << diagnostics;
    EXPECT_EQ(before, printPackage());
  }
};

TEST_F(StructuredAvailabilityContractsTest,
       ExternAvailabilityLoopReportsCycleInHardwareValueAvailability) {
  for (unsigned mutation = 0; mutation != 3; ++mutation) {
    SCOPED_TRACE(mutation);
    buildExternLoop();
    // The unbounded proof needs well under 2^8 work units. This bounded debit
    // turns a missing cycle proof into budget exhaustion after a finite
    // recursion instead of a stack overflow.
    constexpr uint64_t workLimit = 1 << 15;
    assertControl(workLimit);
    auto combined = externInstance.getResult(0);
    if (mutation == 0)
      externInstance->setOperand(1, combined);
    else if (mutation == 1)
      externInstance->setOperand(
          1, op(ac::BitsExtractOp::getOperationName(), {combined}, {bits(8)},
                {f("low", literal(0))})
                 ->getResult(0));
    else
      externInstance->setOperand(
          1, op(ac::BitsBinaryOp::getOperationName(), {combined, combined},
                {bits(8)}, {f("opcode", b.getStringAttr("and"))})
                 ->getResult(0));
    // The cycle is reported at the value re-entered while still active, which
    // is the extern instance producing it.
    assertRejects("ac.instance", "cycle in hardware value availability",
                  workLimit);
  }
}

TEST_F(StructuredAvailabilityContractsTest,
       OrdinaryCollectionWithPartialTableInputRequiresScalarInstanceRouting) {
  startValidRoot({table(2, bits(8)), bits(1)},
                 {"family", "family_available"}, {1});
  auto cell = addDefinition("Cell", "cell.py", {bits(8)}, {"data"}, {bits(8)},
                            {"out"});
  op(ac::YieldOp::getOperationName(), {cell.getBody().front().getArgument(0)});
  b.setInsertionPointToEnd(&module.getBody().front());
  auto family = table(2, bits(8));
  collection = addCollection("Cell", {splat(constant(7, 8), family)}, {family});
  op(ac::YieldOp::getOperationName(), {collection.getResult(0), one});
  addSystem("Root");
  assertControl();

  // Both the exported Table and its literal-one companion claim totality.
  // Only the Collection's partial Table input is not total, and an ordinary
  // Collection has no scalar lane that could route that availability.
  collection->setOperand(0, splat(payload, family));
  assertRejects("ac.collection",
                "availability requires scalar instance routing for ordinary "
                "Collections");
}

TEST_F(StructuredAvailabilityContractsTest,
       ResultFreeExternCollectionStillRequiresTotalInputs) {
  startValidRoot({bits(8)}, {"result"}, {-1});
  addExtern();
  b.setInsertionPointToEnd(&module.getBody().front());
  auto family = table(2, bits(8));
  // No result asks for its own availability; every declared input of the
  // extern Collection still has to be total.
  collection = addCollection("External", {splat(constant(7, 8), family)}, {});
  op(ac::YieldOp::getOperationName(), {constant(5, 8)});
  addSystem("Root");
  assertControl();

  collection->setOperand(0, splat(payload, family));
  assertRejects("ac.collection",
                "availability requires scalar instance routing for ordinary "
                "Collections");
}

} // namespace
