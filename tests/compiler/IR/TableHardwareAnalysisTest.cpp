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
      %tail = "ac.table.view"(%input) {kind = "slice", parameters = {offsets = [#w1], sizes = [#w2], strides = [#w1]}} : (!t3) -> !t2
      "ac.yield"(%out, %tail) : (!t2, !t2) -> ()
    }) {sym_name = "unit.View", source_owner = {package = "", path = "unit.py"}, parameters = [], type_parameters = [], function_type = (!t3) -> (!t2, !t2), input_names = ["input"], output_names = ["out", "tail"]} : () -> ()
  )mlir");
  ASSERT_TRUE(unit);
  expectModuleRows(*unit, "unit.View",
                   {{{0, {}}, {{0, {}}}}, {{1, {}}, {{0, {}}}}});
  // Equal input and result shapes must not conflate the two slice offsets.
  ac::HardwareAnalysis analysis(*unit);
  SmallVector<ac::TableViewOp> views;
  unit->walk([&](ac::TableViewOp view) { views.push_back(view); });
  ASSERT_EQ(views.size(), 2u);
  for (unsigned i : {0u, 1u, 0u}) {
    auto source = analysis.getViewSourceOrdinal(views[i], 1, {});
    ASSERT_TRUE(succeeded(source));
    EXPECT_EQ(*source, i + 1);
  }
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

TEST_F(TableHardwareAnalysisTest, RelativeFieldIDsPreserveEachHeaderOccurrence) {
  auto unit = parse(R"mlir(
    ac.struct "types.Header" fields [{name = "valid", type = !b1}, {name = "tag", type = !b8}]
    ac.struct "types.Packet" fields [{name = "headerA", type = !ac.struct<"types.Header">}, {name = "headerB", type = !ac.struct<"types.Header">}, {name = "data", type = !ac.bits<32>}]
  )mlir");
  ASSERT_TRUE(unit);
  Builder b(&context);
  ac::HardwareAnalysis analysis(*unit);
  auto packet = record("types.Packet");
  auto first = b.getStringAttr("headerA"), second = b.getStringAttr("headerB");
  auto valid = b.getStringAttr("valid"), tag = b.getStringAttr("tag");
  auto field = analysis.lookupField(analysis.lookupStruct(packet), second, *unit);
  ASSERT_TRUE(succeeded(field));
  ASSERT_NE(*field, nullptr);
  EXPECT_EQ((*field)->ordinal, 1u);
  EXPECT_EQ((*field)->declaredType, record("types.Header"));

  auto tree = analysis.getFieldTree(packet, {}, *unit);
  ASSERT_TRUE(succeeded(tree));
  auto fields = (*tree)->getFields();
  ASSERT_EQ(fields.size(), 3u);
  EXPECT_EQ(fields[0].child, fields[1].child);
  ASSERT_NE(fields[0].child, nullptr);
  EXPECT_EQ(fields[0].child->nodeCount, 3u);
  const SmallVector<ac::FieldPath> expected{
      {}, {first}, {first, valid}, {first, tag}, {second},
      {second, valid}, {second, tag}, {b.getStringAttr("data")}};
  ASSERT_EQ((*tree)->nodeCount, expected.size());
  EXPECT_EQ((*tree)->leafCount, 5u);
  SmallVector<acir::analysis::FieldRef> nodes;
  for (auto [id, names] : llvm::enumerate(expected)) {
    auto ref = (*tree)->lookup(names, *unit);
    ASSERT_TRUE(succeeded(ref));
    EXPECT_EQ(ref->id, id);
    auto byID = (*tree)->getField(id, *unit);
    ASSERT_TRUE(succeeded(byID));
    EXPECT_EQ(byID->child, ref->child);
    EXPECT_EQ(byID->ordinal, ref->ordinal);
    auto reverse = (*tree)->getPath(id, *unit);
    ASSERT_TRUE(succeeded(reverse));
    EXPECT_EQ(*reverse, names);
    nodes.push_back(*ref);
  }
  EXPECT_EQ(nodes[4].size, 3u);
  EXPECT_TRUE(nodes[4].contains(nodes[6]));
  EXPECT_FALSE(nodes[5].overlaps(nodes[6]));
  EXPECT_FALSE(nodes[3].overlaps(nodes[6]));
  EXPECT_TRUE(failed((*tree)->getPath((*tree)->nodeCount, *unit)));
  EXPECT_FALSE((*tree)->hasCachedLeaves());
  // Count published leaf lists for this root, independently of budget units.
  auto countLists = [&]() { return unsigned((*tree)->hasCachedLeaves()); };
  unsigned before = countLists();
  auto leaves = (*tree)->getLeaves(*unit);
  ASSERT_TRUE(succeeded(leaves));
  unsigned cold = countLists() - before;
  EXPECT_EQ(cold, 1u);
  RecordProperty("cold_leaf_lists_built", cold);
  before = countLists();
  auto reused = analysis.getLogicalLeaves(packet, {}, *unit);
  ASSERT_TRUE(succeeded(reused));
  EXPECT_EQ(*reused, *leaves);
  EXPECT_EQ(countLists(), before);
  RecordProperty("warm_leaf_lists_built", countLists() - before);
  EXPECT_EQ((*leaves)->ids,
            (SmallVector<acir::analysis::FieldID>{2, 3, 5, 6, 7}));
  for (StringRef extent : {"4", "512"}) {
    auto rows = ac::TableType::get(&context, b.getArrayAttr({integer(extent)}),
                                   packet);
    auto rowPaths = analysis.getLogicalLeaves(rows, {}, *unit);
    ASSERT_TRUE(succeeded(rowPaths));
    EXPECT_EQ(*rowPaths, *leaves);
    auto tableTree = analysis.getFieldTree(rows, {}, *unit);
    ASSERT_TRUE(succeeded(tableTree));
    EXPECT_EQ((*tableTree)->leafCount, 5u);
    EXPECT_EQ((*tableTree)->nodeCount, 8u);
    auto packed = analysis.getLayout(rows, {}, *unit);
    ASSERT_TRUE(succeeded(packed));
    EXPECT_EQ((*packed)->getLeaves().size(), 1u);
  }

  // Same nominal type, different declaration in another package.
  OwningOpRef<mlir::ModuleOp> clone(unit->clone());
  auto header = cast<ac::StructOp>(
      SymbolTable::lookupSymbolIn(*clone, "types.Header"));
  header->setAttr("fields", b.getArrayAttr({header.getFields()[0]}));
  ac::HardwareAnalysis other(*clone);
  auto changed = other.getFieldTree(packet, {}, *clone);
  ASSERT_TRUE(succeeded(changed));
  EXPECT_EQ((*changed)->nodeCount, 6u);
  EXPECT_EQ((*tree)->nodeCount, 8u);
}

TEST_F(TableHardwareAnalysisTest, FieldQueriesChargeConstructionAndReuse) {
  auto unit = parse("");
  ASSERT_TRUE(unit);
  ac::HardwareAnalysis analysis(*unit);
  auto pair = record("types.Pair");
  uint64_t work = 0;
  auto debit = [&](uint64_t units, Operation *) {
    work += units;
    return success();
  };
  ac::HardwareAnalysis interrupted(*unit);
  auto tree = interrupted.getFieldTree(pair, {}, *unit);
  ASSERT_TRUE(succeeded(tree));
  auto deny = [](uint64_t, Operation *) { return failure(); };
  EXPECT_TRUE(failed((*tree)->getLeaves(*unit, deny)));
  EXPECT_FALSE((*tree)->hasCachedLeaves());
  ASSERT_TRUE(succeeded((*tree)->getLeaves(*unit)));
  auto first = analysis.getLogicalLeaves(pair, {}, *unit, debit);
  ASSERT_TRUE(succeeded(first));
  uint64_t initial = work;
  // Grow the cache with unrelated roots while the original view is borrowed.
  for (unsigned width = 1; width <= 128; ++width) {
    auto bits = ac::BitsType::get(
        &context, ac::MathIntAttr::get(&context, llvm::APSInt::get(width)));
    ASSERT_TRUE(succeeded(analysis.getFieldTree(bits, {}, *unit)));
  }
  work = 0;
  auto again = analysis.getLogicalLeaves(pair, {}, *unit, debit);
  ASSERT_TRUE(succeeded(again));
  EXPECT_EQ(*again, *first);
  EXPECT_GT(work, 0u);
  EXPECT_LT(work, initial);
  RecordProperty("initial_work_units", std::to_string(initial));
  RecordProperty("cached_work_units", std::to_string(work));
  uint64_t borrowed = work;
  work = 0;
  auto copy = analysis.getFieldPaths(pair, {}, *unit, debit);
  ASSERT_TRUE(succeeded(copy));
  EXPECT_EQ(*copy, (*first)->paths);
  EXPECT_GT(work, borrowed);
  RecordProperty("copy_work_units", std::to_string(work));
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
  auto opaque = analysis.getFieldTree(t, bindings, owner);
  ASSERT_TRUE(succeeded(opaque));
  EXPECT_EQ((*opaque)->type, t);
  EXPECT_EQ((*opaque)->nodeCount, 1u);
  EXPECT_TRUE(failed((*opaque)->lookup({b.getStringAttr("left")}, owner)));
  bindings.types["T"] = ac::BitsType::get(&context, expr);
  auto table = ac::TableType::get(&context, b.getArrayAttr({integer("3")}), t);
  auto open = analysis.getResolvedType(table, bindings, owner);
  ASSERT_TRUE(succeeded(open));
  EXPECT_EQ(open->state, ResolutionState::Symbolic);
  auto shape = analysis.getShapeInfo(table, bindings, owner);
  ASSERT_TRUE(succeeded(shape));
  EXPECT_EQ((*shape)->elementCount, 3u);
  EXPECT_TRUE(failed(analysis.getPackedWidth(table, bindings, owner)));
  auto symbolic = analysis.getLogicalLeaves(table, bindings, owner);
  ASSERT_TRUE(succeeded(symbolic));
  ASSERT_EQ((*symbolic)->paths.size(), 1u);
  EXPECT_TRUE((*symbolic)->paths.front().empty());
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
  auto nested = analysis.getShapeInfo(table, bindings, owner);
  ASSERT_TRUE(succeeded(nested));
  EXPECT_EQ((*nested)->dimensions, (SmallVector<uint64_t>{3, 3}));
  EXPECT_EQ((*nested)->elementCount, 9u);
  bindings.types["T"] = t;
  EXPECT_TRUE(failed(analysis.getResolvedType(t, bindings, owner)));
  bindings.types["T"] = bits;
  const acir::analysis::PackedLayout *first = nullptr;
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
    auto layout = analysis.getLayout(table, bindings, owner);
    ASSERT_TRUE(succeeded(layout));
    EXPECT_EQ((*layout)->type, concrete);
    if (!first)
      first = *layout;
    EXPECT_EQ(*layout == first, width == 8);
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
  EXPECT_TRUE(failed(analysis.getLayout(table, bindings, owner)));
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
    auto bound = analysis.getFieldTree(t, bindings, owner);
    ASSERT_TRUE(succeeded(bound));
    EXPECT_EQ((*bound)->type, record(name));
    EXPECT_EQ((*bound)->nodeCount, 3u);
    auto selected = (*bound)->lookup({b.getStringAttr("left")}, owner);
    ASSERT_TRUE(succeeded(selected));
    EXPECT_EQ(selected->id, 1u);
  }
}

TEST_F(TableHardwareAnalysisTest, TableShapeControlsRowMajorAndPackedOffsets) {
  auto unit = parse("");
  ASSERT_TRUE(unit);
  Builder b(&context);
  ac::HardwareAnalysis analysis(*unit);
  auto byte = ac::BitsType::get(&context, integer("8"));
  auto dims = b.getArrayAttr({integer("2"), integer("3")});
  auto table = ac::TableType::get(&context, dims, byte);
  auto layout = analysis.getLayout(table, {}, *unit);
  ASSERT_TRUE(succeeded(layout));
  EXPECT_EQ((*layout)->width, 48u);
  const auto &packed = (*layout)->table;
  ASSERT_NE(packed.element, nullptr);
  EXPECT_EQ(packed.element->width, 8u);
  ASSERT_NE(packed.shape, nullptr);
  EXPECT_EQ(packed.shape->elementCount, 6u);
  EXPECT_EQ(packed.shape->ordinal({1, 0}), 3u);
  EXPECT_EQ(packed.shape->coordinates(3), (SmallVector<uint64_t>{1, 0}));
  EXPECT_FALSE(packed.shape->ordinal({0, 3}));
  EXPECT_FALSE(packed.shape->ordinal({2, 0}));
  EXPECT_FALSE(packed.shape->ordinal({1}));
  EXPECT_EQ(packed.elementLow(0), 40u);
  EXPECT_EQ(packed.elementLow(3), 16u);
  EXPECT_EQ(packed.elementLow(5), 0u);
  EXPECT_FALSE(packed.elementLow(6));
  EXPECT_EQ(packed.elementOrdinal(47), 0u);
  EXPECT_EQ(packed.elementOrdinal(16), 3u);
  EXPECT_EQ(packed.elementOrdinal(0), 5u);
  EXPECT_FALSE(packed.elementOrdinal(48));

  auto reversed = analysis.getShapeInfo(b.getArrayAttr({dims[1], dims[0]}),
                                        {}, *unit);
  ASSERT_TRUE(succeeded(reversed));
  EXPECT_EQ((*reversed)->elementCount, 6u);
  EXPECT_EQ((*reversed)->ordinal({1, 0}), 2u);
  EXPECT_EQ((*reversed)->coordinates(3), (SmallVector<uint64_t>{1, 1}));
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
  auto layout = analysis.getLayout(record("types.Shared"), {}, *unit);
  ASSERT_TRUE(succeeded(layout));
  EXPECT_FALSE((*layout)->hasCachedLeaves());
  const auto &fields = (*layout)->fields;
  ASSERT_EQ(fields.size(), 2u);
  EXPECT_EQ(fields[0].name.getValue(), "first");
  EXPECT_EQ(fields[0].low, 25u);
  EXPECT_EQ(fields[1].low, 0u);
  ASSERT_NE(fields[0].layout, nullptr);
  EXPECT_EQ(fields[0].layout, fields[1].layout);
  auto parent = analysis.getLayout(envelope, {}, *unit);
  ASSERT_TRUE(succeeded(parent));
  ASSERT_EQ((*parent)->fields.size(), 3u);
  ASSERT_NE((*parent)->fields[1].layout, nullptr);
  EXPECT_EQ((*parent)->fields[1].layout->table.element, fields[0].layout);
  auto expanded = (*layout)->getLeaves();
  EXPECT_TRUE((*layout)->hasCachedLeaves());
  ASSERT_EQ(expanded.size(), 4u);
  EXPECT_EQ(expanded[0].low, 49u);
  EXPECT_EQ(expanded[2].low, 24u);
  EXPECT_FALSE(fields[0].layout->hasCachedLeaves());
  EXPECT_EQ(expanded[0].path[0].getValue(), "first");
  EXPECT_EQ(expanded[2].path[0].getValue(), "second");
  // Keep borrowed paths and fields live while growing the owning cache.
  for (uint64_t n = 2; n < 150; ++n) {
    auto w = ac::MathIntAttr::get(&context, llvm::APSInt::get(n));
    auto bits = ac::BitsType::get(&context, w);
    ASSERT_TRUE(succeeded(analysis.getPackedWidth(bits, {}, *unit)));
  }
  auto same = analysis.getLayout(record("types.Shared"), {}, *unit);
  ASSERT_TRUE(succeeded(same));
  EXPECT_EQ(*same, *layout);
  EXPECT_EQ(fields[0].layout->width, 25u);
  EXPECT_EQ((*layout)->getLeaves().data(), expanded.data());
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
  auto tree = analysis.getFieldTree(table, {}, *unit);
  ASSERT_TRUE(succeeded(tree));
  auto cells = (*tree)->getField(2, *unit);
  ASSERT_TRUE(succeeded(cells));
  EXPECT_TRUE(isa<ac::TableType>(cells->type));
  EXPECT_EQ(cells->size, 3u); // The collection itself, header and lanes.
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
    EXPECT_TRUE(failed(analysis.getFieldTree(record("types.Cycle"), {}, *unit)));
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
