// CDC physical construction and logical-to-expanded correspondence belong
// to GFIRToHWIR. Analysis supplies only read-only equations and final checks.
#include "pycircuit/Conversion/GFIRToHWIR.h"
#include "Dialect/ACIR/HardwareCDCGraph.h"
#include "Dialect/ACIR/SourceCheckBudget.h"
#include "SampledResetMasks.h"
#include "pycircuit/Dialect/ACIR/GFIRPackageValidation.h"
#include "pycircuit/Dialect/ACIR/HardwareCDC.h"
#include "pycircuit/Dialect/GFIR/GFIROps.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/IRMapping.h"
#include "mlir/IR/SymbolTable.h"
#include "llvm/ADT/APSInt.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/Support/raw_ostream.h"

using namespace mlir;
namespace acir::ac {
using detail::cdc::Circuit;
using detail::cdc::getCircuit;
using detail::cdc::registerSymbol;
using detail::cdc::resolve;

namespace {
Operation *registerImport(Operation *resource) {
  Builder b(resource->getContext());
  Type bit = resource->getOperand(0).getType();
  auto payload = TypeParamType::get(
      b.getContext(), FlatSymbolRefAttr::get(b.getContext(), registerSymbol),
      b.getStringAttr("T"));
  SmallVector<Type> inputs{bit, bit, bit, payload, payload, payload};
  SmallVector<Attribute> names;
  for (auto name : {"clk", "rst", "en", "d", "init", "reset_value"})
    names.push_back(b.getStringAttr(name));
  OperationState state(resource->getLoc(), ModuleImportOp::getOperationName());
  state.addAttributes(
      {b.getNamedAttr("sym_name", b.getStringAttr(registerSymbol)),
       b.getNamedAttr(
           "source_owner",
           b.getDictionaryAttr(
               {b.getNamedAttr("package", b.getStringAttr("pycircuit")),
                b.getNamedAttr("path", b.getStringAttr("__builtins__.py"))})),
       b.getNamedAttr("parameters", b.getArrayAttr({})),
       b.getNamedAttr("type_parameters",
                      b.getArrayAttr({b.getStringAttr("T")})),
       b.getNamedAttr("function_type", TypeAttr::get(FunctionType::get(
                                           b.getContext(), inputs, {payload}))),
       b.getNamedAttr("input_names", b.getArrayAttr(names)),
       b.getNamedAttr("output_names", b.getArrayAttr({b.getStringAttr("q")})),
       b.getNamedAttr("semantic_kind", b.getStringAttr("hardware")),
       b.getNamedAttr("primitive_kind", b.getStringAttr("dffe")),
       b.getNamedAttr("ac.register_contract", b.getI64IntegerAttr(3)),
       b.getNamedAttr(
           "dependency_summary",
           b.getArrayAttr({b.getDictionaryAttr(
               {b.getNamedAttr(
                    "output",
                    b.getDictionaryAttr(
                        {b.getNamedAttr("port", b.getI64IntegerAttr(0)),
                         b.getNamedAttr("path", b.getArrayAttr({}))})),
                b.getNamedAttr("inputs", b.getArrayAttr({}))})}))});
  return Operation::create(state);
}
// Source authority is exact, inert attribute assembly: even unknown extension
// attributes can contain symbol/type references to the removed declaration.
// Keeping the whole dictionary also avoids collisions between a source custom
// attribute and a dictionary chosen to encode that attribute.
StringAttr provenance(Attribute value, Builder &b) {
  std::string assembly;
  llvm::raw_string_ostream stream(assembly);
  value.print(stream);
  return b.getStringAttr(stream.str());
}
DictionaryAttr witnessAttributes(const Circuit &circuit) {
  auto *source = circuit.source;
  Builder b(source->getContext());
  NamedAttrList attributes;
  // These checked fields drive the retained public component contract. All
  // remaining attributes are preserved losslessly in the source snapshot.
  for (auto name : {"instance_name", "occurrence", "resource_contract", "source_domain",
                    "target_domain", "write_domain", "read_domain",
                    "source_edge", "target_edge", "write_edge", "read_edge",
                    "reset_polarity", "reset_policy", "release_cycles"})
    if (auto value = source->getAttr(name))
      attributes.set(name, value);
  if (hasIndependentCDCReset(source))
    for (StringRef name : {"write_reset_polarity", "read_reset_polarity"})
      attributes.set(name, source->getAttr(name));
  auto instance = cast<InstanceOp>(source);
  HardwareAnalysis analysis(source->getParentOfType<mlir::ModuleOp>());
  auto *declaration = analysis.resolveCallee(instance);
  attributes.set(
      "ac.cdc_source",
      b.getDictionaryAttr({
          b.getNamedAttr("instance", provenance(source->getAttrDictionary(), b)),
          b.getNamedAttr("declaration",
                         provenance(declaration->getAttrDictionary(), b))}));
  attributes.set("logical_kind", b.getStringAttr(circuit.kind));
  attributes.set("implementation", b.getI64IntegerAttr(
      hasIndependentCDCReset(source) ? 3 : 2));
  if (circuit.depth)
    attributes.set("depth", circuit.depth);
  return attributes.getDictionary(b.getContext());
}
Operation *firstResource(mlir::ModuleOp package) {
  Operation *first = nullptr;
  package.walk([&](Operation *op) {
    if (!first && isCDCInstance(dyn_cast<InstanceOp>(op)))
      first = op;
  });
  return first;
}

SmallVector<Operation *, 0> declareNodes(OpBuilder &builder,
                                        const Circuit &circuit) {
  SmallVector<Operation *, 0> nodes;
  for (const auto &equation : circuit.nodes) {
    OperationState state(circuit.source->getLoc(), equation.operation);
    state.addTypes(equation.types);
    state.addAttributes(equation.attributes);
    if (!equation.body.empty())
      state.addRegion();
    nodes.push_back(builder.create(state));
  }
  return nodes;
}

void bindNodes(const Circuit &circuit, const SmallVector<Operation *, 0> &nodes,
               const IRMapping &mapping) {
  Location loc = circuit.source->getLoc();
  for (auto [equation, operation] : llvm::zip_equal(circuit.nodes, nodes)) {
    SmallVector<Value> inputs;
    for (auto ref : equation.inputs)
      inputs.push_back(resolve(ref, nodes, mapping));
    operation->setOperands(inputs);
    if (equation.body.empty())
      continue;
    auto *block = new Block;
    operation->getRegion(0).push_back(block);
    for (auto type : equation.arguments)
      block->addArgument(type, loc);
    OpBuilder builder(loc.getContext());
    builder.setInsertionPointToEnd(block);
    SmallVector<Operation *, 0> children;
    for (const auto &child : equation.body) {
      OperationState state(loc, child.operation);
      state.addTypes(child.types);
      state.addAttributes(child.attributes);
      for (auto ref : child.inputs)
        state.addOperands(resolve(ref, children, mapping, block));
      children.push_back(builder.create(state));
    }
  }
}
} // namespace
FailureOr<OwningOpRef<mlir::ModuleOp>>
materializeHardwareCDC(mlir::ModuleOp logical,
                       HardwareSourceCheckLimits limits) {
  if (failed(verifyRoutedPackage(logical, limits)))
    return failure();
  detail::SourceCheckBudget budget(limits);
  budget.setPhase("CDC physicalization");
  SmallVector<Circuit, 0> circuits;
  LogicalResult valid = success();
  logical.walk([&](Operation *op) {
    if (!isCDCInstance(dyn_cast<InstanceOp>(op)) || failed(valid))
      return;
    auto spec = getCircuit(op, budget);
    if (failed(spec))
      valid = failure();
    else
      circuits.push_back(std::move(*spec));
  });
  if (failed(valid))
    return failure();
  auto cloneBudget = logical.walk([&](Operation *op) {
    return failed(budget.debit(64 + 16 * op->getNumOperands() +
                                   16 * op->getNumResults() +
                                   32 * op->getAttrs().size(),
                               op))
               ? WalkResult::interrupt()
               : WalkResult::advance();
  });
  if (cloneBudget.wasInterrupted())
    return failure();
  IRMapping mapping;
  OwningOpRef<mlir::ModuleOp> result =
      cast<mlir::ModuleOp>(logical->clone(mapping));
  if (!circuits.empty() && SymbolTable::lookupSymbolIn(logical, registerSymbol))
    return logical.emitError(
        "CDC register symbol collides with logical declaration");
  OpBuilder b(logical.getContext());
  b.setInsertionPointToStart(result->getBody());
  if (!circuits.empty())
    b.insert(registerImport(circuits.front().source));
  // Declare all nodes and logical-result replacements before binding any input.
  // SSA graph regions allow feedback through committed storage cuts.
  SmallVector<SmallVector<Operation *, 0>, 0> realized;
  for (auto &circuit : circuits) {
    b.setInsertionPoint(mapping.lookup(circuit.source));
    auto nodes = declareNodes(b, circuit);
    for (auto [original, ref] :
         llvm::zip(circuit.source->getResults(), circuit.outputs)) {
      auto replacement = resolve(ref, nodes, mapping);
      mapping.lookup(original).replaceAllUsesWith(replacement);
      mapping.erase(original);
      mapping.map(original, replacement);
    }
    realized.push_back(std::move(nodes));
  }
  for (auto [circuit, nodes] : llvm::zip(circuits, realized)) {
    bindNodes(circuit, nodes, mapping);
    auto *declaration = mapping.lookup(circuit.source);
    OpBuilder witnessBuilder(declaration);
    SmallVector<Value> witnessInputs;
    for (auto input : circuit.source->getOperands())
      witnessInputs.push_back(mapping.lookup(input));
    for (auto output : circuit.outputs)
      witnessInputs.push_back(resolve(output, nodes, mapping));
    OperationState witness(circuit.source->getLoc(), "ac.cdc.refinement");
    witness.addOperands(witnessInputs);
    witness.addAttributes(witnessAttributes(circuit).getValue());
    witnessBuilder.create(witness);
    declaration->erase();
  }
  // Canonical logical declarations have no final-package meaning, including
  // unused imports. Every corresponding instance has already been expanded.
  SmallVector<Operation *> imports;
  result->walk([&](ModuleImportOp imported) {
    if (isCDCPrimitive(imported))
      imports.push_back(imported);
  });
  for (auto *imported : imports)
    imported->erase();
  // Reuse bound routed admission for every retained generic occurrence.
  if (failed(verifyRoutedPackage(*result, limits)))
    return failure();
  return std::move(result);
}
namespace {
class Correspondence {
  mlir::ModuleOp logical, expanded;
  detail::SourceCheckBudget budget;
  IRMapping mapping;
  SmallVector<std::pair<Operation *, Operation *>, 0> unchanged;
  struct Expansion {
    Circuit circuit;
    SmallVector<Operation *, 0> nodes;
    Operation *witness = nullptr;
  };
  SmallVector<Expansion, 0> expansions;
  LogicalResult reject(StringRef reason) {
    return logical.emitError() << "CDC correspondence: " << reason;
  }
  LogicalResult index(Operation *source, Operation *target) {
    if (failed(budget.debit(32, source)))
      return failure();
    if (source->getNumResults() != target->getNumResults() ||
        source->getNumRegions() != target->getNumRegions())
      return reject("surrounding operation shape differs");
    unchanged.push_back({source, target});
    mapping.map(source, target);
    for (auto [a, b] : llvm::zip(source->getResults(), target->getResults()))
      mapping.map(a, b);
    for (auto [left, right] :
         llvm::zip(source->getRegions(), target->getRegions())) {
      if (left.getBlocks().size() != right.getBlocks().size())
        return reject("surrounding blocks differ");
      for (auto [a, b] : llvm::zip(left, right)) {
        if (a.getNumArguments() != b.getNumArguments())
          return reject("block arguments differ");
        mapping.map(&a, &b);
        for (auto [x, y] : llvm::zip(a.getArguments(), b.getArguments())) {
          if (x.getType() != y.getType() || x.getLoc() != y.getLoc())
            return reject("argument type/location differs");
          mapping.map(x, y);
        }
        auto cursor = b.begin();
        if (source == logical.getOperation()) {
          if (auto *resource = firstResource(logical)) {
            if (cursor == b.end())
              return reject("missing CDC primitive import");
            Operation *actual = &*cursor++;
            Operation *expected = registerImport(resource);
            bool same =
                actual->getName() == expected->getName() &&
                actual->getAttrDictionary() == expected->getAttrDictionary() &&
                actual->getLoc() == expected->getLoc() &&
                !actual->getNumOperands() && !actual->getNumResults() &&
                !actual->getNumRegions();
            expected->destroy();
            if (!same)
              return reject("CDC primitive import differs");
          }
        }
        for (auto &op : a) {
          if (isCDCPrimitive(&op))
            continue;
          if (isCDCInstance(dyn_cast<InstanceOp>(&op))) {
            auto equations = getCircuit(&op, budget);
            if (failed(equations))
              return failure();
            Expansion expansion{std::move(*equations), {}};
            for (auto &node : expansion.circuit.nodes) {
              if (cursor == b.end())
                return reject("missing generated node");
              auto *actual = &*cursor++;
              if (failed(budget.debit(64 + actual->getNumOperands(), &op)))
                return failure();
              if (actual->getName().getStringRef() != node.operation ||
                  actual->getAttrDictionary() !=
                      node.attributes.getDictionary(op.getContext()) ||
                  !llvm::equal(actual->getResultTypes(), node.types) ||
                  actual->getLoc() != op.getLoc() ||
                  actual->getNumRegions() != (node.body.empty() ? 0u : 1u) ||
                  actual->getNumSuccessors())
                return reject(
                    "generated component kind/type/policy/identity differs");
              expansion.nodes.push_back(actual);
            }
            for (auto [result, ref] :
                 llvm::zip(op.getResults(), expansion.circuit.outputs))
              mapping.map(result, resolve(ref, expansion.nodes, mapping));
            if (cursor == b.end() ||
                cursor->getName().getStringRef() != "ac.cdc.refinement")
              return reject("missing component proof witness");
            expansion.witness = &*cursor++;
            expansions.push_back(std::move(expansion));
          } else {
            if (cursor == b.end())
              return reject("missing surrounding operation");
            if (failed(index(&op, &*cursor++)))
              return failure();
          }
        }
        if (cursor != b.end())
          return reject("extra generated or surrounding operation");
      }
    }
    return success();
  }

public:
  Correspondence(mlir::ModuleOp logical, mlir::ModuleOp expanded,
                 HardwareSourceCheckLimits limits)
      : logical(logical), expanded(expanded), budget(limits) {
    budget.setPhase("CDC independent correspondence");
  }
  LogicalResult run() {
    if (failed(index(logical, expanded)))
      return failure();
    for (auto [source, target] : unchanged) {
      if (failed(budget.debit(32 + source->getNumOperands(), source)))
        return failure();
      if (source->getName() != target->getName() ||
          source->getAttrDictionary() != target->getAttrDictionary() ||
          source->getLoc() != target->getLoc() ||
          !llvm::equal(source->getResultTypes(), target->getResultTypes()) ||
          source->getNumOperands() != target->getNumOperands() ||
          source->getNumSuccessors() != target->getNumSuccessors())
        return reject("surrounding operation semantics differ");
      for (auto [a, b] :
           llvm::zip(source->getOperands(), target->getOperands()))
        if (mapping.lookupOrNull(a) != b)
          return reject("surrounding SSA connection differs");
      for (auto [a, b] :
           llvm::zip(source->getSuccessors(), target->getSuccessors()))
        if (mapping.lookupOrNull(a) != b)
          return reject("surrounding successor differs");
    }
    // Complete the surrounding SSA map before checking resource inputs: another
    // resource may refer forward to a later graph operation.
    // Final-only legality cannot prove that the witness retained the source
    // endpoint identities, including controls unused by the selected circuit.
    for (auto &expansion : expansions) {
      auto *source = expansion.circuit.source;
      auto *witness = expansion.witness;
      if (failed(budget.debit(64 + source->getNumOperands() +
                                     source->getNumResults(),
                             source)))
        return failure();
      auto attributes = witnessAttributes(expansion.circuit);
      if (witness->getAttrDictionary() != attributes ||
          witness->getLoc() != source->getLoc() || witness->getNumResults() ||
          witness->getNumRegions() || witness->getNumSuccessors())
        return reject("resource witness policy/identity differs");
      SmallVector<Value> inputs(source->getOperands());
      llvm::append_range(inputs, source->getResults());
      if (inputs.size() != witness->getNumOperands())
        return reject("resource witness pin inventory differs");
      for (auto [original, actual] :
           llvm::zip(inputs, witness->getOperands()))
        if (mapping.lookupOrNull(original) != actual)
          return reject("resource witness SSA connection differs");
      if (failed(verifyHardwareCDCComponent(witness)))
        return failure();
      if (failed(detail::cdc::verifyNodes(expansion.circuit.nodes,
              expansion.nodes, mapping, source, budget)))
        return failure();
    }
    return success();
  }
};
} // namespace
LogicalResult
verifyHardwareCDCMaterialization(mlir::ModuleOp logical,
                                 mlir::ModuleOp expanded,
                                 HardwareSourceCheckLimits limits) {
  if (!expanded || failed(verifyRoutedPackage(logical, limits)) ||
      failed(verifyRoutedPackage(expanded, limits)))
    return failure();
  return Correspondence(logical, expanded, limits).run();
}
} // namespace acir::ac

namespace acir {
namespace {
DictionaryAttr endpointOccurrence(gfir::AsyncFifoOp fifo, OpBuilder &builder,
                                  StringRef endpoint) {
  NamedAttrList occurrence(fifo.getOccurrence());
  auto site = fifo.getOccurrence().getAs<DictionaryAttr>("site");
  NamedAttrList definition(site);
  SmallVector<Attribute> path(site.getAs<ArrayAttr>("ast_path").getValue());
  path.push_back(builder.getDictionaryAttr({
      builder.getNamedAttr("kind", builder.getStringAttr("field")),
      builder.getNamedAttr("name", builder.getStringAttr(endpoint))}));
  definition.set("ast_path", builder.getArrayAttr(path));
  occurrence.set("site", definition.getDictionary(builder.getContext()));
  return occurrence.getDictionary(builder.getContext());
}

// The two requests are sampled on their respective clocks. Their local
// availability and both reset pins are authenticated by the final verifier.
ac::RuleOp createFIFOEndpointRule(gfir::AsyncFifoOp fifo, OpBuilder &builder,
                                 bool write, DictionaryAttr location) {
  Value clock = write ? fifo.getWriteClock() : fifo.getReadClock();
  Value request = write ? fifo.getPush() : fifo.getPop();
  SmallVector<Value> sampling{clock, fifo.getWriteReset()};
  if (fifo.getWriteReset() != fifo.getReadReset())
    sampling.push_back(fifo.getReadReset());
  StringAttr edge = write ? fifo.getWriteEdgeAttr() : fifo.getReadEdgeAttr();
  StringRef endpoint = write ? "__cdc_write" : "__cdc_read";
  auto occurrence = endpointOccurrence(fifo, builder, endpoint);
  auto named = [&](StringRef name, Attribute value) {
    return builder.getNamedAttr(name, value);
  };
  auto index = [&](int64_t value) { return builder.getI64IntegerAttr(value); };
  ArrayAttr empty = builder.getArrayAttr({});
  auto id = builder.getDictionaryAttr({
      named("registration", occurrence), named("check", occurrence),
      named("obligation", index(0))});
  auto guard = builder.getStringAttr("guard_known");
  auto check = builder.getDictionaryAttr({
      named("id", id), named("kind", guard), named("location", location)});
  auto reset = [&](unsigned capture, StringAttr polarity) {
    return builder.getDictionaryAttr({
        named("capture", index(capture)),
        named("kind", builder.getStringAttr("async")),
        named("polarity", polarity)});
  };
  SmallVector<Attribute> resets{reset(1, fifo.getWriteResetPolarityAttr())};
  if (sampling.size() == 3)
    resets.push_back(reset(2, fifo.getReadResetPolarityAttr()));
  auto control = builder.getDictionaryAttr({
      named("kind", builder.getStringAttr("callable_guard")), named("id", id),
      named("invocation", empty), named("predecessor", index(-1)),
      named("path", builder.getDictionaryAttr({}))});
  auto admission = builder.getDictionaryAttr({
      named("clock_capture", index(0)), named("edge", edge),
      named("resets", builder.getArrayAttr(resets)), named("fire_result", index(0)),
      named("controls", builder.getArrayAttr({control})),
      named("body_checks", empty), named("observations", empty)});
  Location loc = fifo.getLoc();
  Type bit = request.getType();
  OperationState registration(loc, ac::RuleOp::getOperationName());
  // The final capture is patched to the equation's availability result.
  registration.addOperands(sampling);
  registration.addOperands({request, request});
  registration.addTypes({bit, bit, bit});
  registration.addAttributes({
      named("name", builder.getStringAttr((fifo.getInstanceName() + endpoint).str())),
      named("occurrence", occurrence),
      named("ac.required_checks", builder.getArrayAttr({check})),
      named("ac.sampled_admission", admission)});
  auto *body = new Block;
  registration.addRegion()->push_back(body);
  auto rule = cast<ac::RuleOp>(builder.create(registration));
  for (Value capture : rule.getCaptures())
    body->addArgument(capture.getType(), loc);
  {
    OpBuilder::InsertionGuard insert(builder);
    builder.setInsertionPointToStart(body);
    OperationState one(loc, ac::BitsConstantOp::getOperationName());
    one.addTypes(bit);
    one.addAttribute("value", ac::MathIntAttr::get(
                                  builder.getContext(), llvm::APSInt::getUnsigned(1)));
    Value reached = builder.create(one)->getResult(0);
    Value raw = body->getArgument(sampling.size());
    OperationState compare(loc, ac::BitsCompareOp::getOperationName());
    compare.addTypes(bit);
    compare.addOperands({raw, reached});
    compare.addAttribute("predicate", builder.getStringAttr("case_eq"));
    Value requestKnownHigh = builder.create(compare)->getResult(0);
    OperationState admissionTest(loc, ac::BitsBinaryOp::getOperationName());
    admissionTest.addTypes(bit);
    admissionTest.addOperands(
        {requestKnownHigh, body->getArgument(sampling.size() + 1)});
    admissionTest.addAttribute("opcode", builder.getStringAttr("and"));
    Value fire = builder.create(admissionTest)->getResult(0);
    OperationState yielded(loc, ac::YieldOp::getOperationName());
    yielded.addOperands({fire, raw, reached});
    builder.create(yielded);
  }
  OperationState expectation(loc, ac::SourceExpectOp::getOperationName());
  expectation.addOperands({rule.getResult(1), rule.getResult(2)});
  expectation.addOperands(sampling);
  expectation.addAttributes({named("kind", guard), named("location", location),
                             named("ac.check_id", id)});
  builder.create(expectation);
  return rule;
}
} // namespace
} // namespace acir

LogicalResult acir::detail::materializeStructuredCDC(mlir::ModuleOp candidate) {
  namespace cdc = ac::detail::cdc;
  SmallVector<Operation *> resources;
  candidate.walk([&](Operation *resource) {
    if (isa<gfir::AsyncRegOp, gfir::AsyncFifoOp>(resource))
      resources.push_back(resource);
  });
  if (resources.empty())
    return success();
  if (SymbolTable::lookupSymbolIn(candidate, cdc::registerSymbol))
    return candidate.emitError("CDC register symbol collides with a declaration");

  OpBuilder builder(candidate.getContext());
  builder.setInsertionPointToStart(candidate.getBody());
  builder.insert(ac::registerImport(resources.front()));
  ac::detail::SourceCheckBudget budget(ac::HardwareSourceCheckLimits{});
  budget.setPhase("Structured CDC physicalization");
  for (Operation *resource : resources) {
    builder.setInsertionPoint(resource);
    auto fifo = dyn_cast<gfir::AsyncFifoOp>(resource);
    bool independent = fifo && fifo.getWriteReset() != fifo.getReadReset();
    OperationState state(resource->getLoc(),
                         ac::CDCRefinementOp::getOperationName());
    state.addAttributes(resource->getAttrs());
    state.addAttribute("logical_kind", builder.getStringAttr(fifo ? "async_fifo" : "async_reg"));
    state.addAttribute("implementation", builder.getI64IntegerAttr(independent ? 3 : 2));
    state.addAttribute("resource_contract", builder.getI64IntegerAttr(independent ? 2 : 1));
    state.addAttribute(
        "ac.cdc_source",
        builder.getDictionaryAttr({
            builder.getNamedAttr("instance", ac::provenance(
                                                 resource->getAttrDictionary(), builder)),
            builder.getNamedAttr("declaration", resource->getName().getIdentifier())}));
    SmallVector<Value> inputs(resource->getOperands());
    SmallVector<Value> placeholders;
    ac::RuleOp writeRule, readRule;
    if (fifo) {
      auto owner = cast<ac::ModuleOp>(resource->getParentOp());
      auto one = builder.getI64IntegerAttr(1);
      auto location = builder.getDictionaryAttr({
          builder.getNamedAttr("path", owner.getSourceOwner().getAs<StringAttr>("path")),
          builder.getNamedAttr("line", one),
          builder.getNamedAttr("column", one),
          builder.getNamedAttr("end_line", one),
          builder.getNamedAttr("end_column", builder.getI64IntegerAttr(2))});
      auto literal = builder.getDictionaryAttr({
          builder.getNamedAttr("kind", builder.getStringAttr("integer")),
          builder.getNamedAttr("value", ac::MathIntAttr::get(
              builder.getContext(), llvm::APSInt::getUnsigned(fifo.getDepth())))});
      state.attributes.set("depth", ac::StaticExprAttr::get(
          builder.getContext(), builder.getDictionaryAttr({
              builder.getNamedAttr("kind", builder.getStringAttr("literal")),
              builder.getNamedAttr("value", literal),
              builder.getNamedAttr("origin", fifo.getOccurrence()),
              builder.getNamedAttr("location", location)})));
      if (independent) {
        state.addAttribute("reset_policy", builder.getStringAttr("flush_on_either"));
      } else {
        state.attributes.erase("write_reset_polarity");
        state.attributes.erase("read_reset_polarity");
        state.addAttribute("reset_polarity", fifo.getWriteResetPolarityAttr());
        inputs.erase(inputs.begin() + 3);
      }
      writeRule = createFIFOEndpointRule(fifo, builder, true, location);
      readRule = createFIFOEndpointRule(fifo, builder, false, location);
      inputs[inputs.size() - 2] = writeRule.getResult(0);
      inputs.back() = readRule.getResult(0);
      placeholders = {fifo.getInput(), fifo.getPush(), fifo.getPop()};
      auto empty = builder.getArrayAttr({});
      NamedAttrList wiring(owner->getAttrOfType<DictionaryAttr>("ac.transaction_wiring"));
      SmallVector<Attribute> writers;
      if (auto current = dyn_cast_or_null<ArrayAttr>(wiring.get("writers")))
        llvm::append_range(writers, current.getValue());
      for (ac::RuleOp rule : {writeRule, readRule})
        writers.push_back(builder.getDictionaryAttr({
            builder.getNamedAttr("registration", rule.getOccurrence()),
            builder.getNamedAttr("ordinary_results", builder.getI64IntegerAttr(0)),
            builder.getNamedAttr("candidates", empty)}));
      if (!wiring.get("states"))
        wiring.set("states", empty);
      if (!wiring.get("incoming"))
        wiring.set("incoming", empty);
      wiring.set("writers", builder.getArrayAttr(writers));
      owner->setAttr("ac.transaction_wiring", wiring.getDictionary(builder.getContext()));
      addSampledResetMask(writeRule);
      addSampledResetMask(readRule);
    } else {
      placeholders.push_back(cast<gfir::AsyncRegOp>(resource).getInput());
    }
    state.addOperands(inputs);
    // Bind the witness results after allocating every equation node.
    state.addOperands(placeholders);
    Operation *witness = builder.create(state);
    auto equations = cdc::getCircuit(witness, budget);
    if (failed(equations))
      return failure();

    builder.setInsertionPoint(witness);
    auto nodes = ac::declareNodes(builder, *equations);
    IRMapping pins;
    for (Value pin : inputs)
      pins.map(pin, pin);
    ac::bindNodes(*equations, nodes, pins);
    SmallVector<Value> outputs;
    for (auto [index, ref] : llvm::enumerate(equations->outputs)) {
      Value output = cdc::resolve(ref, nodes, pins);
      outputs.push_back(output);
      witness->setOperand(inputs.size() + index, output);
      resource->getResult(index).replaceAllUsesWith(output);
    }
    if (fifo) {
      writeRule->setOperand(writeRule.getNumOperands() - 1, outputs[1]);
      readRule->setOperand(readRule.getNumOperands() - 1, outputs[2]);
    }
    resource->erase();
  }
  return success();
}
