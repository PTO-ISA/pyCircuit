// SPDX-License-Identifier: BSD-3-Clause

#include "pycircuit/Dialect/GFIR/StructuredProgram.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/SymbolTable.h"
#include "llvm/ADT/APSInt.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringSet.h"

using namespace mlir;

namespace acir::gfir {
namespace {

using ProjectionPath = SmallVector<Operation *, 3>;

bool isStaticRow(ac::TableGetOp lookup, ac::HardwareAnalysis &analysis,
                 bool committedStateOnly) {
  auto table = cast<ac::TableType>(lookup.getInput().getType());
  if (table.getShape().size() != 1)
    return false;
  auto constant = lookup.getIndex().getDefiningOp<ac::BitsConstantOp>();
  auto literal = committedStateOnly ? ac::BitsConstant4Op{}
                                   : lookup.getIndex().getDefiningOp<ac::BitsConstant4Op>();
  if (!constant && !literal)
    return false;
  auto width = analysis.getPackedWidth(lookup.getIndex().getType(), {}, lookup);
  auto size = analysis.getTableSize(table, {}, lookup);
  if (failed(width) || failed(size))
    return false;
  if (literal) {
    auto pattern = literal.getPattern();
    return pattern.find_first_not_of("01") == StringRef::npos &&
           llvm::APInt(*width, pattern, 2).ult(*size);
  }
  auto value = analysis.evaluateStatic(constant.getValue(), {}, constant);
  if (failed(value))
    return false;
  auto integer = dyn_cast<ac::MathIntAttr>(*value);
  return integer && llvm::APSInt(integer.getCanonicalValue()).zextOrTrunc(*width).ult(*size);
}

Value constructedField(Value value, ac::StructGetOp projection,
                       const ac::HardwareAnalysis &analysis) {
  auto create = value.getDefiningOp<ac::StructCreateOp>();
  if (!create)
    return {};
  auto record = analysis.lookupStruct(create.getResult().getType());
  for (auto [index, field] : llvm::enumerate(record.getFields())) {
    if (cast<DictionaryAttr>(field).getAs<StringAttr>("name") !=
        projection.getFieldAttr())
      continue;
    Value source = create.getValues()[index];
    if (ac::areEquivalentHardwareTypes(source.getType(),
                                       projection.getResult().getType()))
      return source;
    break;
  }
  return {};
}

void collectProjections(Value value, Block *graph, ProjectionPath &projection,
                        SmallVectorImpl<ProjectionPath> &result,
                        ac::HardwareAnalysis &analysis, bool committedStateOnly) {
  for (Operation *user : value.getUsers()) {
    if (user->getBlock() != graph || user->use_empty())
      continue;
    if (auto field = dyn_cast<ac::StructGetOp>(user)) {
      projection.push_back(user);
      auto member = field.getResult();
      if (isa<ac::BitsType, ac::EnumType>(member.getType()))
        result.push_back(projection);
      else
        collectProjections(member, graph, projection, result, analysis,
                           committedStateOnly);
      projection.pop_back();
    } else if (auto lookup = dyn_cast<ac::TableGetOp>(user)) {
      if (lookup.getInput() != value || !isStaticRow(lookup, analysis, committedStateOnly))
        continue;
      projection.push_back(user);
      result.push_back(projection);
      projection.pop_back();
    }
  }
}

// Identical projections on separate instances share one private output port.
Operation *projectOp(OpBuilder &builder, Operation *original, ValueRange operands) {
  auto match = [&](Operation *user) {
    return user->getBlock() == builder.getInsertionBlock() &&
        user->getName() == original->getName() &&
        user->getAttrs() == original->getAttrs() &&
        user->getNumResults() == original->getNumResults() &&
        llvm::all_of(llvm::zip_equal(user->getResultTypes(), original->getResultTypes()),
                     [](auto pair) {
                       return ac::areEquivalentHardwareTypes(std::get<0>(pair),
                                                             std::get<1>(pair));
                     }) &&
        llvm::equal(user->getOperands(), operands);
  };
  if (operands.empty()) {
    for (auto user : builder.getInsertionBlock()->getOps<ac::BitsConstantOp>())
      if (match(user)) return user;
    for (auto user : builder.getInsertionBlock()->getOps<ac::BitsConstant4Op>())
      if (match(user)) return user;
  } else {
    for (Operation *user : operands.front().getUsers())
      if (match(user)) return user;
  }

  OperationState state(original->getLoc(), original->getName());
  state.addOperands(operands);
  state.addTypes(original->getResultTypes());
  state.addAttributes(original->getAttrs());
  return builder.create(state);
}

} // namespace

bool projectStructuredFields(mlir::ModuleOp package, const StructuredProgram &program,
                             bool committedStateOnly) {
  ac::HardwareAnalysis analysis(package);
  llvm::StringMap<SmallVector<CallOp>> calls;
  for (const auto &definition : program.definitions) {
    auto owner = definition.module;
    auto &graph = owner.getBody().front();
    for (CallOp call : graph.getOps<CallOp>()) {
      auto receiver = call.getReceiverAttr();
      if (!receiver || call.getInterfaceAttr())
        continue;
      auto instance = dyn_cast_or_null<InstanceOp>(SymbolTable::lookupSymbolIn(
          owner, receiver.getRootReference()));
      if (instance)
        calls[instance.getCallee()].push_back(call);
    }
  }

  bool changed = false;
  // Follow new forwarding projections from callers to callees. Automatic
  // emission keeps the committed-state path and its existing traversal.
  const auto &definitions = program.definitions;
  for (size_t ordinal = 0; ordinal < definitions.size(); ++ordinal) {
    const auto &definition = definitions[
        committedStateOnly ? ordinal : definitions.size() - ordinal - 1];
    auto module = definition.module;
    if (module == program.definitions[program.rootIndex].module)
      continue;
    auto callers = calls.find(module.getSymName());
    if (callers == calls.end())
      continue;
    auto yield = cast<YieldOp>(module.getBody().front().getTerminator());
    SmallVector<Value> results(yield.getValues());
    SmallVector<Attribute> names(module.getOutputNames().begin(),
                                 module.getOutputNames().end());
    llvm::StringSet<> used;
    for (ArrayAttr list : {module.getInputNames(), module.getOutputNames()})
      for (Attribute name : list)
        used.insert(cast<StringAttr>(name).getValue());

    struct Replacement {
      CallOp caller;
      Value source;
      unsigned port;
    };
    SmallVector<Replacement> replacements;
    llvm::DenseMap<Operation *, unsigned> projectedOps;
    DenseMap<Operation *, DenseMap<unsigned, Type>> projectedTypes;
    // Find demands before changing any call signature or removing its users.
    for (CallOp caller : callers->second) {
      for (auto [port, input] : llvm::enumerate(yield.getValues())) {
        if (!isa<ac::StructType, ac::TableType>(input.getType()) ||
            (committedStateOnly &&
             (!input.getDefiningOp<ReadOp>() || !isa<ac::StructType>(input.getType()))))
          continue;
        ProjectionPath projection;
        SmallVector<ProjectionPath> paths;
        collectProjections(caller->getResult(port), caller->getBlock(), projection,
                           paths, analysis, committedStateOnly);
        for (const auto &path : paths) {
          OpBuilder builder(yield);
          Value current = input;
          for (auto [depth, step] : llvm::enumerate(path)) {
            projectedOps.try_emplace(step, depth);
            SmallVector<Value, 2> projectedResults;
            if (auto field = dyn_cast<ac::StructGetOp>(step))
              if (Value value = constructedField(current, field, analysis))
                projectedResults.push_back(value);
            if (projectedResults.empty()) {
              SmallVector<Value, 2> operands{current};
              if (auto lookup = dyn_cast<ac::TableGetOp>(step))
                operands.push_back(
                    projectOp(builder, lookup.getIndex().getDefiningOp(), {})->getResult(0));
              llvm::append_range(projectedResults,
                                 projectOp(builder, step, operands)->getResults());
            }
            current = projectedResults.front();
            if (step != path.back())
              continue;
            for (auto [source, projected] : llvm::zip(step->getResults(), projectedResults)) {
              if (source.use_empty())
                continue;
              auto &callerTypes = projectedTypes[caller];
              // A producer port can be shared across callers with different
              // type provenance. Each call's SSA users require its exact type.
              unsigned slot = 0;
              for (; slot < results.size(); ++slot) {
                if (results[slot] != projected)
                  continue;
                Type type = slot < caller.getNumResults()
                    ? caller.getResult(slot).getType() : callerTypes.lookup(slot);
                if (!type || type == source.getType())
                  break;
              }
              replacements.push_back({caller, source, slot});
              if (slot >= caller.getNumResults())
                callerTypes.try_emplace(slot, source.getType());
              if (slot < results.size())
                continue;
              std::string name = "state_field_" + std::to_string(results.size());
              while (!used.insert(name).second)
                name += "_";
              names.push_back(builder.getStringAttr(name));
              results.push_back(projected);
            }
          }
        }
      }
    }
    if (replacements.empty())
      continue;

    changed = true;
    OpBuilder builder(yield);
    SmallVector<Type> types(ValueRange(results).getTypes());
    module->setAttr("function_type", TypeAttr::get(
        builder.getFunctionType(module.getFunctionType().getInputs(), types)));
    module->setAttr("output_names", builder.getArrayAttr(names));
    yield->setOperands(results);

    // Redirect each projection through the matching receiver, before replacing
    // its existing (possibly still live) aggregate outputs.
    DenseMap<Operation *, Operation *> expanded;
    for (CallOp call : callers->second) {
      builder.setInsertionPoint(call);
      OperationState state(call.getLoc(), call->getName());
      state.addOperands(call.getInputs());
      SmallVector<Type> callTypes(call->getResultTypes());
      llvm::append_range(callTypes, ArrayRef(types).drop_front(call.getNumResults()));
      if (auto found = projectedTypes.find(call); found != projectedTypes.end())
        for (auto [slot, type] : found->second)
          callTypes[slot] = type;
      state.addTypes(callTypes);
      state.addAttributes(call->getAttrs());
      expanded[call] = builder.create(state);
    }
    for (auto [caller, source, port] : replacements)
      source.replaceAllUsesWith(expanded.lookup(caller)->getResult(port));
    for (CallOp call : callers->second) {
      call->replaceAllUsesWith(expanded.lookup(call)->getResults().take_front(call.getNumResults()));
      call.erase();
    }
    SmallVector<std::pair<unsigned, Operation *>> dead;
    for (auto [op, depth] : projectedOps)
      dead.emplace_back(depth, op);
    llvm::sort(dead, [](auto left, auto right) { return left.first > right.first; });
    for (auto [depth, op] : dead)
      if (op->use_empty())
        op->erase();
  }
  return changed;
}
} // namespace acir::gfir
