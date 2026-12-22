#include "mlir/AsmParser/AsmParser.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/Diagnostics.h"
#include "mlir/IR/SymbolTable.h"
#include "mlir/IR/Verifier.h"
#include "mlir/Parser/Parser.h"
#include "pycircuit/Dialect/ACIR/ACIRDialect.h"
#include "pycircuit/Dialect/ACIR/HardwareAnalysis.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/Support/raw_ostream.h"
#include "gtest/gtest.h"

#include <string>
#include <vector>

namespace {
namespace ac = acir::ac;
using namespace mlir;

const char *preamble = R"mlir(
#w0 = #ac.static_expr<{kind = "literal", location = {path = "unit.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}, origin = {site = {definition = @unit.Declared, ast_path = []}, expansion = []}, value = {kind = "integer", value = #ac.math_int<0>}}>
#w1 = #ac.static_expr<{kind = "literal", location = {path = "unit.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}, origin = {site = {definition = @unit.Declared, ast_path = []}, expansion = []}, value = {kind = "integer", value = #ac.math_int<1>}}>
#w2 = #ac.static_expr<{kind = "literal", location = {path = "unit.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}, origin = {site = {definition = @unit.Declared, ast_path = []}, expansion = []}, value = {kind = "integer", value = #ac.math_int<2>}}>
#w3 = #ac.static_expr<{kind = "literal", location = {path = "unit.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}, origin = {site = {definition = @unit.Declared, ast_path = []}, expansion = []}, value = {kind = "integer", value = #ac.math_int<3>}}>
#w8 = #ac.static_expr<{kind = "literal", location = {path = "unit.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}, origin = {site = {definition = @unit.Declared, ast_path = []}, expansion = []}, value = {kind = "integer", value = #ac.math_int<8>}}>
!b1 = !ac.bits<#w1>
!b8 = !ac.bits<#w8>
!t2 = !ac.table<[#w2], !b8>
!t3 = !ac.table<[#w3], !b8>
!pair2 = !ac.table<[#w2], !ac.struct<"types.Pair">>
!pair3 = !ac.table<[#w3], !ac.struct<"types.Pair">>
)mlir";
const char *records = R"mlir(
ac.struct "types.Pair" fields [{name = "left", type = !b8}, {name = "right", type = !b1}]
ac.struct "types.Other" fields [{name = "left", type = !b8}, {name = "right", type = !b1}]
)mlir";

struct Endpoint {
  unsigned port;
  std::vector<std::string> path;
};
struct Row {
  Endpoint output;
  std::vector<Endpoint> inputs;
};

class TableHardwareAnalysisTest : public ::testing::Test {
protected:
  MLIRContext context;
  std::string diagnostics;
  void SetUp() override { context.loadDialect<ac::ACIRDialect>(); }
  OwningOpRef<mlir::ModuleOp> parse(StringRef body, bool verify = true) {
    return parseSourceString<mlir::ModuleOp>(
        std::string(preamble) + "module {" + records + body.str() + "}",
        ParserConfig(&context, verify));
  }
  std::string declaration(StringRef signature,
                          StringRef typeParameters = "[]") {
    return "\"ac.module.import\"() {semantic_kind = \"hardware\", sym_name = \"unit.Declared\", "
           "source_owner = {package = \"\", path = \"unit.py\"}, "
           "parameters = [], type_parameters = " +
           typeParameters.str() + ", function_type = " + signature.str() +
           ", input_names = [\"input\"], output_names = [\"output\"], "
           "dependency_summary = [{output = {port = 0 : i64, path = []}, "
           "inputs = []}]} : () -> ()\n";
  }
  ac::ModuleImportOp imported(mlir::ModuleOp unit) {
    return cast<ac::ModuleImportOp>(
        SymbolTable::lookupSymbolIn(unit, "unit.Declared"));
  }
  ac::StructType record(StringRef name) {
    return ac::StructType::get(&context, StringAttr::get(&context, name));
  }
  ac::StaticExprAttr integer(StringRef value) {
    return cast<ac::StaticExprAttr>(parseAttribute(
        R"mlir(#ac.static_expr<{kind = "literal", location = {path = "unit.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}, origin = {site = {definition = @unit.Declared, ast_path = []}, expansion = []}, value = {kind = "integer", value = #ac.math_int<)mlir" +
            value.str() + ">}}>",
        &context));
  }
  ArrayAttr path(const std::vector<std::string> &names) {
    Builder b(&context);
    SmallVector<Attribute> attrs;
    for (const auto &name : names)
      attrs.push_back(b.getStringAttr(name));
    return b.getArrayAttr(attrs);
  }
  DictionaryAttr endpoint(const Endpoint &value) {
    Builder b(&context);
    return b.getDictionaryAttr(
        {b.getNamedAttr("port", b.getI64IntegerAttr(value.port)),
         b.getNamedAttr("path", path(value.path))});
  }
  void setSummary(ac::ModuleImportOp declaration,
                  const std::vector<Row> &rows) {
    Builder b(&context);
    SmallVector<Attribute> entries;
    for (const Row &row : rows) {
      SmallVector<Attribute> inputs;
      for (const auto &input : row.inputs)
        inputs.push_back(endpoint(input));
      entries.push_back(b.getDictionaryAttr(
          {b.getNamedAttr("output", endpoint(row.output)),
           b.getNamedAttr("inputs", b.getArrayAttr(inputs))}));
    }
    declaration->setAttr("dependency_summary", b.getArrayAttr(entries));
  }
  void expectRows(ArrayRef<ac::OutputDependency> rows,
                  const std::vector<Row> &expected) {
    ASSERT_EQ(rows.size(), expected.size());
    for (auto [i, row] : llvm::enumerate(rows)) {
      EXPECT_EQ(row.output.port, expected[i].output.port);
      EXPECT_EQ(ArrayAttr::get(&context,
                               SmallVector<Attribute>(row.output.path.begin(),
                                                      row.output.path.end())),
                path(expected[i].output.path));
      ASSERT_EQ(row.inputs.size(), expected[i].inputs.size());
      for (auto [j, input] : llvm::enumerate(row.inputs)) {
        EXPECT_EQ(input.port, expected[i].inputs[j].port);
        EXPECT_EQ(
            ArrayAttr::get(&context, SmallVector<Attribute>(input.path.begin(),
                                                            input.path.end())),
            path(expected[i].inputs[j].path));
      }
    }
  }
  void expectImportRows(mlir::ModuleOp unit, ac::ModuleImportOp declaration,
                        const std::vector<Row> &expected) {
    ac::HardwareAnalysis analysis(unit);
    auto rows = analysis.getImportDependencies(declaration);
    ASSERT_TRUE(succeeded(rows)) << diagnostics;
    expectRows(*rows, expected);
  }
  void expectModuleRows(mlir::ModuleOp unit, StringRef name,
                        const std::vector<Row> &expected) {
    ac::HardwareAnalysis analysis(unit);
    auto definition = dyn_cast_or_null<ac::ModuleOp>(analysis.lookupDefinition(name));
    ASSERT_TRUE(definition);
    auto facts = analysis.analyzeModule(definition);
    ASSERT_TRUE(succeeded(facts)) << diagnostics;
    expectRows(facts->dependencies, expected);
  }
};

TEST_F(TableHardwareAnalysisTest,
       BitsPayloadRelationsKeepOriginalTableEndpoints) {
  for (StringRef signature : {"(!t3) -> !b8", "(!b8) -> !t3", "(!t2) -> !t3"}) {
    SCOPED_TRACE(signature.str());
    auto unit = parse(declaration(signature));
    ASSERT_TRUE(unit);
    const std::vector<Row> expected{{{0, {}}, {{0, {}}}}};
    setSummary(imported(*unit), expected);
    ASSERT_TRUE(succeeded(mlir::verify(*unit)));
    expectImportRows(*unit, imported(*unit), expected);
  }
}

TEST_F(TableHardwareAnalysisTest,
       NominalAggregatePrefixesExpandOnlyCorrespondingFields) {
  for (StringRef signature :
       {"(!pair3) -> !ac.struct<\"types.Pair\">",
        "(!ac.struct<\"types.Pair\">) -> !pair2", "(!pair3) -> !pair2"}) {
    SCOPED_TRACE(signature.str());
    auto unit = parse(declaration(signature));
    ASSERT_TRUE(unit);
    setSummary(imported(*unit), {{{0, {}}, {{0, {}}}}});
    ASSERT_TRUE(succeeded(mlir::verify(*unit)));
    expectImportRows(
        *unit, imported(*unit),
        {{{0, {"left"}}, {{0, {"left"}}}}, {{0, {"right"}}, {{0, {"right"}}}}});
  }
}

TEST_F(TableHardwareAnalysisTest,
       OpaqueFormalIdentityRemainsStrictAfterTablePeeling) {
  for (bool matching : {true, false}) {
    auto unit = parse(declaration(
        matching ? "(!ac.table<[#w3], !ac.type_param<@unit.Declared, \"T\">>) "
                   "-> !ac.type_param<@unit.Declared, \"T\">"
                 : "(!ac.table<[#w3], !ac.type_param<@unit.Declared, \"T\">>) "
                   "-> !ac.type_param<@unit.Declared, \"U\">",
        "[\"T\", \"U\"]"));
    ASSERT_TRUE(unit);
    setSummary(imported(*unit), {{{0, {}}, {{0, {}}}}});
    ac::HardwareAnalysis analysis(*unit);
    EXPECT_EQ(succeeded(analysis.getImportDependencies(imported(*unit))),
              matching);
  }
}

TEST_F(TableHardwareAnalysisTest,
       InvalidLogicalAggregateRelationsAndCoverageStayRejected) {
  for (unsigned mutation = 0; mutation != 6; ++mutation) {
    SCOPED_TRACE(mutation);
    StringRef signature =
        mutation == 0   ? "(!pair3) -> !ac.struct<\"types.Other\">"
        : mutation == 1 ? "(!pair3) -> !b8"
                        : "(!pair3) -> !ac.struct<\"types.Pair\">";
    auto unit = parse(declaration(signature));
    ASSERT_TRUE(unit);
    std::vector<Row> rows{{{0, {}}, {{0, {}}}}};
    if (mutation == 2)
      rows = {{{0, {"left"}}, {{0, {"missing"}}}}, {{0, {"right"}}, {}}};
    if (mutation == 3)
      rows = {{{0, {"left"}}, {{0, {"left"}}, {0, {"left"}}}},
              {{0, {"right"}}, {}}};
    if (mutation == 4)
      rows.push_back({{0, {"left"}}, {}});
    if (mutation == 5)
      rows = {{{0, {"left"}}, {{0, {"left"}}}}};
    setSummary(imported(*unit), rows);
    ac::HardwareAnalysis analysis(*unit);
    EXPECT_TRUE(failed(analysis.getImportDependencies(imported(*unit))));
  }
}

TEST_F(TableHardwareAnalysisTest,
       ShapeChangingViewKeepsItsWholeInputDependency) {
  auto unit = parse(R"mlir(
    "ac.module"() ({
    ^bb0(%input: !t3):
      %out = "ac.table.view"(%input) {kind = "slice", parameters = {offsets = [#w0], sizes = [#w2], strides = [#w1]}} : (!t3) -> !t2
      "ac.yield"(%out) : (!t2) -> ()
    }) {sym_name = "unit.View", source_owner = {package = "", path = "unit.py"}, parameters = [], type_parameters = [], function_type = (!t3) -> !t2, input_names = ["input"], output_names = ["out"]} : () -> ()
  )mlir");
  ASSERT_TRUE(unit);
  expectModuleRows(*unit, "unit.View", {{{0, {}}, {{0, {}}}}});
}

TEST_F(TableHardwareAnalysisTest,
       TableStructGetHasExactFieldAndIndexDependencies) {
  auto unit = parse(R"mlir(
    "ac.module"() ({
    ^bb0(%input: !pair3, %index: !b8):
      %picked, %valid = "ac.table.get"(%input, %index) : (!pair3, !b8) -> (!ac.struct<"types.Pair">, !b1)
      %left = ac.struct.get %picked["left"] : (!ac.struct<"types.Pair">) -> !b8
      "ac.yield"(%left, %valid) : (!b8, !b1) -> ()
    }) {sym_name = "unit.Project", source_owner = {package = "", path = "unit.py"}, parameters = [], type_parameters = [], function_type = (!pair3, !b8) -> (!b8, !b1), input_names = ["input", "index"], output_names = ["left", "valid"]} : () -> ()
  )mlir");
  ASSERT_TRUE(unit);
  expectModuleRows(*unit, "unit.Project",
                   {{{0, {}}, {{0, {"left"}}, {1, {}}}}, {{1, {}}, {{1, {}}}}});
}

TEST_F(TableHardwareAnalysisTest,
       ViewAndInstanceShapeRulesRemainIndependentAndStrict) {
  auto unit = parse(declaration("(!t2) -> !t2") + R"mlir(
    "ac.module"() ({
    ^bb0(%correct: !t2, %wrong: !t3):
      %out = "ac.instance"(%correct) {instance_name = "child", callee = @unit.Declared, parameters = [], type_arguments = [], occurrence = {site = {definition = @unit.Parent, ast_path = []}, expansion = []}} : (!t2) -> !t2
      "ac.yield"(%out) : (!t2) -> ()
    }) {sym_name = "unit.Parent", source_owner = {package = "", path = "unit.py"}, parameters = [], type_parameters = [], function_type = (!t2, !t3) -> !t2, input_names = ["correct", "wrong"], output_names = ["out"]} : () -> ()
  )mlir");
  ASSERT_TRUE(unit);
  auto module =
      cast<ac::ModuleOp>(SymbolTable::lookupSymbolIn(*unit, "unit.Parent"));
  auto instance = *module.getBody().front().getOps<ac::InstanceOp>().begin();
  instance->setOperand(0, module.getBody().front().getArgument(1));
  ac::HardwareAnalysis analysis(*unit);
  ac::HardwareBindings bindings;
  bindings.owner = module;
  EXPECT_TRUE(failed(analysis.verifyInstance(instance, bindings)));
  // The view payload agreement moved to the staged collection entry (r3
  // rows); the native verification is grammar-only, so the malformed shape
  // is rejected there instead of at parse-time verification.
  auto malformed = parse(R"mlir(
    "ac.module"() ({
    ^bb0(%input: !t3):
      %out = "ac.table.view"(%input) {kind = "reshape", parameters = {shape = [#w2]}} : (!t3) -> !t2
      "ac.yield"(%out) : (!t2) -> ()
    }) {sym_name = "unit.BadView", source_owner = {package = "", path = "unit.py"}, parameters = [], type_parameters = [], function_type = (!t3) -> !t2, input_names = ["input"], output_names = ["out"]} : () -> ()
  )mlir", /*verify=*/false);
  ASSERT_TRUE(malformed);
  ac::HardwareAnalysis malformedAnalysis(*malformed);
  ac::TableViewOp badView;
  malformed->walk(
      [&](ac::TableViewOp view) { badView = view; return mlir::WalkResult::interrupt(); });
  ASSERT_TRUE(badView);
  EXPECT_TRUE(failed(malformedAnalysis.verifyCollectionOperation(
      badView.getOperation(), {}, /*requireResolved=*/true)));
}

TEST_F(TableHardwareAnalysisTest, EachLayoutEntryResolvesEachDeclarationOnce) {
  struct CountingAnalysis : ac::HardwareAnalysis {
    using HardwareAnalysis::HardwareAnalysis;
    mutable unsigned lookups = 0;
    ac::StructOp lookupStruct(ac::StructType type) const override {
      ++lookups;
      return HardwareAnalysis::lookupStruct(type);
    }
  };
  auto unit = parse("");
  ASSERT_TRUE(unit);
  auto pair = record("types.Pair");
  CountingAnalysis regular(*unit);
  auto resolved = regular.getResolvedType(pair, {}, *unit);
  ASSERT_TRUE(succeeded(resolved));
  EXPECT_EQ(regular.lookups, 1u);
  auto leaves = regular.getLeaves(pair, {}, *unit);
  ASSERT_TRUE(succeeded(leaves));
  EXPECT_EQ(leaves->size(), 2u);
  EXPECT_EQ(regular.lookups, 1u);

  // The closed-payload entry can start with an entirely cold resolver.
  CountingAnalysis direct(*unit);
  for (unsigned i = 0; i < 2; ++i) {
    auto width = ac::detail::packedHardwareWidth(direct, pair, {}, *unit);
    ASSERT_TRUE(succeeded(width));
    EXPECT_EQ(*width, 9u);
    EXPECT_EQ(direct.lookups, 1u);
  }
  OwningOpRef<mlir::ModuleOp> clone(unit->clone());
  CountingAnalysis other(*clone);
  auto rebound = other.getResolvedType(pair, {}, *clone);
  ASSERT_TRUE(succeeded(rebound));
  EXPECT_EQ(other.lookups, 1u);
  EXPECT_NE(rebound->declaration, resolved->declaration);
  EXPECT_EQ(rebound->declaration, SymbolTable::lookupSymbolIn(*clone, "types.Pair"));
}

TEST_F(TableHardwareAnalysisTest, ResolutionTracksTheWholeBindingAndNominalType) {
  using acir::analysis::ResolutionState;
  auto unit = parse(declaration("(!b8) -> !b8", "[\"T\"]"), false);
  ASSERT_TRUE(unit);
  auto owner = imported(*unit);
  ac::HardwareBindings bindings;
  bindings.owner = owner;
  Builder b(&context);
  auto symbol = FlatSymbolRefAttr::get(owner.getSymNameAttr());
  auto t = ac::TypeParamType::get(&context, symbol, b.getStringAttr("T"));
  auto ref = b.getDictionaryAttr({
      b.getNamedAttr("kind", b.getStringAttr("parameter")),
      b.getNamedAttr("owner", symbol),
      b.getNamedAttr("name", b.getStringAttr("W"))});
  auto expr = ac::StaticExprAttr::get(&context, b.getDictionaryAttr({
      b.getNamedAttr("kind", b.getStringAttr("reference")),
      b.getNamedAttr("ref", ref)}));
  owner->setAttr("parameters", b.getArrayAttr({b.getDictionaryAttr({
      b.getNamedAttr("name", b.getStringAttr("W")),
      b.getNamedAttr("type", TypeAttr::get(ac::MathIntType::get(&context)))})}));
  ac::HardwareAnalysis analysis(*unit);
  bindings.types["T"] = ac::BitsType::get(&context, expr);
  auto table = ac::TableType::get(&context, b.getArrayAttr({integer("3")}), t);
  auto open = analysis.getResolvedType(table, bindings, owner);
  ASSERT_TRUE(succeeded(open));
  EXPECT_EQ(open->state, ResolutionState::Symbolic);
  EXPECT_TRUE(failed(analysis.getPackedWidth(table, bindings, owner)));
  auto viaWidth = ac::BitsType::get(
      &context, ac::StaticExprAttr::get(&context, b.getDictionaryAttr({
                    b.getNamedAttr("kind", b.getStringAttr("type_width")),
                    b.getNamedAttr("type", TypeAttr::get(t))})));
  auto bits = bindings.types.lookup("T");
  auto shallow = analysis.getResolvedType(viaWidth, bindings, owner);
  ASSERT_TRUE(succeeded(shallow));
  EXPECT_EQ(shallow->state, ResolutionState::Symbolic);
  bindings.types["T"] =
      ac::TableType::get(&context, b.getArrayAttr({integer("3")}), bits);
  auto deep = analysis.getResolvedType(viaWidth, bindings, owner);
  ASSERT_TRUE(succeeded(deep));
  EXPECT_EQ(deep->state, ResolutionState::Symbolic);
  EXPECT_NE(shallow->canonicalType, deep->canonicalType);
  bindings.types["T"] = t;
  EXPECT_TRUE(failed(analysis.getResolvedType(t, bindings, owner)));
  bindings.types["T"] = bits;
  for (auto width : {8, 32, 8}) {
    bindings.integers["W"] = ac::MathIntAttr::get(&context, llvm::APSInt::get(width));
    auto result = analysis.getResolvedType(table, bindings, owner);
    ASSERT_TRUE(succeeded(result));
    EXPECT_EQ(result->state, ResolutionState::Resolved);
    auto concrete = cast<ac::TableType>(result->canonicalType);
    EXPECT_EQ(cast<ac::BitsType>(concrete.getElementType()).getWidthSpec(),
              bindings.integers.lookup("W"));
    EXPECT_FALSE(cast<ac::StaticExprAttr>(concrete.getShape()[0])
                     .getTree().get("location"));
    auto packed = analysis.getPackedWidth(table, bindings, owner);
    ASSERT_TRUE(succeeded(packed));
    EXPECT_EQ(*packed, 3u * width);
    auto closed = analysis.resolveType(deep->canonicalType, bindings, owner);
    ASSERT_TRUE(succeeded(closed));
    auto expected = ac::MathIntAttr::get(&context, llvm::APSInt::get(3 * width));
    EXPECT_EQ(*closed, ac::BitsType::get(&context, expected));
  }
  bindings.integers.clear();
  auto again = analysis.getResolvedType(table, bindings, owner);
  ASSERT_TRUE(succeeded(again));
  EXPECT_EQ(again->state, ResolutionState::Symbolic);
  EXPECT_EQ(again->canonicalType, open->canonicalType);
  auto twice = analysis.resolveType(again->canonicalType, bindings, owner);
  ASSERT_TRUE(succeeded(twice));
  EXPECT_EQ(*twice, again->canonicalType);
  NamedAttrList unknown(ref);
  unknown.set("name", b.getStringAttr("Missing"));
  NamedAttrList tree(expr.getTree());
  tree.set("ref", unknown.getDictionary(&context));
  auto invalid = ac::BitsType::get(
      &context, ac::StaticExprAttr::get(&context, tree.getDictionary(&context)));
  bindings.integers["Missing"] =
      ac::MathIntAttr::get(&context, llvm::APSInt::get(8));
  EXPECT_TRUE(failed(analysis.getResolvedType(invalid, bindings, owner)));
  bindings.integers.clear();
  for (StringRef name : {"types.Pair", "types.Other"}) {
    bindings.types["T"] = record(name);
    auto value = analysis.getResolvedType(t, bindings, owner);
    ASSERT_TRUE(succeeded(value));
    EXPECT_EQ(value->declaration, SymbolTable::lookupSymbolIn(*unit, name));
    EXPECT_EQ(value->canonicalType, record(name));
  }
}

TEST_F(TableHardwareAnalysisTest,
       NestedTablesKeepCompactLeavesAndMostSignificantFieldOrder) {
  auto unit = parse(R"mlir(
    "ac.enum"() {sym_name = "types.Mode", width = #ac.math_int<3>, encoding = "explicit", members = [{name = "IDLE", code = #ac.math_int<0>}, {name = "RUN", code = #ac.math_int<5>}]} : () -> ()
    ac.struct "types.Cell" fields [{name = "header", type = !b1}, {name = "lanes", type = !t3}]
    ac.struct "types.Envelope" fields [{name = "prefix", type = !b8}, {name = "cells", type = !ac.table<[#w3], !ac.struct<"types.Cell">>}, {name = "suffix", type = !b1}]
    ac.struct "types.Shared" fields [{name = "first", type = !ac.struct<"types.Cell">}, {name = "second", type = !ac.struct<"types.Cell">}]
    ac.struct "types.Modes" fields [{name = "modes", type = !ac.table<[#w3], !ac.enum<"types.Mode">>}]
  )mlir");
  ASSERT_TRUE(unit);
  ASSERT_TRUE(succeeded(mlir::verify(*unit)));
  ac::HardwareAnalysis analysis(*unit);
  auto envelope = record("types.Envelope");
  auto leaves = analysis.getLeaves(envelope, {}, *unit);
  ASSERT_TRUE(succeeded(leaves));
  ASSERT_EQ(leaves->size(), 3u);
  const std::vector<std::string> names{"prefix", "cells", "suffix"};
  const uint64_t lows[]{76, 1, 0}, widths[]{8, 75, 1};
  for (unsigned i = 0; i != 3; ++i) {
    ASSERT_EQ((*leaves)[i].path.size(), 1u);
    EXPECT_EQ((*leaves)[i].path.front().getValue(), names[i]);
    EXPECT_EQ((*leaves)[i].low, lows[i]);
    EXPECT_EQ((*leaves)[i].width, widths[i]);
  }
  EXPECT_TRUE(isa<ac::TableType>((*leaves)[1].type));
  auto width = analysis.getPackedWidth(envelope, {}, *unit);
  ASSERT_TRUE(succeeded(width));
  EXPECT_EQ(*width, 84u); // 8 + 3 * (1 + 3 * 8) + 1, crossing 64 bits.
  auto shared = analysis.getPackedWidth(
      record("types.Shared"), {}, *unit);
  ASSERT_TRUE(succeeded(shared));
  EXPECT_EQ(*shared, 50u); // Repeated acyclic children are not recursion.
  auto modes = analysis.getPackedWidth(
      record("types.Modes"), {}, *unit);
  ASSERT_TRUE(succeeded(modes));
  EXPECT_EQ(*modes, 9u);
}

TEST_F(TableHardwareAnalysisTest,
       AlternatingStructTablePathsRetainExactDependencyLeaves) {
  auto unit = parse(R"mlir(
    ac.struct "types.Cell" fields [{name = "header", type = !b1}, {name = "lanes", type = !t3}]
    ac.struct "types.Envelope" fields [{name = "prefix", type = !b8}, {name = "cells", type = !ac.table<[#w3], !ac.struct<"types.Cell">>}, {name = "suffix", type = !b1}]
  )mlir" + declaration("(!ac.table<[#w2], !ac.struct<\"types.Envelope\">>) -> !ac.struct<\"types.Envelope\">"));
  ASSERT_TRUE(unit);
  setSummary(imported(*unit), {{{0, {}}, {{0, {}}}}});
  ASSERT_TRUE(succeeded(mlir::verify(*unit)));
  expectImportRows(*unit, imported(*unit),
             {{{0, {"prefix"}}, {{0, {"prefix"}}}},
              {{0, {"cells", "header"}}, {{0, {"cells", "header"}}}},
              {{0, {"cells", "lanes"}}, {{0, {"cells", "lanes"}}}},
              {{0, {"suffix"}}, {{0, {"suffix"}}}}});
  ac::HardwareAnalysis analysis(*unit);
  auto table = imported(*unit).getFunctionType().getInput(0);
  auto width = analysis.getPackedWidth(table, {}, *unit);
  ASSERT_TRUE(succeeded(width));
  EXPECT_EQ(*width, 168u); // Enclosing multiplicity two, field extent three.
  auto leaves = analysis.getLeaves(table, {}, *unit);
  ASSERT_TRUE(succeeded(leaves));
  ASSERT_EQ(leaves->size(), 1u);
  EXPECT_TRUE(leaves->front().path.empty());
  EXPECT_EQ(leaves->front().width, 168u);
}

TEST_F(TableHardwareAnalysisTest,
       CyclesThroughTablesAndUnresolvedNominalsFailLayout) {
  for (StringRef fields : {
           "ac.struct \"types.Cycle\" fields [{name = \"entries\", type = !ac.table<[#w3], !ac.struct<\"types.Cycle\">>}]",
           "ac.struct \"types.Cycle\" fields [{name = \"entries\", type = !ac.table<[#w3], !ac.struct<\"types.Child\">>}]\nac.struct \"types.Child\" fields [{name = \"parent\", type = !ac.struct<\"types.Cycle\">}]",
           "ac.struct \"types.Cycle\" fields [{name = \"entries\", type = !ac.table<[#w3], !ac.struct<\"types.Missing\">>}]"}) {
    SCOPED_TRACE(fields.str());
    auto unit = parse(fields, false);
    ASSERT_TRUE(unit);
    diagnostics.clear();
    ScopedDiagnosticHandler handler(&context, [&](Diagnostic &d) {
      llvm::raw_string_ostream out(diagnostics);
      d.print(out);
      return success();
    });
    ac::HardwareAnalysis analysis(*unit);
    EXPECT_TRUE(failed(analysis.getPackedWidth(
        record("types.Cycle"), {}, *unit)));
    EXPECT_TRUE(failed(analysis.getLeaves(
        record("types.Cycle"), {}, *unit)));
    EXPECT_TRUE(diagnostics.find("recursive packed struct layout") !=
                    std::string::npos ||
                diagnostics.find("unresolved nominal hardware struct") !=
                    std::string::npos)
        << diagnostics;
  }
}

TEST_F(TableHardwareAnalysisTest,
       InvalidNestedExtentsAndCheckedLayoutArithmeticRejectBeforeEmission) {
  Builder b(&context);
  auto byte = ac::BitsType::get(&context, integer("8"));
  auto huge = ac::BitsType::get(&context, integer("18446744073709551615"));
  const std::vector<std::vector<Type>> cases{
      {ac::TableType::get(&context, b.getArrayAttr({integer("0")}), byte)},
      {ac::TableType::get(&context, b.getArrayAttr({integer("-1")}), byte)},
      {ac::TableType::get(&context,
                         b.getArrayAttr({integer("9223372036854775807"),
                                         integer("3")}), byte)},
      {ac::TableType::get(&context, b.getArrayAttr({integer("3")}), huge)},
      {huge, byte}};
  for (auto [i, types] : llvm::enumerate(cases)) {
    SCOPED_TRACE(i);
    auto unit = parse("");
    ASSERT_TRUE(unit);
    auto declaration = cast<ac::StructOp>(
        SymbolTable::lookupSymbolIn(*unit, "types.Pair"));
    SmallVector<Attribute> fields;
    for (auto [j, type] : llvm::enumerate(types))
      fields.push_back(b.getDictionaryAttr(
          {b.getNamedAttr("name", b.getStringAttr("field" + std::to_string(j))),
           b.getNamedAttr("type", TypeAttr::get(type))}));
    declaration->setAttr("fields", b.getArrayAttr(fields));
    diagnostics.clear();
    ScopedDiagnosticHandler handler(&context, [&](Diagnostic &d) {
      llvm::raw_string_ostream out(diagnostics);
      d.print(out);
      return success();
    });
    // The struct declaration's native verify is grammar-only (r3
    // ACIRPacketOps row); the bound extent checks live in the staged
    // struct entry and fire below.
    EXPECT_TRUE(succeeded(mlir::verify(*unit)));
    ac::HardwareAnalysis analysis(*unit);
    EXPECT_TRUE(failed(analysis.verifyStructOperation(declaration, {}, true)));
    EXPECT_TRUE(failed(analysis.getPackedWidth(record("types.Pair"), {}, *unit)));
    EXPECT_TRUE(failed(analysis.getLeaves(record("types.Pair"), {}, *unit)));
    EXPECT_TRUE(diagnostics.find("positive") != std::string::npos ||
                diagnostics.find("exceeds signed 64 bits") != std::string::npos ||
                diagnostics.find("overflow") != std::string::npos)
        << diagnostics;
  }
}
} // namespace
