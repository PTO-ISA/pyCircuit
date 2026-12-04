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

bool isStaticRow(ac::TableGetOp lookup, ac::HardwareAnalysis &analysis) {
  auto table = cast<ac::TableType>(lookup.getInput().getType());
  auto constant = lookup.getIndex().getDefiningOp<ac::BitsConstantOp>();
  if (!constant || table.getShape().size() != 1)
    return false;
  auto width = analysis.getPackedWidth(lookup.getIndex().getType(), {}, lookup);
  auto size = analysis.getTableSize(table, {}, lookup);
  auto value = analysis.evaluateStatic(constant.getValue(), {}, constant);
  if (failed(width) || failed(size) || failed(value))
    return false;
  auto integer = dyn_cast<ac::MathIntAttr>(*value);
  return integer && llvm::APSInt(integer.getCanonicalValue()).zextOrTrunc(*width).ult(*size);
}

void collectProjections(Value value, Block *graph, ProjectionPath &projection,
                        SmallVectorImpl<ProjectionPath> &result,
                        ac::HardwareAnalysis &analysis) {
  for (Operation *user : value.getUsers()) {
    if (user->getBlock() != graph)
      continue;
    if (auto field = dyn_cast<ac::StructGetOp>(user)) {
      projection.push_back(user);
      auto member = field.getResult();
      if (isa<ac::BitsType, ac::EnumType>(member.getType()))
        result.push_back(projection);
      else
        collectProjections(member, graph, projection, result, analysis);
      projection.pop_back();
    } else if (auto lookup = dyn_cast<ac::TableGetOp>(user)) {
      if (lookup.getInput() != value || !isStaticRow(lookup, analysis))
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
        llvm::equal(user->getResultTypes(), original->getResultTypes()) &&
        llvm::equal(user->getOperands(), operands);
  };
  if (operands.empty()) {
    for (auto user : builder.getInsertionBlock()->getOps<ac::BitsConstantOp>())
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

bool projectStructuredStateReads(mlir::ModuleOp package,
                                 const StructuredProgram &program) {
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
  for (const auto &definition : program.definitions) {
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
    // Find demands before changing any call signature or removing its users.
    for (CallOp caller : callers->second) {
      for (auto [port, input] : llvm::enumerate(yield.getValues())) {
        if (!input.getDefiningOp<ReadOp>() || !isa<ac::StructType>(input.getType()))
          continue;
        ProjectionPath projection;
        SmallVector<ProjectionPath> paths;
        collectProjections(caller->getResult(port), caller->getBlock(), projection,
                           paths, analysis);
        for (const auto &path : paths) {
          OpBuilder builder(yield);
          Value current = input;
          for (auto [depth, step] : llvm::enumerate(path)) {
            projectedOps.try_emplace(step, depth);
            SmallVector<Value, 2> operands{current};
            if (auto lookup = dyn_cast<ac::TableGetOp>(step))
              operands.push_back(projectOp(builder, lookup.getIndex().getDefiningOp(), {})->getResult(0));
            auto *copy = projectOp(builder, step, operands);
            current = copy->getResult(0);
            if (step != path.back())
              continue;
            for (auto [source, projected] : llvm::zip(step->getResults(), copy->getResults())) {
              if (source.use_empty())
                continue;
              auto existing = llvm::find(results, projected);
              replacements.push_back({caller, source, static_cast<unsigned>(existing - results.begin())});
              if (existing != results.end())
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
      state.addTypes(types);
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
