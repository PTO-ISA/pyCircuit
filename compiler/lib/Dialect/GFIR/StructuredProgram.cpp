#include "pycircuit/Dialect/GFIR/StructuredProgram.h"
#include "Dialect/ACIR/ACIRSourceContracts.h"
#include "Dialect/ACIR/HardwareValueAvailability.h"
#include "Dialect/ACIR/HardwareValueProofs.h"
#include "Dialect/GFIR/StructuredClocked.h"
#include "Dialect/GFIR/StructuredVerification.h"
#include "pycircuit/Analysis/GFIR/ProgramAnalysis.h"
#include "pycircuit/Analysis/GFIR/ConstructionPlan.h"
#include "pycircuit/Transforms/GFIR/ReuseReads.h"
#include "pycircuit/Dialect/ACIR/SourceOnlyOp.h"
#include "mlir/IR/Verifier.h"
#include "mlir/Pass/Pass.h"
#include "mlir/Pass/PassRegistry.h"
#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallBitVector.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringSet.h"
#include <algorithm>
#include <bit>
#include <iterator>
#include <limits>

using namespace mlir;

namespace acir::gfir {
namespace detail {

LogicalResult verifyAttributes(Operation *op, ArrayRef<StringRef> allowed) {
  for (NamedAttribute attr : op->getAttrs())
    if (!llvm::is_contained(allowed, attr.getName().getValue()))
      return op->emitOpError() << "unsupported GFIR attribute "
                               << attr.getName();
  return success();
}

bool isCombinational(Operation *op) {
  return ac::detail::isStrictBitsOperation(op) ||
         isa<ac::BitsConstantOp, ac::BitsConstant4Op, ac::BitsSelectOp,
             ac::StructCreateOp, ac::StructGetOp, ac::EnumCreateOp,
             ac::EnumToBitsOp, ac::EnumFromBitsOp>(op);
}

Value resolveRuleCapture(BlockArgument argument) {
  auto rule = dyn_cast<RuleOp>(argument.getOwner()->getParentOp());
  unsigned ordinal = argument.getArgNumber();
  if (!rule || ordinal >= rule.getCaptures().size())
    return {};
  return rule.getCaptures()[ordinal];
}

std::optional<uint64_t> loopOrdinalLimit(Value value) {
  auto conversion = value.getDefiningOp<OrdinalBitsOp>();
  if (!conversion)
    return std::nullopt;
  auto loop = dyn_cast<LoopOp>(conversion->getParentOp());
  auto ordinal = dyn_cast<BlockArgument>(conversion.getOrdinal());
  if (!loop || !ordinal || ordinal.getOwner() != conversion->getBlock() ||
      ordinal.getArgNumber() != 0)
    return std::nullopt;
  auto count = loop.getTripCountAttr().getValue();
  if (count.isNegative())
    return std::nullopt;
  return count.getZExtValue();
}

LogicalResult verifyValueOperation(const ac::HardwareAnalysis &hardware,
                                  Operation *op, StringRef scope) {
  if (auto view = dyn_cast<ac::TableViewOp>(op)) {
    auto input = cast<ac::TableType>(view.getInput().getType());
    if (view.getKind() != "reshape" && view.getKind() != "slice" &&
        view.getKind() != "transpose" &&
        (view.getKind() != "rotate" || input.getShape().size() != 1))
      return view.emitOpError(
          "GFIR supports reshapes, slices, transposes and rank-one rotations");
  } else if (!isCombinational(op) &&
             !isa<ac::TableCreateOp, ac::TableIndexOp, ac::TableReadOp,
                  ac::TableGetOp, ac::TableSplatOp, ac::TableMapOp,
                  ac::TableMatchOp, ac::TableChooseOp, ac::TableFoldOp>(op)) {
    return op->emitOpError() << "operation is unavailable in " << scope;
  }
  ac::HardwareBindings bindings;
  bindings.owner = op->getParentOfType<ModuleOp>();
  auto verifyBound = [&](Operation *value) {
    if (isa<ac::TableReadOp>(value))
      return hardware.verifyCollectionOperation(value, bindings, true,
                                                resolveRuleCapture,
                                                loopOrdinalLimit);
    return hardware.verifyResolvedOperation(value, bindings);
  };
  if (!isa<ac::TableMapOp, ac::TableMatchOp>(op))
    return verifyBound(op);
  // The native region verifiers enforce the pure Table row grammar.
  // Check the resolved types and bounds of those operations here.
  auto checked = op->walk([&](Operation *row) {
    return !isa<ac::YieldOp>(row) && failed(verifyBound(row))
               ? WalkResult::interrupt()
               : WalkResult::advance();
  });
  return success(!checked.wasInterrupted());
}

bool isStructuredLeaf(Type type, unsigned maxTableRank) {
  if (auto table = dyn_cast<ac::TableType>(type)) {
    const size_t rank = table.getShape().size();
    return rank > 0 && rank <= maxTableRank &&
           isa<ac::BitsType, ac::StructType, ac::EnumType>(table.getElementType());
  }
  return isa<ac::BitsType, ac::EnumType>(type);
}

bool matchesSignature(CallOp call, FunctionType type) {
  auto equivalent = [](TypeRange actual, TypeRange formal) {
    return actual.size() == formal.size() &&
           llvm::all_of(llvm::zip(actual, formal), [](auto pair) {
             return ac::areEquivalentHardwareTypes(std::get<0>(pair), std::get<1>(pair));
           });
  };
  if (auto signature = call.getBindingTypeAttr())
    return equivalent(cast<FunctionType>(signature.getValue()).getInputs(), type.getInputs()) &&
           equivalent(call.getOutputs().getTypes(), type.getResults());
  return equivalent(call.getInputs().getTypes(), type.getInputs()) &&
         equivalent(call.getOutputs().getTypes(), type.getResults());
}

} // namespace detail
namespace {

using detail::verifyAttributes;

struct InstancePath {
  SmallVector<InstanceOp, 2> instances;
  SmallVector<unsigned, 2> definitions;
};

SmallVector<StringAttr> symbolComponents(SymbolRefAttr symbol) {
  SmallVector<StringAttr> path{symbol.getRootReference()};
  for (auto nested : symbol.getNestedReferences())
    path.push_back(nested.getAttr());
  return path;
}

LogicalResult verifyRoot(RootOp root) {
  if (failed(verifyAttributes(root, {"callee", "kind", "domains", "execution_policy",
                                     "system_samples", "functional_step",
                                     "ac.clock_rates", "ac.async_fifos"})))
    return failure();
  auto rawDomains = root->getAttr("domains");
  auto domains = dyn_cast_if_present<ArrayAttr>(rawDomains);
  if (rawDomains && !domains)
    return root.emitOpError("domains require an array of domain bindings");
  auto samples = root.getSystemSamplesAttr();
  bool scheduled = root->hasAttr("ac.clock_rates");
  if (scheduled && (root.getKind() != "system" || !domains || domains.empty() ||
                    samples || detail::hasGeneratedDomain(root) ||
                    !root->getParentOp()->hasAttr("gfir.hierarchy")))
    return root.emitOpError("clock rates require a hierarchical System with named domains");
  if (!scheduled && root->hasAttr("ac.async_fifos"))
    return root.emitOpError("AsyncFIFO requires a System clock schedule");
  if (!scheduled && root.getKind() == "system" && !detail::hasGeneratedDomain(root) &&
      (!domains || domains.empty() || !samples || !samples.get("inputs")))
    return root.emitOpError("System requires a generated default or explicitly sampled domains");
  if (root.getKind() != "system" && samples)
    return root.emitOpError("only a System can declare sample rows");
  if (Attribute raw = root->getAttr("execution_policy")) {
    auto policy = dyn_cast<DictionaryAttr>(raw);
    auto reset = policy ? policy.getAs<StringAttr>("reset") : StringAttr();
    if (!policy || policy.size() != 1 || !reset ||
        (reset.getValue() != "strict" && reset.getValue() != "if_one"))
      return root.emitOpError("execution policy requires reset = strict or if_one");
  }
  return success();
}

LogicalResult verifyReplayValue(Operation *op, const ac::HardwareAnalysis &hardware,
                                StringRef scope) {
  if (auto constant = dyn_cast<ac::BitsConstant4Op>(op))
    if (constant.getPattern().find_first_of("xXzZ") != StringRef::npos)
      return op->emitOpError() << scope << " requires known literals";
  if (auto binary = dyn_cast<ac::BitsBinaryOp>(op))
    if ((binary.getOpcode() == "udiv" || binary.getOpcode() == "urem") &&
        !ac::detail::nonzero(binary.getRhs(), hardware, op))
      return op->emitOpError() << scope << " division requires a proven nonzero denominator";
  return success();
}

// Stutter reduction requires a complete finite-state witness. The caller
// checks that the witness is a whole read of the root's sole variable; the
// closed program analysis supplies instance/domain and resource identities.
LogicalResult verifyFixedPointExecution(
    const StructuredProgram &program, const ac::HardwareAnalysis &hardware,
    ac::detail::SourceCheckBudget &budget) {
  budget.setPhase("structured fixed-point execution");
  for (auto [index, definition] : llvm::enumerate(program.definitions)) {
    auto module = definition.module;
    const bool isRoot = index == program.rootIndex;
    if (definition.explicitDomains || !definition.childStates.empty() ||
        !definition.incomingStates.empty())
      return module.emitOpError(
          "fixed-point execution requires a single inherited domain and local state");
    if (const auto &clocked = definition.clocked) {
      if (!clocked->fifos.empty() || !clocked->memories.empty() ||
          (!isRoot && !clocked->variables.empty()))
        return module.emitOpError(
            "fixed-point execution does not admit hidden state or native resources");
      if (isRoot && clocked->rules.size() != 1)
        return module.emitOpError(
            "fixed-point root requires one atomic clocked Rule");
    }
    if (module.walk([&](Operation *op) {
          if (failed(budget.debit(1, op)))
            return WalkResult::interrupt();
          auto reject = [&](StringRef message) {
            op->emitOpError(message);
            return WalkResult::interrupt();
          };
          if (isa<RegisterOp, ExplicitMemoryOp, EffectOp>(op))
            return reject("fixed-point execution does not admit explicit "
                          "storage, assertions or observations");
          if (auto guard = dyn_cast<GuardOp>(op))
            if (!ac::detail::literalIs(guard.getPredicate(), 1, hardware, op))
              return reject("fixed-point callable guards must be total and unconditional");
          return failed(verifyReplayValue(op, hardware, "fixed-point execution"))
                     ? WalkResult::interrupt()
                     : WalkResult::advance();
        }).wasInterrupted())
      return failure();
  }
  return success();
}

LogicalResult verifyRequestInterface(
    ModuleOp module, const StructuredClocked &clocked, StringAttr publication,
    const ac::HardwareAnalysis &hardware, bool timing,
    ac::detail::SourceCheckBudget &budget) {
  auto signature = module.getFunctionType();
  auto inputs = module.getInputNames();
  auto outputs = module.getOutputNames();
  auto error = [&] {
    return module.emitOpError("request execution requires the checked request/response ABI for its strategy");
  };
  if (!publication || signature.getNumInputs() != (timing ? 3u : 2u) || signature.getNumResults() < 2 ||
      inputs[0] != StringAttr::get(module.getContext(), "request") ||
      inputs[1] != StringAttr::get(module.getContext(), "active") ||
      (timing && inputs[2] != StringAttr::get(module.getContext(), "consume")) ||
      outputs[0] != StringAttr::get(module.getContext(), "ack") ||
      outputs[1] != StringAttr::get(module.getContext(), "completion") ||
      clocked.fifos.size() != (timing ? 2u : 0u) || !clocked.memories.empty())
    return error();
  auto bitOne = [&](Type type) {
    auto width = hardware.getPackedWidth(type, {}, module);
    return isa<ac::BitsType>(type) && succeeded(width) && *width == 1;
  };
  if (!bitOne(signature.getInput(1)) || (timing && !bitOne(signature.getInput(2))) ||
      !bitOne(signature.getResult(0)))
    return error();
  auto request = dyn_cast<ac::StructType>(signature.getInput(0));
  auto response = dyn_cast<ac::StructType>(signature.getResult(1));
  auto declaration = response ? hardware.lookupStruct(response) : ac::StructOp();
  if (!request || !declaration)
    return error();
  auto field = hardware.lookupField(declaration, publication, module,
      [&](uint64_t work, Operation *site) { return budget.debit(work, site); });
  if (failed(field))
    return failure();
  if (!*field || !bitOne((*field)->declaredType))
    return error();
  auto *yield = module.getBody().front().getTerminator();
  auto ruleIndex = [&](unsigned result) -> std::optional<unsigned> {
    auto value = yield->getOperand(result).getDefiningOp<ResultOp>();
    if (value)
      for (auto [index, rule] : llvm::enumerate(clocked.rules)) {
        auto operation = rule.operation;
        if (operation.getSymName() == value.getRule())
          return index;
      }
    return std::nullopt;
  };
  auto offer = ruleIndex(0), consume = ruleIndex(1);
  if (!offer || !consume || offer == consume)
    return error();
  for (unsigned port = 2; port < outputs.size(); ++port)
    if (!isa<ac::BitsType>(signature.getResult(port)) ||
        outputs[port] != StringAttr::get(module.getContext(), "snapshot_" + std::to_string(port - 2)))
      return error();
  if (!timing)
    return success();
  for (auto [index, ingress] : llvm::enumerate(clocked.fifos)) {
    const auto &egress = clocked.fifos[1 - index];
    if (ingress.producers.size() == 1 && ingress.producers.front() == *offer &&
        egress.consumers.size() == 1 && egress.consumers.front() == *consume &&
        ingress.consumers.size() == 1 && ingress.consumers == egress.producers &&
        ingress.consumers.front() != *offer && ingress.consumers.front() != *consume &&
        ingress.element == request && egress.element == response)
      return success();
  }
  return error();
}

LogicalResult verifyFunctionalRequestClosure(
    const StructuredProgram &program, const ac::HardwareAnalysis &hardware,
    ac::detail::SourceCheckBudget &budget) {
  budget.setPhase("structured functional request execution");
  for (const auto &definition : program.definitions) {
    auto module = definition.module;
    if (definition.explicitDomains ||
        (definition.clocked && (!definition.clocked->fifos.empty() || !definition.clocked->memories.empty())))
      return module.emitOpError("functional requests require scalar state and a resource-free closure");
    if (module.walk([&](Operation *op) {
          if (failed(budget.debit(1, op)))
            return WalkResult::interrupt();
          if (auto variable = dyn_cast<VarOp>(op))
            if (!isa<ac::BitsType>(variable.getInitial().getType())) {
              variable.emitOpError("functional requests require finite scalar state");
              return WalkResult::interrupt();
            }
          if (isa<RegisterOp, ExplicitMemoryOp>(op)) {
            op->emitOpError("functional requests do not admit explicit storage");
            return WalkResult::interrupt();
          }
          return failed(verifyReplayValue(op, hardware, "functional request execution"))
                     ? WalkResult::interrupt()
                     : WalkResult::advance();
        }).wasInterrupted())
      return failure();
  }
  return success();
}

LogicalResult verifyAtomicStep(
    RootOp root, const StructuredDefinition &definition, ac::HardwareAnalysis &hardware) {
  auto declaration = root.getFunctionalStepAttr();
  auto states = declaration.getAs<ArrayAttr>("state");
  auto tables = declaration.getAs<ArrayAttr>("tables");
  bool hasStop = bool(declaration.get("stop"));
  if (!states || !tables || declaration.size() != 2u + unsigned(hasStop))
    return root.emitOpError("functional_step requires state and tables arrays and an optional stop");
  // A clocked child requires a clocked parent or explicit domains.
  if (root.getKind() != "module" || definition.clocked || definition.explicitDomains ||
      definition.hasChecks())
    return root.emitOpError("functional_step requires a pure combinational module without checks or availability");

  SmallVector<unsigned> inputs, outputs;
  auto module = definition.module;
  auto signature = module.getFunctionType();
  auto bitsWidth = [&](Type type) -> std::optional<unsigned> {
    if (!isa<ac::BitsType>(type))
      return std::nullopt;
    auto width = hardware.getPackedWidth(type, {}, module);
    if (failed(width) || !*width || *width > 64)
      return std::nullopt;
    return unsigned(*width);
  };
  for (Type type : signature.getInputs()) {
    if (auto table = dyn_cast<ac::TableType>(type)) {
      if (table.getShape().size() != 1)
        return root.emitOpError("functional_step table inputs must have rank one");
      auto size = hardware.getTableSize(table, {}, module);
      if (failed(size) || !*size)
        return root.emitOpError("functional_step table inputs require a positive row count");
      type = table.getElementType();
    }
    auto width = bitsWidth(type);
    if (!width)
      return root.emitOpError("functional_step inputs require Bits of width 1 to 64 per element");
    inputs.push_back(*width);
  }
  for (Type type : signature.getResults()) {
    auto width = bitsWidth(type);
    if (!width)
      return root.emitOpError("functional_step outputs require scalar Bits of width 1 to 64");
    outputs.push_back(*width);
  }
  auto ordinal = [](DictionaryAttr record, StringRef key, unsigned count) -> std::optional<unsigned> {
    auto value = record ? record.getAs<IntegerAttr>(key) : IntegerAttr();
    if (!value || !value.getType().isSignlessInteger(64) || value.getInt() < 0 ||
        uint64_t(value.getInt()) >= count)
      return std::nullopt;
    return unsigned(value.getInt());
  };
  llvm::BitVector written(signature.getNumInputs());
  for (Attribute raw : states) {
    auto row = dyn_cast<DictionaryAttr>(raw);
    auto input = ordinal(row, "input", signature.getNumInputs());
    auto next = ordinal(row, "next", signature.getNumResults());
    if (!input || !next || row.size() != 2 || isa<ac::TableType>(signature.getInput(*input)) ||
        inputs[*input] != outputs[*next] || written.test(*input))
      return root.emitOpError("functional_step state needs a unique scalar input and a same-width next result");
    written.set(*input);
  }
  for (Attribute raw : tables) {
    auto row = dyn_cast<DictionaryAttr>(raw);
    auto input = ordinal(row, "input", signature.getNumInputs());
    auto enable = ordinal(row, "enable", signature.getNumResults());
    auto index = ordinal(row, "index", signature.getNumResults());
    auto value = ordinal(row, "value", signature.getNumResults());
    if (!input || !enable || !index || !value || row.size() != 4 ||
        !isa<ac::TableType>(signature.getInput(*input)) || written.test(*input) ||
        outputs[*enable] != 1 || outputs[*value] != inputs[*input])
      return root.emitOpError("functional_step table write needs a unique table input, Bits1 enable, "
                              "scalar index and element-width value results");
    written.set(*input);
  }
  if (hasStop) {
    auto stop = ordinal(declaration, "stop", signature.getNumResults());
    if (!stop || outputs[*stop] != 1)
      return root.emitOpError("functional_step stop must select a Bits1 result");
  }
  return success();
}

/// Topological ordering over an explicit dependency graph. Include unused
/// definitions and wires so an invalid feedback edge cannot disappear at emit.
FailureOr<SmallVector<unsigned>>
getOrder(ArrayRef<SmallVector<unsigned>> dependents,
         SmallVector<unsigned> remaining, Operation *site, StringRef cycle) {
  SmallVector<unsigned> order;
  for (auto [i, count] : llvm::enumerate(remaining))
    if (count == 0)
      order.push_back(i);
  for (unsigned head = 0; head < order.size(); ++head)
    for (unsigned next : dependents[order[head]])
      if (--remaining[next] == 0)
        order.push_back(next);
  if (order.size() != remaining.size())
    return site->emitOpError() << cycle;
  return order;
}

// The ordinal of one reference formal of a module.
std::optional<unsigned> referenceOrdinal(ModuleOp module, StringRef name) {
  if (auto rows = module.getRefFormalsAttr())
    for (auto [ordinal, raw] : llvm::enumerate(rows))
      if (cast<DictionaryAttr>(raw).getAs<StringAttr>("name").getValue() == name)
        return ordinal;
  return std::nullopt;
}

class Analyzer {
public:
  Analyzer(mlir::ModuleOp package, ac::HardwareAnalysis &hardware,
           ac::detail::SourceCheckBudget &budget)
      : package(package), hardware(hardware), budget(budget),
        hierarchy(package->hasAttr("gfir.hierarchy")),
        debit([&budget](uint64_t work, Operation *site) {
          return budget.debit(work, site);
        }) {}
  FailureOr<StructuredProgram> run();

private:
  llvm::StringMap<std::pair<unsigned, unsigned>> explicitInputs;
  llvm::DenseMap<Operation *, std::pair<Value, Value>> domainPins;
  LogicalResult verifyDefinition(ModuleOp module, bool clocked);
  FailureOr<StructuredDefinition> analyzeDefinition(ModuleOp module);
  LogicalResult planHardware(StructuredDefinition &definition);
  LogicalResult bindOrderedMethods(StructuredDefinition &definition,
                                   StructuredClocked &local);
  FailureOr<const StructuredMethodEffects *>
  bindOrderedCall(StructuredDefinition &definition, StructuredClocked &local,
                  CallOp call, std::optional<unsigned> rule);
  FailureOr<InstancePath> resolveInstancePath(ModuleOp owner, ArrayRef<StringAttr> names,
                                               CallOp call);
  FailureOr<unsigned> bindStateRoute(StructuredDefinition &caller, const InstancePath &path,
                                     unsigned state, bool writes, unsigned rule, CallOp call);
  LogicalResult bindMethodFormals(StructuredDefinition &caller, StructuredChildMethod &binding,
                                 MethodOp method, const StructuredMethodEffects &effect,
                                 unsigned rule, CallOp call);
  LogicalResult analyzeAvailability(
      StructuredDefinition &definition,
      const llvm::DenseMap<Operation *, unsigned> &clockedCallNodes);
  LogicalResult analyzeOrderedCaptureAvailability(
      StructuredDefinition &definition, ArrayRef<StructuredAvailability> wireSources);
  FailureOr<SmallVector<unsigned>> orderDefinitions(ArrayRef<ModuleOp> modules);
  FailureOr<unsigned> findWire(const StructuredDefinition &definition,
                               const ac::WireEndpoint &endpoint, Operation *site);
  FailureOr<analysis::FieldRef> updateField(const analysis::FieldTree &tree,
                                             StructUpdateOp update);
  LogicalResult addValue(StructuredDefinition &definition, Value value);
  FailureOr<SmallVector<ac::WireEndpoint>> dependencies(ac::WireEndpoint endpoint);
  FailureOr<bool> isCommittedSnapshot(ac::WireEndpoint endpoint,
                                      const llvm::SmallDenseSet<Operation *, 2> &reads,
                                      RuleOp rule);
  FailureOr<uint64_t> verifyPureLoop(LoopOp loop);
  FailureOr<SmallVector<ac::WireEndpoint>>
  pureLoopDependencies(LoopOp loop, unsigned result, ac::FieldPath path);
  LogicalResult bindCall(CallOp call, InstanceOp receiver,
                         ModuleOp callee);
  LogicalResult describeFifoQuery(StructuredDefinition &definition,
                                  StructuredWire &wire, CallOp call,
                                  StructuredFifoUse use);
  LogicalResult appendReadyDependencies(const StructuredDefinition &definition,
                                        const StructuredFifo &fifo,
                                        std::optional<unsigned> rule,
                                        SmallVectorImpl<unsigned> &dependencies);

  mlir::ModuleOp package;
  ac::HardwareAnalysis &hardware;
  ac::detail::SourceCheckBudget &budget;
  const bool hierarchy;
  const analysis::FieldDebit debit;
  llvm::DenseMap<Operation *, SmallVector<ac::OutputDependency>> explicitMemoryDependencies;
  llvm::DenseMap<Operation *, llvm::BitVector> usedResultPorts;
  llvm::DenseSet<Operation *> clockedModules;
  llvm::DenseMap<Operation *, llvm::SmallDenseSet<unsigned>> inputDemands;
  bool inputDemandsChanged = false;
  StructuredProgram result;
};

// Static construction templates are optional provenance. Check their shape
// without interpreting expressions or expanding the loop a second time.
LogicalResult verifyStaticLoops(ModuleOp module, Attribute raw,
                                ac::detail::SourceCheckBudget &budget) {
  auto loops = dyn_cast<ArrayAttr>(raw);
  if (!loops)
    return module.emitOpError("ac.static_loops requires an array");
  auto nonnegative = [](IntegerAttr number) {
    return number && number.getType().isSignlessInteger(64) && number.getInt() >= 0;
  };
  auto pathStep = [&](Attribute step) {
    if (auto field = dyn_cast<StringAttr>(step))
      return !field.getValue().empty();
    return nonnegative(dyn_cast<IntegerAttr>(step));
  };
  llvm::DenseSet<Attribute> paths, seen;
  SmallVector<Attribute> pending;
  for (Attribute item : loops) {
    auto loop = dyn_cast<DictionaryAttr>(item);
    if (!loop || loop.size() != 4)
      return module.emitOpError("ac.static_loops expects path, index, count and bindings");
    auto path = loop.getAs<ArrayAttr>("path");
    auto index = loop.getAs<StringAttr>("index");
    auto bindings = loop.getAs<ArrayAttr>("bindings");
    if (!path || path.empty() || !index || index.getValue().empty() ||
        !nonnegative(loop.getAs<IntegerAttr>("count")) || !bindings)
      return module.emitOpError("invalid ac.static_loops descriptor");
    if (failed(budget.debit(1 + path.size() + bindings.size(), module)))
      return failure();
    if (!llvm::all_of(path, pathStep) || !paths.insert(path).second)
      return module.emitOpError("invalid or duplicate ac.static_loops path");
    for (Attribute entry : bindings) {
      auto binding = dyn_cast<DictionaryAttr>(entry);
      auto targets = binding ? binding.getAs<ArrayAttr>("targets") : ArrayAttr();
      if (!targets || binding.size() != 2 || !binding.get("value"))
        return module.emitOpError("ac.static_loops binding requires targets and value");
      if (failed(budget.debit(targets.size(), module)))
        return failure();
      pending.append(targets.begin(), targets.end());
      pending.push_back(binding.get("value"));
    }
  }
  // MLIR can share subexpressions. Visit each distinct node only once.
  while (!pending.empty()) {
    Attribute node = pending.pop_back_val();
    if (!seen.insert(node).second)
      continue;
    auto expr = dyn_cast<ArrayAttr>(node);
    auto kind = expr && !expr.empty() ? dyn_cast<StringAttr>(expr[0]) : StringAttr();
    if (!kind || kind.getValue().empty())
      return module.emitOpError("ac.static_loops expression requires a node kind");
    if (failed(budget.debit(expr.size(), module)))
      return failure();
    for (Attribute operand : expr.getValue().drop_front())
      if (!isa<StringAttr>(operand))
        pending.push_back(operand);
  }
  return success();
}

LogicalResult Analyzer::verifyDefinition(ModuleOp module, bool clocked) {
  auto body = &module.getBody().front();
  if (failed(verifyAttributes(module, {"sym_name", "function_type", "source_owner",
                                       "input_names", "output_names", "domains",
                                       "ref_formals", "ac.port_domains",
                                       "reset_kind", "ac.static_loops"})))
    return failure();
  if (Attribute loops = module->getAttr("ac.static_loops")) {
    if (!hierarchy)
      return module.emitOpError("ac.static_loops requires a preserved hierarchy");
    if (failed(verifyStaticLoops(module, loops, budget)))
      return failure();
  }
  if (Attribute raw = module->getAttr("reset_kind")) {
    auto kind = dyn_cast<StringAttr>(raw);
    if (!clocked || !result.namedClockDomains || !kind ||
        (kind.getValue() != "sync" && kind.getValue() != "async"))
      return module.emitOpError("reset_kind requires a clocked Module in a named clock graph");
  }
  Attribute rawDomains = module->getAttr("domains");
  auto domains = dyn_cast_if_present<ArrayAttr>(rawDomains);
  bool explicitRoot = !explicitInputs.empty() && module.getSymName() == result.root.getCalleeAttr().getValue();
  llvm::StringMap<ClockSourceOp> derivedDomains;
  for (auto clock : body->getOps<ClockSourceOp>()) {
    if (!explicitRoot)
      return clock.emitOpError("registered clock source requires the explicit domain root");
    if (failed(verifyAttributes(clock, {"domain", "source_domain", "occurrence"})))
      return failure();
    if (explicitInputs.count(clock.getDomain()) ||
        !derivedDomains.try_emplace(clock.getDomain(), clock).second)
      return clock.emitOpError("repeated clock domain name");
  }
  if (module->hasAttr("ac.port_domains") &&
      (!explicitRoot || !module->getAttrOfType<DictionaryAttr>("ac.port_domains")))
    return module.emitOpError("port domains require an explicit named root");
  if (explicitRoot) {
    if (!domains || domains.size() != explicitInputs.size() + derivedDomains.size())
      return module.emitOpError("formal domains must match external and derived clock names");
    llvm::StringSet<> seen;
    for (Attribute raw : domains) {
      auto name = dyn_cast<StringAttr>(raw);
      if (!name || (!explicitInputs.count(name.getValue()) &&
                    !derivedDomains.contains(name.getValue())) ||
          !seen.insert(name.getValue()).second)
        return module.emitOpError("unknown or repeated explicit domain");
    }
    for (auto clock : body->getOps<ClockSourceOp>())
      if (!seen.contains(clock.getSourceDomain()))
        return clock.emitOpError("source_domain must be an existing clock domain");
    for (Operation &op : *body)
      if (isa<VarOp, MethodOp, RuleOp>(op))
        return op.emitOpError("explicit domain wrapper cannot own local transactions");
  } else if (clocked) {
    if (!domains || domains.size() != 1 ||
        domains[0] != StringAttr::get(module.getContext(), "default"))
      return module.emitOpError("clocked module requires the default formal domain");
    for (ArrayAttr names : {module.getInputNames(), module.getOutputNames()})
      if (llvm::any_of(names, [](Attribute attr) {
            auto name = cast<StringAttr>(attr).getValue();
            return name == "pyc_clk" || name == "pyc_rst";
          }))
        return module.emitOpError("root port conflicts with a generated domain port");
  } else if (rawDomains && (!domains || !domains.empty())) {
    return module.emitOpError("structured combinational module requires empty domains");
  }
  llvm::StringMap<InstanceOp> instances;
  llvm::SmallDenseSet<Operation *> bound;
  for (auto instance : body->getOps<InstanceOp>()) {
    if (failed(verifyAttributes(instance, {"sym_name", "callee", "domains",
                                          "ref_actuals", "ac.payload_constraint",
                                          "ac.async_bindings", "ac.async_endpoint"})))
      return failure();
    auto *callee = hardware.lookupDefinition(instance.getCalleeAttr().getValue());
    if (result.root.getKind() == "system" &&
        instance.getCalleeAttr() == result.root.getCalleeAttr())
      return instance.emitOpError("System cannot be used as a child module");
    if (!explicitInputs.empty() && instance.getCalleeAttr() == result.root.getCalleeAttr())
      return instance.emitOpError("explicit domain wrapper cannot be a child");
    const bool native = isa_and_nonnull<PrimitiveOp>(callee);
    if (instance->hasAttr("ac.async_bindings") &&
        (!explicitRoot || !result.root->hasAttr("ac.clock_rates") ||
         !instance->getAttrOfType<DictionaryAttr>("ac.async_bindings")))
      return instance.emitOpError("AsyncFIFO bindings require a scheduled System child");
    if (instance->hasAttr("ac.async_endpoint") &&
        (!native || !result.root->hasAttr("ac.clock_rates") ||
         !instance->getAttrOfType<UnitAttr>("ac.async_endpoint") ||
         cast<PrimitiveOp>(callee).getNativeKind() != "fifo"))
      return instance.emitOpError("AsyncFIFO endpoint requires a scheduled FIFO");
    if (explicitRoot && native)
      return instance.emitOpError("explicit domain wrapper cannot own native resources");
    if (native) {
      if (instance.getRefActualsAttr())
        return instance.emitOpError("native resources take no module references");
      bound.insert(instance);
    } else if (!isa_and_nonnull<ModuleOp>(callee)) {
      return instance.emitOpError("callee must be a defined Module or native primitive");
    } else {
      if (instance->hasAttr("ac.payload_constraint"))
        return instance.emitOpError("payload constraint requires a native resource instance");
    }
    const bool inheritsClock = native || clockedModules.contains(callee);
    if (inheritsClock && !clocked && !explicitRoot)
      return instance.emitOpError("clocked child requires the parent's default domain");
    if (explicitRoot && (inheritsClock || result.root->hasAttr("ac.clock_rates"))) {
      auto binding = instance->getAttrOfType<DictionaryAttr>("domains");
      auto name = binding ? binding.getAs<StringAttr>("default") : StringAttr();
      if (!binding || binding.size() != 1 || !name ||
          (!explicitInputs.count(name.getValue()) && !derivedDomains.contains(name.getValue())))
        return instance.emitOpError("clocked child requires an explicit named domain binding");
      // Validate the reset source even when no hardware plan will be built.
      auto domain = name.getValue();
      auto source = derivedDomains.lookup(domain);
      llvm::SmallDenseSet<Operation *> visited;
      while (auto derived = derivedDomains.lookup(domain)) {
        if (failed(budget.debit(1, derived)))
          return failure();
        if (!visited.insert(derived).second)
          return derived.emitOpError("cyclic clock domains lack an external reset");
        domain = derived.getSourceDomain();
      }
      auto [clock, reset] = explicitInputs.lookup(domain);
      if (!hierarchy)
        domainPins.try_emplace(instance, source ? Value(source.getResult()) : body->getArgument(clock),
                               body->getArgument(reset));
    } else if (auto raw = instance->getAttr("domains")) {
      auto binding = dyn_cast<DictionaryAttr>(raw);
      if (!binding ||
          (inheritsClock
               ? (binding.size() != 1 ||
                  binding.getAs<StringAttr>("default") !=
                      StringAttr::get(module.getContext(), "default"))
               : !binding.empty()))
        return instance.emitOpError("unsupported structured instance domain binding");
    }
    instances.try_emplace(instance.getSymName(), instance);
  }
  // Every reference actual of an instance binds one callee formal, in the
  // callee's order, to a sibling instance or to a formal of this module.
  // It is settled before any call is read: an instance may name a sibling
  // declared later in the same module.
  ArrayAttr noFormals = ArrayAttr::get(module.getContext(), {});
  auto ownFormals = module.getRefFormalsAttr();
  for (auto instance : body->getOps<InstanceOp>()) {
    auto callee = dyn_cast_or_null<ModuleOp>(
        hardware.lookupDefinition(instance.getCalleeAttr().getValue()));
    auto formals = callee ? callee.getRefFormalsAttr() : ArrayAttr();
    auto actuals = instance.getRefActualsAttr();
    // An absent attribute binds no formal, which is right only for a callee
    // that takes none. Another tool may spell an empty list out: it binds
    // the same nothing, so both lists are read as arrays from here on.
    if (!formals && !actuals)
      continue;
    formals = formals ? formals : noFormals;
    actuals = actuals ? actuals : noFormals;
    if (actuals.size() != formals.size())
      return instance.emitOpError(
          "reference actuals must cover exactly the callee's reference formals");
    for (auto [position, raw] : llvm::enumerate(actuals)) {
      auto actual = cast<DictionaryAttr>(raw);
      auto formal = cast<DictionaryAttr>(formals[position]);
      if (actual.getAs<StringAttr>("formal") != formal.getAs<StringAttr>("name"))
        return instance.emitOpError("reference actuals must follow the callee's formal order");
      auto target = actual.getAs<SymbolRefAttr>("symbol");
      auto accepts = formal.getAs<FlatSymbolRefAttr>("target");
      StructuredReferenceActual binding;
      binding.target = accepts;
      if (actual.getAs<StringAttr>("kind").getValue() == "local_instance") {
        auto local = instances.lookup(target.getRootReference().getValue());
        if (local == instance)
          return instance.emitOpError("an instance cannot be its own module reference");
        if (local && local.getCalleeAttr() == accepts)
          binding.local = local;
      } else if (auto index = referenceOrdinal(
                     module, target.getRootReference().getValue())) {
        auto row = cast<DictionaryAttr>(ownFormals[*index]);
        if (row.getAs<SymbolRefAttr>("target") == accepts)
          binding.formal = *index;
      }
      if (!binding.local && !binding.formal)
        return instance.emitOpError("reference actual must name an instance or formal "
                                    "that accepts the callee formal's definition");
      result.referenceActuals[instance].push_back(binding);
    }
  }
  llvm::StringSet<> registers;
  auto matchesDomainInputs = [&](StringRef domain, Value clock, Value reset = {}) {
    auto pins = explicitInputs.find(domain);
    return pins != explicitInputs.end() &&
           clock == body->getArgument(pins->second.first) &&
           (!reset || reset == body->getArgument(pins->second.second));
  };
  for (Operation &op : *body) {
    if (isa<InstanceOp, ClockSourceOp, StaticForOp, ac::StaticGetOp>(op) ||
        (clocked && isa<VarOp, MethodOp, RuleOp, ReadOp>(op)))
      continue;
    if (clocked && isa<ResultOp>(op)) {
      if (failed(verifyAttributes(&op, {"rule", "ordinal"})))
        return failure();
      continue;
    }
    if (isa<YieldOp>(op)) {
      if (failed(verifyAttributes(&op, {})))
        return failure();
      continue;
    }
    if (auto async = dyn_cast<AsyncRegOp>(op)) {
      if (failed(verifyAttributes(async, {"instance_name", "occurrence",
                                          "source_domain", "target_domain",
                                          "target_edge", "reset_polarity"})))
        return failure();
      if (!explicitRoot)
        return async.emitOpError("requires explicit clock domains on the root");
      if (!registers.insert(async.getInstanceName()).second ||
          instances.contains(async.getInstanceName()))
        return async.emitOpError("CDC instance name is repeated");
      if (!matchesDomainInputs(async.getSourceDomain(), async.getSourceClock()) ||
          !matchesDomainInputs(async.getTargetDomain(), async.getTargetClock(),
                               async.getReset()))
        return async.emitOpError("pins must match their declared domain inputs");
      continue;
    }
    if (auto fifo = dyn_cast<AsyncFifoOp>(op)) {
      if (failed(verifyAttributes(fifo, {"instance_name", "occurrence", "depth",
                                         "write_domain", "read_domain", "write_edge",
                                         "read_edge", "write_reset_polarity",
                                         "read_reset_polarity"})))
        return failure();
      if (!explicitRoot)
        return fifo.emitOpError("requires explicit clock domains on the root");
      if (!registers.insert(fifo.getInstanceName()).second ||
          instances.contains(fifo.getInstanceName()))
        return fifo.emitOpError("CDC instance name is repeated");
      if (!matchesDomainInputs(fifo.getWriteDomain(), fifo.getWriteClock(),
                               fifo.getWriteReset()) ||
          !matchesDomainInputs(fifo.getReadDomain(), fifo.getReadClock(),
                               fifo.getReadReset()))
        return fifo.emitOpError("pins must match their declared domain inputs");
      continue;
    }
    if (isa<RegisterOp, ExplicitMemoryOp>(op)) {
      const bool memory = isa<ExplicitMemoryOp>(op);
      if (failed(memory
                     ? verifyAttributes(&op, {"instance_name", "callee", "parameters",
                                               "type_arguments", "occurrence"})
                     : verifyAttributes(&op, {"instance_name", "callee",
                                               "type_arguments", "occurrence",
                                               "edge", "reset_kind", "reset_polarity",
                                               "init_kind"})))
        return failure();
      auto name = op.getAttrOfType<StringAttr>("instance_name").getValue();
      if (!registers.insert(name).second || instances.contains(name))
        return op.emitOpError("explicit storage instance name is repeated");
      auto callee = op.getAttrOfType<FlatSymbolRefAttr>("callee");
      auto imported = dyn_cast_or_null<ac::ModuleImportOp>(
          hardware.lookupDefinition(callee.getValue()));
      if (!(memory ? ac::detail::isExplicitMemoryImport(imported)
                   : ac::detail::isExplicitRegisterImport(imported)))
        return op.emitOpError("requires a canonical explicit storage declaration");
      auto signature = imported.getFunctionType();
      if (op.getNumOperands() != signature.getNumInputs() ||
          op.getNumResults() != signature.getNumResults())
        return op.emitOpError("explicit storage requires all declared pins");
      auto parameters = memory ? cast<ExplicitMemoryOp>(op).getParameters()
                               : Builder(op.getContext()).getArrayAttr({});
      auto bindings = hardware.bindCallee(
          imported, parameters, op.getAttrOfType<ArrayAttr>("type_arguments"), {}, &op);
      if (failed(bindings))
        return failure();
      auto check = [&](Type actual, Type formal) -> LogicalResult {
        auto expected = hardware.resolveType(formal, *bindings, &op);
        auto supplied = hardware.resolveType(actual, {}, &op);
        if (failed(expected) || failed(supplied))
          return failure();
        if (*supplied != *expected)
          return op.emitOpError(memory ? "explicit Memory pin type differs from its declaration"
                                       : "explicit register pin type differs from its declaration");
        return success();
      };
      for (auto [actual, formal] :
           llvm::zip_equal(op.getOperandTypes(), signature.getInputs()))
        if (failed(check(actual, formal)))
          return failure();
      for (auto [actual, formal] :
           llvm::zip_equal(op.getResultTypes(), signature.getResults()))
        if (failed(check(actual, formal)))
          return failure();
      if (failed(hardware.verifyResolvedOperation(&op, {})))
        return failure();
      if (memory) {
        auto dependencies = hardware.getImportDependencies(imported, *bindings);
        if (failed(dependencies))
          return failure();
        explicitMemoryDependencies.try_emplace(&op, std::move(*dependencies));
      }
      continue;
    }
    if (auto call = dyn_cast<CallOp>(op)) {
      if (clocked && call.getInterfaceAttr())
        continue;
      if (failed(verifyAttributes(call, {"receiver"})))
        return failure();
      auto receiverAttr = call.getReceiverAttr();
      auto receiver = receiverAttr ? instances.lookup(receiverAttr.getRootReference().getValue())
                                   : InstanceOp();
      if (!receiver)
        return call.emitOpError("receiver must be a declared local instance");
      auto callee = dyn_cast_or_null<ModuleOp>(
          hardware.lookupDefinition(receiver.getCalleeAttr().getValue()));
      if (!callee)
        return receiver.emitOpError("callee must be a defined structured module");
      if (!bound.insert(receiver).second)
        return call.emitOpError("instance already has a call binding");
      if (failed(bindCall(call, receiver, callee)))
        return failure();
      continue;
    }
    if (auto loop = dyn_cast<LoopOp>(op)) {
      auto work = verifyPureLoop(loop);
      if (failed(work) || failed(budget.debit(*work, loop)))
        return failure();
      continue;
    }
    if (failed(detail::verifyValueOperation(hardware, &op,
                                            "the GFIR graph")))
      return failure();
  }
  for (auto instance : body->getOps<InstanceOp>())
    if (!bound.contains(instance))
      return instance.emitOpError("instance requires a call binding");
  return success();
}

LogicalResult Analyzer::bindCall(CallOp call,
                                 InstanceOp receiver, ModuleOp callee) {
  if (!detail::matchesSignature(call, callee.getFunctionType()))
    return call.emitOpError("instance call type does not match callee signature");
  result.graphReceivers.try_emplace(call, receiver);
  if (hierarchy) {
    result.instanceCalls.try_emplace(receiver, call);
    return success();
  }
  if (failed(budget.debit(call.getNumResults(), call)))
    return failure();
  auto &used = usedResultPorts.try_emplace(callee, call.getNumResults()).first->second;
  for (auto [ordinal, output] : llvm::enumerate(call.getOutputs()))
    if (!output.use_empty())
      used.set(ordinal);
  return success();
}

FailureOr<InstancePath>
Analyzer::resolveInstancePath(ModuleOp owner, ArrayRef<StringAttr> names, CallOp call) {
  if (failed(budget.debit(names.size(), call)))
    return failure();
  InstancePath path;
  for (auto name : names) {
    auto instance = dyn_cast_or_null<InstanceOp>(SymbolTable::lookupSymbolIn(owner, name));
    auto *callee = instance ? hardware.lookupDefinition(instance.getCalleeAttr().getValue())
                            : nullptr;
    if (!isa_and_nonnull<ModuleOp>(callee))
      return call.emitOpError("receiver or owner path requires declared ordinary instances");
    unsigned ordinal = result.definitionIds.lookup(callee);
    if (!result.definitions[ordinal].clocked)
      return call.emitOpError("Method state path must share the caller's default domain");
    path.instances.push_back(instance);
    path.definitions.push_back(ordinal);
    owner = cast<ModuleOp>(callee);
  }
  return path;
}

FailureOr<unsigned> Analyzer::bindStateRoute(StructuredDefinition &caller,
                                              const InstancePath &path,
                                              unsigned state, bool writes,
                                              unsigned rule, CallOp call) {
  unsigned leaf = path.definitions.back();
  StructuredStateRoute route{path.instances, leaf, state};
  if (failed(budget.debit(caller.childStates.size() + path.instances.size(), call)))
    return failure();
  auto existing = llvm::find_if(caller.childStates, [&](const auto &entry) {
    return entry.route == route;
  });
  if (existing == caller.childStates.end()) {
    caller.childStates.push_back({route, {}});
    existing = std::prev(caller.childStates.end());
  }
  // Writable actuals still need an owner slot. The bound transaction
  // analysis checks the actual writes, without building HWIR proposal routes.
  if (hierarchy)
    return existing - caller.childStates.begin();
  if (writes) {
    if (existing->writer && *existing->writer != rule)
      return call.emitOpError("child state write overlaps another Rule");
    if (llvm::any_of(result.definitions[leaf].clocked->rules,
                                [&](const StructuredRule &entry) {
                                  return llvm::is_contained(entry.writes, state);
                                }))
      return call.emitOpError("child Method state overlaps a local Rule writer");
    existing->writer = rule;
  }
  for (unsigned ordinal : path.definitions) {
    auto &owner = result.definitions[ordinal];
    route.path.erase(route.path.begin());
    if (writes &&
        llvm::any_of(owner.childStates, [&](const auto &entry) {
          return entry.route == route && entry.writer;
        }))
      return call.emitOpError("child Method state overlaps a descendant Rule writer");
    auto incoming = llvm::find_if(owner.incomingStates, [&](const auto &entry) {
      return entry.route == route;
    });
    if (incoming == owner.incomingStates.end())
      owner.incomingStates.push_back({route, writes});
    else
      incoming->writable |= writes;
  }
  return existing - caller.childStates.begin();
}

LogicalResult Analyzer::bindMethodFormals(StructuredDefinition &caller,
                                           StructuredChildMethod &binding,
                                           MethodOp method,
                                           const StructuredMethodEffects &effect,
                                           unsigned rule, CallOp call) {
  auto writable = method.getWritableAttr();
  auto bindings = call.getBindingsAttr();
  if ((writable ? writable.size() : 0) != (bindings ? bindings.size() : 0))
    return call.emitOpError("all and only writable Method formals require bindings");
  if (!bindings)
    return success();
  llvm::SmallDenseSet<unsigned> formalOrdinals;
  for (auto row : writable)
    formalOrdinals.insert(cast<IntegerAttr>(row.getValue()).getValue().getZExtValue());
  struct Place {
    StructuredStateRoute route;
    uint64_t low, high;
  };
  SmallVector<Place> places;
  for (unsigned state : effect.states)
    places.push_back({{binding.path, binding.definition, state},
                      0, std::numeric_limits<uint64_t>::max()});
  for (auto raw : bindings) {
    auto row = cast<DictionaryAttr>(raw);
    unsigned formal = row.getAs<IntegerAttr>("ordinal").getValue().getZExtValue();
    if (!formalOrdinals.contains(formal))
      return call.emitOpError("binding ordinal must refer to a writable Method formal");
    auto names = symbolComponents(row.getAs<SymbolRefAttr>("owner"));
    auto varName = names.pop_back_val();
    auto path = resolveInstancePath(caller.module, names, call);
    if (failed(path))
      return failure();
    bool local = path->instances.empty();
    unsigned owner = local ? result.definitions.size() : path->definitions.back();
    auto ownerModule = local ? caller.module : result.definitions[owner].module;
    auto declared = ownerModule.getBody().front().getOps<VarOp>();
    auto var = llvm::find_if(declared, [&](VarOp var) { return var.getSymNameAttr() == varName; });
    if (var == declared.end())
      return call.emitOpError("bound owner must resolve to an actual gfir.var");
    auto variable = *var;
    unsigned state = std::distance(declared.begin(), var);
    Type actual = variable.getInitial().getType();
    StructuredFormalBinding bound{formal, state, local,
                                  llvm::is_contained(effect.formalWrites, formal)};
    uint64_t low = 0, width;
    if (auto fields = row.getAs<ArrayAttr>("fields")) {
      auto projection = detail::describeStateFields(hardware, budget, actual, fields, call);
      if (failed(projection))
        return failure();
      actual = projection->types.back();
      low = projection->low;
      width = projection->width;
      bound.projection = std::move(*projection);
    } else {
      auto packed = hardware.getPackedWidth(actual, {}, call);
      if (failed(packed))
        return failure();
      width = *packed;
    }
    if (auto rowIndex = row.getAs<IntegerAttr>("index_operand")) {
      auto table = dyn_cast<ac::TableType>(actual);
      if (!table || table.getShape().size() != 1 ||
          !isa<ac::BitsType>(table.getElementType()))
        return call.emitOpError("indexed writable binding requires a rank-one Bits Table");
      bound.indexOperand = rowIndex.getValue().getZExtValue();
      ac::HardwareBindings indexBindings;
      indexBindings.owner = caller.module;
      if (failed(hardware.verifySourceIndex(call.getInputs()[*bound.indexOperand],
                                            table, indexBindings, call,
                                            detail::resolveRuleCapture,
                                            detail::loopOrdinalLimit)))
        return failure();
      bound.table = table;
      actual = table.getElementType();
    }
    auto supplied = hardware.resolveType(actual, {}, call);
    auto expected = hardware.resolveType(method.getFunctionType().getInput(formal),
                                         {}, call);
    if (failed(supplied) || failed(expected))
      return failure();
    if (*supplied != *expected)
      return call.emitOpError("writable binding payload must match the nominal formal type");
    StructuredStateRoute place{path->instances, owner, state};
    // An unknown or dynamic index may touch every row of the selected table.
    if (llvm::any_of(places, [&](const auto &other) {
          return other.route == place && low < other.high && other.low < low + width;
        }))
      return call.emitOpError("writable formals overlap another actual owner of this invocation");
    places.push_back({std::move(place), low, low + width});
    if (!local) {
      auto slot = bindStateRoute(caller, *path, state, bound.writes, rule, call);
      if (failed(slot))
        return failure();
      bound.slot = *slot;
    }
    binding.formals.push_back(std::move(bound));
  }
  return success();
}

// Resolve a nonlocal ordered call without treating a nested invocation as a
// Rule. Native resources and ordinary self calls use the clocked verifier.
FailureOr<const StructuredMethodEffects *>
Analyzer::bindOrderedCall(StructuredDefinition &definition, StructuredClocked &local,
                          CallOp call, std::optional<unsigned> rule) {
  auto &calls = local.childMethodCalls;
  auto module = definition.module;
  auto receiver = call.getReceiverAttr();
  auto reference = call.getRefReceiverAttr();
  if (!receiver && !reference && !call.getBindingsAttr())
    return nullptr;
  SmallVector<StringAttr> receiverNames;
  if (receiver) {
    auto first = dyn_cast_or_null<InstanceOp>(
        SymbolTable::lookupSymbolIn(module, receiver.getRootReference()));
    if (!first) {
      if (!rule)
        return call.emitOpError("call receiver must name an instance of this module");
      return nullptr; // The Rule verifier diagnoses an unknown resource.
    }
    auto *firstDefinition = hardware.lookupDefinition(first.getCalleeAttr().getValue());
    if (receiver.getNestedReferences().empty() &&
        isa_and_nonnull<PrimitiveOp>(firstDefinition))
      return nullptr;
    receiverNames = symbolComponents(receiver);
  }
  if (!call.getInterfaceAttr())
    return call.emitOpError("ordered instance call requires a Method name");
  // The linker writes no bindings for a borrowed call. A writable formal
  // would name an owner that only the reference can reach.
  if (reference && call.getBindingsAttr())
    return call.emitOpError(
        "writable formals are not supported on a Method reached through a "
        "module reference");
  auto path = resolveInstancePath(module, receiverNames, call);
  if (failed(path))
    return failure();
  // A reference call reaches the target of a reference formal of this
  // definition. Its route is relative to that target.
  std::optional<unsigned> formal;
  bool itself = false;
  unsigned calleeIndex = result.definitions.size();
  if (reference) {
    formal = referenceOrdinal(module, reference.getValue());
    if (!formal)
      return call.emitOpError(
          "module reference call must name a reference formal of this module");
    auto row = cast<DictionaryAttr>(module.getRefFormalsAttr()[*formal]);
    auto target = hardware.lookupDefinition(row.getAs<FlatSymbolRefAttr>("target").getValue());
    // A formal that accepts this definition itself reaches the Methods of
    // the plan being built; it takes the index this definition will have.
    itself = target == module.getOperation();
    if (itself && !rule)
      return call.emitOpError("a nested Method cannot use a self-typed reference formal");
    auto found = result.definitionIds.find(target);
    if (itself)
      calleeIndex = result.definitions.size();
    else if (found == result.definitionIds.end() || !result.definitions[found->second].clocked)
      return call.emitOpError("module reference formal must accept a defined clocked module");
    else
      calleeIndex = found->second;
    path->definitions.push_back(calleeIndex);
  } else if (receiver) {
    calleeIndex = path->definitions.back();
  }
  const auto &callee = (receiver || (formal && !itself))
                           ? *result.definitions[calleeIndex].clocked
                           : local;
  if (failed(budget.debit(callee.methods.size(), call)))
    return failure();
  auto found = llvm::find_if(callee.methods, [&](MethodOp method) {
    return method.getSymName() == call.getInterfaceAttr().getValue();
  });
  if (found == callee.methods.end())
    return call.emitOpError("interface must resolve to a Method on the actual receiver");
  MethodOp method = *found;
  if (!detail::matchesSignature(call, method.getFunctionType()))
    return call.emitOpError("child Method operands and results must match its signature");
  unsigned methodIndex = found - callee.methods.begin();
  auto effects = callee.directMethodEffects.find(methodIndex);
  if (effects == callee.directMethodEffects.end())
    return call.emitOpError("bound Method requires a bounded chain of state, value and ordered control operations");
  const auto &effect = effects->second;
  if (failed(budget.debit(effect.expandedWork, call)))
    return failure();
  StructuredChildMethod binding{path->instances, calleeIndex, methodIndex,
                                effect.requiresSampling, {}, {}};
  binding.formal = formal;
  if (!rule) {
    // A Method has no Rule ordinal. Its state and resource accesses are
    // bound per actual call from an outer Rule by transaction analysis.
    if (call.getBindingsAttr() || (method.getWritableAttr() && !method.getWritableAttr().empty()))
      return call.emitOpError("nested cross-instance calls cannot bind writable formals");
    calls.try_emplace(call, std::move(binding));
    return &effect;
  }
  if (!hierarchy && receiver)
    for (unsigned state : effect.states) {
      const bool writes = llvm::is_contained(effect.writes, state);
      auto slot = bindStateRoute(definition, *path, state, writes, *rule, call);
      if (failed(slot))
        return failure();
      binding.states.emplace_back(state, *slot);
    }
  if (failed(bindMethodFormals(definition, binding, method, effect, *rule, call)))
    return failure();
  calls.try_emplace(call, std::move(binding));
  return &effect;
}

LogicalResult Analyzer::bindOrderedMethods(StructuredDefinition &definition,
                                            StructuredClocked &local) {
  auto &calls = local.childMethodCalls;
  auto module = definition.module;
  auto &body = module.getBody().front();
  for (auto [index, rule] : llvm::enumerate(body.getOps<RuleOp>())) {
    SmallVector<CallOp> orderedCalls;
    rule.walk<WalkOrder::PreOrder>([&](Operation *operation) {
      if (auto call = dyn_cast<CallOp>(operation))
        orderedCalls.push_back(call);
      return isa<RuleOp, IfOp>(operation) ? WalkResult::advance() : WalkResult::skip();
    });
    bool usesChild = false;
    for (auto call : orderedCalls) {
      auto effects = bindOrderedCall(definition, local, call, unsigned(index));
      if (failed(effects))
        return failure();
      usesChild |= *effects != nullptr;
    }
    if (usesChild)
      for (auto call : orderedCalls) {
        auto receiver = call.getReceiverAttr();
        if (!receiver || calls.contains(call))
          continue;
        if (hierarchy && receiver.getNestedReferences().empty()) {
          auto name = receiver.getRootReference();
          if (llvm::any_of(local.fifos, [&](StructuredFifo &fifo) {
                return fifo.instance.getSymNameAttr() == name;
              }) ||
              llvm::any_of(local.memories, [&](StructuredMemory &mem) {
                return mem.isTransactionalSync() && mem.instance.getSymNameAttr() == name;
              }))
            continue; // Native signatures are checked in verifyBody.
        }
        return call.emitOpError("bound Methods cannot share a Rule with native resource calls");
      }
  }
  return success();
}

FailureOr<SmallVector<unsigned>>
Analyzer::orderDefinitions(ArrayRef<ModuleOp> modules) {
  llvm::DenseMap<Operation *, unsigned> indices;
  SmallVector<SmallVector<unsigned>> dependents(modules.size());
  SmallVector<unsigned> remaining(modules.size(), 0);
  for (auto [index, module] : llvm::enumerate(modules))
    indices.try_emplace(module, index);
  for (unsigned index = 0; index < modules.size(); ++index) {
    ModuleOp module = modules[index];
    for (auto instance : module.getBody().front().getOps<InstanceOp>()) {
      auto found = indices.find(hardware.lookupDefinition(instance.getCalleeAttr().getValue()));
      if (found == indices.end())
        continue;
      unsigned dependency = found->second;
      dependents[dependency].push_back(index);
      ++remaining[index];
    }
    // A reference call reads the analysis of its formal's target definition.
    module.walk([&](CallOp call) {
      auto reference = call.getRefReceiverAttr();
      if (!reference)
        return;
      auto ordinal = referenceOrdinal(module, reference.getValue());
      if (!ordinal)
        return;
      auto row = cast<DictionaryAttr>(module.getRefFormalsAttr()[*ordinal]);
      auto target = indices.find(hardware.lookupDefinition(
          row.getAs<FlatSymbolRefAttr>("target").getValue()));
      // A formal that accepts this definition itself reads no other
      // definition's analysis.
      if (target == indices.end() || target->second == index)
        return;
      dependents[target->second].push_back(index);
      ++remaining[index];
    });
  }
  return getOrder(dependents, std::move(remaining), package,
                  "recursive GFIR hierarchy");
}

LogicalResult Analyzer::addValue(StructuredDefinition &definition, Value value) {
  auto *site = value.getParentRegion()->getParentOp();
  if (!isa<ac::BitsType, ac::StructType, ac::EnumType, ac::TableType>(value.getType()))
    return site->emitOpError("structured combinational value requires a closed hardware type");
  auto layout = hardware.getLayout(value.getType(), {}, site);
  if (failed(layout))
    return failure();
  if ((*layout)->width > std::numeric_limits<unsigned>::max())
    return site->emitOpError("structured value has an unsupported packed leaf");
  auto leaves = (*layout)->getLeaves();
  if (leaves.empty())
    return failure();
  auto &ids = definition.valueWires[value];
  // A row-dependent Table query broadcasts its lookup grid before reshaping
  // and mapping it. All three operations can produce rank-two intermediates.
  const unsigned maxTableRank =
      isa_and_nonnull<ac::TableSplatOp, ac::TableViewOp, ac::TableMapOp>(
          value.getDefiningOp()) ? 2 : 1;
  for (const auto &leaf : leaves) {
    if (!detail::isStructuredLeaf(leaf.type, maxTableRank) || leaf.width == 0)
      return site->emitOpError("structured value has an unsupported packed leaf");
    auto add = [&](ac::FieldPath path, bool tableField) -> LogicalResult {
      if (failed(budget.debit(1 + path.size(), site)))
        return failure();
      ids.push_back(definition.wires.size());
      definition.wires.push_back(
          {{value, std::move(path)}, unsigned(leaf.low), unsigned(leaf.width),
           leaf.type, {}, {}, {}, {}, {}, {}, tableField});
      return success();
    };
    auto table = dyn_cast<ac::TableType>(leaf.type);
    if (!table || !isa<ac::StructType>(table.getElementType())) {
      if (failed(add(leaf.path, false)))
        return failure();
      continue;
    }
    // A Table is one packed value, but the shared dependency rules follow
    // each logical field within its rows. The packed representation stays
    // unchanged, including when a Table is itself a field of another Struct.
    auto fields = hardware.getLogicalLeaves(table, {}, site, debit);
    if (failed(fields) || (*fields)->paths.empty())
      return failure();
    for (const auto &field : (*fields)->paths) {
      if (failed(budget.debit(1 + leaf.path.size() + field.size(), site)))
        return failure();
      ac::FieldPath path = leaf.path;
      llvm::append_range(path, field);
      if (failed(add(std::move(path), true)))
        return failure();
    }
  }
  return success();
}

FailureOr<uint64_t> Analyzer::verifyPureLoop(LoopOp loop) {
  using Budget = ac::detail::SourceCheckBudget;
  if (failed(detail::verifyAttributes(loop, {"trip_count"})))
    return failure();
  auto width = hardware.getPackedWidth(loop.getResults().back().getType(), {}, loop);
  if (failed(width) || *width != 1)
    return loop.emitOpError("pure loop continuation result must be Bits1");
  auto &body = loop.getBody().front();
  auto step = cast<StepOp>(body.getTerminator());
  if (step.getBreakIf())
    return step.emitOpError("pure loop requires a fixed number of iterations");
  uint64_t count = loop.getTripCountAttr().getInt();
  uint64_t iterationWork = body.getNumArguments();
  for (Operation &operation : body.without_terminator()) {
    uint64_t work = 1 + operation.getNumOperands() + operation.getNumResults();
    if (failed(budget.debit(work, &operation)))
      return failure();
    if (auto nested = dyn_cast<LoopOp>(operation)) {
      auto nestedWork = verifyPureLoop(nested);
      if (failed(nestedWork))
        return failure();
      work = Budget::add(work, *nestedWork);
    } else if (auto ordinal = dyn_cast<OrdinalBitsOp>(operation)) {
      auto bits = hardware.getPackedWidth(ordinal.getValue().getType(), {}, ordinal);
      if (failed(bits) || !*bits || (*bits < 64 && count > 1 && (count - 1) >> *bits))
        return ordinal.emitOpError("Bits width cannot represent every range ordinal");
    } else if (failed(detail::verifyValueOperation(hardware, &operation,
                                                   "the pure loop body"))) {
      return failure();
    }
    iterationWork = Budget::add(iterationWork, work);
  }
  return Budget::multiply(count, iterationWork);
}

FailureOr<SmallVector<ac::WireEndpoint>> Analyzer::pureLoopDependencies(
    LoopOp loop, unsigned result, ac::FieldPath path) {
  auto &body = loop.getBody().front();
  auto step = cast<StepOp>(body.getTerminator());
  SmallVector<ac::WireEndpoint> captures;
  if (result == loop.getInitial().size())
    return captures;
  SmallVector<ac::WireEndpoint> carries{{body.getArgument(result + 1), std::move(path)}};
  auto append = [&](SmallVectorImpl<ac::WireEndpoint> &values, ac::WireEndpoint edge) {
    if (failed(budget.debit(1 + values.size() + edge.path.size(), loop)))
      return failure();
    if (!llvm::is_contained(values, edge))
      values.push_back(std::move(edge));
    return success();
  };
  // Compose the carried field dependencies in reverse. Stable transfers can
  // reuse the same captured inputs for the remaining iterations.
  uint64_t count = loop.getTripCountAttr().getInt();
  for (uint64_t iteration = 0; iteration < count && !carries.empty(); ++iteration) {
    SmallVector<ac::WireEndpoint> pending;
    for (const auto &carried : carries) {
      unsigned ordinal = cast<BlockArgument>(carried.value).getArgNumber() - 1;
      pending.push_back({step.getValues()[ordinal], carried.path});
    }
    SmallVector<ac::WireEndpoint> previous;
    llvm::DenseMap<Value, SmallVector<ac::FieldPath>> visited;
    while (!pending.empty()) {
      auto edge = pending.pop_back_val();
      auto &seen = visited[edge.value];
      if (failed(budget.debit(1 + seen.size() + edge.path.size(), loop)))
        return failure();
      if (llvm::is_contained(seen, edge.path))
        continue;
      seen.push_back(edge.path);
      if (auto argument = dyn_cast<BlockArgument>(edge.value);
          argument && argument.getOwner() == &body) {
        if (argument.getArgNumber() && failed(append(previous, std::move(edge))))
          return failure();
        continue;
      }
      auto *owner = edge.value.getDefiningOp();
      if (!owner)
        owner = edge.value.getParentBlock()->getParentOp();
      if (!loop->isProperAncestor(owner)) {
        if (failed(append(captures, std::move(edge))))
          return failure();
      } else if (!isa<OrdinalBitsOp>(owner)) {
        auto edges = dependencies(std::move(edge));
        if (failed(edges))
          return failure();
        llvm::append_range(pending, *edges);
      }
    }
    if (failed(budget.debit(ac::detail::SourceCheckBudget::multiply(
                                carries.size(), previous.size()), loop)))
      return failure();
    const bool stable = previous.size() == carries.size() &&
                        llvm::all_of(previous, [&](const ac::WireEndpoint &edge) {
                          return llvm::is_contained(carries, edge);
                        });
    carries = std::move(previous);
    if (stable)
      break;
  }
  for (auto &edge : carries) {
    edge.value = loop.getInitial()[cast<BlockArgument>(edge.value).getArgNumber() - 1];
    if (failed(append(captures, std::move(edge))))
      return failure();
  }
  return captures;
}

FailureOr<analysis::FieldRef>
Analyzer::updateField(const analysis::FieldTree &tree, StructUpdateOp update) {
  auto fields = update.getFields();
  if (failed(budget.debit(fields.size(), update)))
    return failure();
  ac::FieldPath path;
  for (Attribute name : fields)
    path.push_back(cast<StringAttr>(name));
  return tree.lookup(path, update, debit);
}

FailureOr<SmallVector<ac::WireEndpoint>>
Analyzer::dependencies(ac::WireEndpoint endpoint) {
  if (auto update = endpoint.value.getDefiningOp<StructUpdateOp>()) {
    auto tree = hardware.getFieldTree(update.getRecord().getType(), {}, update, debit);
    if (failed(tree))
      return failure();
    auto target = updateField(**tree, update);
    auto field = (*tree)->lookup(endpoint.path, update, debit);
    if (failed(target) || failed(field))
      return failure();
    if (target->contains(*field)) {
      endpoint.path.erase(endpoint.path.begin(),
                          endpoint.path.begin() + update.getFields().size());
      endpoint.value = update.getValue();
    } else {
      endpoint.value = update.getRecord();
    }
    return SmallVector<ac::WireEndpoint>{std::move(endpoint)};
  }
  if (auto loop = endpoint.value.getDefiningOp<LoopOp>())
    return pureLoopDependencies(loop, cast<OpResult>(endpoint.value).getResultNumber(),
                                std::move(endpoint.path));
  auto edges = hardware.getDependencies(endpoint.value, endpoint.path, {}, debit);
  auto *regionOp = endpoint.value.getDefiningOp();
  if (failed(edges) || !isa_and_nonnull<ac::TableMapOp, ac::TableMatchOp>(regionOp))
    return edges;
  // The shared dependency query follows these results to the row SSA.
  // Walk those endpoints until reaching the enclosing module graph again.
  SmallVector<ac::WireEndpoint> result;
  llvm::DenseMap<Value, SmallVector<ac::FieldPath>> visited;
  while (!edges->empty()) {
    auto edge = edges->pop_back_val();
    auto &paths = visited[edge.value];
    if (failed(budget.debit(1 + paths.size() + edge.path.size(), regionOp)))
      return failure();
    if (llvm::is_contained(paths, edge.path))
      continue;
    paths.push_back(edge.path);
    if (edge.value.getParentBlock() == regionOp->getBlock()) {
      result.push_back(std::move(edge));
      continue;
    }
    auto nested = hardware.getDependencies(edge.value, edge.path, {}, debit);
    if (failed(nested))
      return failure();
    edges->append(nested->begin(), nested->end());
  }
  return result;
}

FailureOr<unsigned> Analyzer::findWire(const StructuredDefinition &definition,
                                        const ac::WireEndpoint &endpoint,
                                        Operation *site) {
  auto where = definition.valueWires.find(endpoint.value);
  if (failed(budget.debit(1, site)))
    return failure();
  if (where == definition.valueWires.end())
    return site->emitOpError("unresolved field dependency in GFIR");
  const auto &wires = where->second;
  if (endpoint.path.empty()) {
    if (wires.size() == 1 && definition.wires[wires.front()].endpoint.path.empty())
      return wires.front();
    return site->emitOpError("unresolved field dependency in GFIR");
  }
  // addValue emits logical leaves in declaration order, even when an entire
  // Table shares one physical interval. Reuse the sorted IDs for this type
  // and select the actual wire from this particular SSA value.
  auto tree = hardware.getFieldTree(endpoint.value.getType(), {}, site, debit);
  if (failed(tree))
    return failure();
  auto field = (*tree)->lookup(endpoint.path, site, debit);
  if (failed(field))
    return failure();
  auto leaves = (*tree)->getLeaves(site, debit);
  if (failed(leaves))
    return failure();
  const auto &ids = (*leaves)->ids;
  if (failed(budget.debit(std::bit_width(ids.size()), site)))
    return failure();
  auto it = llvm::lower_bound(ids, field->id);
  if (it == ids.end() || *it != field->id || ids.size() != wires.size())
    return site->emitOpError("unresolved field dependency in GFIR");
  return wires[it - ids.begin()];
}

FailureOr<bool>
Analyzer::isCommittedSnapshot(ac::WireEndpoint endpoint,
                              const llvm::SmallDenseSet<Operation *, 2> &reads,
                              RuleOp rule) {
  SmallVector<ac::WireEndpoint> pending{std::move(endpoint)};
  llvm::DenseMap<Value, SmallVector<ac::FieldPath>> seen;
  bool dependsOnState = false;
  while (!pending.empty()) {
    auto current = pending.pop_back_val();
    auto &paths = seen[current.value];
    if (failed(budget.debit(1 + paths.size() + current.path.size(), rule)))
      return failure();
    if (llvm::is_contained(paths, current.path))
      continue;
    paths.push_back(current.path);
    auto *producer = current.value.getDefiningOp();
    if (reads.contains(producer)) {
      dependsOnState = true;
      continue;
    }
    if (!producer || producer->getBlock() != &rule.getBody().front() ||
        (!detail::isCombinational(producer) && !isa<StructUpdateOp>(producer)))
      return false;
    auto inputs = dependencies(std::move(current));
    if (failed(inputs))
      return failure();
    pending.append(inputs->begin(), inputs->end());
  }
  return dependsOnState;
}

LogicalResult Analyzer::appendReadyDependencies(
    const StructuredDefinition &definition, const StructuredFifo &fifo,
    std::optional<unsigned> rule, SmallVectorImpl<unsigned> &dependencies) {
  if (!fifo.downstreamPop)
    return success();
  if (fifo.rawOutput) {
    auto call = fifo.rawOutput;
    auto wire = findWire(definition, {call.getInputs().front(), {}}, call);
    if (failed(wire))
      return failure();
    dependencies.push_back(*wire);
  } else if (!hierarchy) {
    // The definition's local consumers omit calls through Methods and
    // references. Bind those edges once, on actual transactions, below.
    if (failed(budget.debit(fifo.consumers.size(), fifo.instance)))
      return failure();
    for (unsigned consumer : fifo.consumers)
      if (consumer != rule)
        dependencies.push_back(definition.wires.size() + consumer);
  }
  return success();
}

LogicalResult Analyzer::describeFifoQuery(StructuredDefinition &definition,
                                           StructuredWire &wire, CallOp call,
                                           StructuredFifoUse use) {
  auto result = cast<OpResult>(wire.endpoint.value).getResultNumber();
  auto query = StructuredFifoQuery::Ready;
  if (use.access == StructuredFifoAccess::RawOut)
    query = result == 0 ? StructuredFifoQuery::Valid : StructuredFifoQuery::Data;
  else if (use.access == StructuredFifoAccess::Status && result != 0)
    query = result == 1 ? StructuredFifoQuery::Valid : StructuredFifoQuery::Data;
  if (query == StructuredFifoQuery::Ready) {
    if (failed(appendReadyDependencies(definition, definition.clocked->fifos[use.fifo],
                                       {}, wire.dependencies)))
      return failure();
  }
  wire.fifoQuery = std::pair(use.fifo, query);
  return success();
}

LogicalResult Analyzer::analyzeOrderedCaptureAvailability(
    StructuredDefinition &definition, ArrayRef<StructuredAvailability> wireSources) {
  auto &plan = *definition.clocked;
  for (auto &consumer : plan.rules) {
    auto rule = consumer.operation;
    auto &ordered = rule.getBody().front();
    for (auto [index, capture] : llvm::enumerate(rule.getCaptures())) {
      const auto &leaves = definition.valueWires.find(capture)->second;
      if (ordered.getArgument(index).use_empty())
        continue;
      for (unsigned leaf : leaves) {
        const auto &sources = wireSources[leaf];
        if (sources.empty())
          continue;
        const auto &field = definition.wires[leaf];
        if (!isa<ac::BitsType>(field.type) ||
            !isa<ac::BitsType, ac::StructType>(capture.getType()))
          return rule.emitOpError("available captures require Bits or a Struct of Bits fields");
        if (failed(budget.debit(sources.size() + field.endpoint.path.size(), rule)))
          return failure();
        consumer.guardCaptures.push_back({unsigned(index), sources,
            {field.endpoint.path.begin(), field.endpoint.path.end()}});
      }
    }
    if (consumer.guardCaptures.empty())
      continue;

    using Dependencies = SmallVector<unsigned>;
    // IDs are relative to the value being tracked. Zero guards the whole
    // value. Only the boundary guard captures need their original names.
    struct LeafDependency {
      analysis::FieldID field;
      unsigned availability;
      bool operator==(const LeafDependency &) const = default;
    };
    using LeafDependencies = SmallVector<LeafDependency>;
    using ValueDependencies = llvm::DenseMap<Value, LeafDependencies>;
    using CandidateDependencies = llvm::DenseMap<unsigned, Dependencies>;
    ValueDependencies required;
    CandidateDependencies candidateRequired;
    for (auto [index, capture] : llvm::enumerate(consumer.guardCaptures)) {
      auto argument = ordered.getArgument(capture.capture);
      analysis::FieldID id = 0;
      if (!capture.fields.empty()) {
        auto tree = hardware.getFieldTree(argument.getType(), {}, rule, debit);
        if (failed(tree))
          return failure();
        auto field = (*tree)->lookup(capture.fields, rule, debit);
        if (failed(field))
          return failure();
        id = field->id;
      }
      required[argument].push_back({id, unsigned(index)});
    }
    using UseKind = StructuredDataCaptureUse::Kind;
    unsigned nextAvailability = consumer.guardCaptures.size();
    SmallVector<Operation *, 2> calls;
    SmallVector<std::pair<Operation *, uint64_t>, 2> iterations;
    SmallVector<IfOp> arms;
    struct IndexedUse {
      WriteOp write;
      StructuredDataCaptureUse use;
      SmallVector<IfOp> arms;
    };
    SmallVector<IndexedUse, 0> indexedUses;
    bool hasRequiredUses = false;
    auto unique = [](SmallVectorImpl<unsigned> &sources) {
      llvm::sort(sources);
      sources.erase(std::unique(sources.begin(), sources.end()), sources.end());
    };
    auto allLeaves = [&](ArrayRef<LeafDependency> leaves) {
      Dependencies result;
      for (const auto &leaf : leaves)
        result.push_back(leaf.availability);
      unique(result);
      return result;
    };
    auto scalar = [](ArrayRef<unsigned> sources) {
      LeafDependencies result;
      for (unsigned id : sources)
        result.push_back({0, id});
      return result;
    };
    // Scatter a dependency only to leaves covered by its subtree. For an
    // update, translate replacement IDs to the record's coordinate system.
    using ByLeaf = SmallVector<SmallVector<unsigned, 1>>;
    auto byLeaf = [&](const analysis::FieldTree &tree, ArrayRef<analysis::FieldID> ids,
                      ArrayRef<LeafDependency> dependencies, Operation *site,
                      const analysis::FieldRef *replacement = nullptr)
        -> FailureOr<ByLeaf> {
      using Budget = ac::detail::SourceCheckBudget;
      if (failed(budget.debit(Budget::multiply(
              ids.size(), 1 + Budget::bytes(sizeof(ByLeaf::value_type))), site)))
        return failure();
      ByLeaf result(ids.size());
      for (auto dep : dependencies) {
        if (replacement)
          dep.field += replacement->id;
        auto range = tree.getField(dep.field, site, debit);
        if (failed(range) ||
            failed(budget.debit(std::bit_width(ids.size()), site)))
          return failure();
        for (auto it = llvm::lower_bound(ids, range->id);
             it != ids.end() && range->contains(*it); ++it) {
          if (failed(budget.debit(1, site)))
            return failure();
          result[it - ids.begin()].push_back(dep.availability);
        }
      }
      return result;
    };
    auto joinSelection = [&](Operation *site, Type type, const Dependencies &predicate,
                             ArrayRef<LeafDependency> yes, ArrayRef<LeafDependency> no)
        -> FailureOr<LeafDependencies> {
      if (llvm::equal(yes, no)) {
        LeafDependencies joined(yes.begin(), yes.end());
        llvm::append_range(joined, scalar(predicate));
        return joined;
      }
      auto tree = hardware.getFieldTree(type, {}, site, debit);
      if (failed(tree))
        return failure();
      auto fields = (*tree)->getLeaves(site, debit);
      if (failed(fields))
        return failure();
      const auto &ids = (*fields)->ids;
      auto truth = byLeaf(**tree, ids, yes, site);
      if (failed(truth))
        return failure();
      auto alternative = byLeaf(**tree, ids, no, site);
      if (failed(alternative))
        return failure();
      LeafDependencies joined;
      for (auto [id, onTrue, onFalse] : llvm::zip_equal(ids, *truth, *alternative)) {
        if (failed(budget.debit(1 + predicate.size() + onTrue.size() + onFalse.size(), site)))
          return failure();
        unique(onTrue);
        unique(onFalse);
        if (onTrue == onFalse) {
          onTrue.append(predicate);
          unique(onTrue);
          for (unsigned dependency : onTrue)
            joined.push_back({id, dependency});
          continue;
        }
        unsigned availability = nextAvailability++;
        plan.captureSelections[site].push_back(
            {availability, SmallVector<unsigned, 2>(predicate.begin(), predicate.end()),
             SmallVector<unsigned, 2>(onTrue.begin(), onTrue.end()),
             SmallVector<unsigned, 2>(onFalse.begin(), onFalse.end()), calls, iterations});
        joined.push_back({id, availability});
      }
      return joined;
    };
    auto demand = [&](Operation *use, unsigned operand, UseKind kind,
                      const Dependencies &sources) {
      if (sources.empty())
        return;
      plan.dataCaptureUses[use].push_back(
          {sources, operand, kind, calls, iterations});
      for (IfOp arm : arms)
        plan.checkedBranches.insert(arm);
      hasRequiredUses = true;
      consumer.sampled = true;
    };
    auto transfer = [&](auto &&self, Block &block, ValueDependencies &values,
                        CandidateDependencies &candidates)
        -> FailureOr<SmallVector<LeafDependencies>> {
      for (Operation &op : block) {
        if (failed(budget.debit(1, &op)))
          return failure();
        auto projected = [&](Value operand) { return values.lookup(operand); };
        auto deps = [&](Value operand) { return allLeaves(projected(operand)); };
        if (auto yield = dyn_cast<YieldOp>(op)) {
          SmallVector<LeafDependencies> outputs;
          for (auto [ordinal, value] : llvm::enumerate(yield.getValues())) {
            outputs.push_back(projected(value));
            if (!isa<IfOp>(block.getParentOp()))
              demand(yield, ordinal, UseKind::Return, allLeaves(outputs.back()));
          }
          return outputs;
        }
        if (auto step = dyn_cast<StepOp>(op)) {
          SmallVector<LeafDependencies> outputs;
          for (Value value : step.getValues())
            outputs.push_back(projected(value));
          return outputs;
        }
        if (auto read = dyn_cast<ReadOp>(op)) {
          values[read.getValue()] =
              scalar(candidates.lookup(plan.stateAccesses.lookup(read)));
          continue;
        }
        if (auto get = dyn_cast<ac::StructGetOp>(op)) {
          auto dependencies = projected(get.getValue());
          if (dependencies.empty())
            continue;
          auto tree = hardware.getFieldTree(get.getValue().getType(), {}, get, debit);
          if (failed(tree))
            return failure();
          auto field = (*tree)->lookup({get.getFieldAttr()}, get, debit);
          if (failed(field))
            return failure();
          auto &result = values[get.getResult()];
          for (auto leaf : dependencies) {
            if (leaf.field) {
              if (!field->contains(leaf.field))
                continue;
              leaf.field -= field->id;
            }
            result.push_back(leaf);
          }
          continue;
        }
        if (auto update = dyn_cast<StructUpdateOp>(op)) {
          // Rebase only the replacement subtree. A dependency on a whole
          // record (e.g. a conditional selection) must remain on every
          // inherited leaf but must NOT guard the overwritten leaves.
          auto base = projected(update.getRecord());
          auto replacement = projected(update.getValue());
          if (base.empty() && replacement.empty())
            continue;
          auto tree = hardware.getFieldTree(update.getRecord().getType(), {}, update, debit);
          if (failed(tree))
            return failure();
          auto target = updateField(**tree, update);
          if (failed(target))
            return failure();
          auto fields = (*tree)->getLeaves(update, debit);
          if (failed(fields))
            return failure();
          const auto &ids = (*fields)->ids;
          auto old = byLeaf(**tree, ids, base, update);
          if (failed(old))
            return failure();
          auto next = byLeaf(**tree, ids, replacement, update, &*target);
          if (failed(next))
            return failure();
          auto &result = values[update.getResult()];
          for (auto [i, id] : llvm::enumerate(ids)) {
            const auto &sources = target->contains(id) ? (*next)[i] : (*old)[i];
            if (failed(budget.debit(1 + sources.size(), update)))
              return failure();
            for (unsigned availability : sources)
              result.push_back({id, availability});
          }
          continue;
        }
        if (auto create = dyn_cast<ac::StructCreateOp>(op)) {
          auto tree = hardware.getFieldTree(create.getResult().getType(), {}, create, debit);
          if (failed(tree))
            return failure();
          auto &result = values[create.getResult()];
          auto fields = (*tree)->getFields();
          if (failed(budget.debit(fields.size(), create)))
            return failure();
          for (auto [field, value] : llvm::zip_equal(fields, create.getValues()))
            for (auto leaf : projected(value))
              result.push_back({field.startID + leaf.field, leaf.availability});
          continue;
        }
        if (auto branch = dyn_cast<IfOp>(op)) {
          Dependencies selector = deps(branch.getPredicate());
          if (!selector.empty())
            plan.checkedBranches.insert(branch);
          demand(branch, 0, UseKind::Branch, selector);
          arms.push_back(branch);
          CandidateDependencies yes = candidates, no = candidates;
          auto onTrue = self(self, branch.getThenBody().front(), values, yes);
          auto onFalse = self(self, branch.getElseBody().front(), values, no);
          arms.pop_back();
          if (failed(onTrue) || failed(onFalse))
            return failure();
          for (auto [result, truth, alternative] :
               llvm::zip_equal(branch.getResults(), *onTrue, *onFalse)) {
            auto availability = joinSelection(branch, result.getType(), selector, truth, alternative);
            if (failed(availability))
              return failure();
            values[result] = std::move(*availability);
          }
          for (const auto &entry : no)
            yes[entry.first].append(entry.second);
          for (auto &entry : yes)
            unique(entry.second);
          candidates = std::move(yes);
          continue;
        }
        if (auto call = dyn_cast<CallOp>(op)) {
          if (plan.childMethodCalls.contains(call) ||
              plan.transactionMemoryCalls.contains(call)) {
            for (auto [ordinal, argument] : llvm::enumerate(call.getInputs()))
              demand(call, ordinal, UseKind::CallArgument, deps(argument));
            // Admitting the actuals covers the resulting Method effects or
            // Memory access. A synchronous result has its own live check.
            continue;
          }
          auto local = plan.methodCalls.find(call);
          if (local == plan.methodCalls.end())
            return call.emitOpError("available captures through a bound call are not supported");
          auto method = plan.methods[local->second];
          auto &body = method.getBody().front();
          ValueDependencies arguments;
          for (auto [formal, actual] :
               llvm::zip_equal(method.getExplicitArguments(), call.getInputs()))
            arguments[formal] = projected(actual);
          calls.push_back(call);
          auto results = self(self, body, arguments, candidates);
          calls.pop_back();
          if (failed(results))
            return failure();
          for (auto [value, sources] : llvm::zip_equal(call.getOutputs(), *results))
            values[value] = std::move(sources);
          continue;
        }
        if (auto loop = dyn_cast<LoopOp>(op)) {
          auto &body = loop.getBody().front();
          auto step = cast<StepOp>(body.getTerminator());
          SmallVector<LeafDependencies> carried;
          for (Value initial : loop.getInitial())
            carried.push_back(projected(initial));
          uint64_t count = loop.getTripCountAttr().getInt();
          if (count && step.getBreakIf())
            return loop.emitOpError(
                "capture availability through early loop exits is unsupported");
          for (uint64_t ordinal = 0; ordinal < count; ++ordinal) {
            if (failed(budget.debit(values.size() + carried.size(), loop)))
              return failure();
            ValueDependencies nested = values;
            for (auto [argument, deps] :
                 llvm::zip_equal(body.getArguments().drop_front(), carried))
              nested[argument] = deps;
            iterations.emplace_back(loop.getOperation(), ordinal);
            auto next = self(self, body, nested, candidates);
            iterations.pop_back();
            if (failed(next))
              return failure();
            carried = std::move(*next);
          }
          for (auto [result, deps] :
               llvm::zip_equal(loop.getResults().drop_back(), carried))
            values[result] = std::move(deps);
          continue;
        }
        if (auto write = dyn_cast<WriteOp>(op)) {
          auto sources = deps(write.getValue());
          if (!sources.empty() && plan.writePaths.contains(write))
            return write.emitOpError("available writes to fields require an explicit write path proof");
          demand(write, 1, UseKind::StateWrite, sources);
          auto &prior = candidates[plan.stateAccesses.lookup(write)];
          if (Value index = write.getIndex()) {
            auto indexSources = deps(index);
            hasRequiredUses |= !indexSources.empty();
            prior.append(sources);
            prior.append(indexSources);
            unique(prior);
            if (failed(budget.debit(1 + indexSources.size() + calls.size() +
                                    iterations.size() + arms.size(), write)))
              return failure();
            indexedUses.push_back({write,
                {std::move(indexSources), 2, UseKind::StateWrite, calls, iterations},
                arms});
          } else {
            prior = std::move(sources);
          }
          continue;
        }
        if (auto effect = dyn_cast<EffectOp>(op)) {
          UseKind kind = effect.getKind() == "assert" ? UseKind::Assertion
                                                      : UseKind::Observation;
          for (auto [ordinal, value] : llvm::enumerate(effect.getValues()))
            demand(effect, ordinal, kind, deps(value));
          continue;
        }
        if (auto guard = dyn_cast<GuardOp>(op)) {
          auto ids = deps(guard.getPredicate());
          if (ids.empty())
            continue;
          auto argument = dyn_cast<BlockArgument>(guard.getPredicate());
          if (!argument || argument.getOwner() != &ordered || &block != &ordered)
            return guard.emitOpError("an available guard requires a direct Rule input");
          plan.guardedCaptureUses.try_emplace(guard, ids.front());
          hasRequiredUses = true;
          consumer.sampled = true;
          continue;
        }
        if (auto select = dyn_cast<ac::BitsSelectOp>(op)) {
          auto result = select.getResult();
          auto availability = joinSelection(select, result.getType(), deps(select.getCondition()),
                                            projected(select.getTrueValue()),
                                            projected(select.getFalseValue()));
          if (failed(availability))
            return failure();
          values[result] = std::move(*availability);
          continue;
        }
        Dependencies inputs;
        for (Value operand : op.getOperands()) {
          auto sources = deps(operand);
          if (failed(budget.debit(inputs.size() + sources.size(), &op)))
            return failure();
          inputs.append(sources);
        }
        if (inputs.empty())
          continue;
        if (!ac::detail::isStrictBitsOperation(&op))
          return op.emitOpError("capture availability requires a strict computation or ordered use");
        unique(inputs);
        for (Value value : op.getResults())
          values[value] = scalar(inputs);
      }
      return block.getParentOp()->emitOpError("availability analysis requires an ordered terminator");
    };
    if (failed(transfer(transfer, ordered, required, candidateRequired)))
      return failure();
    // Once a Rule needs sampled availability, the final verifier expects
    // one ordered witness for each indexed write, including always-available
    // addresses. Keep total-availability Rules on their existing path.
    if (hasRequiredUses && !indexedUses.empty()) {
      consumer.sampled = true;
      for (auto &indexed : indexedUses) {
        for (IfOp arm : indexed.arms) {
          plan.indexedWriteBranches.insert(arm);
          if (!indexed.use.captures.empty())
            plan.checkedBranches.insert(arm);
        }
        plan.dataCaptureUses[indexed.write].push_back(std::move(indexed.use));
      }
    }
  }
  return success();
}

LogicalResult Analyzer::analyzeAvailability(
    StructuredDefinition &definition,
    const llvm::DenseMap<Operation *, unsigned> &clockedCallNodes) {
  auto *clocked = definition.clocked ? &*definition.clocked : nullptr;
  const bool hasLocalResults = clocked && llvm::any_of(clocked->rules, [](const StructuredRule &rule) {
    return rule.sampled && !rule.resultUses.empty();
  });
  auto childFor = [&](CallOp call) -> const StructuredDefinition * {
    auto receiver = result.graphReceivers.lookup(call);
    if (!receiver || call.getInterfaceAttr())
      return nullptr;
    auto found = result.definitionIds.find(
        hardware.lookupDefinition(receiver.getCalleeAttr().getValue()));
    return found == result.definitionIds.end() ? nullptr : &result.definitions[found->second];
  };
  const bool hasChildResults = llvm::any_of(definition.module.getBody().front().getOps<CallOp>(), [&](auto call) {
    auto *child = childFor(call);
    return child && !child->outputAvailability.empty();
  });
  auto demands = inputDemands.find(definition.module);
  if (demands != inputDemands.end()) {
    llvm::StringSet<> names;
    for (auto list : {definition.module.getInputNames(), definition.module.getOutputNames()})
      for (auto name : list)
        names.insert(cast<StringAttr>(name).getValue());
    for (unsigned port = 0; port < definition.module.getFunctionType().getNumInputs(); ++port) {
      if (!demands->second.contains(port))
        continue;
      auto argument = definition.module.getBody().front().getArgument(port);
      const auto &leaves = definition.valueWires.find(argument)->second;
      for (auto [ordinal, leaf] : llvm::enumerate(leaves)) {
        const auto &wire = definition.wires[leaf];
        std::string name = "__pyc_valid_in_" + std::to_string(port);
        if (!wire.endpoint.path.empty()) name += "_" + std::to_string(ordinal);
        while (!names.insert(name).second) name += "_";
        definition.inputAvailability.push_back({port, StringAttr::get(package.getContext(), name),
                                               leaf, wire.endpoint.path});
      }
    }
  }
  if (!hasLocalResults && !hasChildResults && definition.inputAvailability.empty())
    return success();

  using Source = StructuredAvailabilitySource;
  SmallVector<StructuredAvailability> wireSources(definition.wires.size());
  auto merge = [&](StructuredAvailability &into, const StructuredAvailability &from,
                   Operation *site) -> LogicalResult {
    if (from.empty())
      return success();
    if (failed(budget.debit(into.size() + from.size(), site)))
      return failure();
    StructuredAvailability combined;
    std::set_union(into.begin(), into.end(), from.begin(), from.end(),
                   std::back_inserter(combined));
    into = std::move(combined);
    return success();
  };
  for (unsigned index : definition.order) {
    if (index >= definition.wires.size()) {
      if (index < definition.firstClockedCallNode()) {
        auto &rule = clocked->rules[index - definition.wires.size()];
        for (Value capture : rule.operation.getCaptures())
          if (llvm::any_of(definition.valueWires.find(capture)->second, [&](unsigned leaf) {
                return !wireSources[leaf].empty();
              })) {
            rule.sampled = true;
            rule.afterSnapshot = nullptr;
          }
      }
      continue;
    }
    const auto &wire = definition.wires[index];
    if (auto argument = dyn_cast<BlockArgument>(wire.endpoint.value)) {
      for (auto [ordinal, input] : llvm::enumerate(definition.inputAvailability))
        if (input.wire == index)
          wireSources[index].push_back({input.path.empty() ? Source::Kind::Input : Source::Kind::FieldInput,
                                      input.path.empty() ? argument.getArgNumber() : unsigned(ordinal)});
      continue;
    }
    if (wire.ruleResult) {
      unsigned rule = wire.ruleResult->first;
      if (clocked->rules[rule].sampled)
        wireSources[index].push_back({Source::Kind::Rule, rule});
      continue;
    }
    auto *site = wire.endpoint.value.getDefiningOp();
    // FIFO outputs are native values. The downstream readiness edge still
    // participates in scheduling; admission is consumed at the raw pins.
    if (wire.fifoQuery)
      continue;
    if (auto select = dyn_cast_or_null<ac::BitsSelectOp>(site)) {
      auto condition = findWire(definition, {select.getCondition(), {}}, select);
      auto yes = findWire(definition, {select.getTrueValue(), {}}, select);
      auto no = findWire(definition, {select.getFalseValue(), {}}, select);
      if (failed(condition) || failed(yes) || failed(no))
        return failure();
      if (failed(merge(wireSources[index], wireSources[*condition], select)))
        return failure();
      if (wireSources[*yes] == wireSources[*no]) {
        if (failed(merge(wireSources[index], wireSources[*yes], select)))
          return failure();
      } else {
        if (failed(budget.debit(1 + wireSources[*yes].size() + wireSources[*no].size(), select)))
          return failure();
        unsigned expression = definition.availabilitySelects.size();
        definition.availabilitySelects.push_back({index, *condition, wireSources[*yes], wireSources[*no]});
        StructuredAvailability selected{{Source::Kind::Select, expression}};
        if (failed(merge(wireSources[index], selected, select)))
          return failure();
      }
      continue;
    }
    if (wire.call) {
      const auto &child = result.definitions[wire.call->definition];
      const auto &output = child.outputs[wire.call->output];
      auto addChild = [&](Source::Kind kind, unsigned resultPort) {
        if (!child.clocked) {
          if (llvm::any_of(wire.dependencies, [&](unsigned input) {
                return !wireSources[input].empty();
              }))
            wireSources[index].push_back({Source::Kind::PureOutput, index});
          return;
        }
        unsigned call = clockedCallNodes.lookup(site) - definition.firstClockedCallNode();
        wireSources[index].push_back({kind, call, resultPort});
      };
      if (auto field = output.fieldOutput) {
        if (!child.fieldOutputs[*field].sources.empty())
          addChild(Source::Kind::ChildField, *field);
      } else {
        if (failed(budget.debit(child.outputAvailability.size(), site)))
          return failure();
        if (llvm::any_of(child.outputAvailability, [&](const auto &available) {
              return available.port == output.port.port;
            }))
          addChild(Source::Kind::ChildOutput, output.port.port);
      }
    }
    for (unsigned dep : wire.dependencies) {
      if (dep >= wireSources.size() || wireSources[dep].empty())
        continue;
      if (wire.call)
        continue;
      if (!isa<ac::StructCreateOp, ac::StructGetOp>(site) &&
          !ac::detail::isStrictBitsOperation(site))
        return site->emitOpError("gated Rule results require a supported graph operation");
      if (failed(merge(wireSources[index], wireSources[dep], site)))
        return failure();
    }
  }

  auto module = definition.module;
  auto &body = module.getBody().front();
  auto checkInputs = [&](Operation *site, ValueRange inputs) -> LogicalResult {
    for (Value input : inputs) {
      const auto &leaves = definition.valueWires.find(input)->second;
      if (llvm::any_of(leaves, [&](unsigned wire) { return !wireSources[wire].empty(); }))
        return site->emitOpError("gated Rule results require consumer admission here");
    }
    return success();
  };
  for (Operation &op : body)
    if (isa<RegisterOp, ExplicitMemoryOp>(op) &&
        failed(checkInputs(&op, op.getOperands())))
      return failure();
  for (auto call : body.getOps<CallOp>()) {
    if (call.getInterfaceAttr()) {
      if (clocked) {
        auto fifoUse = clocked->fifoCalls.find(call);
        if (fifoUse != clocked->fifoCalls.end() &&
            (fifoUse->second.access == StructuredFifoAccess::RawIn ||
             fifoUse->second.access == StructuredFifoAccess::RawOut))
          continue;
      }
      if (failed(checkInputs(call, call.getInputs())))
        return failure();
      continue;
    }
    auto receiver = result.graphReceivers.lookup(call);
    auto callee = receiver ? dyn_cast_or_null<ModuleOp>(hardware.lookupDefinition(
                                 receiver.getCalleeAttr().getValue())) : ModuleOp();
    for (auto [port, actual] : llvm::enumerate(call.getInputs())) {
      const auto &leaves = definition.valueWires.find(actual)->second;
      if (llvm::none_of(leaves, [&](unsigned leaf) { return !wireSources[leaf].empty(); }))
        continue;
      const bool record = isa<ac::StructType>(actual.getType());
      if (!callee || (!record && (!isa<ac::BitsType>(actual.getType()) || leaves.size() != 1)) ||
          (record && llvm::any_of(leaves, [&](unsigned leaf) {
                        return !isa<ac::BitsType>(definition.wires[leaf].type);
                      })))
        return call.emitOpError("available Module inputs require scalar Bits or a Struct of Bits fields");
      if (record && callee.getSymName() == result.root.getCalleeAttr().getValue())
        return call.emitOpError("a selected root cannot also receive a partial Struct through an instance");
      if (!clockedModules.contains(callee) &&
          llvm::any_of(callee.getFunctionType().getResults(), [](Type type) {
            return !isa<ac::BitsType>(type);
          }))
        return call.emitOpError("available pure Module currently requires scalar results");
      inputDemandsChanged |= inputDemands[callee].insert(port).second;
    }
  }
  if (clocked && failed(analyzeOrderedCaptureAvailability(definition, wireSources)))
    return failure();

  SmallVector<StructuredAvailability> ports(module.getFunctionType().getNumResults());
  SmallVector<std::optional<unsigned>> firstLeaves(ports.size());
  llvm::BitVector mixedPorts(ports.size());
  for (const auto &output : definition.outputs) {
    unsigned port = output.port.port;
    const auto &sources = wireSources[output.wire];
    if (!firstLeaves[port]) {
      firstLeaves[port] = output.wire;
    } else {
      const auto &first = wireSources[*firstLeaves[port]];
      if (failed(budget.debit(first.size() + sources.size(), module)))
        return failure();
      if (first != sources)
        mixedPorts.set(port);
    }
    if (failed(merge(ports[port], sources, module)))
      return failure();
  }
  llvm::StringSet<> names;
  for (auto list : {module.getInputNames(), module.getOutputNames()})
    for (auto name : list)
      names.insert(cast<StringAttr>(name).getValue());
  auto uniqueName = [&](std::string name) {
    while (!names.insert(name).second)
      name += "_";
    return StringAttr::get(module.getContext(), name);
  };
  for (auto [port, sources] : llvm::enumerate(ports)) {
    if (sources.empty())
      continue;
    definition.outputAvailability.push_back(
        {unsigned(port), uniqueName("__pyc_valid_out_" + std::to_string(port)),
         std::move(sources)});
  }
  definition.wireAvailability = wireSources;
  auto used = usedResultPorts.find(module);
  if (used == usedResultPorts.end() || !mixedPorts.any())
    return success();
  for (auto [index, output] : llvm::enumerate(definition.outputs)) {
    unsigned port = output.port.port;
    if (!mixedPorts.test(port) || !used->second.test(port))
      continue;
    if (definition.wires[output.wire].tableField)
      return module.emitOpError("a partially available Table requires an explicit field projection");
    const auto &sources = wireSources[output.wire];
    if (failed(budget.debit(1 + output.port.path.size() + sources.size(), module)))
      return failure();
    output.fieldOutput = definition.fieldOutputs.size();
    StringAttr available;
    if (!sources.empty())
      available = uniqueName("__pyc_valid_field_" + std::to_string(index));
    definition.fieldOutputs.push_back(
        {unsigned(index), uniqueName("__pyc_field_out_" + std::to_string(index)),
         available, sources});
  }
  return success();
}

FailureOr<StructuredDefinition> Analyzer::analyzeDefinition(ModuleOp module) {
  StructuredDefinition definition;
  definition.module = module;
  definition.explicitDomains = !explicitInputs.empty() && module.getSymName() == result.root.getCalleeAttr().getValue();
  auto &body = module.getBody().front();
  llvm::StringMap<unsigned> rules;
  if (clockedModules.contains(module)) {
    auto plan = detail::analyzeClocked(module, hardware, budget,
        [&](StructuredClocked &analysis, CallOp call) {
          return bindOrderedCall(definition, analysis, call, std::nullopt);
        },
        [&](StructuredClocked &analysis) -> FailureOr<ArrayRef<StructuredChildState>> {
          if (failed(bindOrderedMethods(definition, analysis)))
            return failure();
          return ArrayRef(definition.childStates);
        });
    if (failed(plan))
      return failure();
    definition.clocked = std::move(*plan);
    for (auto [index, rule] : llvm::enumerate(definition.clocked->rules))
      rules.try_emplace(rule.operation.getSymName(), index);
  }
  for (Value value : body.getArguments())
    if (failed(addValue(definition, value)))
      return failure();
  for (Operation &op : body) {
    if (isa<ac::TableSplatOp>(op) &&
        llvm::all_of(op.getResult(0).getUsers(),
                     [](Operation *use) { return isa<VarOp>(use); }))
      continue;
    for (Value value : op.getResults())
      if (failed(addValue(definition, value)))
        return failure();
  }

  auto childDefinition = [&](InstanceOp instance) -> unsigned {
    return result.definitionIds.lookup(hardware.lookupDefinition(instance.getCalleeAttr().getValue()));
  };
  for (auto [index, wire] : llvm::enumerate(definition.wires)) {
    auto endpoint = wire.endpoint;
    auto *op = endpoint.value.getDefiningOp();
    SmallVector<ac::WireEndpoint> edges;
    if (auto call = dyn_cast_or_null<CallOp>(op)) {
      if (call.getInterfaceAttr()) {
        const auto &plan = *definition.clocked;
        if (auto memory = plan.memoryCalls.find(call); memory != plan.memoryCalls.end()) {
          wire.memory = memory->second;
          if (plan.memories[*wire.memory].asynchronous())
            edges.push_back({call.getInputs().front(), {}});
        } else if (failed(describeFifoQuery(definition, wire, call,
                                            plan.fifoCalls.lookup(call)))) {
          return failure();
        }
      } else {
        auto receiver = result.graphReceivers.lookup(call);
        unsigned target = childDefinition(receiver);
        const auto &child = result.definitions[target];
        unsigned port = cast<OpResult>(endpoint.value).getResultNumber();
        // Outputs are grouped by port, then by the same logical leaf
        // ordinal as the matching SSA result. Check just that one path.
        if (failed(budget.debit(std::bit_width(child.outputs.size()) +
                                    endpoint.path.size(), op)))
          return failure();
        auto first = llvm::lower_bound(
            child.outputs, port, [](const StructuredOutput &output, unsigned port) {
              return output.port.port < port;
            });
        size_t ordinal = index - definition.valueWires.at(endpoint.value).front();
        size_t output = (first - child.outputs.begin()) + ordinal;
        if (output >= child.outputs.size() || child.outputs[output].port.port != port ||
            child.outputs[output].port.path != endpoint.path)
          return call.emitOpError("callee output field is unresolved");
        wire.call = StructuredCall{receiver, target, unsigned(output)};
      }
    } else if (auto read = dyn_cast_or_null<ReadOp>(op)) {
      wire.state = definition.clocked->stateAccesses.lookup(read);
    } else if (auto output = dyn_cast_or_null<ResultOp>(op)) {
      unsigned ruleIndex = rules.lookup(output.getRuleAttr().getValue());
      unsigned ordinal = output.getOrdinalAttr().getInt();
      wire.ruleResult = std::pair(ruleIndex, ordinal);
    } else if (auto memory = dyn_cast_or_null<ExplicitMemoryOp>(op)) {
      unsigned result = cast<OpResult>(endpoint.value).getResultNumber();
      for (const ac::OutputDependency &dependency :
           explicitMemoryDependencies.find(op)->second)
        if (dependency.output.port == result && dependency.output.path == endpoint.path)
          for (const ac::PortEndpoint &input : dependency.inputs)
            edges.push_back({memory.getInputs()[input.port], input.path});
    } else if (auto get = dyn_cast_or_null<ac::StaticGetOp>(op)) {
      // A shifted array edge belongs to the indexed dependency graph. A
      // scalar definition order cannot decide its direction or legality.
      if (get.getKind() == "extract")
        edges.push_back({get.getDrivers().front(), {}});
    } else if (auto clock = dyn_cast_or_null<ClockSourceOp>(op)) {
      edges.push_back({clock.getInput(), {}});
    } else if (op && !isa<RegisterOp, AsyncRegOp, AsyncFifoOp>(op)) {
      auto computed = dependencies(endpoint);
      if (failed(computed))
        return failure();
      edges = std::move(*computed);
    }
    for (const auto &edge : edges) {
      auto dep = findWire(definition, edge, module);
      if (failed(dep))
        return failure();
      wire.dependencies.push_back(*dep);
    }
  }
  for (auto [port, value] : llvm::enumerate(cast<YieldOp>(body.getTerminator()).getValues()))
    for (unsigned wire : definition.valueWires.at(value))
      definition.outputs.push_back(
          {{unsigned(port), definition.wires[wire].endpoint.path}, wire, {}, false});
  if (!hierarchy && failed(planHardware(definition)))
    return failure();
  if (llvm::any_of(body, [](Operation &op) {
        return isa<StaticForOp, StaticIfOp, StaticBindOp, StaticYieldOp, ac::StaticGetOp>(op);
      })) {
    auto construction = bindConstruction(module);
    if (failed(construction))
      return failure();
    definition.construction = std::make_shared<ConstructionPlan>(std::move(*construction));
  }
  for (auto &wire : definition.wires) {
    auto get = wire.endpoint.value.getDefiningOp<ac::StaticGetOp>();
    if (!get || get.getKind() != "select")
      continue;
    for (Value driver : get.getDrivers()) {
      auto dep = findWire(definition, {driver, wire.endpoint.path}, get);
      if (failed(dep))
        return failure();
      wire.dependencies.push_back(*dep);
    }
  }
  return definition;
}

// Closed packages use a per-definition plan to generate physical ports,
// ordered proposals and clocked child calls. Hierarchy packages schedule
// actual Rule and field nodes in DependencyAnalysis instead.
LogicalResult Analyzer::planHardware(StructuredDefinition &definition) {
  auto module = definition.module;
  auto &body = module.getBody().front();
  SmallVector<llvm::SmallDenseSet<Operation *, 2>> committedReads;
  if (definition.clocked) {
    committedReads.resize(definition.clocked->rules.size());
    auto demands = inputDemands.find(module);
    for (auto [index, rule] : llvm::enumerate(definition.clocked->rules)) {
      if (rule.resultUses.empty() || rule.writes.empty() || rule.sampled ||
          !rule.requirements.empty())
        continue;
      // Captured values and saved SSA results remain immutable. Work can
      // freeze the yield operands before evaluating later proposals.
      auto &ordered = rule.operation.getBody().front();
      auto yield = cast<YieldOp>(ordered.getTerminator());
      // Availability may promote a Rule to sampled. A committed snapshot may
      // bypass Work only when every capture is independently available.
      if (llvm::all_of(rule.operation.getCaptures(), [&](Value capture) {
            auto input = dyn_cast<BlockArgument>(capture);
            return input && input.getOwner() == &body &&
                   (demands == inputDemands.end() ||
                    !demands->second.contains(input.getArgNumber()));
          })) {
        for (Operation &op : ordered.without_terminator()) {
          if (failed(budget.debit(1, &op)))
            return failure();
          if (isa<ReadOp>(op))
            committedReads[index].insert(&op);
          else if (!detail::isCombinational(&op))
            break;
        }
      }
      llvm::SmallDenseSet<Operation *> producers;
      for (Value result : yield.getValues())
        if (auto *producer = result.getDefiningOp())
          producers.insert(producer);
      Operation *cut = &ordered.front();
      for (Operation &op : llvm::reverse(ordered.without_terminator()))
        if (producers.contains(&op)) {
          cut = op.getNextNode();
          break;
        }
      if (cut != yield.getOperation())
        rule.afterSnapshot = cut;
    }
  }
  auto parentInput = [&](CallOp call, const StructuredDefinition &child,
                         unsigned input) -> ac::WireEndpoint {
    const auto &source = child.wires[input].endpoint;
    auto arg = cast<BlockArgument>(source.value).getArgNumber();
    return {call.getInputs()[arg], source.path};
  };
  llvm::DenseMap<Operation *, unsigned> clockedCallNodes;
  for (auto call : body.getOps<CallOp>()) {
    if (call.getInterfaceAttr())
      continue;
    auto receiver = result.graphReceivers.lookup(call);
    unsigned target = result.definitionIds.lookup(
        hardware.lookupDefinition(receiver.getCalleeAttr().getValue()));
    const auto &child = result.definitions[target];
    if (!child.outputAvailability.empty() && child.clocked && !definition.clocked)
      return call.emitOpError("gated child outputs require a clocked caller");
    if (!child.clocked)
      continue;
    definition.sourceCheckCount = ac::detail::SourceCheckBudget::add(
        definition.sourceCheckCount, child.sourceCheckCount);
    auto &prepare = definition.clockedCalls.emplace_back(
        StructuredClockedCall{call, receiver, target, {}});
    clockedCallNodes.try_emplace(
        call, definition.firstClockedCallNode() + definition.clockedCalls.size() - 1);
    if (definition.explicitDomains) {
      auto [clock, reset] = domainPins.lookup(receiver);
      auto clockWire = findWire(definition, {clock, {}}, call);
      auto resetWire = findWire(definition, {reset, {}}, call);
      if (failed(clockWire) || failed(resetWire))
        return failure();
      prepare.domainInputs = std::pair<unsigned, unsigned>{*clockWire, *resetWire};
      prepare.dependencies.push_back(*clockWire);
      prepare.dependencies.push_back(*resetWire);
    }
    for (unsigned input : child.preparationInputs) {
      auto parent = findWire(definition, parentInput(call, child, input), call);
      if (failed(parent))
        return failure();
      prepare.dependencies.push_back(*parent);
    }
    for (const auto &input : child.inputAvailability) {
      auto parent = findWire(definition, {call.getInputs()[input.port], input.path}, call);
      if (failed(parent))
        return failure();
      prepare.dependencies.push_back(*parent);
    }
    for (const auto &state : definition.childStates)
      if (!state.route.path.empty() && state.route.path.front() == receiver &&
          state.writer)
        prepare.dependencies.push_back(definition.wires.size() + *state.writer);
  }
  size_t count = definition.firstClockedCallNode() + definition.clockedCalls.size();
  SmallVector<SmallVector<unsigned>> dependents(count);
  SmallVector<unsigned> remaining(count);
  for (auto [index, wire] : llvm::enumerate(definition.wires)) {
    if (wire.call) {
      auto call = wire.endpoint.value.getDefiningOp<CallOp>();
      const auto &child = result.definitions[wire.call->definition];
      const auto &match = child.outputs[wire.call->output];
      if (match.requiresPreparation) {
        wire.dependencies.push_back(clockedCallNodes.lookup(call));
      } else {
        for (unsigned input : match.inputs) {
          auto dep = findWire(definition, parentInput(call, child, input), module);
          if (failed(dep))
            return failure();
          wire.dependencies.push_back(*dep);
        }
      }
    } else if (wire.ruleResult) {
      auto [ruleIndex, ordinal] = *wire.ruleResult;
      bool committed = false;
      if (!committedReads[ruleIndex].empty()) {
        RuleOp rule = definition.clocked->rules[ruleIndex].operation;
        auto yield = cast<YieldOp>(rule.getBody().front().getTerminator());
        // The result can be wrapped after a candidate write and still
        // depend only on a read of the state committed before the Rule.
        auto snapshot = isCommittedSnapshot(
            {yield.getValues()[ordinal], wire.endpoint.path}, committedReads[ruleIndex], rule);
        if (failed(snapshot))
          return failure();
        committed = *snapshot;
      }
      if (!committed)
        wire.dependencies.push_back(definition.wires.size() + ruleIndex);
    }
    for (unsigned dependency : wire.dependencies)
      dependents[dependency].push_back(index);
    remaining[index] = wire.dependencies.size();
  }
  if (definition.clocked) {
    for (auto [index, rule] : llvm::enumerate(definition.clocked->rules)) {
      unsigned grant = definition.wires.size() + index;
      for (Value capture : rule.operation.getCaptures()) {
        auto fields = definition.valueWires.find(capture);
        if (fields == definition.valueWires.end())
          return rule.operation.emitOpError("capture must have graph field dependencies");
        if (failed(budget.debit(fields->second.size(), rule.operation)))
          return failure();
        rule.dependencies.append(fields->second.begin(), fields->second.end());
      }
      for (const auto &requirement : rule.requirements) {
        if (requirement.requiresReady &&
            failed(appendReadyDependencies(definition, definition.clocked->fifos[requirement.fifo],
                                           unsigned(index), rule.dependencies)))
          return failure();
      }
      llvm::sort(rule.dependencies);
      rule.dependencies.erase(std::unique(rule.dependencies.begin(),
                                           rule.dependencies.end()),
                              rule.dependencies.end());
      for (unsigned dependency : rule.dependencies)
        dependents[dependency].push_back(grant);
      remaining[grant] = rule.dependencies.size();
    }
  }
  for (auto [index, call] : llvm::enumerate(definition.clockedCalls)) {
    unsigned node = definition.firstClockedCallNode() + index;
    for (unsigned dependency : call.dependencies)
      dependents[dependency].push_back(node);
    remaining[node] = call.dependencies.size();
  }
  auto order = getOrder(dependents, std::move(remaining), module,
                        definition.clockedCalls.empty()
                            ? "GFIR combinational cycle in field dependencies"
                            : "GFIR field and child preparation dependencies cannot be scheduled");
  if (failed(order))
    return failure();
  definition.order = std::move(*order);

  // Collapse immediate dependencies to the input leaves each exported value
  // requires. Keep argument order stable across printing and reloading.
  SmallVector<SmallVector<unsigned>> inputs(count);
  llvm::BitVector prepared(count);
  for (unsigned index : definition.order) {
    const bool isWire = index < definition.wires.size();
    if (isWire && isa<BlockArgument>(definition.wires[index].endpoint.value))
      inputs[index].push_back(index);
    if (!isWire)
      prepared.set(index);
    for (unsigned dep : definition.dependencies(index)) {
      if (prepared.test(dep))
        prepared.set(index);
      SmallVector<unsigned> combined;
      if (failed(budget.debit(inputs[index].size() + inputs[dep].size(), module)))
        return failure();
      std::set_union(inputs[index].begin(), inputs[index].end(), inputs[dep].begin(),
                     inputs[dep].end(), std::back_inserter(combined));
      inputs[index] = std::move(combined);
    }
  }
  for (auto &output : definition.outputs) {
    if (failed(budget.debit(1 + inputs[output.wire].size(), module)))
      return failure();
    output.inputs = inputs[output.wire];
    output.requiresPreparation = prepared.test(output.wire);
  }
  if (failed(analyzeAvailability(definition, clockedCallNodes)))
    return failure();
  if (definition.clocked) {
    if (failed(detail::buildClockedChecks(module, *definition.clocked, result.definitions, budget)))
      return failure();
    for (const auto &rule : definition.clocked->rules) {
      if (!rule.assertions.empty() && !detail::hasGeneratedDomain(result.root))
        return rule.operation->emitOpError("assertions require a generated-default-domain root");
      definition.sourceCheckCount = ac::detail::SourceCheckBudget::add(
          definition.sourceCheckCount, rule.checks.size());
    }
  }
  if (failed(budget.debit(definition.sourceCheckCount, module)))
    return failure();
  if (definition.clocked || !definition.clockedCalls.empty()) {
    llvm::BitVector preparationInputs(definition.wires.size());
    auto include = [&](unsigned node) -> LogicalResult {
      if (failed(budget.debit(inputs[node].size(), module)))
        return failure();
      for (unsigned input : inputs[node])
        preparationInputs.set(input);
      return success();
    };
    for (unsigned node = definition.wires.size(); node < count; ++node)
      if (failed(include(node)))
        return failure();
    for (const auto &output : definition.outputs)
      if (output.requiresPreparation && failed(include(output.wire)))
        return failure();
    auto includeRaw = [&](CallOp binding) -> LogicalResult {
      if (!binding)
        return success();
      for (Value value : binding.getInputs()) {
        auto wires = definition.valueWires.find(value);
        if (wires == definition.valueWires.end())
          return binding.emitOpError("native input must have resolved graph fields");
        for (unsigned wire : wires->second)
          if (failed(include(wire)))
            return failure();
      }
      return success();
    };
    if (definition.clocked) {
      for (const auto &fifo : definition.clocked->fifos)
        if (failed(includeRaw(fifo.rawInput)) || failed(includeRaw(fifo.rawOutput)))
          return failure();
      for (const auto &memory : definition.clocked->memories)
        if (failed(includeRaw(memory.raw)))
          return failure();
    }
    for (unsigned input : preparationInputs.set_bits())
      definition.preparationInputs.push_back(input);
  }
  return success();
}

FailureOr<StructuredProgram> Analyzer::run() {
  if (package->walk([](Operation *operation) {
        if (!operation->hasTrait<ac::SourceOnlyOpTrait>())
          return WalkResult::advance();
        operation->emitOpError("ACIR source operation cannot appear in GFIR");
        return WalkResult::interrupt();
      }).wasInterrupted())
    return failure();
  if (failed(mlir::verify(package)) ||
      failed(verifyAttributes(package, {"gfir.contract", "gfir.profile",
                                        "gfir.hierarchy",
                                        "gfir.execution_model", "gfir.execution_selection",
                                        "ac.source_units", "ac.source_sites"})))
    return failure();
  if (hierarchy) {
    auto version = package->getAttrOfType<IntegerAttr>("gfir.hierarchy");
    if (!version || !version.getType().isSignlessInteger(64) ||
        version.getInt() != 1)
      return package.emitOpError(
          "unsupported GFIR hierarchy version; expected gfir.hierarchy = 1 : i64");
  }
  if (Attribute sites = package->getAttr("ac.source_sites");
      sites && !isa<ArrayAttr>(sites))
    return package.emitOpError("ac.source_sites must be an array");
  if (Attribute raw = package->getAttr("gfir.profile")) {
    auto profile = dyn_cast<StringAttr>(raw);
    if (!profile || profile.getValue() != "pycircuit-v1")
      return package.emitOpError("unsupported GFIR profile");
  }
  if (Attribute raw = package->getAttr("ac.source_units")) {
    auto inventory = dyn_cast<ArrayAttr>(raw);
    if (!inventory)
      return package.emitOpError("ac.source_units must be an array");
    for (Attribute entry : inventory) {
      auto owner = dyn_cast<DictionaryAttr>(entry);
      if (!owner)
        return package.emitOpError("ac.source_units must contain SourceOwners");
      if (failed(budget.debit(1, package)) ||
          failed(ac::detail::verifySourceOwner(
              owner, [&] { return package.emitOpError(); })))
        return failure();
    }
  }
  auto contract = package->getAttrOfType<IntegerAttr>("gfir.contract");
  if (!contract || !contract.getType().isSignlessInteger(64) || contract.getInt() != 1)
    return package.emitOpError("GFIR requires gfir.contract = 1 : i64");
  auto roots = package.getOps<RootOp>();
  if (!llvm::hasSingleElement(roots))
    return package.emitOpError("GFIR requires one gfir.root");
  result.root = *roots.begin();
  if (failed(verifyRoot(result.root)))
    return failure();
  auto top = dyn_cast_or_null<ModuleOp>(
      hardware.lookupDefinition(result.root.getCalleeAttr().getValue()));
  if (!top)
    return result.root.emitOpError("root must select a defined structured module");
  if (auto formals = top.getRefFormalsAttr(); formals && !formals.empty())
    return top.emitOpError("structured root has unbound module reference formals");
  auto rootType = top.getFunctionType();
  bool generatedDomain = detail::hasGeneratedDomain(result.root);
  if (result.root.getKind() == "system" &&
      (rootType.getNumResults() || (generatedDomain && rootType.getNumInputs())))
    return result.root.emitOpError("System requires a closed module interface");
  if (auto metadata = result.root.getSystemSamplesAttr()) {
    if (failed(ac::getSystemSampleRows(metadata, top)))
      return failure();
    if (!generatedDomain) {
      auto inputs = metadata.getAs<ArrayAttr>("inputs");
      if (!inputs || inputs.size() != rootType.getNumInputs())
        return result.root.emitOpError(
            "explicit System samples must cover its closed logical input boundary");
      for (Type input : rootType.getInputs()) {
        auto width = hardware.getPackedWidth(input, {}, result.root);
        if (!isa<ac::BitsType>(input) || failed(width) || *width != 1)
          return result.root.emitOpError("System sample controls require one-bit logical inputs");
      }
    }
  }
  if (auto domains = result.root->getAttrOfType<ArrayAttr>("domains");
      domains && !domains.empty() && !detail::hasGeneratedDomain(result.root)) {
    llvm::DenseSet<std::pair<unsigned, unsigned>> pairs;
    for (Attribute raw : domains) {
      if (failed(budget.debit(1, result.root)))
        return failure();
      auto domain = dyn_cast<DictionaryAttr>(raw);
      auto name = domain ? domain.getAs<StringAttr>("name") : StringAttr();
      auto edge = domain ? domain.getAs<StringAttr>("edge") : StringAttr();
      if (!domain || domain.size() != 4 || !name || name.getValue().empty() ||
          !edge || edge.getValue() != "rising" || explicitInputs.count(name.getValue()))
        return result.root.emitOpError("expected unique named rising input domain");
      SmallVector<unsigned> pair;
      for (StringRef key : {"clock", "reset"}) {
        auto endpoint = domain.getAs<DictionaryAttr>(key);
        auto input = endpoint ? endpoint.getAs<IntegerAttr>("input") : IntegerAttr();
        if (!endpoint || endpoint.size() != 1 || !input || !input.getType().isSignlessInteger(64) ||
            input.getInt() < 0 || uint64_t(input.getInt()) >= top.getFunctionType().getNumInputs())
          return result.root.emitOpError("domain requires a scalar input ordinal");
        unsigned ordinal = input.getInt();
        Type type = top.getFunctionType().getInput(ordinal);
        auto width = hardware.getPackedWidth(type, {}, result.root);
        if (!isa<ac::BitsType>(type) || failed(width) || *width != 1)
          return result.root.emitOpError("domain requires scalar Bits1 inputs");
        pair.push_back(ordinal);
      }
      auto endpoints = std::make_pair(pair[0], pair[1]);
      if (pair[0] == pair[1] || !pairs.insert(endpoints).second)
        return result.root.emitOpError("named domains require distinct clock/reset pairs");
      explicitInputs.try_emplace(name.getValue(), endpoints);
    }
  }
  SmallVector<ModuleOp> modules;
  budget.setPhase("GFIR field dependency verification");
  for (Operation &op : *package.getBody()) {
    if (failed(budget.debit(1, &op)))
      return failure();
    if (auto module = dyn_cast<ModuleOp>(op)) {
      modules.push_back(module);
      if (auto domains = module->getAttrOfType<ArrayAttr>("domains");
          domains && domains.size() == 1 &&
          domains[0] == StringAttr::get(module.getContext(), "default"))
        clockedModules.insert(module);
    } else if (isa<ac::StructOp, ac::EnumOp>(op)) {
      if (failed(hardware.verifyResolvedOperation(&op, {})))
        return failure();
    } else if (auto imported = dyn_cast<ac::ModuleImportOp>(op)) {
      if (!ac::detail::isExplicitStorageImport(imported))
        return imported.emitOpError("only explicit storage declarations are allowed");
      if (failed(hardware.verifyImport(imported)))
        return failure();
    } else if (auto primitive = dyn_cast<PrimitiveOp>(op)) {
      if (!detail::hasGeneratedDomain(result.root) && explicitInputs.empty())
        return primitive.emitOpError("native declarations require a clocked root");
      if (primitive.getNativeKind() == "memory") {
        if (failed(detail::describeRawMemory(primitive, hardware)))
          return failure();
      } else if (failed(detail::verifyFifoPrimitive(primitive, hardware))) {
        return failure();
      }
    } else if (!isa<RootOp>(op)) {
      return op.emitOpError("unexpected declaration in GFIR package");
    }
  }
  if (!explicitInputs.empty())
    clockedModules.erase(top);
  if (clockedModules.contains(top) != detail::hasGeneratedDomain(result.root))
    return result.root.emitOpError("generated domain must match the selected Module's domains");
  result.namedClockDomains = !explicitInputs.empty();
  for (auto module : modules)
    if (failed(verifyDefinition(module, clockedModules.contains(module))))
      return failure();
  auto order = orderDefinitions(modules);
  if (failed(order))
    return failure();
  do {
    inputDemandsChanged = false;
    result.definitionIds.clear();
    result.definitions.clear();
    for (unsigned index : *order) {
      auto module = modules[index];
      auto definition = analyzeDefinition(module);
      if (failed(definition))
        return failure();
      result.definitionIds.try_emplace(module, result.definitions.size());
      result.definitions.push_back(std::move(*definition));
    }
  } while (!hierarchy && inputDemandsChanged);
  result.rootIndex = result.definitionIds.lookup(top);
  return std::move(result);
}

} // namespace

FailureOr<StructuredProgram>
detail::analyzeDefinitions(mlir::ModuleOp package, ac::HardwareAnalysis &hardware,
                           ac::detail::SourceCheckBudget &budget) {
  return Analyzer(package, hardware, budget).run();
}

LogicalResult detail::verifyExecutionContract(mlir::ModuleOp package,
                                              StructuredProgram &result,
                                              ac::HardwareAnalysis &hardware,
                                              ac::detail::SourceCheckBudget &budget) {
  auto top = result.definitions[result.rootIndex].module;
  auto selection = package->getAttrOfType<StringAttr>("gfir.execution_selection");
  if (package->hasAttr("gfir.execution_selection") &&
      (!selection || (selection.getValue() != "timing" && selection.getValue() != "functional")))
    return result.root.emitOpError("execution selection must be timing or functional");
  if (Attribute raw = package->getAttr("gfir.execution_model")) {
    auto model = dyn_cast<DictionaryAttr>(raw);
    auto profile = model ? model.getAs<StringAttr>("profile") : StringAttr();
    auto stateOutput = model ? model.getAs<IntegerAttr>("state_output")
                             : IntegerAttr();
    auto signature = top.getFunctionType();
    const auto &rootDefinition = result.definitions[result.rootIndex];
    if (!model || model.size() != 2 || !profile || result.root.getKind() != "module" ||
        !detail::hasGeneratedDomain(result.root) || !rootDefinition.clocked)
      return result.root.emitOpError("invalid Structured execution model");
    if (profile.getValue() == "request_response_v1") {
      bool timing = !selection || selection.getValue() == "timing";
      if (failed(verifyRequestInterface(top, *rootDefinition.clocked,
              model.getAs<StringAttr>("publication_field"), hardware, timing, budget)) ||
          (!timing && failed(verifyFunctionalRequestClosure(result, hardware, budget))))
        return failure();
    } else {
      if (profile.getValue() != "clocked_fixedpoint_v1" || !stateOutput ||
          !stateOutput.getType().isSignlessInteger(64) || stateOutput.getInt() < 0 ||
          stateOutput.getInt() >= 2 || signature.getNumInputs() != 1 ||
          signature.getNumResults() != 2)
        return result.root.emitOpError("inconsistent clocked fixed-point execution model");
      const auto &states = rootDefinition.clocked->variables;
      auto *yield = top.getBody().front().getTerminator();
      auto read = yield->getOperand(stateOutput.getInt()).getDefiningOp<ReadOp>();
      if (states.size() != 1 || !read ||
          read.getStateAttr().getValue() != SymbolTable::getSymbolName(states.front()).getValue())
        return top.emitOpError("fixed-point state output must read the sole whole state cell");
      if (failed(verifyFixedPointExecution(result, hardware, budget)))
        return failure();
    }
    result.executionModel = model;
  }
  if (selection && !result.executionModel)
    return result.root.emitOpError("execution selection requires a checked model");
  if (result.root.getFunctionalStepAttr() &&
      failed(verifyAtomicStep(result.root, result.definitions[result.rootIndex], hardware)))
    return failure();
  if (result.hierarchy)
    return success();
  for (auto [index, definition] : llvm::enumerate(result.definitions)) {
    if (!definition.clocked)
      continue;
    auto &fifos = definition.clocked->fifos;
    auto credit = llvm::find_if(fifos, [](const auto &fifo) { return fifo.localPopCredit; });
    if (credit == fifos.end())
      continue;
    // This local route closes the incoming proposal at the ABI boundary.
    // Child routes need corresponding private actual operands.
    if (index != result.rootIndex ||
        llvm::any_of(result.definitions, [&](const auto &parent) {
          return llvm::any_of(parent.clockedCalls, [&](const auto &call) {
            return call.definition == index;
          });
        }))
      return credit->instance->emitOpError(
          "ordered local FIFO credit requires a selected root without parent instances");
  }
  return success();
}

namespace {

class PrintTransactionsPass
    : public PassWrapper<PrintTransactionsPass, OperationPass<mlir::ModuleOp>> {
public:
  MLIR_DEFINE_EXPLICIT_INTERNAL_INLINE_TYPE_ID(PrintTransactionsPass)
  StringRef getArgument() const final { return "gfir-print-transactions"; }
  StringRef getDescription() const final { return "Print bound Rule transactions in a hierarchy GFIR package"; }
  void runOnOperation() final {
    auto &program = getAnalysis<ProgramAnalysis>().result;
    if (failed(program))
      return signalPassFailure();
    if (!program->transactions) {
      getOperation().emitOpError("transaction listing requires a --preserve-hierarchy package");
      return signalPassFailure();
    }
    program->transactions->print(*program, llvm::errs());
    markAllAnalysesPreserved();
  }
};

class VerifyStructuredPass
    : public PassWrapper<VerifyStructuredPass, OperationPass<mlir::ModuleOp>> {
public:
  MLIR_DEFINE_EXPLICIT_INTERNAL_INLINE_TYPE_ID(VerifyStructuredPass)
  StringRef getArgument() const final { return "gfir-verify"; }
  StringRef getDescription() const final { return "Verify a closed GFIR package"; }
  void runOnOperation() final {
    if (failed(getAnalysis<ProgramAnalysis>().result))
      signalPassFailure();
    else
      markAllAnalysesPreserved();
  }
};

} // namespace

// Rewrites can change the provenance of table results and the writer graph.
// Never verify the new graph against copied labels from the previous graph.
LogicalResult detail::verifyAfterRewrite(mlir::ModuleOp package) {
  clearTableAnnotations(package);
  if (failed(mlir::verify(package)))
    return failure();
  // The pass manager still holds the pre-rewrite facts until this pass exits.
  auto program = analyzeProgram(package);
  if (failed(program))
    return failure();
  program->tables.annotate();
  return success();
}

namespace {
using detail::verifyAfterRewrite;

class RecoverStructuredRowWritePass
    : public PassWrapper<RecoverStructuredRowWritePass, OperationPass<mlir::ModuleOp>> {
public:
  MLIR_DEFINE_EXPLICIT_INTERNAL_INLINE_TYPE_ID(RecoverStructuredRowWritePass)
  StringRef getArgument() const final { return "gfir-recover-row-write"; }
  StringRef getDescription() const final {
    return "Recover a proven indexed state write from a whole record update";
  }
  void runOnOperation() final {
    auto package = getOperation();
    auto &program = getAnalysis<ProgramAnalysis>().result;
    if (failed(program)) {
      signalPassFailure();
      return;
    }
    if (!recoverStructuredRowWrite(package, *program)) {
      markAllAnalysesPreserved();
      return;
    }
    if (failed(verifyAfterRewrite(package)))
      signalPassFailure();
  }
};

class CompactStructuredHistoryStatePass
    : public PassWrapper<CompactStructuredHistoryStatePass, OperationPass<mlir::ModuleOp>> {
public:
  MLIR_DEFINE_EXPLICIT_INTERNAL_INLINE_TYPE_ID(CompactStructuredHistoryStatePass)
  StringRef getArgument() const final { return "gfir-compact-history-state"; }
  StringRef getDescription() const final {
    return "Compact a proven single-writer guarded history into a logical Table";
  }
  void runOnOperation() final {
    auto package = getOperation();
    auto &program = getAnalysis<ProgramAnalysis>().result;
    if (failed(program)) {
      signalPassFailure();
      return;
    }
    if (!compactStructuredHistoryState(package, *program)) {
      markAllAnalysesPreserved();
      return;
    }
    if (failed(verifyAfterRewrite(package)))
      signalPassFailure();
  }
};

class ProjectStructuredFieldsPass
    : public PassWrapper<ProjectStructuredFieldsPass, OperationPass<mlir::ModuleOp>> {
public:
  MLIR_DEFINE_EXPLICIT_INTERNAL_INLINE_TYPE_ID(ProjectStructuredFieldsPass)
  StringRef getArgument() const final { return "gfir-project-fields"; }
  StringRef getDescription() const final {
    return "Forward demanded fields through verified private module outputs";
  }
  void runOnOperation() final {
    auto package = getOperation();
    auto &program = getAnalysis<ProgramAnalysis>().result;
    if (failed(program)) {
      signalPassFailure();
      return;
    }
    if (!projectStructuredFields(package, *program)) {
      markAllAnalysesPreserved();
      return;
    }
    if (failed(verifyAfterRewrite(package)))
      signalPassFailure();
  }
};

} // namespace

FailureOr<StructuredMethodBinding>
StructuredProgram::methodBinding(const StructuredClocked &caller,
                                 CallOp call) const {
  StructuredMethodBinding binding;
  const auto *callee = &caller;
  if (auto child = caller.childMethodCalls.find(call);
      child != caller.childMethodCalls.end()) {
    binding.receiver = &child->second;
    binding.method = child->second.method;
    callee = &*definitions[child->second.definition].clocked;
  } else if (auto self = caller.methodCalls.find(call);
             self != caller.methodCalls.end()) {
    binding.method = self->second;
    auto forwarded = caller.forwardedFormals.find(call);
    if (forwarded != caller.forwardedFormals.end())
      binding.forwarded = forwarded->second;
  } else {
    return call.emitOpError("missing ordered Method binding");
  }
  binding.target = callee->methods[binding.method];
  // Captures belong to the receiver's graph. They have no caller operand
  // and do not participate in writable argument numbering.
  auto args = binding.target.getExplicitArguments();
  // The verifier checked distinct formal ordinals and a suffix of index
  // operands. Bindings need not occur in parameter order.
  llvm::SmallBitVector writable(args.size());
  unsigned indices = 0;
  if (binding.receiver)
    for (const auto &formal : binding.receiver->formals) {
      writable.set(formal.formal);
      indices += formal.indexOperand.has_value();
    }
  for (auto bindingPair : binding.forwarded)
    writable.set(bindingPair.first);
  auto inputs = call.getInputs();
  if (inputs.size() != args.size() - writable.count() + indices)
    return call.emitOpError("ordinary operands do not match bound Method formals");
  for (BlockArgument arg : args)
    if (!writable.test(arg.getArgNumber()))
      binding.inputs.emplace_back(arg, inputs[binding.inputs.size()]);
  return binding;
}

void registerStructuredGFIRPasses() {
  registerTableAnalysisPass();
  registerReuseReadsPass();
  PassRegistration<PrintTransactionsPass>();
  PassRegistration<VerifyStructuredPass>();
  PassRegistration<RecoverStructuredRowWritePass>();
  PassRegistration<CompactStructuredHistoryStatePass>();
  PassRegistration<ProjectStructuredFieldsPass>();
}

} // namespace acir::gfir
