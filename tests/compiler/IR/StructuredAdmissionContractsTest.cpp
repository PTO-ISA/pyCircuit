// Sampled admission and write-domain contracts that the structured final
// chain still enforces. Every case first proves its unmodified fixture with
// the native verifier, the direct admission and wiring proofs and the plan
// entry the emitter runs, then applies one mutation and requires both
// rejection and the exact diagnostic text.
#include "Dialect/ACIR/HardwareSampledAdmission.h"
#include "Dialect/ACIR/SourceCheckBudget.h"
#include "mlir/AsmParser/AsmParser.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/Diagnostics.h"
#include "mlir/IR/Verifier.h"
#include "pycircuit/Dialect/ACIR/ACIRDialect.h"
#include "pycircuit/Dialect/ACIR/HardwareAnalysis.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/Support/raw_ostream.h"
#include "gtest/gtest.h"
#include <string>
#include <utility>

namespace {
namespace ac = acir::ac;
namespace detail = acir::ac::detail;
using namespace mlir;

class StructuredAdmissionContractsTest : public ::testing::Test {
protected:
  MLIRContext context;
  OpBuilder b{&context};
  OwningOpRef<mlir::ModuleOp> package;
  ac::ModuleOp definition;
  ac::ModuleImportOp dffe;
  ac::CollectionOp storage;
  ac::RuleOp rule;
  ac::ValueRequireOp requiredUse;
  ac::TableMapOp write;
  ac::TableType table, maskTable;
  Value clkTable, rstTable;
  std::string diagnostics;

  // @Owner inputs. The call domain pins follow the data inputs.
  enum Input : unsigned { Guard = 0, Address = 1, Other = 2, Path = 3 };
  // Rule body captures, in order: clock, reset, guard, address, other, raw
  // path and the old Table Q.
  enum Capture : unsigned {
    Clock = 0,
    Reset = 1,
    GuardValue = 2,
    AddressValue = 3,
    OtherValue = 4,
    PathValue = 5,
    OldValue = 6
  };
  // Sampled Rule results: the candidate D/E, the internal fire, one
  // raw/reached pair per control (callable guard, then required use) and,
  // for an indexed write, the private write-domain mask Table.
  enum Result : unsigned {
    Data = 0,
    Enable = 1,
    Fire = 2,
    GuardRaw = 3,
    GuardReached = 4,
    UseRaw = 5,
    UseReached = 6,
    Mask = 7
  };

  void SetUp() override { context.loadDialect<ac::ACIRDialect>(); }
  Location loc() { return FileLineColLoc::get(&context, "wiring.py", 4, 2); }
  NamedAttribute f(StringRef name, Attribute value) {
    return b.getNamedAttr(name, value);
  }
  DictionaryAttr d(std::initializer_list<NamedAttribute> fields) {
    return b.getDictionaryAttr(fields);
  }
  DictionaryAttr occurrence(uint64_t index, StringRef symbol = "Owner") {
    auto step = d({f("kind", b.getStringAttr("index")),
                   f("value", b.getI64IntegerAttr(index))});
    return d(
        {f("site", d({f("definition", FlatSymbolRefAttr::get(&context, symbol)),
                      f("ast_path", b.getArrayAttr({step}))})),
         f("expansion", b.getArrayAttr({}))});
  }
  DictionaryAttr span() {
    return d({f("path", b.getStringAttr("wiring.py")),
              f("line", b.getI64IntegerAttr(4)),
              f("column", b.getI64IntegerAttr(2)),
              f("end_line", b.getI64IntegerAttr(4)),
              f("end_column", b.getI64IntegerAttr(21))});
  }
  DictionaryAttr checkID(uint64_t check, uint64_t obligation) {
    return d({f("registration", occurrence(7)), f("check", occurrence(check)),
              f("obligation", b.getI64IntegerAttr(obligation))});
  }
  DictionaryAttr stateID() {
    return d({f("owner", d({f("instance_path", b.getArrayAttr({}))})),
              f("declaration", occurrence(20)),
              f("element", b.getArrayAttr({}))});
  }
  ac::StaticExprAttr literal(uint64_t value) {
    std::string text =
        "#ac.static_expr<{kind = \"literal\", value = {kind = \"integer\", "
        "value = #ac.math_int<" +
        std::to_string(value) +
        ">}, origin = {site = {definition = @Owner, ast_path = []}, "
        "expansion = []}, location = {path = \"wiring.py\", line = 4 : i64, "
        "column = 2 : i64, end_line = 4 : i64, end_column = 21 : i64}}>";
    return cast<ac::StaticExprAttr>(parseAttribute(text, &context));
  }
  Type bit() { return ac::BitsType::get(&context, literal(1)); }
  Type address() { return ac::BitsType::get(&context, literal(2)); }
  Type byte() { return ac::BitsType::get(&context, literal(8)); }
  ac::TableType tableOf(Type element) {
    return ac::TableType::get(&context, b.getArrayAttr({literal(4)}),
                              element);
  }
  Operation *op(StringRef name, ValueRange operands = {},
                TypeRange results = {}, ArrayRef<NamedAttribute> attrs = {}) {
    OperationState state(loc(), name);
    state.addOperands(operands);
    state.addTypes(results);
    state.addAttributes(attrs);
    return b.create(state);
  }
  Value constant(uint64_t value, unsigned width = 1) {
    return op(ac::BitsConstantOp::getOperationName(), {},
              {ac::BitsType::get(&context, literal(width))},
              {f("value", literal(value))})
        ->getResult(0);
  }
  Value splat(Value value, ac::TableType type) {
    return op(ac::TableSplatOp::getOperationName(), {value}, {type},
              {f("shape", type.getShape())})
        ->getResult(0);
  }
  DictionaryAttr wiring(ArrayRef<Attribute> states,
                        ArrayRef<Attribute> incoming,
                        ArrayRef<Attribute> writers) {
    return d({f("states", b.getArrayAttr(states)),
              f("incoming", b.getArrayAttr(incoming)),
              f("writers", b.getArrayAttr(writers))});
  }
  DictionaryAttr statefulWiring() {
    return wiring({occurrence(20)}, {},
                  {writer({candidate(stateID(), Data, Enable)})});
  }
  DictionaryAttr writer(ArrayRef<Attribute> candidates) {
    return d({f("registration", occurrence(7)),
              f("ordinary_results", b.getI64IntegerAttr(0)),
              f("candidates", b.getArrayAttr(candidates))});
  }
  DictionaryAttr candidate(DictionaryAttr state, uint64_t data,
                           uint64_t enable) {
    return d({f("state", state), f("data", b.getI64IntegerAttr(data)),
              f("enable", b.getI64IntegerAttr(enable))});
  }
  void addPrimitive() {
    b.setInsertionPointToEnd(package->getBody());
    Type payload = ac::TypeParamType::get(
        &context, FlatSymbolRefAttr::get(&context, "storage"),
        b.getStringAttr("T"));
    OperationState state(loc(), ac::ModuleImportOp::getOperationName());
    state.addAttributes(
        {f("semantic_kind", b.getStringAttr("hardware")),
         f("sym_name", b.getStringAttr("storage")),
         f("source_owner",
           d({f("package", b.getStringAttr("gfsim")),
              f("path", b.getStringAttr("dffe.py"))})),
         f("parameters", b.getArrayAttr({})),
         f("type_parameters", b.getArrayAttr({b.getStringAttr("T")})),
         f("function_type",
           TypeAttr::get(b.getFunctionType(
               {bit(), bit(), bit(), payload, payload}, {payload}))),
         f("input_names",
           b.getArrayAttr({b.getStringAttr("clk"), b.getStringAttr("rst"),
                           b.getStringAttr("en"), b.getStringAttr("d"),
                           b.getStringAttr("init")})),
         f("output_names", b.getArrayAttr({b.getStringAttr("q")})),
         f("primitive_kind", b.getStringAttr("dffe")),
         f("dependency_summary",
           b.getArrayAttr({d({
               f("output", d({f("port", b.getI64IntegerAttr(0)),
                              f("path", b.getArrayAttr({}))})),
               f("inputs", b.getArrayAttr({}))})}))});
    dffe = cast<ac::ModuleImportOp>(b.create(state));
  }
  // A definition with exactly the @Owner signature. With `domain` it also
  // declares pyc_clk/pyc_rst as its call domain.
  ac::ModuleOp addDefinition(StringRef symbol, StringRef path, bool domain) {
    b.setInsertionPointToEnd(package->getBody());
    OperationState state(loc(), ac::ModuleOp::getOperationName());
    NamedAttrList attributes(
        {f("sym_name", b.getStringAttr(symbol)),
         f("source_owner", d({f("package", b.getStringAttr("")),
                              f("path", b.getStringAttr(path))})),
         f("parameters", b.getArrayAttr({})),
         f("type_parameters", b.getArrayAttr({})),
         f("input_names",
           b.getStrArrayAttr({"enabled", "address", "other", "path",
                              "pyc_clk", "pyc_rst"})),
         f("output_names", b.getArrayAttr({})),
         f("function_type",
           TypeAttr::get(b.getFunctionType(
               {bit(), address(), address(), bit(), bit(), bit()}, {})))});
    if (domain)
      attributes.set("ac.domain_inputs",
                     d({f("clock", b.getI64IntegerAttr(4)),
                        f("reset", b.getI64IntegerAttr(5))}));
    state.addAttributes(attributes.getDictionary(&context).getValue());
    state.addRegion();
    auto added = cast<ac::ModuleOp>(b.create(state));
    auto *body = new Block;
    added.getBody().push_back(body);
    for (Type type : added.getFunctionType().getInputs())
      body->addArgument(type, loc());
    b.setInsertionPointToEnd(body);
    return added;
  }
  // @Owner(enabled, address, other, path, pyc_clk, pyc_rst) holds one Table
  // of four bytes in a DFFE Collection, the shape the final chain emits for a
  // Table register. Its sampled Rule `tick` is admitted by the `enabled`
  // guard. With `indexed` the Rule also requires the use of `address` under
  // the raw `path` and writes that one addressed element, exporting the
  // private write-domain mask; otherwise it writes the whole Table.
  void build(bool indexed = true) {
    table = tableOf(byte());
    maskTable = tableOf(bit());
    package = mlir::ModuleOp::create(loc());
    package->getOperation()->setAttr("ac.stage", b.getStringAttr("final"));
    addPrimitive();
    definition = addDefinition("Owner", "wiring.py", true);
    auto &body = definition.getBody().front();
    Value init = splat(constant(0, 8), table);
    Value clk = body.getArgument(4), rst = body.getArgument(5);
    // A Collection replicates the scalar DFFE over the Table shape, so its
    // control columns are replicated Tables as well. The D/E columns are set
    // once the Rule exists.
    clkTable = splat(clk, maskTable);
    rstTable = splat(rst, maskTable);
    storage = cast<ac::CollectionOp>(
        op(ac::CollectionOp::getOperationName(),
           {clkTable, rstTable, clkTable, init, init}, {table},
           {f("callee", FlatSymbolRefAttr::get(&context, "storage")),
            f("instance_name", b.getStringAttr("state")),
            f("parameters", b.getArrayAttr({})),
            f("shape", table.getShape()),
            f("type_arguments", b.getArrayAttr({TypeAttr::get(byte())})),
            f("occurrence", occurrence(20))}));

    auto guardID = checkID(8, 0), useID = checkID(9, 1);
    auto guard = d({f("id", guardID),
                    f("invocation", b.getArrayAttr({})),
                    f("kind", b.getStringAttr("callable_guard")),
                    f("path", b.getDictionaryAttr({})),
                    f("predecessor", b.getI64IntegerAttr(-1))});
    auto use = d({f("id", useID),
                  f("invocation", b.getArrayAttr({})),
                  f("kind", b.getStringAttr("value_available")),
                  f("path", b.getDictionaryAttr({})),
                  f("predecessor", b.getI64IntegerAttr(0))});
    auto requiredCheck = [&](DictionaryAttr id) {
      return d({f("id", id), f("kind", b.getStringAttr("guard_known")),
                f("location", span())});
    };
    NamedAttrList admission;
    admission.set("clock_capture", b.getI64IntegerAttr(Clock));
    admission.set("reset_capture", b.getI64IntegerAttr(Reset));
    admission.set("fire_result", b.getI64IntegerAttr(Fire));
    SmallVector<Attribute> controls{guard}, obligations{requiredCheck(guardID)};
    if (indexed) {
      controls.push_back(use);
      obligations.push_back(requiredCheck(useID));
    }
    admission.set("controls", b.getArrayAttr(controls));
    admission.set("body_checks", b.getArrayAttr({}));
    admission.set("observations", b.getArrayAttr({}));
    NamedAttrList checks;
    checks.set("name", b.getStringAttr("tick"));
    checks.set("occurrence", occurrence(7));
    checks.set("ac.required_checks", b.getArrayAttr(obligations));
    OperationState ruleState(loc(), ac::RuleOp::getOperationName());
    ruleState.addOperands({clk, rst, body.getArgument(Guard),
                           body.getArgument(Address), body.getArgument(Other),
                           body.getArgument(Path), storage.getResult(0)});
    if (indexed) {
      // The required use is the ordered witness of the indexed state write:
      // the proof recognizes it as `state_write` with operand 2. The write
      // domain selects candidate 0 by the sequential index and exports the
      // mask as the last Rule result.
      auto requirement = d({f("control", b.getI64IntegerAttr(1)),
                            f("kind", b.getStringAttr("state_write")),
                            f("operand", b.getI64IntegerAttr(2)),
                            f("occurrence", occurrence(9)),
                            f("location", span())});
      auto domain = d({f("candidate", b.getI64IntegerAttr(0)),
                       f("selectors",
                         b.getArrayAttr(
                             {d({f("index", b.getI64IntegerAttr(0))})})),
                       f("mask", b.getI64IntegerAttr(Mask))});
      admission.set("requirements", b.getArrayAttr({requirement}));
      admission.set("write_domains", b.getArrayAttr({domain}));
      ruleState.addTypes({table, bit(), bit(), bit(), bit(), bit(), bit(),
                          maskTable});
    } else {
      ruleState.addTypes({table, bit(), bit(), bit(), bit()});
    }
    checks.append("ac.sampled_admission",
                  admission.getDictionary(&context));
    ruleState.addAttributes(checks.getDictionary(&context).getValue());
    ruleState.addRegion();
    rule = cast<ac::RuleOp>(b.create(ruleState));
    auto *ruleBody = new Block;
    rule.getBody().push_back(ruleBody);
    for (Value operand : rule.getCaptures())
      ruleBody->addArgument(operand.getType(), loc());
    b.setInsertionPointToEnd(ruleBody);

    // The internal fire is the case equality of the raw guard with one.
    Value ruleOne = constant(1);
    Value fire = op(ac::BitsCompareOp::getOperationName(),
                    {captured(GuardValue), ruleOne}, {bit()},
                    {f("predicate", b.getStringAttr("case_eq"))})
                     ->getResult(0);
    Value next;
    if (indexed) {
      // The required use keeps the write address. Its own availability is
      // one and its raw path is the statement path.
      requiredUse = cast<ac::ValueRequireOp>(
          op(ac::ValueRequireOp::getOperationName(),
             {captured(AddressValue), ruleOne, captured(PathValue)}, {bit()},
             {f("occurrence", occurrence(9)), f("source_location", span())}));
      // The selected write: each row compares its full ordinal with the
      // splatted address and merges the splatted value where they are equal.
      OperationState mapState(loc(), ac::TableMapOp::getOperationName());
      mapState.addOperands({captured(OldValue),
                            splat(captured(AddressValue), tableOf(address())),
                            splat(constant(5, 8), table),
                            splat(captured(PathValue), maskTable)});
      mapState.addTypes({table, maskTable});
      mapState.addAttribute("shape", table.getShape());
      mapState.addAttribute("operandSegmentSizes",
                            b.getDenseI32ArrayAttr({4, 0}));
      mapState.addRegion();
      write = cast<ac::TableMapOp>(b.create(mapState));
      auto *mapBody = new Block;
      write.getBody().push_back(mapBody);
      mapBody->addArgument(address(), loc());
      mapBody->addArgument(byte(), loc());
      mapBody->addArgument(address(), loc());
      mapBody->addArgument(byte(), loc());
      mapBody->addArgument(bit(), loc());
      b.setInsertionPointToEnd(mapBody);
      auto equal = op(ac::BitsCompareOp::getOperationName(),
                      {mapBody->getArgument(0), mapBody->getArgument(2)},
                      {bit()}, {f("predicate", b.getStringAttr("eq"))});
      auto merge = op(ac::ValueMergeOp::getOperationName(),
                      {mapBody->getArgument(1), equal->getResult(0),
                       mapBody->getArgument(3)},
                      {byte(), bit()},
                      {f("operandSegmentSizes",
                         b.getDenseI32ArrayAttr({1, 1, 1})),
                       f("paths", b.getArrayAttr({b.getArrayAttr({})}))});
      auto rowMask = op(ac::BitsBinaryOp::getOperationName(),
                        {mapBody->getArgument(4), equal->getResult(0)},
                        {bit()}, {f("opcode", b.getStringAttr("and"))});
      op(ac::YieldOp::getOperationName(),
         {merge->getResult(0), rowMask->getResult(0)});
      next = write->getResult(0);
      b.setInsertionPointToEnd(ruleBody);
    } else {
      next = op(ac::ValueMergeOp::getOperationName(),
                {captured(OldValue), fire, splat(constant(5, 8), table)},
                {table, bit()},
                {f("operandSegmentSizes", b.getDenseI32ArrayAttr({1, 1, 1})),
                 f("paths", b.getArrayAttr({b.getArrayAttr({})}))})
                 ->getResult(0);
    }
    // The candidate enable is AND(final fire, raw intent). The reached
    // prefix of every control is that same final fire.
    Value intent = op(ac::BitsSelectOp::getOperationName(),
                      {captured(PathValue), ruleOne, ruleOne}, {bit()})
                       ->getResult(0);
    Value enable = op(ac::BitsBinaryOp::getOperationName(), {fire, intent},
                      {bit()}, {f("opcode", b.getStringAttr("and"))})
                       ->getResult(0);
    if (indexed) {
      op(ac::YieldOp::getOperationName(),
         {next, enable, fire, captured(GuardValue), ruleOne,
          requiredUse->getResult(0), fire, write->getResult(1)});
    } else {
      op(ac::YieldOp::getOperationName(),
         {next, enable, fire, captured(GuardValue), ruleOne});
    }

    // The DFFE Collection commits exactly the candidate pair of its single
    // Rule, and every control keeps its guard terminal. The replicated
    // enable column is created after the Rule body is closed.
    b.setInsertionPointToEnd(&body);
    storage->setOperands({clkTable, rstTable,
                          splat(rule.getResult(Enable), maskTable),
                          rule.getResult(Data), init});
    op(ac::YieldOp::getOperationName());
    b.setInsertionPoint(body.getTerminator());
    SmallVector<std::pair<unsigned, DictionaryAttr>> terminals;
    terminals.emplace_back(GuardRaw, guardID);
    if (indexed)
      terminals.emplace_back(UseRaw, useID);
    for (auto [ordinal, id] : terminals)
      op(ac::SourceExpectOp::getOperationName(),
         {rule.getResult(ordinal), rule.getResult(ordinal + 1), clk, rst}, {},
         {f("kind", b.getStringAttr("guard_known")), f("location", span()),
          f("ac.check_id", id)});
    definition->setAttr("ac.transaction_wiring", statefulWiring());
    b.setInsertionPointToEnd(package->getBody());
    op(ac::SystemOp::getOperationName(), {}, {},
       {f("domain", b.getStringAttr("default")),
        f("entry",
          d({f("callee", FlatSymbolRefAttr::get(&context, "Owner")),
             f("parameters", b.getArrayAttr({})),
             f("type_arguments", b.getArrayAttr({}))}))});
  }
  Value captured(unsigned index) {
    return rule.getBody().front().getArgument(index);
  }
  // @Parent forwards every input to one instance of @Owner and becomes the
  // selected root. @Owner is then reached only through that instance.
  void addParent() {
    ac::ModuleOp parent = addDefinition("Parent", "parent.py", true);
    auto &body = parent.getBody().front();
    op(ac::InstanceOp::getOperationName(), body.getArguments(), {},
       {f("callee", FlatSymbolRefAttr::get(&context, "Owner")),
        f("instance_name", b.getStringAttr("child")),
        f("parameters", b.getArrayAttr({})),
        f("type_arguments", b.getArrayAttr({})),
        f("occurrence", occurrence(31, "Parent"))});
    op(ac::YieldOp::getOperationName());
    ac::SystemOp system = *package->getOps<ac::SystemOp>().begin();
    NamedAttrList entry(system.getEntry());
    entry.set("callee", FlatSymbolRefAttr::get(&context, "Parent"));
    system->setAttr("entry", entry.getDictionary(&context));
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
  LogicalResult verifies() {
    return capture([&] { return mlir::verify(*package); });
  }
  // A fresh analysis, budget and validation per query: no verdict about an
  // earlier IR state can survive a mutation.
  template <typename Query> auto prove(Query query) {
    return capture([&] {
      ac::HardwareAnalysis analysis(*package);
      detail::SourceCheckBudget budget({1 << 22});
      detail::SampledAdmissionValidation validation(analysis, budget);
      return query(analysis, budget, validation);
    });
  }
  LogicalResult provesRule() {
    return prove([&](ac::HardwareAnalysis &, detail::SourceCheckBudget &,
                     detail::SampledAdmissionValidation &validation) {
      ac::HardwareBindings bindings;
      bindings.owner = definition;
      return success(succeeded(validation.verify(rule, bindings)));
    });
  }
  LogicalResult provesWiring() {
    return prove([&](ac::HardwareAnalysis &analysis,
                     detail::SourceCheckBudget &budget,
                     detail::SampledAdmissionValidation &validation) {
      SmallVector<std::pair<ac::ModuleOp, ac::HardwareBindings>> scopes;
      for (auto module : package->getOps<ac::ModuleOp>()) {
        ac::HardwareBindings bindings;
        bindings.owner = module;
        scopes.emplace_back(module, std::move(bindings));
      }
      return detail::verifyTransactionWiring(analysis, scopes, validation,
                                             budget);
    });
  }
  // The plan entry is what the staged pipeline runs before emission: raw
  // preflight, native verification, per-definition source checks (including
  // Rule admission), the package envelope and then the wiring proofs.
  LogicalResult provesPlan() {
    return capture([&] {
      auto plan = ac::HardwareAnalysis(*package).getSourceCheckPlan();
      return success(succeeded(plan));
    });
  }
  std::string printPackage() {
    std::string text;
    llvm::raw_string_ostream stream(text);
    package->print(stream);
    return text;
  }
  // The unmodified fixture passes every entry and is left untouched.
  void assertControl() {
    auto before = printPackage();
    ASSERT_TRUE(succeeded(verifies())) << diagnostics;
    ASSERT_TRUE(succeeded(provesRule())) << diagnostics;
    ASSERT_TRUE(succeeded(provesWiring())) << diagnostics;
    ASSERT_TRUE(succeeded(provesPlan())) << diagnostics;
    EXPECT_TRUE(diagnostics.empty()) << diagnostics;
    EXPECT_EQ(before, printPackage());
  }
  // Every captured diagnostic ends with a newline.
  bool reports(StringRef site, StringRef message) {
    std::string line = "'" + site.str() + "' op " + message.str() + "\n";
    return diagnostics.find(line) != std::string::npos;
  }
  // One mutation stays inside the verified op grammar. Both the direct
  // wiring proof and the plan entry must then fail and report exactly
  // `message` on the `site` operation, without touching the IR.
  void assertRejects(StringRef site, StringRef message) {
    auto before = printPackage();
    ASSERT_TRUE(succeeded(verifies()))
        << "mutation left the verified operation grammar\n"
        << diagnostics;
    EXPECT_TRUE(failed(provesWiring()))
        << "wiring proof unexpectedly admitted the mutation\n"
        << before;
    EXPECT_TRUE(reports(site, message)) << diagnostics;
    EXPECT_TRUE(failed(provesPlan()))
        << "plan entry unexpectedly admitted the mutation\n"
        << before;
    EXPECT_TRUE(reports(site, message)) << diagnostics;
    EXPECT_EQ(before, printPackage());
  }
};

TEST_F(StructuredAdmissionContractsTest,
       TransactionWiringParserRejectsBindingsOwnedElsewhere) {
  build();
  assertControl();
  auto parse = [&](Operation *owner, DictionaryAttr companion) {
    definition->setAttr("ac.transaction_wiring", companion);
    return prove([&](ac::HardwareAnalysis &analysis,
                     detail::SourceCheckBudget &budget,
                     detail::SampledAdmissionValidation &) {
      ac::HardwareBindings bindings;
      bindings.owner = owner;
      return detail::parseTransactionWiring(definition, analysis, bindings,
                                            budget);
    });
  };
  auto own = parse(definition, statefulWiring());
  ASSERT_TRUE(succeeded(own)) << diagnostics;
  ASSERT_EQ(own->states.size(), 1u);
  ASSERT_EQ(own->writers.size(), 1u);

  ac::ModuleOp other = addDefinition("Other", "other.py", false);
  op(ac::YieldOp::getOperationName());
  std::pair<StringRef, Operation *> owners[] = {
      {"the storage leaf import", dffe.getOperation()},
      {"another definition", other.getOperation()},
      {"the package", package->getOperation()}};
  for (auto [label, owner] : owners) {
    SCOPED_TRACE(label.str());
    // Both companions are parsed under foreign bindings. The owner check is
    // the parser's first report: a stateful companion would also trip the
    // later binding checks, an empty one has nothing else to lean on.
    EXPECT_TRUE(failed(parse(owner, statefulWiring()))) << diagnostics;
    EXPECT_TRUE(reports("ac.module",
                        "transaction wiring bindings have the wrong owner"))
        << diagnostics;
    EXPECT_TRUE(failed(parse(owner, wiring({}, {}, {})))) << diagnostics;
    EXPECT_TRUE(reports("ac.module",
                        "transaction wiring bindings have the wrong owner"))
        << diagnostics;
  }
}

TEST_F(StructuredAdmissionContractsTest,
       SampledWitnessWithoutTransactionWiringCompanionIsRejected) {
  // The whole-Table Rule carries no write domains. The plan entry checks Rule
  // admission before the wiring, so a write-domain Rule that lost its
  // companion is rejected there first and never reaches this message.
  for (bool nested : {false, true}) {
    SCOPED_TRACE(nested ? "nested definition" : "root definition");
    build(false);
    if (nested)
      addParent();
    assertControl();
    // The sampled Rule remains, together with its guard terminal. Only its
    // companion inventory disappears.
    definition->removeAttr("ac.transaction_wiring");
    assertRejects("ac.module", "sampled/check/internal-port witness requires "
                                "transaction_wiring companion");
  }
}

TEST_F(StructuredAdmissionContractsTest,
       IndexedWriteRequiredUseMustMatchTheActualSelectedWrite) {
  for (unsigned mutation = 0; mutation != 5; ++mutation) {
    SCOPED_TRACE(mutation);
    build();
    assertControl();
    b.setInsertionPoint(requiredUse);
    switch (mutation) {
    case 0: // another equal-width address input
      requiredUse->setOperand(0, captured(OtherValue));
      break;
    case 1: // a literal address
      requiredUse->setOperand(0, constant(1, 2));
      break;
    case 2: // a literal path in place of the raw statement path
      requiredUse->setOperand(2, constant(1));
      break;
    case 3: // the raw path with its polarity flipped
      requiredUse->setOperand(
          2, op(ac::BitsUnaryOp::getOperationName(), {captured(PathValue)},
                {bit()}, {f("opcode", b.getStringAttr("not"))})
                 ->getResult(0));
      break;
    default: // an unrelated factor added to the raw path
      requiredUse->setOperand(
          2, op(ac::BitsBinaryOp::getOperationName(),
                {captured(PathValue), captured(GuardValue)}, {bit()},
                {f("opcode", b.getStringAttr("and"))})
                 ->getResult(0));
      break;
    }
    assertRejects("ac.rule",
                  "indexed write required-use address or raw path differs from "
                  "actual selected write");
  }
}

TEST_F(StructuredAdmissionContractsTest,
       PrivateWriteDomainMaskCannotEscapeItsVerifiedComposition) {
  for (unsigned consumer = 0; consumer != 3; ++consumer) {
    SCOPED_TRACE(consumer);
    build();
    assertControl();
    // The single-Rule fixture exports its mask to no user. Give it one
    // unrelated reader: a Table read, a Table fold or another Rule capture.
    auto &body = definition.getBody().front();
    b.setInsertionPoint(body.getTerminator());
    StringRef site;
    if (consumer == 0) {
      op(ac::TableGetOp::getOperationName(),
         {rule.getResult(Mask), constant(1, 2)}, {bit(), bit()});
      site = "ac.table.get";
    } else if (consumer == 1) {
      op(ac::TableFoldOp::getOperationName(), {rule.getResult(Mask)},
         {bit()}, {f("kind", b.getStringAttr("and"))});
      site = "ac.table.fold";
    } else {
      OperationState leak(loc(), ac::RuleOp::getOperationName());
      leak.addOperands({rule.getResult(Mask)});
      leak.addAttributes({f("name", b.getStringAttr("leak")),
                          f("occurrence", occurrence(60))});
      leak.addRegion();
      auto capturedRule = cast<ac::RuleOp>(b.create(leak));
      auto *leakBody = new Block;
      capturedRule.getBody().push_back(leakBody);
      leakBody->addArgument(maskTable, loc());
      b.setInsertionPointToEnd(leakBody);
      op(ac::YieldOp::getOperationName());
      site = "ac.rule";
    }
    assertRejects(site, "private write-domain mask escapes its verified "
                        "composition");
  }
}

} // namespace
