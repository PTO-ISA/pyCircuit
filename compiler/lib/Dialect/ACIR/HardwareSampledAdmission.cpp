#include "HardwareSampledAdmission.h"
#include "HardwarePhysicalState.h"
#include "pycircuit/Dialect/ACIR/HardwareDomains.h"
#include "pycircuit/Dialect/ACIR/HardwareCDC.h"
#include "HardwareQueueResources.h"
#include "HardwareValueAvailability.h"
#include "HardwareGrantProof.h"
#include "ACIRSourceContracts.h"
#include "SourceCheckBudget.h"
#include "SourceProvenance.h"
#include "HardwareSourceChecks.h"
#include "mlir/IR/Verifier.h"
#include "llvm/ADT/APSInt.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/Hashing.h"
#include "llvm/ADT/STLExtras.h"
#include <algorithm>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <tuple>

using namespace mlir;
namespace acir::ac::detail {
static FailureOr<HardwareIdentityEndpoint>
normalizeCurrentIdentityEndpoint(HardwareIdentityEndpoint current,
                                 const HardwareIdentityStopPolicy &stops,
                                 const HardwareAnalysis &analysis,
                                 SourceCheckBudget &budget,
                                 const HardwareIdentityStopIndex *stopIndex);
namespace {
LogicalResult charge(SourceCheckBudget &budget, Operation *site, uint64_t count,
                     uint64_t size) {
  return budget.debit(
      SourceCheckBudget::multiply(
          count, SourceCheckBudget::add(1, SourceCheckBudget::bytes(size))),
      site);
}
FailureOr<int64_t> index(DictionaryAttr row, StringRef key, Operation *site,
                         bool predecessor = false) {
  auto attr = row ? row.getAs<IntegerAttr>(key) : IntegerAttr();
  auto type = attr ? dyn_cast<IntegerType>(attr.getType()) : IntegerType();
  if (!type || !type.isSignless() || type.getWidth() != 64 ||
      attr.getInt() < (predecessor ? -1 : 0))
    return site->emitOpError() << key << " must be a nonnegative signless i64"
                               << (predecessor ? " (or predecessor -1)" : "");
  return attr.getInt();
}
LogicalResult exact(DictionaryAttr row, ArrayRef<StringRef> fields,
                    Operation *site, StringRef name) {
  if (!row || row.size() != fields.size())
    return site->emitOpError() << name << " requires its exact closed fields";
  for (auto field : fields)
    if (!row.get(field))
      return site->emitOpError() << name << " is missing " << field;
  return success();
}
// Closed identity validators and structural comparators walk nested metadata.
// Prepay every visited node before invoking those existing owners; there is no
// alternate identity parser or unaccounted comparison traversal here.
LogicalResult payAttribute(Attribute attr, SourceCheckBudget &budget,
                           Operation *site, uint64_t *comparisonWork = nullptr) {
  using Budget = SourceCheckBudget;
  auto payNode = [&](uint64_t units) {
    if (comparisonWork)
      *comparisonWork = Budget::add(*comparisonWork, units);
    return budget.debit(units, site);
  };
  auto payLeaf = [&](Attribute value) -> LogicalResult {
    if (auto text = dyn_cast<StringAttr>(value))
      return payNode(Budget::bytes(text.getValue().size()));
    if (comparisonWork) {
      if (auto symbol = dyn_cast<FlatSymbolRefAttr>(value))
        return payNode(Budget::bytes(symbol.getValue().size()));
      if (auto integer = dyn_cast<IntegerAttr>(value))
        return payNode(integer.getValue().getNumWords());
      if (auto integer = dyn_cast<MathIntAttr>(value)) {
        // Structural comparison parses the decimal spelling into an APSInt.
        uint64_t digits = integer.getCanonicalValue().size();
        return payNode(Budget::multiply(digits, Budget::bytes(digits)));
      }
    }
    return success();
  };
  if (failed(payNode(1)))
    return failure();
  if (!attr)
    return success();
  if (!isa<ArrayAttr, DictionaryAttr>(attr))
    return payLeaf(attr);
  SmallVector<Attribute, 0> pending;
  auto push = [&](Attribute value) {
    if (failed(payNode(1)))
      return failure();
    if (pending.size() == pending.capacity()) {
      uint64_t capacity = std::max(
          uint64_t(2), SourceCheckBudget::add(
                           SourceCheckBudget::multiply(pending.capacity(), 2), 1));
      uint64_t storage = SourceCheckBudget::multiply(
          capacity - pending.capacity(), sizeof(Attribute));
      if (capacity == std::numeric_limits<uint64_t>::max() ||
          storage == std::numeric_limits<uint64_t>::max() ||
          capacity > pending.max_size())
        return budget.debit(std::numeric_limits<uint64_t>::max(), site);
      if (failed(budget.debit(SourceCheckBudget::add(SourceCheckBudget::bytes(storage),
                                                pending.size()), site)))
        return failure();
      pending.reserve(capacity);
    }
    pending.push_back(value);
    return success();
  };
  auto children = [&](Attribute value) -> LogicalResult {
    if (auto array = dyn_cast<ArrayAttr>(value)) {
      for (Attribute item : array)
        if (failed(push(item)))
          return failure();
    } else if (auto dictionary = dyn_cast<DictionaryAttr>(value)) {
      for (auto item : dictionary)
        if (failed(payNode(Budget::bytes(item.getName().getValue().size()))) ||
            failed(push(item.getValue())))
          return failure();
    }
    return success();
  };
  if (failed(children(attr)))
    return failure();
  while (!pending.empty()) {
    Attribute value = pending.pop_back_val();
    if (!value)
      continue;
    if (failed(payLeaf(value)) || failed(children(value)))
      return failure();
  }
  return success();
}
LogicalResult payComparison(Attribute lhs, Attribute rhs,
                            SourceCheckBudget &budget, Operation *site) {
  if (lhs == rhs)
    return budget.debit(1, site);
  if (failed(payAttribute(lhs, budget, site)) ||
      failed(payAttribute(rhs, budget, site)))
    return failure();
  return success();
}
bool identical(Attribute lhs, Attribute rhs) {
  // Missing metadata never establishes logical identity. The owning closed
  // validators below reject malformed non-null attributes before comparison.
  return lhs && rhs &&
         (lhs == rhs || compareClosedSourceStructure(lhs, rhs) == 0);
}
Operation *valueSite(Value value) {
  if (auto result = dyn_cast<OpResult>(value))
    return result.getOwner();
  return cast<BlockArgument>(value).getOwner()->getParentOp();
}
ModuleOp valueModule(Value value) {
  Operation *site = valueSite(value);
  return isa<ModuleOp>(site) ? cast<ModuleOp>(site)
                             : site->getParentOfType<ModuleOp>();
}
LogicalResult bitOne(Value value, const HardwareAnalysis &analysis,
                     const HardwareBindings &bindings, Operation *site,
                     SourceCheckBudget &budget) {
  if (failed(budget.debit(1, site)))
    return failure();
  auto type = analysis.resolveType(value.getType(), bindings, site);
  if (failed(type))
    return failure();
  if (!isa<BitsType>(*type))
    return site->emitOpError() << "sampled admission requires Bits1 operands";
  auto width = analysis.getPackedWidth(*type, bindings, site);
  if (failed(width))
    return failure();
  if (*width != 1)
    return site->emitOpError() << "sampled admission requires width one";
  return success();
}
FailureOr<HardwareBindings> scopeBindings(const HardwareIdentityScope &scope,
                                          const HardwareAnalysis &analysis,
                                          SourceCheckBudget &budget,
                                          Operation *site) {
  if (!scope.root || scope.rootBindings.owner != scope.root.operator->())
    return site->emitOpError() << "identity root bindings have the wrong owner";
  if (failed(
          budget.debit(SourceCheckBudget::bindings(scope.rootBindings), site)))
    return failure();
  auto root = scope.root;
  if (!root.getBody().hasOneBlock())
    return site->emitOpError() << "identity root requires one graph block";
  HardwareBindings bound = scope.rootBindings;
  bound.owner = scope.root;
  ModuleOp owner = scope.root;
  for (auto instance : scope.path) {
    if (failed(budget.debit(
            SourceCheckBudget::add(1, SourceCheckBudget::bindings(bound)),
            site)))
      return failure();
    if (instance->getParentOp() != owner.operator->())
      return site->emitOpError()
             << "identity path is not an actual instance path";
    auto child = dyn_cast_or_null<ModuleOp>(analysis.resolveCallee(instance));
    if (!child || !child.getBody().hasOneBlock() ||
        !analysis.getPrimitiveKind(child).empty())
      return site->emitOpError()
             << "identity path requires ordinary module instances";
    auto next = analysis.bindInstance(instance, bound);
    if (failed(next))
      return failure();
    owner = child;
    bound = std::move(*next);
  }
  return bound;
}
ModuleOp scopeOwner(const HardwareIdentityScope &scope,
                    const HardwareAnalysis &analysis) {
  return scope.path.empty() ? scope.root
                            : dyn_cast_or_null<ModuleOp>(
                                  analysis.resolveCallee(scope.path.back()));
}
bool sameScope(const HardwareIdentityScope &a, const HardwareIdentityScope &b) {
  return a.root == b.root && a.path == b.path &&
         sameHardwareBindings(a.rootBindings, b.rootBindings);
}
bool sameEndpoint(const HardwareIdentityEndpoint &a,
                  const HardwareIdentityEndpoint &b) {
  return a.value == b.value && sameScope(a.scope, b.scope) &&
         areEquivalentHardwareTypes(a.resolvedType, b.resolvedType);
}
LogicalResult payScope(const HardwareIdentityScope &scope,
                       SourceCheckBudget &budget, Operation *site) {
  return budget.debit(
      SourceCheckBudget::add(
          SourceCheckBudget::bindings(scope.rootBindings),
          SourceCheckBudget::add(
              SourceCheckBudget::bytes(sizeof(HardwareIdentityScope)),
              SourceCheckBudget::multiply(scope.path.size(),
                                          sizeof(InstanceOp) / 8 + 1))),
      site);
}
FailureOr<HardwareIdentityScope> copyScope(const HardwareIdentityScope &scope,
                                           SourceCheckBudget &budget,
                                           Operation *site) {
  if (failed(payScope(scope, budget, site)))
    return failure();
  return scope;
}
FailureOr<HardwareIdentityScope> childScope(const HardwareIdentityScope &scope,
                                            InstanceOp instance,
                                            SourceCheckBudget &budget) {
  auto copied = copyScope(scope, budget, instance);
  if (failed(copied) || failed(charge(budget, instance, 1, sizeof(InstanceOp))))
    return failure();
  copied->path.push_back(instance);
  return std::move(*copied);
}
FailureOr<std::optional<bool>> literal(const HardwareIdentityEndpoint &endpoint,
                                       const HardwareAnalysis &analysis,
                                       SourceCheckBudget &budget) {
  auto constant = endpoint.value.getDefiningOp<BitsConstantOp>();
  if (!constant)
    return std::optional<bool>();
  auto bound = scopeBindings(endpoint.scope, analysis, budget, constant);
  if (failed(bound) || failed(budget.debit(1, constant)))
    return failure();
  auto value = analysis.evaluateStatic(constant.getValue(), *bound, constant);
  if (failed(value))
    return failure();
  auto integer = dyn_cast<MathIntAttr>(*value);
  if (!integer)
    return constant->emitOpError()
           << "sampled literal requires a known integer";
  llvm::APSInt number(integer.getCanonicalValue());
  if (number.isZero())
    return std::optional<bool>(false);
  if (number == 1)
    return std::optional<bool>(true);
  return std::optional<bool>();
}
FailureOr<HardwareIdentityEndpoint>
normalized(Value value, const HardwareIdentityScope &scope,
           const HardwareIdentityStopPolicy &policy,
           const HardwareAnalysis &analysis, SourceCheckBudget &budget) {
  auto endpoint = makeIdentityEndpoint(value, scope, analysis, budget);
  if (failed(endpoint))
    return failure();
  return normalizeCurrentIdentityEndpoint(std::move(*endpoint), policy, analysis,
                                          budget, nullptr);
}
LogicalResult wholeStateID(DictionaryAttr state, Operation *site) {
  if (failed(verifyStateID(state, [&] { return site->emitOpError(); })))
    return failure();
  if (!state.getAs<ArrayAttr>("element").empty())
    return site->emitOpError()
           << "sampled transaction state requires whole finite ownership";
  return success();
}
LogicalResult verifyStateAllocation(Operation *storage,
                                    const HardwareAnalysis &analysis) {
  if (!isa<acir::LogicalStateOpInterface>(storage))
    return verifyPhysicalStateAllocation(storage, analysis);
  if (failed(getStateLayout(storage)) || storage->getNumResults() != 1)
    return storage->emitOpError() << "invalid logical state layout";
  return success();
}
FailureOr<Operation *> directState(ModuleOp module, DictionaryAttr declaration,
                                  const HardwareAnalysis &analysis,
                                  SourceCheckBudget &budget) {
  if (!module.getBody().hasOneBlock())
    return module->emitOpError()
           << "transaction state owner requires one graph block";
  Operation *found = nullptr;
  for (Operation &operation : module.getBody().front()) {
    auto *instance = &operation;
    if (!isa<InstanceOp, CollectionOp>(instance) &&
        !isa<acir::LogicalStateOpInterface>(instance))
      continue;
    if (failed(budget.debit(1, instance)))
      return failure();
    auto actual = instance->getAttrOfType<DictionaryAttr>("occurrence");
    if (failed(payAttribute(actual, budget, instance)) ||
        failed(verifyOccurrence(actual,
                                [&] { return instance->emitOpError(); })) ||
        failed(payComparison(actual, declaration, budget, instance)))
      return failure();
    if (!identical(instance->getAttrOfType<DictionaryAttr>("occurrence"),
                   declaration))
      continue;
    if (found)
      return module->emitOpError()
             << "state declaration resolves to multiple logical or physical allocations";
    if (failed(verifyStateAllocation(instance, analysis)))
      return failure();
    found = instance;
  }
  if (!found)
    return module->emitOpError()
           << "transaction inventory has no matching direct state allocation";
  return found;
}
LogicalResult bindStateEndpoint(StateEndpoint &result, Operation *storage,
                               ModuleOp owner, const HardwareBindings &bound,
                               const HardwareAnalysis &analysis,
                               SourceCheckBudget &budget) {
  if (failed(budget.debit(SourceCheckBudget::multiply(
                             2, SourceCheckBudget::bindings(bound)), owner)))
    return failure();
  auto payload = analysis.resolveType(storage->getResult(0).getType(), bound, owner);
  if (failed(payload)) return failure();
  // Catalog identities retain template payloads. The bound-definition walk
  // revisits each reachable occurrence with its actual Integer bindings.
  if (failed(verifySourceTemplateType(analysis, storage->getResult(0).getType(),
                                    bound, owner))) return failure();
  result.owner = owner;
  result.storage = storage;
  result.ownerBindings = bound;
  result.payloadType = *payload;
  result.q = storage->getResult(0);
  if (auto logical = dyn_cast<acir::LogicalStateOpInterface>(storage)) {
    auto layout = getStateLayout(storage);
    if (failed(layout)) return failure();
    result.policy = layout->policy;
    result.form = StateEndpointForm::Logical;
    result.storageBindings = bound;
    result.clock = logical.getStateClock();
    result.reset = logical.getStateReset();
    result.initial = logical.getStateInitial();
    result.resetValue = layout->resetValue;
    for (auto update :
         owner.getBody().front().getOps<acir::LogicalStateUpdateOpInterface>()) {
      if (failed(budget.debit(1, update))) return failure();
      if (update->getNumOperands() != 3 || update->getNumResults() ||
          update->getNumRegions())
        return update.emitOpError() << "logical state update requires three operands and no results or regions";
      if (update.getUpdatedStateQ() != logical.getStateQ()) continue;
      if (result.update)
        return logical.getOperation()->emitOpError()
               << "logical state requires exactly one update";
      result.update = update;
    }
    if (!result.update)
      return logical.getOperation()->emitOpError()
             << "logical state requires exactly one update";
    result.data = result.update.getStateCandidate();
    result.enable = result.update.getStateWriteIntent();
    auto candidate = analysis.resolveType(result.data.getType(), bound, result.update);
    auto intentWidth = analysis.getPackedWidth(result.enable.getType(), bound, result.update);
    if (failed(candidate) || failed(intentWidth)) return failure();
    if (!areEquivalentHardwareTypes(*candidate, result.payloadType) || *intentWidth != 1)
      return result.update.emitOpError() << "bound candidate and intent must match logical state payload and one bit";
    return success();
  }
  return bindPhysicalStateEndpoint(result, storage, bound, analysis);
}
} // namespace

LogicalResult readSampledEvent(SampledAdmissionView &view, DictionaryAttr row,
                               SourceCheckBudget &budget) {
  auto rule = view.rule;
  auto capture = [&](DictionaryAttr record, StringRef field) -> FailureOr<Value> {
    auto ordinal = index(record, field, rule);
    if (failed(ordinal))
      return failure();
    if (uint64_t(*ordinal) >= rule.getCaptures().size())
      return rule.emitOpError() << field << " is outside the sampled captures";
    return rule.getCaptures()[*ordinal];
  };
  auto clock = capture(row, "clock_capture");
  if (failed(clock))
    return failure();
  view.clock = *clock;
  if (!row.get("resets")) {
    auto reset = capture(row, "reset_capture");
    if (failed(reset))
      return failure();
    view.legacyReset = *reset;
    view.resets.push_back(
        {*reset, RegisterResetKind::Sync, RegisterResetPolarity::High});
    return success();
  }
  auto edge = row.getAs<StringAttr>("edge");
  auto resets = row.getAs<ArrayAttr>("resets");
  if (!edge || (edge.getValue() != "posedge" && edge.getValue() != "negedge") ||
      !resets || row.get("reset_capture"))
    return rule.emitOpError("sampled event requires edge and a reset set");
  view.edge = edge.getValue() == "posedge" ? RegisterEdge::Posedge
                                          : RegisterEdge::Negedge;
  if (failed(charge(budget, rule, resets.size(), sizeof(HardwareSamplingReset))))
    return failure();
  view.resets.reserve(resets.size());
  for (Attribute raw : resets) {
    auto entry = dyn_cast<DictionaryAttr>(raw);
    if (failed(exact(entry, {"capture", "kind", "polarity"}, rule, "sampled reset")))
      return failure();
    auto value = capture(entry, "capture");
    auto kind = entry.getAs<StringAttr>("kind");
    auto polarity = entry.getAs<StringAttr>("polarity");
    if (failed(value) || !kind ||
        (kind.getValue() != "sync" && kind.getValue() != "async") || !polarity ||
        (polarity.getValue() != "high" && polarity.getValue() != "low"))
      return rule.emitOpError("invalid sampled reset binding");
    HardwareSamplingReset reset{
        *value,
        kind.getValue() == "sync" ? RegisterResetKind::Sync
                                  : RegisterResetKind::Async,
        polarity.getValue() == "high" ? RegisterResetPolarity::High
                                      : RegisterResetPolarity::Low};
    for (const auto &prior : view.resets) {
      if (failed(budget.debit(1, rule)))
        return failure();
      if (prior.value == reset.value && prior.kind == reset.kind &&
          prior.polarity == reset.polarity)
        return rule.emitOpError("duplicate sampled reset binding");
    }
    view.resets.push_back(reset);
  }
  return success();
}

FailureOr<SampledAdmissionView>
parseSampledAdmission(RuleOp rule, const HardwareAnalysis &analysis,
                      const HardwareBindings &bindings,
                      SourceCheckBudget &budget) {
  auto lexical = dyn_cast<ModuleOp>(rule->getParentOp());
  if (bindings.owner != lexical)
    return rule->emitOpError()
           << "sampled admission bindings have the wrong owner";
  if (failed(charge(budget, rule, 1, sizeof(SampledAdmissionView))))
    return failure();
  auto module = dyn_cast<ModuleOp>(rule->getParentOp());
  auto row = rule->getAttrOfType<DictionaryAttr>("ac.sampled_admission");
  NamedAttrList core;
  if (row) core.assign(row.getValue());
  if ((row && row.get("ehr_entries")) || rule->hasAttr("ac.after") ||
      rule->hasAttr("ac.callable_after"))
    return rule->emitOpError() << "after ordering and EHR entry forwarding are retired";
  core.erase("requirements");
  core.erase("resources");
  core.erase("queue_proposals");
  core.erase("memory_proposals");
  core.erase("write_domains");
  auto masked = row ? row.getAs<BoolAttr>("reset_masked") : BoolAttr();
  if (row && row.get("reset_masked") && (!masked || !masked.getValue()))
    return rule.emitOpError("reset_masked requires true");
  core.erase("reset_masked");
  bool eventPolicy = row && row.get("resets");
  if (masked && !eventPolicy) return rule.emitOpError("reset masks require the current event-context schema");
  auto packageContract = analysis.getPackage()->getAttrOfType<IntegerAttr>("ac.routed_contract");
  if (packageContract ? eventPolicy != (packageContract.getInt() == 7)
                      : eventPolicy && !usesNamedHardwareDomains(analysis.getPackage()))
    return rule.emitOpError("sampled event schema must match the hardware clock model");
  SmallVector<StringRef, 7> fields{"clock_capture", "fire_result", "controls",
                                    "body_checks", "observations"};
  if (eventPolicy)
    fields.append({"edge", "resets"});
  else
    fields.push_back("reset_capture");
  auto writeDomains = row ? row.getAs<ArrayAttr>("write_domains") : ArrayAttr();
  if (row && row.get("write_domains") && (!writeDomains || writeDomains.empty()))
    return rule->emitOpError() << "write_domains requires a nonempty array";
  auto resources = row ? row.getAs<ArrayAttr>("resources") : ArrayAttr();
  auto queueProposals = row ? row.getAs<ArrayAttr>("queue_proposals") : ArrayAttr();
  auto memoryProposals = row ? row.getAs<ArrayAttr>("memory_proposals") : ArrayAttr();
  for (StringRef key : {"resources", "queue_proposals", "memory_proposals"})
    if (row && row.get(key)) {
      auto entries = row.getAs<ArrayAttr>(key);
      if (!entries || entries.empty())
        return rule->emitOpError() << key << " requires a nonempty array";
    }
  auto requirements = row ? row.getAs<ArrayAttr>("requirements") : ArrayAttr();
  if (row && row.get("requirements") && (!requirements || requirements.empty()))
    return rule->emitOpError() << "requirements requires a nonempty array";
  if (!module || rule->getNumRegions() != 1 || !rule.getBody().hasOneBlock() ||
      failed(exact(core.getDictionary(rule.getContext()), fields, rule,
                   "ac.sampled_admission")))
    return failure();
  if (failed(payAttribute(row, budget, rule)))
    return failure();
  auto fire = index(row, "fire_result", rule);
  auto controls = row.getAs<ArrayAttr>("controls");
  auto bodyChecks = row.getAs<ArrayAttr>("body_checks");
  auto observations = row.getAs<ArrayAttr>("observations");
  if (rule.getBody().front().empty())
    return rule->emitOpError() << "sampled Rule requires a yield terminator";
  auto yielded = dyn_cast<YieldOp>(rule.getBody().front().getTerminator());
  if (failed(fire))
    return failure();
  if (!controls || controls.empty() || !bodyChecks || !observations ||
      !yielded || *fire >= rule->getNumResults())
    return rule->emitOpError()
           << "sampled admission captures/inventories are outside Rule layout";
  uint64_t checkBase = SourceCheckBudget::add(*fire, 1);
  for (Attribute raw : observations) {
    auto observation = dyn_cast<DictionaryAttr>(raw);
    if (failed(exact(observation, {"id", "value_count", "path"}, rule,
                     "sampled observation")))
      return failure();
    auto count = index(observation, "value_count", rule);
    if (failed(count))
      return failure();
    checkBase =
        SourceCheckBudget::add(checkBase, SourceCheckBudget::add(1, *count));
  }
  uint64_t checkCount =
      SourceCheckBudget::add(controls.size(), bodyChecks.size());
  uint64_t legacyTotal = SourceCheckBudget::add(
      checkBase, SourceCheckBudget::multiply(2, checkCount));
  uint64_t total = legacyTotal;
  if (queueProposals)
    for (Attribute raw : queueProposals) {
      auto proposal = dyn_cast<DictionaryAttr>(raw);
      auto kind = proposal ? proposal.getAs<StringAttr>("kind") : StringAttr();
      if (!kind || (kind.getValue() != "pop" && kind.getValue() != "push"))
        return rule->emitOpError() << "queue proposal kind must be pop or push";
      total = SourceCheckBudget::add(total, kind.getValue() == "push" ? 3 : 2);
    }
  if (memoryProposals)
    for (Attribute raw : memoryProposals) {
      auto proposal = dyn_cast<DictionaryAttr>(raw);
      auto arguments = proposal ? proposal.getAs<ArrayAttr>("arguments") : ArrayAttr();
      if (!arguments) return rule->emitOpError() << "Memory proposal requires argument suffix";
      total = SourceCheckBudget::add(total, SourceCheckBudget::add(2, arguments.size()));
    }
  total = SourceCheckBudget::add(total, writeDomains ? writeDomains.size() : 0);
  if (total == std::numeric_limits<uint64_t>::max() ||
      total != rule->getNumResults() || yielded->getNumOperands() != total)
    return rule->emitOpError() << "sampled admission requires exact "
                                  "observation and check suffix layout";
  auto required = rule->getAttrOfType<ArrayAttr>("ac.required_checks");
  if (!required || required.size() != checkCount)
    return rule->emitOpError() << "sampled admission requires exactly its "
                                  "ordered control/assert obligations";
  // Each three-field record needs a slot/shape check and seven bounded field
  // lookups. IDs already belong to the sampled row and are paid for again only
  // when the actual structural comparison traverses distinct attributes.
  constexpr uint64_t requiredRecordWork = 2 + 7 * (3 + 1);
  if (failed(budget.debit(SourceCheckBudget::multiply(required.size(),
                                                      requiredRecordWork),
                          rule)) ||
      failed(payAttribute(rule->getAttr("occurrence"), budget, rule)))
    return failure();
  SampledAdmissionView result;
  result.definition = module;
  result.rule = rule;
  if (failed(readSampledEvent(result, row, budget)) ||
      failed(bitOne(result.clock, analysis, bindings, rule, budget)) ||
      failed(bitOne(yielded->getOperand(*fire), analysis, bindings, rule,
                    budget)) ||
      failed(verifyOccurrence(rule->getAttrOfType<DictionaryAttr>("occurrence"),
                              [&] { return rule->emitOpError(); })) ||
      failed(charge(budget, rule, controls.size(), sizeof(SampledControlView))))
    return failure();
  for (const auto &reset : result.resets)
    if (failed(bitOne(reset.value, analysis, bindings, rule, budget)))
      return failure();
  // A lifted transaction starts in its original lexical allocation. Those
  // allocation frames authenticate provenance; they are not nested callable
  // guards. Verify the prefix before using its depth as the root invocation.
  uint64_t rootInvocationDepth = 0;
  if (rule->hasAttr("ac.registration_path")) {
    if (failed(verifyRoutedRegistration(analysis, rule,
            [&](uint64_t units, Operation *site) {
              return budget.debit(units, site);
            })))
      return failure();
    rootInvocationDepth =
        rule->getAttrOfType<ArrayAttr>("ac.registration_path").size();
  }
  result.fireResult = *fire;
  result.checkBase = checkBase;
  result.totalResults = total;
  auto packageStage = analysis.getPackage()->getAttrOfType<StringAttr>("ac.stage");
  if ((masked && result.resets.empty()) ||
      (packageStage && packageStage.getValue() == "final" && eventPolicy && !result.resets.empty() && !masked))
    return rule.emitOpError("final sampled transactions require the verified common reset mask");
  result.fire = yielded->getOperand(*fire);
  if (!rule->getResult(*fire).use_empty()) {
    auto availabilityUses = getVerifiedValueAvailabilityUses(analysis);
    if (failed(availabilityUses)) return failure();
    auto effects = getAsyncFIFOEndpointEffects(rule);
    if (failed(effects)) return failure();
    std::optional<llvm::DenseMap<Operation *, Operation *>> componentOwners;
    for (OpOperand &use : rule->getResult(*fire).getUses()) {
      if (availabilityUses->contains(&use)) continue;
      bool endpoint = false;
      for (const auto &effect : *effects) {
        if (effect.intent != use.get() || use.getOwner() != effect.resource)
          continue;
        if (isa<CDCRefinementOp>(effect.resource) &&
            failed(verifyHardwareCDCComponent(effect.resource)))
          return failure();
        unsigned push = hasIndependentCDCReset(effect.resource) ? 5 : 4;
        endpoint |= use.getOperandNumber() == (effect.write ? push : push + 1);
      }
      if (endpoint) continue;
      bool hasDerivedEndpoint = llvm::any_of(*effects, [](const auto &effect) {
        return isa<CDCRefinementOp>(effect.resource);
      });
      if (hasDerivedEndpoint) {
        if (!componentOwners) {
          auto owners = getVerifiedCDCComponentOwners(analysis.getPackage());
          if (failed(owners)) return failure();
          componentOwners = std::move(*owners);
        }
        auto owner = componentOwners->find(use.getOwner());
        if (owner != componentOwners->end())
          endpoint = llvm::any_of(*effects, [&](const auto &effect) {
            return effect.intent == use.get() && effect.resource == owner->second;
          });
      }
      if (!endpoint)
        return rule->emitOpError() << "sampled external fire escapes availability routing";
    }
  }
  auto parsePath = [&](DictionaryAttr row,
                       uint64_t before) -> FailureOr<SampledPathRef> {
    auto path = row.getAs<DictionaryAttr>("path");
    if (!path)
      return rule->emitOpError() << "sampled row requires a closed path";
    if (path.empty())
      return SampledPathRef{};
    if (failed(exact(path, {"selection", "when_true"}, rule, "sampled path")))
      return failure();
    auto selection = index(path, "selection", rule);
    auto arm = path.getAs<BoolAttr>("when_true");
    if (failed(selection) || !arm ||
        static_cast<uint64_t>(*selection) >= before ||
        static_cast<uint64_t>(*selection) >= result.controls.size() ||
        result.controls[*selection].kind != SampledControlKind::BranchSelect)
      return rule->emitOpError()
             << "sampled path requires an earlier branch_select and Bool arm";
    if (failed(budget.debit(1, rule)))
      return failure();
    return SampledPathRef{static_cast<uint64_t>(*selection), arm.getValue()};
  };
  auto invocationPrefix = [&](ArrayAttr prefix,
                              ArrayAttr invocation) -> FailureOr<bool> {
    if (failed(budget.debit(1, rule)))
      return failure();
    if (!prefix || !invocation || prefix.size() > invocation.size())
      return false;
    for (uint64_t i = 0; i < prefix.size(); ++i) {
      if (failed(budget.debit(1, rule)) ||
          failed(payComparison(prefix[i], invocation[i], budget, rule)))
        return failure();
      if (!identical(prefix[i], invocation[i]))
        return false;
    }
    return true;
  };
  auto validatePath = [&](SampledPathRef path, ArrayAttr invocation,
                          const SampledControlView *owner) -> LogicalResult {
    bool extendsOwner = !owner || !owner->executionPath.selectionControl;
    while (path.selectionControl) {
      if (failed(budget.debit(1, rule)))
        return failure();
      if (owner &&
          path.selectionControl == owner->executionPath.selectionControl &&
          path.whenTrue == owner->executionPath.whenTrue)
        extendsOwner = true;
      const auto &selection = result.controls[*path.selectionControl];
      auto prefix = invocationPrefix(selection.invocation, invocation);
      if (failed(prefix))
        return failure();
      if (!*prefix)
        return rule->emitOpError()
               << "sampled path references a sibling invocation";
      path = selection.executionPath;
    }
    if (!extendsOwner)
      return rule->emitOpError()
             << "sampled path escapes its callable execution path";
    return success();
  };
  auto callable = [&](ArrayAttr invocation,
                      bool parent, bool pending = false) -> FailureOr<const SampledControlView *> {
    if (!invocation || invocation.size() < rootInvocationDepth ||
        (parent && invocation.size() == rootInvocationDepth))
      return rule->emitOpError() << "sampled invocation has no callable owner";
    for (const auto &prior : result.controls) {
      if (failed(budget.debit(1, rule)))
        return failure();
      if (prior.kind != SampledControlKind::CallableGuard)
        continue;
      uint64_t requiredLength =
          parent ? SourceCheckBudget::add(prior.invocation.size(), 1)
                 : prior.invocation.size();
      if (requiredLength != invocation.size())
        continue;
      if (parent) {
        auto prefix = invocationPrefix(prior.invocation, invocation);
        if (failed(prefix))
          return failure();
        if (*prefix)
          return &prior;
      } else {
        if (failed(payComparison(prior.invocation, invocation, budget, rule)))
          return failure();
        if (identical(prior.invocation, invocation))
          return &prior;
      }
    }
    if (pending) return static_cast<const SampledControlView *>(nullptr);
    return rule->emitOpError()
           << "sampled invocation is absent from callable guard inventory";
  };
  auto validateInvocationFrame = [&](Attribute raw) -> LogicalResult {
    auto frame = dyn_cast<DictionaryAttr>(raw);
    if (failed(exact(frame, {"call", "receiver"}, rule,
                     "sampled invocation frame")) ||
        failed(verifyOccurrence(frame.getAs<DictionaryAttr>("call"),
                                [&] { return rule->emitOpError(); })) ||
        failed(verifyOwnerRef(frame.getAs<DictionaryAttr>("receiver"),
                              [&] { return rule->emitOpError(); })))
      return failure();
    return success();
  };
  result.controls.reserve(controls.size());
  for (auto [ordinal, raw] : llvm::enumerate(controls)) {
    auto guard = dyn_cast<DictionaryAttr>(raw);
    if (failed(exact(guard, {"kind", "id", "invocation", "predecessor", "path"},
                     rule, "sampled control")))
      return failure();
    auto kindAttr = guard.getAs<StringAttr>("kind");
    if (!kindAttr || !llvm::is_contained(
                         ArrayRef<StringRef>{"callable_guard", "ordered_guard", "branch_select", "value_available", "resource_available"},
                         kindAttr.getValue()))
      return rule->emitOpError() << "sampled control has an invalid role";
    auto role = kindAttr.getValue() == "callable_guard"
                    ? SampledControlKind::CallableGuard
                    : kindAttr.getValue() == "ordered_guard"
                          ? SampledControlKind::OrderedGuard
                    : kindAttr.getValue() == "branch_select"
                          ? SampledControlKind::BranchSelect
                          : kindAttr.getValue() == "value_available"
                                ? SampledControlKind::ValueAvailable
                                : SampledControlKind::ResourceAvailable;
    auto id = guard.getAs<DictionaryAttr>("id");
    auto invocation = guard.getAs<ArrayAttr>("invocation");
    auto predecessor = index(guard, "predecessor", rule, true);
    auto path = parsePath(guard, ordinal);
    if (failed(predecessor) || failed(path) ||
        failed(verifyCheckID(id, [&] { return rule->emitOpError(); })))
      return failure();
    if (failed(payComparison(id.get("registration"),
                             rule->getAttr("occurrence"), budget, rule)))
      return failure();
    auto obligation = index(id, "obligation", rule);
    if (failed(obligation))
      return failure();
    if (*predecessor != static_cast<int64_t>(ordinal) - 1 ||
        *obligation != static_cast<int64_t>(ordinal) || !invocation ||
        (ordinal == 0 && (invocation.size() != rootInvocationDepth || path->selectionControl ||
                          role == SampledControlKind::BranchSelect ||
                          role == SampledControlKind::OrderedGuard)) ||
        !identical(id.get("registration"), rule->getAttr("occurrence")))
      return rule->emitOpError() << "sampled control has inconsistent ordinal, "
                                    "registration or invocation";
    if (failed(charge(budget, rule, invocation.size(), sizeof(DictionaryAttr))))
      return failure();
    for (auto frameRaw : invocation)
      if (failed(validateInvocationFrame(frameRaw)))
        return failure();
    // Closed CheckIDs already have distinct obligations equal to their row
    // ordinals and the same verified registration. Only role-specific
    // invocation/site uniqueness still needs a pairwise comparison here.
    if (role == SampledControlKind::CallableGuard ||
        role == SampledControlKind::OrderedGuard ||
        role == SampledControlKind::BranchSelect) {
      for (const auto &prior : result.controls) {
        if (failed(budget.debit(1, rule)))
          return failure();
        if (prior.kind != role || prior.invocation.size() != invocation.size())
          continue;
        if (failed(payComparison(prior.invocation, invocation, budget, rule)))
          return failure();
        bool sameInvocation = identical(prior.invocation, invocation);
        if (role == SampledControlKind::CallableGuard && sameInvocation)
          return rule->emitOpError() << "duplicate sampled callable identity";
        if ((role == SampledControlKind::BranchSelect ||
             role == SampledControlKind::OrderedGuard) && sameInvocation) {
          if (failed(payComparison(prior.id.get("check"), id.get("check"), budget,
                                   rule)))
            return failure();
          if (identical(prior.id.get("check"), id.get("check")))
            return rule->emitOpError() << "duplicate sampled selection site";
        }
      }
    }
    const SampledControlView *owner = nullptr;
    if ((ordinal || role == SampledControlKind::ValueAvailable ||
                    role == SampledControlKind::ResourceAvailable) &&
        !(role == SampledControlKind::CallableGuard &&
          invocation.size() == rootInvocationDepth)) {
      auto found = callable(invocation,
          role == SampledControlKind::CallableGuard,
          role == SampledControlKind::ValueAvailable);
      if (failed(found))
        return failure();
      owner = *found;
      if (!owner && invocation.size() != rootInvocationDepth) {
        auto parent = callable(invocation, true);
        if (failed(parent)) return failure();
        owner = *parent;
      }
    }
    if (failed(validatePath(*path, invocation, owner)))
      return failure();
    auto check = dyn_cast<DictionaryAttr>(required[ordinal]);
    if (failed(exact(check, {"id", "kind", "location"}, rule,
                     "control RequiredCheck")))
      return failure();
    if (failed(payComparison(check.get("id"), id, budget, rule)))
      return failure();
    auto kind = check.getAs<StringAttr>("kind");
    auto location = check.getAs<DictionaryAttr>("location");
    if (failed(payAttribute(location, budget, rule)))
      return failure();
    if (!kind || kind.getValue() != "guard_known" ||
        !identical(check.get("id"), id) ||
        failed(verifySourceSpan(location,
                                [&] { return rule->emitOpError(); })))
      return rule->emitOpError() << "sampled control differs from its ordered "
                                    "guard_known obligation";
    uint64_t predicate = checkBase + 2 * ordinal, reached = predicate + 1;
    if (failed(bitOne(yielded->getOperand(predicate), analysis, bindings, rule,
                      budget)) ||
        failed(bitOne(yielded->getOperand(reached), analysis, bindings, rule,
                      budget)))
      return failure();
    result.controls.push_back(
        {role, id, invocation, *predecessor, *path, predicate, reached,
         yielded->getOperand(predicate), yielded->getOperand(reached)});
  }
  uint64_t nextRequirement = 0;
  if (requirements && failed(charge(budget, rule, requirements.size(),
                                     sizeof(SampledValueRequirement)))) return failure();
  for (auto [ordinal, control] : llvm::enumerate(result.controls)) {
    if (control.kind != SampledControlKind::ValueAvailable) continue;
    if (!requirements || nextRequirement == requirements.size())
      return rule->emitOpError() << "value_available control lacks its requirement";
    auto requirement = dyn_cast<DictionaryAttr>(requirements[nextRequirement++]);
    if (failed(exact(requirement,
          {"control", "kind", "operand", "occurrence", "location"}, rule,
          "sampled value requirement"))) return failure();
    auto indexValue = index(requirement, "control", rule);
    auto operand = index(requirement, "operand", rule);
    auto kind = requirement.getAs<StringAttr>("kind");
    auto occurrence = requirement.getAs<DictionaryAttr>("occurrence");
    auto location = requirement.getAs<DictionaryAttr>("location");
    auto operation = control.raw.getDefiningOp<ValueRequireOp>();
    if (failed(indexValue) || failed(operand) || *indexValue != ordinal ||
        !kind || !llvm::is_contained(ArrayRef<StringRef>{"guard", "branch",
            "state_write", "write_path", "call_argument", "return", "assert",
            "log", "formal_write", "formal_path", "formal_candidate", "queue_push", "memory_argument"}, kind.getValue()) ||
        !operation || operation->getParentOp() != rule ||
        operation.getOccurrence() != occurrence ||
        operation.getSourceLocation() != location ||
        control.id.get("check") != occurrence ||
        failed(verifyOccurrence(occurrence, [&] { return rule->emitOpError(); })) ||
        failed(verifySourceSpan(location, [&] { return rule->emitOpError(); })))
      return rule->emitOpError() << "sampled value requirement differs from actual use witness";
    result.requirements.push_back({ordinal, static_cast<uint64_t>(*operand), kind, occurrence, location,
                                  operation});
  }
  if (requirements && nextRequirement != requirements.size())
    return rule->emitOpError() << "unlisted or duplicate sampled value requirement";
  if (!analysis.getPackage()->hasAttr("ac.routed_contract")) {
    // Argument admission is a prefix of the actual invocation. Authenticate
    // its caller, receiver frame and selected path instead of accepting an
    // unrelated value witness elsewhere in the Rule.
    for (size_t i = 0; i < result.requirements.size();) {
      const auto &first = result.requirements[i];
      if (first.kind.getValue() != "call_argument") {
        ++i;
        continue;
      }
      const auto &caller = result.controls[first.control];
      auto samePath = [](SampledPathRef left, SampledPathRef right) {
        return left.selectionControl == right.selectionControl &&
               (!left.selectionControl || left.whenTrue == right.whenTrue);
      };
      size_t control = first.control;
      std::optional<uint64_t> prior;
      for (; i < result.requirements.size(); ++i, ++control) {
        const auto &argument = result.requirements[i];
        if (argument.control != control || argument.kind.getValue() != "call_argument" ||
            argument.occurrence != first.occurrence)
          break;
        if (failed(budget.debit(1, rule)))
          return failure();
        const auto &site = result.controls[control];
        if ((prior && *prior >= argument.operand) || site.invocation != caller.invocation ||
            !samePath(site.executionPath, caller.executionPath))
          return rule->emitOpError("call argument admission differs from ordered actuals");
        prior = argument.operand;
      }
      if (control >= result.controls.size())
        return rule->emitOpError("call argument admission lacks its actual invocation");
      const auto &callee = result.controls[control];
      auto frame = callee.invocation.size() == caller.invocation.size() + 1
                       ? dyn_cast<DictionaryAttr>(callee.invocation.getValue().back())
                       : DictionaryAttr{};
      if (failed(budget.debit(caller.invocation.size() + 1, rule)))
        return failure();
      if (callee.kind != SampledControlKind::CallableGuard || !frame ||
          frame.get("call") != first.occurrence ||
          !llvm::equal(caller.invocation,
                       callee.invocation.getValue().take_front(caller.invocation.size())) ||
          !samePath(callee.executionPath, caller.executionPath))
        return rule->emitOpError("call argument admission lacks its actual invocation");
    }
  }
  uint64_t nextResource = 0;
  if (resources && failed(charge(budget, rule, resources.size(),
                                 sizeof(SampledResourceView)))) return failure();
  for (auto [ordinal, control] : llvm::enumerate(result.controls)) {
    if (control.kind != SampledControlKind::ResourceAvailable) continue;
    if (!resources || nextResource == resources.size())
      return rule->emitOpError() << "resource_available control lacks resource metadata";
    auto resource = dyn_cast<DictionaryAttr>(resources[nextResource++]);
    if (!resource) return rule->emitOpError() << "sampled queue resource requires a dictionary";
    NamedAttrList resourceCore(resource);
    resourceCore.erase("prospective");
    resourceCore.erase("port");
    if (failed(exact(resourceCore.getDictionary(rule.getContext()), {"control", "kind", "owner", "declaration",
                               "occurrence", "location"}, rule,
                     "sampled queue resource"))) return failure();
    auto controlIndex = index(resource, "control", rule);
    auto kind = resource.getAs<StringAttr>("kind");
    auto owner = resource.getAs<DictionaryAttr>("owner");
    auto declaration = resource.getAs<DictionaryAttr>("declaration");
    auto occurrence = resource.getAs<DictionaryAttr>("occurrence");
    auto location = resource.getAs<DictionaryAttr>("location");
    // The control loop established this RequiredCheck's exact record shape.
    // Pay the additional array slot and bounded location lookup here.
    if (failed(budget.debit(5, rule)))
      return failure();
    if (failed(controlIndex) || *controlIndex != ordinal || !kind ||
        (kind.getValue() != "queue_valid" && kind.getValue() != "queue_ready" && kind.getValue() != "memory_live") ||
        failed(verifyOwnerRef(owner, [&] { return rule->emitOpError(); })) ||
        failed(verifyOccurrence(declaration, [&] { return rule->emitOpError(); })) ||
        failed(verifyOccurrence(occurrence, [&] { return rule->emitOpError(); })) ||
        failed(verifySourceSpan(location, [&] { return rule->emitOpError(); })) ||
        control.id.get("check") != occurrence ||
        cast<DictionaryAttr>(required[ordinal]).get("location") != location)
      return rule->emitOpError() << "queue resource differs from its control obligation";
    SampledResourceView parsed{ordinal, kind, owner, declaration, occurrence, location, std::nullopt};
    if (kind.getValue() == "memory_live") {
      auto port = index(resource, "port", rule);
      if (failed(port)) return failure();
      parsed.memoryPort = *port;
    } else if (resource.get("port"))
      return rule->emitOpError() << "Queue resource cannot carry a Memory port";
    auto prospective = resource.getAs<DictionaryAttr>("prospective");
    if (kind.getValue() != "queue_ready") {
      if (resource.get("prospective"))
        return rule->emitOpError() << "queue_valid cannot carry prospective capacity";
    } else {
      if (!prospective || (prospective.size() != 1 && prospective.size() != 4))
        return rule->emitOpError() << "queue_ready requires closed prospective metadata";
      bool downstream = prospective.size() == 4;
      if (failed(downstream ? exact(prospective, {"capacity", "valid", "external_pop", "prior_pops"}, rule, "prospective queue readiness")
                            : exact(prospective, {"capacity"}, rule, "prospective queue readiness"))) return failure();
      auto capture = [&](StringRef key) -> FailureOr<uint64_t> {
        auto ordinal = index(prospective, key, rule);
        if (failed(ordinal) || uint64_t(*ordinal) >= rule.getNumOperands() ||
            failed(bitOne(rule.getOperand(*ordinal), analysis, bindings, rule, budget)))
          return rule->emitOpError() << "prospective queue capture requires a Bits1 Rule operand";
        return uint64_t(*ordinal);
      };
      auto capacity = capture("capacity");
      if (failed(capacity)) return failure();
      SampledQueueProspectiveView view;
      view.capacityCapture = *capacity;
      if (downstream) {
        auto valid = capture("valid"), external = capture("external_pop");
        auto prior = prospective.getAs<ArrayAttr>("prior_pops");
        if (failed(valid) || failed(external) || !prior) return failure();
        view.validCapture = *valid; view.externalPopCapture = *external;
        if (failed(charge(budget, rule, prior.size(), sizeof(uint64_t)))) return failure();
        for (Attribute item : prior) {
          auto value = dyn_cast<IntegerAttr>(item);
          if (!value || !value.getType().isSignlessInteger(64) || value.getInt() < 0 ||
              (!view.priorPops.empty() && uint64_t(value.getInt()) <= view.priorPops.back()))
            return rule->emitOpError() << "prospective prior_pops requires increasing nonnegative i64 ordinals";
          view.priorPops.push_back(value.getInt());
        }
      }
      parsed.prospective = std::move(view);
    }
    result.resources.push_back(std::move(parsed));
  }
  if (resources && nextResource != resources.size())
    return rule->emitOpError() << "unlisted or duplicate sampled queue resource";
  auto effectPath = [&](ArrayAttr invocation,
                        SampledPathRef path) -> LogicalResult {
    auto owner = callable(invocation, false);
    if (failed(owner))
      return failure();
    return validatePath(path, invocation, *owner);
  };
  if (failed(charge(budget, rule, bodyChecks.size(),
                    sizeof(SampledBodyCheckView))) ||
      failed(charge(budget, rule, observations.size(),
                    sizeof(SampledObservationView))))
    return failure();
  result.bodyChecks.reserve(bodyChecks.size());
  result.observations.reserve(observations.size());
  for (auto [ordinal, raw] : llvm::enumerate(bodyChecks)) {
    auto body = dyn_cast<DictionaryAttr>(raw);
    if (failed(exact(body, {"id", "invocation", "path"}, rule,
                     "sampled body check")))
      return failure();
    auto id = body.getAs<DictionaryAttr>("id");
    auto invocation = body.getAs<ArrayAttr>("invocation");
    auto executionPath = parsePath(body, result.controls.size());
    if (failed(executionPath) ||
        failed(verifyCheckID(id, [&] { return rule->emitOpError(); })) ||
        !invocation || failed(payAttribute(invocation, budget, rule)))
      return failure();
    for (Attribute frame : invocation)
      if (failed(budget.debit(1, rule)) ||
          failed(validateInvocationFrame(frame)))
        return failure();
    if (failed(effectPath(invocation, *executionPath)))
      return failure();
    if (failed(payComparison(id.get("registration"),
                             rule->getAttr("occurrence"), budget, rule)))
      return failure();
    uint64_t obligation = controls.size() + ordinal;
    auto actual = index(id, "obligation", rule);
    auto record = dyn_cast<DictionaryAttr>(required[obligation]);
    if (failed(actual) || *actual != static_cast<int64_t>(obligation) ||
        !identical(id.get("registration"), rule->getAttr("occurrence")) ||
        failed(exact(record, {"id", "kind", "location"}, rule,
                     "assert RequiredCheck")))
      return rule->emitOpError()
             << "sampled body assertion has inconsistent identity/obligation";
    if (failed(payComparison(record.get("id"), id, budget, rule)))
      return failure();
    auto kind = record.getAs<StringAttr>("kind");
    auto location = record.getAs<DictionaryAttr>("location");
    if (failed(payAttribute(location, budget, rule)))
      return failure();
    if (!kind || kind.getValue() != "assert" ||
        !identical(record.get("id"), id) ||
        failed(verifySourceSpan(location,
                                [&] { return rule->emitOpError(); })))
      return rule->emitOpError()
             << "sampled body assertion differs from its ordered obligation";
    uint64_t condition = checkBase + 2 * obligation, path = condition + 1;
    if (failed(bitOne(yielded->getOperand(condition), analysis, bindings, rule,
                      budget)) ||
        failed(bitOne(yielded->getOperand(path), analysis, bindings, rule,
                      budget)))
      return failure();
    result.bodyChecks.push_back({*executionPath, id, invocation, condition,
                                 path, yielded->getOperand(condition),
                                 yielded->getOperand(path)});
  }
  uint64_t path = *fire + 1;
  for (auto [ordinal, raw] : llvm::enumerate(observations)) {
    auto row = cast<DictionaryAttr>(raw);
    auto id = row.getAs<DictionaryAttr>("id");
    auto count = index(row, "value_count", rule);
    if (failed(count) ||
        failed(verifyObservationID(id, [&] { return rule->emitOpError(); })))
      return failure();
    auto invocation = id.getAs<ArrayAttr>("invocation");
    if (failed(payAttribute(invocation, budget, rule)))
      return failure();
    auto executionPath = parsePath(row, result.controls.size());
    if (failed(executionPath))
      return failure();
    if (failed(payComparison(id.get("registration"),
                             rule->getAttr("occurrence"), budget, rule)))
      return failure();
    auto actual = index(id, "ordinal", rule);
    if (failed(actual) || *actual != static_cast<int64_t>(ordinal) ||
        !identical(id.get("registration"), rule->getAttr("occurrence")) ||
        failed(effectPath(invocation, *executionPath)))
      return rule->emitOpError() << "sampled observation has inconsistent "
                                    "ordinal/registration/invocation";
    if (failed(bitOne(yielded->getOperand(path), analysis, bindings, rule,
                      budget)) ||
        failed(charge(budget, rule, *count, sizeof(Value))))
      return failure();
    SampledObservationView observation{*executionPath,
                                       id,
                                       path,
                                       path + 1,
                                       static_cast<uint64_t>(*count),
                                       yielded->getOperand(path),
                                       {}};
    observation.values.reserve(*count);
    for (uint64_t k = 0; k < static_cast<uint64_t>(*count); ++k) {
      Value value = yielded->getOperand(path + 1 + k);
      auto type = analysis.resolveType(value.getType(), bindings, rule);
      if (failed(budget.debit(1, rule)) || failed(type))
        return failure();
      if (!isa<BitsType, EnumType>(*type))
        return rule->emitOpError()
               << "sampled observation requires existing scalar payloads";
      bool concrete = false;
      if (failed(verifySourceTemplateType(analysis, value.getType(), bindings, rule,
                                        &concrete))) return failure();
      if (concrete) {
        auto width = analysis.getPackedWidth(*type, bindings, rule);
        if (failed(width) || failed(budget.debit(
                SourceCheckBudget::multiply(6, *width / 64 + (*width % 64 != 0)), rule)))
          return failure();
      }
      observation.values.push_back(value);
    }
    result.observations.push_back(std::move(observation));
    path += 1 + *count;
  }
  uint64_t queueResult = legacyTotal;
  if (queueProposals && failed(charge(budget, rule, queueProposals.size(),
                                      sizeof(SampledQueueProposalView)))) return failure();
  if (queueProposals) for (Attribute raw : queueProposals) {
    auto row = dyn_cast<DictionaryAttr>(raw);
    NamedAttrList core(row);
    core.erase("resource_control");
    core.erase("data"); core.erase("excluded_controls");
    if (failed(exact(core.getDictionary(rule.getContext()),
                     {"queue", "kind", "occurrence", "location", "raw_path", "path"},
                     rule, "sampled queue proposal"))) return failure();
    auto queue = row.getAs<DictionaryAttr>("queue");
    if (failed(exact(queue, {"owner", "declaration"}, rule, "queue identity")) ||
        failed(verifyOwnerRef(queue.getAs<DictionaryAttr>("owner"),
                              [&] { return rule->emitOpError(); })) ||
        failed(verifyOccurrence(queue.getAs<DictionaryAttr>("declaration"),
                                [&] { return rule->emitOpError(); }))) return failure();
    auto kind = row.getAs<StringAttr>("kind");
    auto occurrence = row.getAs<DictionaryAttr>("occurrence");
    auto location = row.getAs<DictionaryAttr>("location");
    auto rawPath = index(row, "raw_path", rule), path = index(row, "path", rule);
    bool push = kind && kind.getValue() == "push";
    if (!kind || (!push && kind.getValue() != "pop") ||
        failed(rawPath) || failed(path) || uint64_t(*rawPath) != queueResult ||
        uint64_t(*path) != queueResult + 1 ||
        uint64_t(*rawPath) >= yielded->getNumOperands() ||
        uint64_t(*path) >= yielded->getNumOperands() ||
        failed(verifyOccurrence(occurrence, [&] { return rule->emitOpError(); })) ||
        failed(verifySourceSpan(location, [&] { return rule->emitOpError(); })) ||
        failed(bitOne(yielded->getOperand(*rawPath), analysis, bindings, rule, budget)) ||
        failed(bitOne(yielded->getOperand(*path), analysis, bindings, rule, budget)))
      return rule->emitOpError() << "queue proposal requires its exact raw-path/enable suffix";
    SampledQueueProposalView proposal;
    proposal.queue = queue; proposal.kind = kind;
    proposal.occurrence = occurrence; proposal.location = location;
    proposal.rawPathResult = *rawPath; proposal.pathResult = *path;
    proposal.rawPath = yielded->getOperand(*rawPath);
    proposal.path = yielded->getOperand(*path);
    if (!row.get("resource_control"))
      return rule->emitOpError() << "queue proposal requires its resource control";
    {
      auto control = index(row, "resource_control", rule);
      if (failed(control) || uint64_t(*control) >= result.controls.size() ||
          result.controls[*control].kind != SampledControlKind::ResourceAvailable)
        return rule->emitOpError() << "queue proposal resource control must name a resource";
      auto found = llvm::find_if(result.resources, [&](const auto &entry) {
        return entry.control == uint64_t(*control);
      });
      if (found == result.resources.end() || found->owner != queue.get("owner") ||
          found->declaration != queue.get("declaration") ||
          found->occurrence != occurrence || found->location != location ||
          found->kind.getValue() != (push ? "queue_ready" : "queue_valid"))
        return rule->emitOpError() << "queue proposal resource identity must agree";
      proposal.resourceControl = *control;
    }
    if (push) {
      auto data = index(row, "data", rule);
      if (failed(data) || uint64_t(*data) != queueResult + 2 ||
          uint64_t(*data) >= yielded->getNumOperands())
        return rule->emitOpError() << "queue push data must occupy its exact suffix slot";
      proposal.dataResult = *data;
      proposal.data = yielded->getOperand(*data);
    } else if (row.get("data"))
      return rule->emitOpError() << "queue pop cannot publish push data";
    if (Attribute rawExcluded = row.get("excluded_controls")) {
      auto excluded = dyn_cast<ArrayAttr>(rawExcluded);
      if (!excluded || excluded.empty())
        return rule->emitOpError() << "excluded_controls requires a nonempty sorted control array";
      if (failed(charge(budget, rule, excluded.size(), sizeof(uint64_t)))) return failure();
      std::optional<uint64_t> previous;
      for (Attribute rawControl : excluded) {
        auto attr = dyn_cast<IntegerAttr>(rawControl);
        if (!attr || !attr.getType().isSignlessInteger(64) || attr.getInt() < 0 ||
            uint64_t(attr.getInt()) >= result.controls.size() ||
            (previous && uint64_t(attr.getInt()) <= *previous))
          return rule->emitOpError() << "excluded_controls must name sorted unique local controls";
        previous = attr.getInt(); proposal.excludedControls.push_back(*previous);
      }
    }
    result.queueProposals.push_back(std::move(proposal));
    queueResult += push ? 3 : 2;
  }
#include "HardwareMemoryProposalParsing.inc"
#include "HardwareWriteDomainParsing.inc"
  return result;
}

bool ClosedIdentityIndex::Less::operator()(DictionaryAttr lhs,
                                            DictionaryAttr rhs) const {
  return compareClosedSourceStructure(lhs, rhs) < 0;
}

FailureOr<ClosedIdentityIndex::Map::const_iterator>
ClosedIdentityIndex::lookup(DictionaryAttr key, SourceCheckBudget &budget,
                            Operation *site, uint64_t &work) const {
  using Budget = SourceCheckBudget;
  if (failed(payAttribute(key, budget, site, &work)) ||
      failed(budget.debit(
          Budget::multiply(Budget::orderedLookupCost(entries.size()),
                           Budget::add(work, maxWork)),
          site)))
    return failure();
  return entries.lower_bound(key);
}

FailureOr<std::optional<size_t>>
ClosedIdentityIndex::find(DictionaryAttr key, SourceCheckBudget &budget,
                          Operation *site) const {
  uint64_t work = 0;
  auto pos = lookup(key, budget, site, work);
  if (failed(pos))
    return failure();
  if (*pos == entries.end() || !identical((*pos)->first, key))
    return std::optional<size_t>();
  return std::optional((*pos)->second);
}

FailureOr<bool> ClosedIdentityIndex::insert(DictionaryAttr key, size_t ordinal,
                                            SourceCheckBudget &budget,
                                            Operation *site) {
  using Budget = SourceCheckBudget;
  uint64_t work = 0;
  auto pos = lookup(key, budget, site, work);
  if (failed(pos))
    return failure();
  if (*pos != entries.end() && identical((*pos)->first, key))
    return false;
  // lower_bound locates the insertion successor. Prepay adjacent key
  // comparisons as well as rebalancing and the new node.
  if (failed(budget.debit(
          Budget::add(
              Budget::orderedInsertCost(entries.size(), sizeof(Map::value_type)),
              Budget::multiply(3, Budget::add(work, maxWork))),
          site)))
    return failure();
  entries.emplace_hint(*pos, key, ordinal);
  maxWork = std::max(maxWork, work);
  return true;
}

FailureOr<TransactionWiringView>
parseTransactionWiring(ModuleOp module, const HardwareAnalysis &analysis,
                       const HardwareBindings &bindings,
                       SourceCheckBudget &budget) {
  if (bindings.owner != module)
    return module->emitOpError()
           << "transaction wiring bindings have the wrong owner";
  if (failed(charge(budget, module, 1, sizeof(TransactionWiringView))))
    return failure();
  auto row = module->getAttrOfType<DictionaryAttr>("ac.transaction_wiring");
  if (!module.getBody().hasOneBlock() ||
      failed(exact(row, {"states", "incoming", "writers"}, module,
                   "ac.transaction_wiring")))
    return failure();
  if (failed(payAttribute(row, budget, module)))
    return failure();
  auto states = row.getAs<ArrayAttr>("states");
  auto incoming = row.getAs<ArrayAttr>("incoming");
  auto writers = row.getAs<ArrayAttr>("writers");
  if (!states || !incoming || !writers)
    return module->emitOpError()
           << "transaction wiring requires array inventories";
  auto ports = getModulePortLayout(module);
  if (failed(ports))
    return failure();
  uint64_t validityInputs = llvm::count_if(ports->inputValidity,
                                          [](int64_t i) { return i >= 0; });
  ArrayAttr returnInputs;
  if (Attribute raw = module->getAttr("ac.transaction_returns")) {
    auto returns = dyn_cast<DictionaryAttr>(raw);
    returnInputs = returns ? returns.getAs<ArrayAttr>("incoming") : ArrayAttr();
    if (!returnInputs)
      return module->emitOpError() << "transaction returns require incoming routes";
  }
  uint64_t returnCount = returnInputs ? returnInputs.size() : 0;
  uint64_t pairEnd = SourceCheckBudget::add(ports->sourceInputCount,
      SourceCheckBudget::multiply(2, SourceCheckBudget::add(incoming.size(), returnCount)));
  llvm::DenseSet<uint64_t> returnData;
  if (failed(charge(budget, module, returnCount, sizeof(uint64_t) + 64)))
    return failure();
  if (returnInputs) for (Attribute raw : returnInputs) {
    auto route = dyn_cast<DictionaryAttr>(raw);
    if (!route) return module->emitOpError() << "invalid transaction return route";
    auto data = index(route, "data", module);
    auto enable = index(route, "enable", module);
    if (failed(data) || failed(enable)) return failure();
    uint64_t d = *data, e = *enable;
    if (d < ports->sourceInputCount || e != SourceCheckBudget::add(d, 1) ||
        e >= pairEnd || (d - ports->sourceInputCount) % 2 ||
        !returnData.insert(d).second)
      return module->emitOpError() << "transaction return D/E overlaps or escapes the shared input suffix";
  }
  uint64_t queueInputs = 0;
  if (Attribute raw = module->getAttr("ac.queue_wiring")) {
    auto queues = dyn_cast<DictionaryAttr>(raw);
    auto routes = queues ? queues.getAs<ArrayAttr>("incoming") : ArrayAttr();
    if (!routes) return module->emitOpError() << "queue wiring requires incoming routes";
    for (Attribute item : routes) {
      auto route = dyn_cast<DictionaryAttr>(item);
      auto kind = route ? route.getAs<StringAttr>("kind") : StringAttr();
      if (!kind || (kind.getValue() != "push" && kind.getValue() != "pop"))
        return module->emitOpError() << "queue incoming route requires push or pop kind";
      queueInputs = SourceCheckBudget::add(queueInputs, kind.getValue() == "push" ? 2 : 1);
    }
  }
  auto memoryInputs = getMemoryIncomingPortCount(module, analysis, bindings, budget);
  if (failed(memoryInputs)) return failure();
  if (SourceCheckBudget::add(pairEnd,
                             SourceCheckBudget::add(SourceCheckBudget::add(validityInputs, queueInputs), *memoryInputs)) !=
      module.getFunctionType().getNumInputs())
    return module->emitOpError()
           << "transaction, return, Queue, Memory and availability routes must exactly cover appended inputs";
  if (failed(charge(budget, module, states.size(),
                    sizeof(Operation *))) ||
      failed(charge(budget, module, incoming.size(),
                    sizeof(TransactionIncomingView))) ||
      failed(charge(budget, module, writers.size(),
                    sizeof(TransactionWriterView))))
    return failure();
  TransactionWiringView result;
  result.definition = module;
  result.ports = *ports;
  if (states.size() > result.states.max_size() ||
      incoming.size() > result.incoming.max_size() ||
      writers.size() > result.writers.max_size())
    return budget.debit(std::numeric_limits<uint64_t>::max(), module);
  result.states.reserve(states.size());
  result.incoming.reserve(incoming.size());
  result.writers.reserve(writers.size());
  for (auto raw : states) {
    auto declaration = dyn_cast<DictionaryAttr>(raw);
    if (failed(verifyOccurrence(declaration,
                                [&] { return module->emitOpError(); })))
      return failure();
    auto inserted = result.stateDeclarations.insert(
        declaration, result.states.size(), budget, module);
    if (failed(inserted))
      return failure();
    if (!*inserted)
      return module->emitOpError() << "duplicate transaction state inventory";
    result.states.push_back(nullptr);
  }
  auto &body = module.getBody().front();
  Operation *missingLogicalState = nullptr;
  for (Operation &op : body) {
    if (failed(budget.debit(1, &op)))
      return failure();
    bool logical = isa<acir::LogicalStateOpInterface>(op);
    if (states.empty()) {
      if (logical)
        return op.emitOpError()
               << "logical state is missing its transaction inventory";
      continue;
    }
    if (!logical && !isa<InstanceOp, CollectionOp>(op))
      continue;
    auto occurrence = op.getAttrOfType<DictionaryAttr>("occurrence");
    if (failed(payAttribute(occurrence, budget, &op)) ||
        failed(verifyOccurrence(occurrence, [&] { return op.emitOpError(); })))
      return failure();
    auto match = result.stateDeclarations.find(occurrence, budget, &op);
    if (failed(match))
      return failure();
    if (!*match) {
      if (logical && !missingLogicalState)
        missingLogicalState = &op;
      continue;
    }
    auto &storage = result.states[**match];
    if (storage)
      return module->emitOpError()
             << "state declaration resolves to multiple logical or physical allocations";
    storage = &op;
  }
  for (Operation *storage : result.states) {
    if (!storage)
      return module->emitOpError()
             << "transaction inventory has no matching direct state allocation";
    if (failed(verifyStateAllocation(storage, analysis)))
      return failure();
    Type payload = storage->getResult(0).getType();
    if (failed(analysis.resolveType(payload, bindings, module)) ||
        failed(verifySourceTemplateType(analysis, payload, bindings, module)))
      return failure();
  }
  if (missingLogicalState)
    return missingLogicalState->emitOpError()
           << "logical state is missing its transaction inventory";
  uint64_t nextPair = ports->sourceInputCount;
  for (auto raw : incoming) {
    auto entry = dyn_cast<DictionaryAttr>(raw);
    if (failed(exact(entry, {"state", "data", "enable"}, module,
                     "transaction incoming")))
      return failure();
    auto state = entry.getAs<DictionaryAttr>("state");
    auto data = index(entry, "data", module);
    auto enable = index(entry, "enable", module);
    if (failed(data) || failed(enable) || failed(wholeStateID(state, module)))
      return failure();
    while (returnData.contains(nextPair)) {
      if (failed(budget.debit(1, module))) return failure();
      nextPair = SourceCheckBudget::add(nextPair, 2);
    }
    uint64_t expected = nextPair;
    nextPair = SourceCheckBudget::add(nextPair, 2);
    if (expected == std::numeric_limits<uint64_t>::max() ||
        static_cast<uint64_t>(*data) != expected ||
        static_cast<uint64_t>(*enable) != SourceCheckBudget::add(expected, 1) ||
        static_cast<uint64_t>(*enable) >= body.getNumArguments())
      return module->emitOpError()
             << "transaction incoming D/E must occupy its exact appended pair";
    for (const auto &prior : result.incoming) {
      if (failed(payComparison(prior.stateID, state, budget, module)))
        return failure();
      if (identical(prior.stateID, state))
        return module->emitOpError() << "duplicate transaction incoming owner";
    }
    if (failed(bitOne(body.getArgument(*enable), analysis, bindings, module,
                      budget)))
      return failure();
    result.incoming.push_back(
        {state, static_cast<uint64_t>(*data), static_cast<uint64_t>(*enable),
         body.getArgument(*data), body.getArgument(*enable)});
  }
  while (returnData.contains(nextPair)) {
    if (failed(budget.debit(1, module))) return failure();
    nextPair = SourceCheckBudget::add(nextPair, 2);
  }
  if (nextPair != pairEnd)
    return module->emitOpError() << "state and return routes must partition the shared input suffix";
  for (auto raw : writers) {
    auto entry = dyn_cast<DictionaryAttr>(raw);
    if (failed(exact(entry, {"registration", "ordinary_results", "candidates"},
                     module, "transaction writer")))
      return failure();
    auto registration = entry.getAs<DictionaryAttr>("registration");
    auto ordinary = index(entry, "ordinary_results", module);
    auto candidates = entry.getAs<ArrayAttr>("candidates");
    if (failed(ordinary) || !candidates ||
        failed(verifyOccurrence(registration,
                                [&] { return module->emitOpError(); })))
      return failure();
    RuleOp rule;
    for (auto possible : body.getOps<RuleOp>()) {
      if (failed(budget.debit(1, possible)))
        return failure();
      auto actual = possible->getAttrOfType<DictionaryAttr>("occurrence");
      if (failed(payAttribute(actual, budget, possible)) ||
          failed(verifyOccurrence(actual,
                                  [&] { return possible->emitOpError(); })) ||
          failed(payComparison(actual, registration, budget, possible)))
        return failure();
      if (!identical(possible->getAttrOfType<DictionaryAttr>("occurrence"),
                     registration))
        continue;
      if (rule)
        return module->emitOpError()
               << "transaction registration resolves to multiple Rules";
      rule = possible;
    }
    if (!rule || !rule->hasAttr("ac.sampled_admission"))
      return module->emitOpError()
             << "transaction writer must resolve to a sampled Rule";
    for (const auto &prior : result.writers) {
      if (failed(budget.debit(1, module)))
        return failure();
      if (prior.rule == rule)
        return module->emitOpError()
               << "duplicate transaction writer registration";
    }
    auto sampled = parseSampledAdmission(rule, analysis, bindings, budget);
    if (failed(sampled))
      return failure();
    if (SourceCheckBudget::add(
            *ordinary, SourceCheckBudget::multiply(2, candidates.size())) !=
        sampled->fireResult)
      return rule->emitOpError() << "transaction candidate slots must precede "
                                    "fire in exact result layout";
    if (failed(charge(budget, rule, candidates.size(),
                      sizeof(TransactionCandidateView))))
      return failure();
    TransactionWriterView writer;
    writer.registration = registration;
    writer.rule = rule;
    writer.ordinaryResults = *ordinary;
    if (candidates.size() > writer.candidates.max_size())
      return budget.debit(std::numeric_limits<uint64_t>::max(), rule);
    writer.candidates.reserve(candidates.size());
    ClosedIdentityIndex candidateOwners;
    for (auto [ordinal, candidateRaw] : llvm::enumerate(candidates)) {
      auto candidate = dyn_cast<DictionaryAttr>(candidateRaw);
      if (failed(exact(candidate, {"state", "data", "enable"}, rule,
                       "transaction candidate")))
        return failure();
      auto state = candidate.getAs<DictionaryAttr>("state");
      auto data = index(candidate, "data", rule);
      auto enable = index(candidate, "enable", rule);
      if (failed(data) || failed(enable) || failed(wholeStateID(state, rule)))
        return failure();
      uint64_t expected = SourceCheckBudget::add(
          *ordinary, SourceCheckBudget::multiply(2, ordinal));
      if (expected == std::numeric_limits<uint64_t>::max() ||
          static_cast<uint64_t>(*data) != expected ||
          static_cast<uint64_t>(*enable) !=
              SourceCheckBudget::add(expected, 1) ||
          static_cast<uint64_t>(*enable) >= sampled->fireResult)
        return rule->emitOpError()
               << "candidate D/E must cover its exact continuous pair";
      auto added = candidateOwners.insert(state, ordinal, budget, rule);
      if (failed(added))
        return failure();
      if (!*added)
        return rule->emitOpError()
               << "duplicate candidate owner within transaction";
      if (failed(bitOne(rule->getResult(*enable), analysis, bindings, rule,
                        budget)))
        return failure();
      writer.candidates.push_back({state, static_cast<uint64_t>(*data),
                                   static_cast<uint64_t>(*enable),
                                   cast<OpResult>(rule->getResult(*data)),
                                   cast<OpResult>(rule->getResult(*enable))});
    }
    result.writers.push_back(std::move(writer));
  }
  for (auto rule : body.getOps<RuleOp>())
    if (rule->hasAttr("ac.sampled_admission") &&
        !llvm::any_of(result.writers,
                      [&](const auto &writer) { return writer.rule == rule; }))
      return rule->emitOpError()
             << "sampled Rule is missing its transaction writer row";
  return result;
}

namespace {
struct TransactionStateOwner {
  ModuleOp definition;
  HardwareBindings bindings;
  SmallVector<InstanceOp> path;
};

FailureOr<TransactionStateOwner>
resolveTransactionStateOwner(ModuleOp relativeTo, DictionaryAttr stateID,
                             const HardwareAnalysis &analysis,
                             const HardwareBindings &bindings,
                             SourceCheckBudget &budget) {
  if (!relativeTo)
    return analysis.getPackage().emitOpError()
           << "StateID requires a relative module owner";
  if (!relativeTo.getBody().hasOneBlock())
    return relativeTo->emitOpError()
           << "StateID relative owner requires one graph block";
  if (bindings.owner != relativeTo)
    return relativeTo->emitOpError()
           << "StateID bindings have the wrong relative owner";
  if (failed(payAttribute(stateID, budget, relativeTo)) ||
      failed(wholeStateID(stateID, relativeTo)) ||
      failed(charge(budget, relativeTo, 1, sizeof(TransactionStateOwner))) ||
      failed(budget.debit(SourceCheckBudget::bindings(bindings), relativeTo)))
    return failure();
  TransactionStateOwner result{relativeTo, bindings, {}};
  auto path =
      stateID.getAs<DictionaryAttr>("owner").getAs<ArrayAttr>("instance_path");
  for (auto raw : path) {
    auto occurrence = cast<DictionaryAttr>(raw);
    InstanceOp allocation;
    for (auto instance : result.definition.getBody().front().getOps<InstanceOp>()) {
      if (failed(budget.debit(1, instance)))
        return failure();
      auto actual = instance->getAttrOfType<DictionaryAttr>("occurrence");
      if (failed(payAttribute(actual, budget, instance)) ||
          failed(verifyOccurrence(actual,
                                  [&] { return instance->emitOpError(); })) ||
          failed(payComparison(actual, occurrence, budget, instance)))
        return failure();
      if (!identical(actual, occurrence))
        continue;
      if (allocation)
        return result.definition->emitOpError()
               << "StateID owner occurrence resolves ambiguously";
      allocation = instance;
    }
    auto child =
        allocation
            ? dyn_cast_or_null<ModuleOp>(analysis.resolveCallee(allocation))
            : ModuleOp();
    if (!child || !child.getBody().hasOneBlock())
      return result.definition->emitOpError()
             << "StateID owner path must resolve actual ordinary instances";
    if (failed(charge(budget, allocation, 1, sizeof(InstanceOp))) ||
        failed(budget.debit(SourceCheckBudget::bindings(result.bindings),
                            allocation)))
      return failure();
    auto bound = analysis.bindInstance(allocation, result.bindings);
    if (failed(bound))
      return failure();
    result.path.push_back(allocation);
    result.bindings = std::move(*bound);
    result.definition = child;
  }
  return result;
}
} // namespace

FailureOr<StateEndpoint>
resolveTransactionState(ModuleOp relativeTo, DictionaryAttr stateID,
                        const HardwareAnalysis &analysis,
                        const HardwareBindings &bindings,
                        SourceCheckBudget &budget) {
  auto resolved =
      resolveTransactionStateOwner(relativeTo, stateID, analysis, bindings, budget);
  if (failed(resolved))
    return failure();
  ModuleOp owner = resolved->definition;
  auto declaration = stateID.getAs<DictionaryAttr>("declaration");
  auto inventory =
      owner->getAttrOfType<DictionaryAttr>("ac.transaction_wiring");
  auto states = inventory ? inventory.getAs<ArrayAttr>("states") : ArrayAttr();
  uint64_t matching = 0;
  if (states)
    for (Attribute raw : states) {
      if (failed(payAttribute(raw, budget, owner)) ||
          failed(verifyOccurrence(dyn_cast<DictionaryAttr>(raw),
                                  [&] { return owner->emitOpError(); })) ||
          failed(payComparison(raw, declaration, budget, owner)))
        return failure();
      matching += identical(raw, declaration);
    }
  if (!states || matching != 1)
    return owner->emitOpError()
           << "StateID terminal owner is missing its matching inventory";
  auto storage = directState(owner, declaration, analysis, budget);
  if (failed(storage) ||
      failed(charge(budget, owner, 1, sizeof(StateEndpoint))) ||
      failed(budget.debit(SourceCheckBudget::bindings(bindings), owner)))
    return failure();
  StateEndpoint result;
  result.ownerScope = {relativeTo, bindings, std::move(resolved->path)};
  if (failed(bindStateEndpoint(result, *storage, owner, resolved->bindings,
                               analysis, budget)))
    return failure();
  return result;
}

FailureOr<HardwareIdentityEndpoint>
makeIdentityEndpoint(Value value, const HardwareIdentityScope &scope,
                     const HardwareAnalysis &analysis,
                     SourceCheckBudget &budget) {
  Operation *site =
      value ? valueSite(value) : analysis.getPackage().getOperation();
  if (!value ||
      failed(charge(budget, site, 1, sizeof(HardwareIdentityEndpoint))))
    return failure();
  auto bound = scopeBindings(scope, analysis, budget, site);
  if (failed(bound))
    return failure();
  if (valueModule(value) != scopeOwner(scope, analysis))
    return site->emitOpError()
           << "identity SSA value does not belong to its actual owner scope";
  if (failed(budget.debit(1, site)))
    return failure();
  auto type = analysis.resolveType(value.getType(), *bound, site);
  auto copied = copyScope(scope, budget, site);
  if (failed(type) || failed(copied))
    return failure();
  return HardwareIdentityEndpoint{value, std::move(*copied), *type};
}

namespace {
using IdentityStopIndex = HardwareIdentityStopIndex;
uint64_t orderedLookupCost(uint64_t count);
}

static FailureOr<HardwareIdentityEndpoint>
normalizeCurrentIdentityEndpoint(HardwareIdentityEndpoint current,
                                 const HardwareIdentityStopPolicy &stops,
                                 const HardwareAnalysis &analysis,
                                 SourceCheckBudget &budget,
                                 const HardwareIdentityStopIndex *stopIndex) {
  SmallVector<HardwareIdentityEndpoint> seen;
  for (;;) {
    Operation *site = valueSite(current.value);
    auto matchesStop = [&](const HardwareIdentityEndpoint &stop)
        -> FailureOr<bool> {
      if (stop.value != current.value)
        return false;
      if (failed(payScope(stop.scope, budget, site)) ||
          failed(payScope(current.scope, budget, site)))
        return failure();
      return sameEndpoint(stop, current);
    };
    if (stopIndex) {
      if (failed(budget.debit(orderedLookupCost(stopIndex->size()), site)))
        return failure();
      const void *key = current.value.getAsOpaquePointer();
      for (auto position = stopIndex->lower_bound(key);
           position != stopIndex->end() && position->first == key; ++position) {
        if (failed(budget.debit(1, site)))
          return failure();
        auto matches = matchesStop(stops.boundaries[position->second]);
        if (failed(matches)) return failure();
        if (*matches) return current;
      }
    } else {
      if (failed(budget.debit(SourceCheckBudget::add(1, stops.boundaries.size()),
                              site)))
        return failure();
      for (const auto &stop : stops.boundaries) {
        auto matches = matchesStop(stop);
        if (failed(matches)) return failure();
        if (*matches) return current;
      }
    }
    for (const auto &prior : seen) {
      if (failed(budget.debit(1, site)))
        return failure();
      if (prior.value != current.value)
        continue;
      if (failed(payScope(prior.scope, budget, site)) ||
          failed(payScope(current.scope, budget, site)))
        return failure();
      if (sameEndpoint(prior, current))
        return site->emitOpError() << "cyclic sampled hardware identity route";
    }
    if (failed(charge(budget, site, 1, sizeof(HardwareIdentityEndpoint))) ||
        failed(payScope(current.scope, budget, site)))
      return failure();
    seen.push_back(current);
    auto bound = scopeBindings(current.scope, analysis, budget, site);
    if (failed(bound))
      return failure();
    Value next;
    auto nextScope = copyScope(current.scope, budget, site);
    if (failed(nextScope))
      return failure();
    if (auto extract = current.value.getDefiningOp<BitsExtractOp>()) {
      if (failed(analysis.verifyResolvedOperation(extract, *bound)))
        return failure();
      auto low = analysis.evaluateStatic(extract.getLow(), *bound, extract);
      auto input = analysis.getPackedWidth(extract.getInput().getType(), *bound,
                                           extract);
      auto output =
          analysis.getPackedWidth(current.resolvedType, *bound, extract);
      if (failed(low) || failed(input) || failed(output))
        return failure();
      auto integer = dyn_cast<MathIntAttr>(*low);
      if (integer && llvm::APSInt(integer.getCanonicalValue()).isZero() &&
          *input == *output)
        next = extract.getInput();
    } else if (auto argument = dyn_cast<BlockArgument>(current.value)) {
      if (auto rule = dyn_cast<RuleOp>(argument.getOwner()->getParentOp())) {
        if (argument.getArgNumber() >= rule->getNumOperands())
          return rule->emitOpError()
                 << "identity Rule capture ordinal is out of bounds";
        next = rule->getOperand(argument.getArgNumber());
      } else if (stops.traversal ==
                     HardwareIdentityTraversal::OrdinaryInstances &&
                 isa<ModuleOp>(argument.getOwner()->getParentOp()) &&
                 !nextScope->path.empty()) {
        auto instance = nextScope->path.back();
        if (argument.getArgNumber() >= instance->getNumOperands())
          return instance->emitOpError()
                 << "identity actual input ordinal is out of bounds";
        next = instance->getOperand(argument.getArgNumber());
        nextScope->path.pop_back();
      }
    } else if (auto result = dyn_cast<OpResult>(current.value)) {
      if (auto rule = dyn_cast<RuleOp>(result.getOwner())) {
        if (!rule.getBody().hasOneBlock() || rule.getBody().front().empty())
          return rule->emitOpError()
                 << "identity Rule requires one graph block and yield";
        auto yielded =
            dyn_cast<YieldOp>(rule.getBody().front().getTerminator());
        if (!yielded || result.getResultNumber() >= yielded->getNumOperands())
          return rule->emitOpError()
                 << "identity Rule result ordinal is out of bounds";
        next = yielded->getOperand(result.getResultNumber());
      } else if (stops.traversal ==
                 HardwareIdentityTraversal::OrdinaryInstances) {
        if (auto instance = dyn_cast<InstanceOp>(result.getOwner())) {
          auto child =
              dyn_cast_or_null<ModuleOp>(analysis.resolveCallee(instance));
          if (child && analysis.getPrimitiveKind(child).empty()) {
            if (!child.getBody().hasOneBlock() ||
                child.getBody().front().empty())
              return instance->emitOpError()
                     << "identity callee requires one graph block and yield";
            auto yielded =
                dyn_cast<YieldOp>(child.getBody().front().getTerminator());
            if (!yielded ||
                result.getResultNumber() >= yielded->getNumOperands())
              return instance->emitOpError()
                     << "identity Module result ordinal is out of bounds";
            auto nested = childScope(current.scope, instance, budget);
            if (failed(nested))
              return failure();
            nextScope = std::move(nested);
            next = yielded->getOperand(result.getResultNumber());
          }
        }
      }
    }
    if (!next)
      return current;
    auto resolved = makeIdentityEndpoint(next, *nextScope, analysis, budget);
    if (failed(resolved))
      return failure();
    if (!areEquivalentHardwareTypes(current.resolvedType,
                                    resolved->resolvedType))
      return site->emitOpError()
             << "hardware identity route changes resolved payload type";
    current = std::move(*resolved);
  }
}

FailureOr<HardwareIdentityEndpoint>
normalizeIdentityEndpoint(const HardwareIdentityEndpoint &endpoint,
                          const HardwareIdentityStopPolicy &stops,
                          const HardwareAnalysis &analysis,
                          SourceCheckBudget &budget) {
  auto checked =
      makeIdentityEndpoint(endpoint.value, endpoint.scope, analysis, budget);
  if (failed(checked))
    return failure();
  if (!areEquivalentHardwareTypes(checked->resolvedType, endpoint.resolvedType))
    return valueSite(endpoint.value)->emitOpError()
           << "stale identity endpoint resolved type";
  return normalizeCurrentIdentityEndpoint(std::move(*checked), stops, analysis,
                                          budget, nullptr);
}

namespace {
// Red-black tree lookup is bounded by twice the binary height. Prepay the
// complete lookup before touching the index, including an empty-tree probe.
uint64_t orderedLookupCost(uint64_t count) {
  uint64_t cost = 1;
  for (uint64_t n = SourceCheckBudget::add(count, 1); n > 1;
       n = n / 2 + n % 2)
    cost = SourceCheckBudget::add(cost, 2);
  return cost;
}
using PrefixIndexKey = std::pair<const void *, uint64_t>;
struct PrefixIndexLess {
  bool operator()(const PrefixIndexKey &a, const PrefixIndexKey &b) const {
    std::less<const void *> less;
    return less(a.first, b.first) ||
           (a.first == b.first && a.second < b.second);
  }
};
using PrefixIndex = std::map<PrefixIndexKey, uint64_t, PrefixIndexLess>;
uint64_t prefixIndexStorageBytes() {
  return sizeof(PrefixIndex::value_type) + 4 * sizeof(void *);
}
struct IdentityMemoEntry {
  HardwareIdentityEndpoint input, output;
};
class IdentityMemo {
public:
  IdentityMemo(const HardwareAnalysis &analysis, SourceCheckBudget &budget,
               HardwareIdentityStopPolicy policy)
      : analysis(analysis), budget(budget), policy(policy) {}
  IdentityMemo(const HardwareAnalysis &analysis, SourceCheckBudget &budget,
               const PreparedSampledBoundaries &prepared)
      : analysis(analysis), budget(budget),
        policy{HardwareIdentityTraversal::DefinitionLocal,
               prepared.getBoundaries()},
        borrowedStopIndex(&prepared.getStopIndex()) {}
  FailureOr<HardwareIdentityEndpoint>
  normalize(Value value, const HardwareIdentityScope &scope) {
    bool cacheHit;
    auto endpoint = normalizeBorrowedImpl(value, scope, cacheHit);
    if (failed(endpoint))
      return failure();
    // A miss already prepays its output copy. Hits need an owning result only
    // for callers that retain or mutate an endpoint beyond the lookup.
    if (cacheHit &&
        (failed(charge(budget, valueSite(value), 1,
                       sizeof(HardwareIdentityEndpoint))) ||
         failed(payScope((*endpoint)->scope, budget, valueSite(value)))))
      return failure();
    return **endpoint;
  }
  FailureOr<const HardwareIdentityEndpoint *>
  normalizeBorrowed(Value value, const HardwareIdentityScope &scope) {
    bool cacheHit;
    return normalizeBorrowedImpl(value, scope, cacheHit);
  }

  static uint64_t entryStorageBytes() {
    return sizeof(Cache::value_type) + 4 * sizeof(void *);
  }

private:
  // Map nodes stay stable across insertions and are never erased. Borrowers
  // remain inside this immutable proof's lifetime; full scope keys still match.
  FailureOr<const HardwareIdentityEndpoint *>
  normalizeBorrowedImpl(Value value, const HardwareIdentityScope &scope,
                         bool &cacheHit) {
    cacheHit = false;
    if (!value)
      return failure();
    Operation *site = valueSite(value);
    if (!borrowedStopIndex && !stopIndexPrepared) {
      IdentityStopIndex preparedIndex;
      for (auto [ordinal, stop] : llvm::enumerate(policy.boundaries)) {
        if (failed(budget.debit(orderedLookupCost(preparedIndex.size()), site)) ||
            failed(charge(budget, site, 1,
                          sizeof(IdentityStopIndex::value_type) +
                              4 * sizeof(void *))))
          return failure();
        preparedIndex.emplace(stop.value.getAsOpaquePointer(), ordinal);
      }
      stopIndex = std::move(preparedIndex);
      stopIndexPrepared = true;
    }
    const void *key = value.getAsOpaquePointer();
    if (failed(budget.debit(orderedLookupCost(cache.size()), site)))
      return failure();
    auto position = cache.lower_bound(key);
    // A shared callee SSA value may occur in several instance scopes. Index by
    // SSA first, then retain the complete scope comparison within that range.
    for (; position != cache.end() && position->first == key; ++position) {
      const auto &entry = position->second;
      if (failed(budget.debit(1, site)) ||
          failed(payScope(scope, budget, site)) ||
          failed(payScope(entry.input.scope, budget, site)))
        return failure();
      // Immutable IR and this memo's fixed complete stop policy make the same
      // SSA value in the full same scope resolve to the same payload type.
      if (!sameScope(entry.input.scope, scope))
        continue;
      cacheHit = true;
      return &entry.output;
    }
    auto input = makeIdentityEndpoint(value, scope, analysis, budget);
    if (failed(input))
      return failure();
    // Retain the freshly checked input for the cache while giving the route
    // loop its own paid scope copy, without repeating binding/type resolution.
    if (failed(charge(budget, site, 1, sizeof(HardwareIdentityEndpoint))))
      return failure();
    auto currentScope = copyScope(input->scope, budget, site);
    if (failed(currentScope))
      return failure();
    HardwareIdentityEndpoint current{input->value, std::move(*currentScope),
                                      input->resolvedType};
    auto output = normalizeCurrentIdentityEndpoint(
        std::move(current), policy, analysis, budget,
        borrowedStopIndex ? borrowedStopIndex : &stopIndex);
    if (failed(output) ||
        failed(
            charge(budget, valueSite(value), 1, entryStorageBytes())) ||
        failed(budget.debit(3, site)) ||
        failed(payScope(input->scope, budget, valueSite(value))) ||
        failed(payScope(output->scope, budget, valueSite(value))))
      return failure();
    auto saved = cache.emplace_hint(
        position, key,
        IdentityMemoEntry{std::move(*input), std::move(*output)});
    return &saved->second.output;
  }

  using Cache = std::multimap<const void *, IdentityMemoEntry>;
  const HardwareAnalysis &analysis;
  SourceCheckBudget &budget;
  // Immutable for this object's lifetime: traversal and complete stop contents
  // are part of every entry's implicit key, independent of ArrayRef address.
  HardwareIdentityStopPolicy policy;
  const IdentityStopIndex *borrowedStopIndex = nullptr;
  // The policy is complete and immutable for this memo's lifetime. Indexing
  // changes only candidate enumeration; normalization still authenticates every
  // equal-SSA stop's complete scope, bindings and resolved payload type.
  IdentityStopIndex stopIndex;
  bool stopIndexPrepared = false;
  Cache cache;
};
enum class KnownTest : uint8_t { Zero, One, Either };
struct KnownAtom {
  KnownTest test;
  HardwareIdentityEndpoint endpoint;
};
struct Prefix {
  bool impossible = false;
  SmallVector<uint64_t, 0> atoms;
};
enum class PrefixMode : uint8_t { Prefix, SelectionPath, Acceptance };
struct PrefixCache {
  HardwareIdentityEndpoint endpoint;
  PrefixMode mode;
  Prefix prefix;
  bool complete = false;
};
struct ConditionalAtom {
  Prefix selectionPath, acceptance;
};
struct PrefixParseFrame {
  PrefixMode mode;
  HardwareIdentityEndpoint input;
  uint64_t memoIndex;
  unsigned stage = 0;
  std::optional<Prefix> intermediate;
};
struct ExpectedSelectionPaths {
  uint64_t control;
  Prefix whenTrue, whenFalse;
};
// All three grammar modes share one immutable identity context. Only composite
// nodes create DFS frames; raw operands and direct Known-OR children never do.
class OrderedPrefixProof {
public:
  LogicalResult admitPredicate(Value value, Value raw, KnownTest test) {
    auto leaf = identity.normalize(value, *fixedScope);
    auto source = identity.normalize(raw, *fixedScope);
    if (failed(leaf) || failed(source) ||
        failed(charge(budget, valueSite(value), 1, sizeof(AdmittedPredicate))) ||
        failed(payScope(leaf->scope, budget, valueSite(value))) ||
        failed(payScope(source->scope, budget, valueSite(value)))) return failure();
    predicates.push_back({*leaf, *source, test});
    return success();
  }

  OrderedPrefixProof(const HardwareAnalysis &analysis,
                     SourceCheckBudget &budget,
                     const PreparedSampledBoundaries &prepared)
      : analysis(analysis), budget(budget), fixedScope(&prepared.getScope()),
        identity(analysis, budget, prepared) {}
  FailureOr<Prefix> parse(Value value,
                          PrefixMode mode = PrefixMode::Prefix) {
    SmallVector<PrefixParseFrame, 0> frames;
    std::optional<Prefix> completed;
    auto finish = [&](uint64_t position, Prefix result) -> LogicalResult {
      auto saved = copy(result, valueSite(cache[position].endpoint.value));
      if (failed(saved))
        return failure();
      cache[position].prefix = std::move(*saved);
      cache[position].complete = true;
      completed = std::move(result);
      return success();
    };
    auto replay = [&](uint64_t position, Operation *site) -> LogicalResult {
      if (failed(budget.debit(1, site)))
        return failure();
      const auto &entry = cache[position];
      if (!entry.complete)
        return site->emitOpError() << "cyclic sampled admission prefix";
      auto result = copy(entry.prefix, site);
      if (failed(result))
        return failure();
      completed = std::move(*result);
      return success();
    };
    auto start = [&](Value input, PrefixMode inputMode) -> LogicalResult {
      if (!input)
        return failure();
      Operation *site = valueSite(input);
      PrefixIndexKey inputKey{input.getAsOpaquePointer(),
                              static_cast<uint64_t>(inputMode)};
      if (failed(budget.debit(orderedLookupCost(inputIndex.size()), site)))
        return failure();
      auto inputEntry = inputIndex.lower_bound(inputKey);
      if (inputEntry != inputIndex.end() && inputEntry->first == inputKey)
        return replay(inputEntry->second, site);
      auto bindInput = [&](uint64_t position) -> LogicalResult {
        if (failed(charge(budget, site, 1, prefixIndexStorageBytes())) ||
            failed(budget.debit(3, site)))
          return failure();
        inputIndex.emplace_hint(inputEntry, inputKey, position);
        return success();
      };
      auto borrowed = identity.normalizeBorrowed(input, *fixedScope);
      if (failed(borrowed))
        return failure();
      const auto *endpoint = *borrowed;
      PrefixIndexKey key{endpoint->value.getAsOpaquePointer(),
                         static_cast<uint64_t>(inputMode)};
      if (failed(budget.debit(orderedLookupCost(cacheIndex.size()), site)))
        return failure();
      auto indexed = cacheIndex.lower_bound(key);
      if (indexed != cacheIndex.end() && indexed->first == key) {
        const auto &entry = cache[indexed->second];
        if (failed(payScope(entry.endpoint.scope, budget, site)) ||
            failed(payScope(endpoint->scope, budget, site)))
          return failure();
        if (!sameEndpoint(entry.endpoint, *endpoint))
          return site->emitOpError()
                 << "sampled prefix cache differs from its fixed scope or type";
        if (failed(replay(indexed->second, site)))
          return failure();
        return bindInput(indexed->second);
      }
      auto bound = scopeBindings(endpoint->scope, analysis, budget, site);
      if (failed(bound) ||
          failed(bitOne(endpoint->value, analysis, *bound, site, budget)) ||
          failed(grow(cache, site)) || failed(budget.debit(1, site)) ||
          failed(payScope(endpoint->scope, budget, site)))
        return failure();
      uint64_t position = cache.size();
      if (failed(charge(budget, site, 1, prefixIndexStorageBytes())) ||
          failed(budget.debit(3, site)))
        return failure();
      cache.push_back({*endpoint, inputMode, {}, false});
      cacheIndex.emplace_hint(indexed, key, position);
      if (failed(bindInput(position)))
        return failure();
      auto known = literal(*endpoint, analysis, budget);
      if (failed(known))
        return failure();
      if (known->has_value()) {
        Prefix result;
        result.impossible = !**known;
        return finish(position, std::move(result));
      }
      for (const auto &predicate : predicates)
        if (sameEndpoint(predicate.leaf, *endpoint)) {
          auto result = knownValue(predicate.raw, predicate.test, site);
          if (failed(result)) return failure();
          return finish(position, std::move(*result));
        }
      Operation *operation = endpoint->value.getDefiningOp();
      auto binary = dyn_cast_or_null<BitsBinaryOp>(operation);
      auto compare = dyn_cast_or_null<BitsCompareOp>(operation);
      auto select = dyn_cast_or_null<BitsSelectOp>(operation);
      if (!operation)
        return site->emitOpError()
               << "sampled prefix cannot use an unproved raw operand";
      if (failed(analysis.verifyResolvedOperation(operation, *bound)))
        return failure();
      if (compare && compare.getPredicate() == "case_eq") {
        auto lhs = identity.normalize(compare.getLhs(), *fixedScope);
        auto rhs = identity.normalize(compare.getRhs(), *fixedScope);
        if (failed(lhs) || failed(rhs))
          return failure();
        auto left = literal(*lhs, analysis, budget);
        auto right = literal(*rhs, analysis, budget);
        if (failed(left) || failed(right))
          return failure();
        const HardwareIdentityEndpoint *raw = nullptr;
        std::optional<bool> test;
        if (left->has_value() &&
            (inputMode != PrefixMode::Acceptance || **left)) {
          raw = &*rhs;
          test = **left;
        } else if (right->has_value() &&
                   (inputMode != PrefixMode::Acceptance || **right)) {
          raw = &*lhs;
          test = **right;
        }
        if (!raw || (inputMode == PrefixMode::Acceptance && !*test))
          return compare->emitOpError()
                 << "sampled comparison requires its admitted zero/one test";
        auto result =
            knownValue(*raw, *test ? KnownTest::One : KnownTest::Zero, compare);
        if (failed(result))
          return failure();
        return finish(position, std::move(*result));
      }
      if (binary && binary.getOpcode() == "or" &&
          inputMode != PrefixMode::SelectionPath) {
        auto result = knownEither(binary, *bound);
        if (failed(result))
          return failure();
        return finish(position, std::move(*result));
      }
      bool isAnd = binary && binary.getOpcode() == "and" &&
                   inputMode != PrefixMode::Acceptance;
      bool isSelect = select && inputMode == PrefixMode::Prefix;
      if (!isAnd && !isSelect)
        return operation->emitOpError()
               << "sampled control is outside its admitted prefix grammar";
      if (isSelect) {
        auto fallback =
            identity.normalize(select.getFalseValue(), *fixedScope);
        if (failed(fallback))
          return failure();
        auto one = literal(*fallback, analysis, budget);
        if (failed(one) || failed(budget.debit(1, site)))
          return failure();
        if (!one->has_value() || !**one)
          return select->emitOpError()
                 << "sampled bypass requires literal one fallback";
      }
      if (failed(grow(frames, site)) || failed(budget.debit(1, site)) ||
          failed(payScope(endpoint->scope, budget, site)))
        return failure();
      frames.push_back(
          {inputMode, *endpoint, position, 0, std::nullopt});
      return success();
    };
    if (failed(start(value, mode)))
      return failure();
    while (!frames.empty()) {
      // Copy only the stable scalar scheduling data before a possible growth.
      auto &frame = frames.back();
      Operation *site = valueSite(frame.input.value);
      if (failed(budget.debit(1, site)))
        return failure();
      auto binary = frame.input.value.getDefiningOp<BitsBinaryOp>();
      auto select = frame.input.value.getDefiningOp<BitsSelectOp>();
      if (frame.stage == 0) {
        frame.stage = 1;
        Value child = select ? select.getCondition() : binary.getLhs();
        PrefixMode childMode = select ? PrefixMode::SelectionPath : frame.mode;
        if (failed(start(child, childMode)))
          return failure();
      } else if (frame.stage == 1) {
        if (!completed)
          return site->emitOpError() << "incomplete sampled prefix child";
        frame.intermediate = std::move(*completed);
        completed.reset();
        frame.stage = 2;
        Value child = select ? select.getTrueValue() : binary.getRhs();
        PrefixMode childMode = select ? PrefixMode::Acceptance : frame.mode;
        if (failed(start(child, childMode)))
          return failure();
      } else {
        if (!completed || !frame.intermediate)
          return site->emitOpError() << "incomplete sampled prefix children";
        auto result = select
                          ? conditional(*frame.intermediate, *completed, site)
                          : conjunction(*frame.intermediate, *completed, site);
        if (failed(result) || failed(budget.debit(1, site)))
          return failure();
        uint64_t position = frame.memoIndex;
        frames.pop_back();
        completed.reset();
        if (failed(finish(position, std::move(*result))))
          return failure();
      }
    }
    if (!completed)
      return failure();
    return std::move(*completed);
  }
  FailureOr<HardwareIdentityEndpoint>
  normalize(Value value) {
    return identity.normalize(value, *fixedScope);
  }
  FailureOr<HardwareIdentityEndpoint>
  normalize(Value value, const HardwareIdentityScope &scope) {
    return identity.normalize(value, scope);
  }
  FailureOr<Prefix> knownValue(const HardwareIdentityEndpoint &raw,
                               KnownTest test, Operation *site) {
    Prefix result;
    PrefixIndexKey key{raw.value.getAsOpaquePointer(), static_cast<uint64_t>(test)};
    if (failed(budget.debit(orderedLookupCost(knownIndex.size()), site))) return failure();
    auto indexed = knownIndex.lower_bound(key);
    if (indexed != knownIndex.end() && indexed->first == key) {
      const auto &prior = knownAtoms[indexed->second];
      if (failed(payScope(prior.endpoint.scope, budget, site)) ||
          failed(payScope(raw.scope, budget, site))) return failure();
      if (!sameEndpoint(prior.endpoint, raw))
        return site->emitOpError() << "sampled known atom differs from its fixed scope or type";
      if (failed(reserveAtoms(result, 1, site)) || failed(budget.debit(1, site))) return failure();
      result.atoms.push_back(SourceCheckBudget::multiply(indexed->second, 2));
      return result;
    }
    // A miss still performs complete admission against the actual immutable
    // endpoint. Hits reuse only this exact endpoint/test's knownness atom.
    auto bindings = scopeBindings(raw.scope, analysis, budget, site);
    if (failed(bindings) || failed(bitOne(raw.value, analysis, *bindings, site, budget))) return failure();
    auto known = literal(raw, analysis, budget);
    if (failed(known)) return failure();
    if (!*known)
      if (auto require = raw.value.getDefiningOp<ValueRequireOp>()) {
        // Availability one gives this required-use select identical known
        // arms. Keep the raw requirement as a check witness in the graph.
        auto available = identity.normalize(require.getAvailability(), raw.scope);
        if (failed(available)) return failure();
        auto bit = literal(*available, analysis, budget);
        if (failed(bit)) return failure();
        if (bit->value_or(false))
          known = std::optional<bool>(true);
      }
    if (known->has_value()) {
      result.impossible = test != KnownTest::Either && (**known != (test == KnownTest::One));
      return result;
    }
    uint64_t index = knownAtoms.size();
    uint64_t id = SourceCheckBudget::multiply(index, 2);
    if (id == std::numeric_limits<uint64_t>::max()) return budget.debit(id, site);
    if (failed(grow(knownAtoms, site)) || failed(budget.debit(1, site)) ||
        failed(payScope(raw.scope, budget, site)) ||
        failed(charge(budget, site, 1, prefixIndexStorageBytes())) ||
        failed(budget.debit(3, site))) return failure();
    knownAtoms.push_back({test, raw});
    knownIndex.emplace_hint(indexed, key, index);
    if (failed(reserveAtoms(result, 1, site)) || failed(budget.debit(1, site))) return failure();
    result.atoms.push_back(id);
    return result;
  }
  FailureOr<Prefix> conjunction(const Prefix &lhs, const Prefix &rhs,
                                Operation *site) {
    Prefix result;
    result.impossible = lhs.impossible || rhs.impossible;
    if (result.impossible)
      return result;
    uint64_t capacity =
        SourceCheckBudget::add(lhs.atoms.size(), rhs.atoms.size());
    // Full capacity, comparisons, copies and cursor progress are prepaid.
    if (failed(charge(budget, site, 1, sizeof(Prefix))) ||
        failed(budget.debit(SourceCheckBudget::add(
                   1, SourceCheckBudget::multiply(3, capacity)), site)) ||
        failed(reserveAtoms(result, capacity, site)))
      return failure();
    size_t left = 0, right = 0;
    while (left < lhs.atoms.size() || right < rhs.atoms.size()) {
      if (right == rhs.atoms.size() ||
          (left < lhs.atoms.size() && lhs.atoms[left] < rhs.atoms[right]))
        result.atoms.push_back(lhs.atoms[left++]);
      else if (left == lhs.atoms.size() || rhs.atoms[right] < lhs.atoms[left])
        result.atoms.push_back(rhs.atoms[right++]);
      else {
        result.atoms.push_back(lhs.atoms[left++]);
        ++right;
      }
    }
    return result;
  }
  FailureOr<Prefix> conditional(const Prefix &path, const Prefix &acceptance,
                                Operation *site) {
    // Actual children have completed SelectionPath/Acceptance parsing before
    // this call, including pool hits. Expected children use the same restricted
    // known factories. Neither route can supply nested conditional references.
    for (auto [i, entry] : llvm::enumerate(pool)) {
      if (failed(budget.debit(1, site)))
        return failure();
      auto samePath = equivalent(path, entry.selectionPath, site);
      auto sameAcceptance = equivalent(acceptance, entry.acceptance, site);
      if (failed(samePath) || failed(sameAcceptance))
        return failure();
      if (*samePath && *sameAcceptance)
        return reference(i, site);
    }
    if (SourceCheckBudget::add(SourceCheckBudget::multiply(pool.size(), 2), 1) ==
        std::numeric_limits<uint64_t>::max())
      return budget.debit(std::numeric_limits<uint64_t>::max(), site);
    auto savedPath = copy(path, site), savedAcceptance = copy(acceptance, site);
    if (failed(savedPath) || failed(savedAcceptance) ||
        failed(grow(pool, site)) || failed(budget.debit(1, site)))
      return failure();
    uint64_t i = pool.size();
    pool.push_back({std::move(*savedPath), std::move(*savedAcceptance)});
    return reference(i, site);
  }
  LogicalResult equal(const Prefix &lhs, const Prefix &rhs, Operation *site) {
    auto result = equivalent(lhs, rhs, site);
    if (failed(result))
      return failure();
    if (!*result)
      return site->emitOpError()
             << "sampled reached/fire differs from its ordered control prefix";
    return success();
  }

private:
  template <typename T>
  LogicalResult grow(SmallVector<T, 0> &storage, Operation *site) {
    if (storage.size() < storage.capacity())
      return success();
    uint64_t capacity = SourceCheckBudget::add(
        SourceCheckBudget::multiply(storage.capacity(), 2), 1);
    uint64_t bytes =
        SourceCheckBudget::multiply(capacity - storage.capacity(), sizeof(T));
    if (capacity == std::numeric_limits<uint64_t>::max() ||
        bytes == std::numeric_limits<uint64_t>::max() ||
        capacity > storage.max_size())
      return budget.debit(std::numeric_limits<uint64_t>::max(), site);
    if (failed(
            budget.debit(SourceCheckBudget::add(SourceCheckBudget::bytes(bytes),
                                                storage.size()),
                         site)))
      return failure();
    storage.reserve(capacity);
    return success();
  }
  LogicalResult reserveAtoms(Prefix &prefix, uint64_t capacity,
                             Operation *site) {
    if (capacity == std::numeric_limits<uint64_t>::max() ||
        capacity > prefix.atoms.max_size())
      return budget.debit(std::numeric_limits<uint64_t>::max(), site);
    if (failed(budget.debit(
            SourceCheckBudget::multiply(
                capacity, SourceCheckBudget::bytes(sizeof(uint64_t))),
            site)))
      return failure();
    if (capacity)
      prefix.atoms.reserve(capacity);
    return success();
  }
  FailureOr<Prefix> copy(const Prefix &prefix, Operation *site) {
    if (failed(charge(budget, site, 1, sizeof(Prefix))))
      return failure();
    Prefix result;
    result.impossible = prefix.impossible;
    if (failed(reserveAtoms(result, prefix.atoms.size(), site)) ||
        failed(budget.debit(prefix.atoms.size(), site)))
      return failure();
    result.atoms.append(prefix.atoms.begin(), prefix.atoms.end());
    return result;
  }
  FailureOr<bool> equivalent(const Prefix &lhs, const Prefix &rhs,
                             Operation *site) {
    if (failed(budget.debit(SourceCheckBudget::add(
                   1, std::min(lhs.atoms.size(), rhs.atoms.size())), site)))
      return failure();
    return lhs.impossible == rhs.impossible && lhs.atoms == rhs.atoms;
  }
  FailureOr<Prefix> reference(uint64_t i, Operation *site) {
    uint64_t id = SourceCheckBudget::add(SourceCheckBudget::multiply(i, 2), 1);
    if (id == std::numeric_limits<uint64_t>::max())
      return budget.debit(id, site);
    Prefix result;
    if (failed(reserveAtoms(result, 1, site)) || failed(budget.debit(1, site)))
      return failure();
    result.atoms.push_back(id);
    return result;
  }
  FailureOr<Prefix> knownEither(BitsBinaryOp binary,
                                const HardwareBindings &bound) {
    // Six requests: two comparison operations and their four raw operands.
    auto left = identity.normalizeBorrowed(binary.getLhs(), *fixedScope);
    auto right = identity.normalizeBorrowed(binary.getRhs(), *fixedScope);
    if (failed(left) || failed(right) || failed(budget.debit(2, binary)))
      return failure();
    auto a = (*left)->value.getDefiningOp<BitsCompareOp>();
    auto b = (*right)->value.getDefiningOp<BitsCompareOp>();
    if (!a || !b || a.getPredicate() != "case_eq" ||
        b.getPredicate() != "case_eq")
      return binary->emitOpError()
             << "sampled Known requires two case_eq comparisons";
    if (failed(analysis.verifyResolvedOperation(a, bound)) ||
        failed(analysis.verifyResolvedOperation(b, bound)))
      return failure();
    auto al = identity.normalizeBorrowed(a.getLhs(), *fixedScope);
    auto ar = identity.normalizeBorrowed(a.getRhs(), *fixedScope);
    auto bl = identity.normalizeBorrowed(b.getLhs(), *fixedScope);
    auto br = identity.normalizeBorrowed(b.getRhs(), *fixedScope);
    if (failed(al) || failed(ar) || failed(bl) || failed(br))
      return failure();
    auto avl = literal(**al, analysis, budget),
         avr = literal(**ar, analysis, budget);
    auto bvl = literal(**bl, analysis, budget),
         bvr = literal(**br, analysis, budget);
    if (failed(avl) || failed(avr) || failed(bvl) || failed(bvr))
      return failure();
    const HardwareIdentityEndpoint *raw = nullptr;
    for (bool reverse : {false, true}) {
      if (failed(budget.debit(1, binary)))
        return failure();
      const HardwareIdentityEndpoint *as[] = {*ar, *al};
      const HardwareIdentityEndpoint *bs[] = {*br, *bl};
      std::optional<bool> av[] = {*avl, *avr}, bv[] = {*bvl, *bvr};
      for (unsigned i = 0; i < 2; ++i)
        for (unsigned j = 0; j < 2; ++j) {
          if (!av[i].has_value() || *av[i] != reverse || !bv[j].has_value() ||
              *bv[j] == reverse)
            continue;
          if (failed(budget.debit(1, binary)) ||
              failed(payScope(as[i]->scope, budget, binary)) ||
              failed(payScope(bs[j]->scope, budget, binary)))
            return failure();
          if (sameEndpoint(*as[i], *bs[j]))
            raw = as[i];
        }
    }
    if (!raw)
      return binary->emitOpError()
             << "sampled Known comparisons require the same raw endpoint";
    return knownValue(*raw, KnownTest::Either, binary);
  }
  const HardwareAnalysis &analysis;
  SourceCheckBudget &budget;
  const HardwareIdentityScope *const fixedScope;
  IdentityMemo identity;
  SmallVector<KnownAtom, 0> knownAtoms;
  PrefixIndex knownIndex;
  SmallVector<PrefixCache, 0> cache;
  PrefixIndex cacheIndex;
  // Actual SSA queries have a separate index from normalized aliases. The
  // fixed immutable scope and stop policy authenticate reuse within this proof.
  PrefixIndex inputIndex;
  SmallVector<ConditionalAtom, 0> pool;
  struct AdmittedPredicate { HardwareIdentityEndpoint leaf, raw; KnownTest test; };
  SmallVector<AdmittedPredicate, 0> predicates;
};
// One context fixes the immutable package, analysis, budget, definition, full
// bindings, complete stop policy and Rule. Normalized SSA plus resolved type
// supplies the remaining node key; actual occurrence routing is never cached.
class IntentProof {
  using Key = std::pair<const void *, const void *>;
  struct Less {
    bool operator()(const Key &a, const Key &b) const {
      std::less<const void *> less;
      return less(a.first, b.first) ||
             (a.first == b.first && less(a.second, b.second));
    }
  };
  enum class State { Active, Complete };
  struct Frame {
    HardwareIdentityEndpoint endpoint;
    BitsSelectOp select;
    BitsBinaryOp accumulated;
    unsigned child = 0;
  };

public:
  IntentProof(const HardwareAnalysis &analysis, SourceCheckBudget &budget,
              const PreparedSampledBoundaries &prepared, RuleOp rule)
      : analysis(analysis), budget(budget), prepared(prepared), rule(rule),
        identity(analysis, budget, prepared) {}

  static uint64_t nodeStorageBytes() {
    return sizeof(std::pair<const Key, State>) + 4 * sizeof(void *);
  }
  static uint64_t rootStorageBytes() {
    return sizeof(Key) + 4 * sizeof(void *);
  }
  static uint64_t frameStorageBytes() { return sizeof(Frame); }
  FailureOr<HardwareIdentityEndpoint> normalize(Value value) {
    return identity.normalize(value, prepared.getScope());
  }
  LogicalResult prove(Value value) {
    auto root = normalize(value);
    if (failed(root))
      return failure();
    Key rootKey = key(*root);
    if (failed(lookup(roots.size(), valueSite(value))))
      return failure();
    if (roots.count(rootKey))
      return success();
    SmallVector<Frame, 0> pending;
    auto push = [&](HardwareIdentityEndpoint endpoint) -> LogicalResult {
      Operation *site = valueSite(endpoint.value);
      if (failed(bitOne(endpoint.value, analysis,
                        prepared.getScope().rootBindings, site, budget)) ||
          failed(lookup(nodes.size(), site)))
        return failure();
      auto found = nodes.find(key(endpoint));
      if (found != nodes.end()) {
        if (found->second == State::Active)
          return site->emitOpError() << "cyclic transaction write intent";
        return success();
      }
      if (failed(
              charge(budget, site, 1,
                     sizeof(std::pair<const Key, State>) + 4 * sizeof(void *))))
        return failure();
      if (failed(lookup(nodes.size(), site)))
        return failure();
      nodes.emplace(key(endpoint), State::Active);
      auto constant = endpoint.value.getDefiningOp<BitsConstantOp>();
      if (constant) {
        if (failed(analysis.verifyResolvedOperation(
                constant, prepared.getScope().rootBindings)))
          return failure();
        auto known = literal(endpoint, analysis, budget);
        if (failed(known))
          return failure();
        if (!known->has_value())
          return constant->emitOpError() << "transaction intent literal must "
                                            "be known Bits1 zero or one";
        if (failed(lookup(nodes.size(), site)))
          return failure();
        nodes.find(key(endpoint))->second = State::Complete;
        return success();
      }
      auto select = endpoint.value.getDefiningOp<BitsSelectOp>();
      auto accumulated = endpoint.value.getDefiningOp<BitsBinaryOp>();
      if (accumulated && accumulated.getOpcode() != "or")
        accumulated = {};
      if (!select && !accumulated)
        return site->emitOpError() << "transaction intent admits only known "
                                      "Bits1 zero/one, select and raw-path OR";
      Operation *combine = select ? select.getOperation() : accumulated.getOperation();
      if (failed(analysis.verifyResolvedOperation(
              combine, prepared.getScope().rootBindings)) ||
          failed(budget.debit(1, combine)))
        return failure();
      auto selector = normalize(select ? select.getCondition() : accumulated.getRhs());
      if (failed(selector) ||
          failed(bitOne(selector->value, analysis,
                        prepared.getScope().rootBindings, combine, budget)))
        return failure();
      // The selector is Bits1 data and may be unknown. It is not an intent or
      // known-one guard, and contributes no admission obligation.
      if (pending.size() == pending.capacity()) {
        uint64_t capacity = SourceCheckBudget::multiply(
            std::max(uint64_t(1), uint64_t(pending.capacity())), 2);
        uint64_t bytes = SourceCheckBudget::multiply(
            capacity - pending.capacity(), sizeof(Frame));
        if (capacity == std::numeric_limits<uint64_t>::max() ||
            bytes == std::numeric_limits<uint64_t>::max() ||
            capacity > pending.max_size())
          return budget.debit(std::numeric_limits<uint64_t>::max(), site);
        if (failed(budget.debit(
                SourceCheckBudget::add(SourceCheckBudget::bytes(bytes),
                                       pending.size()),
                site)))
          return failure();
        pending.reserve(capacity);
      }
      if (failed(budget.debit(1, site)) ||
          failed(payScope(endpoint.scope, budget, site)))
        return failure();
      pending.push_back({std::move(endpoint), select, accumulated, 0});
      return success();
    };
    if (failed(push(std::move(*root))))
      return failure();
    while (!pending.empty()) {
      auto &frame = pending.back();
      Operation *combine = frame.select ? frame.select.getOperation()
                                       : frame.accumulated.getOperation();
      if (failed(budget.debit(1, combine)))
        return failure();
      if (frame.child < (frame.select ? 2u : 1u)) {
        Value child = frame.accumulated ? frame.accumulated.getLhs()
                      : frame.child == 0 ? frame.select.getTrueValue()
                                         : frame.select.getFalseValue();
        ++frame.child;
        if (failed(budget.debit(1, combine)))
          return failure();
        auto normalized = normalize(child);
        if (failed(normalized) || failed(push(std::move(*normalized))))
          return failure();
      } else {
        if (failed(lookup(nodes.size(), combine)))
          return failure();
        nodes.find(key(frame.endpoint))->second = State::Complete;
        pending.pop_back();
      }
    }
    if (failed(lookup(roots.size(), valueSite(value))) ||
        failed(charge(budget, valueSite(value), 1,
                      sizeof(Key) + 4 * sizeof(void *))))
      return failure();
    roots.insert(rootKey); // Only successful roots are reusable.
    return success();
  }

private:
  static Key key(const HardwareIdentityEndpoint &endpoint) {
    return {endpoint.value.getAsOpaquePointer(),
            endpoint.resolvedType.getAsOpaquePointer()};
  }
  LogicalResult lookup(uint64_t count, Operation *site) {
    uint64_t comparisons = 1;
    for (uint64_t n = SourceCheckBudget::add(count, 1); n > 1;
         n = n / 2 + n % 2)
      comparisons = SourceCheckBudget::add(comparisons, 2);
    return budget.debit(comparisons, site);
  }
  const HardwareAnalysis &analysis;
  SourceCheckBudget &budget;
  const PreparedSampledBoundaries &prepared;
  RuleOp rule;
  IdentityMemo identity;
  std::map<Key, State, Less> nodes;
  std::set<Key, Less> roots;
};
FailureOr<SmallVector<HardwareIdentityEndpoint>>
localBoundaries(ModuleOp module, const HardwareIdentityScope &scope,
                const HardwareAnalysis &analysis, SourceCheckBudget &budget,
                std::optional<TransactionWiringView> &wiring) {
  SmallVector<HardwareIdentityEndpoint> result;
  auto bindings = scopeBindings(scope, analysis, budget, module);
  if (failed(bindings))
    return failure();
  if (module->hasAttr("ac.transaction_wiring")) {
    auto parsed = parseTransactionWiring(module, analysis, *bindings, budget);
    if (failed(parsed))
      return failure();
    wiring = std::move(*parsed);
  }
  for (auto rule : module.getBody().front().getOps<RuleOp>()) {
    uint64_t first = rule->getNumResults();
    if (rule->hasAttr("ac.sampled_admission")) {
      if (wiring) {
        const TransactionWriterView *writer = nullptr;
        for (const auto &candidate : wiring->writers) {
          if (failed(budget.debit(1, rule)))
            return failure();
          if (candidate.rule == rule)
            writer = &candidate;
        }
        if (!writer)
          return rule->emitOpError()
                 << "sampled Rule lacks its transaction writer";
        first = writer->ordinaryResults;
      } else {
        auto sampled = parseSampledAdmission(rule, analysis, *bindings, budget);
        if (failed(sampled))
          return failure();
        first = sampled->fireResult;
      }
    } else if (auto required =
                   rule->getAttrOfType<ArrayAttr>("ac.required_checks")) {
      if (required.size() > rule->getNumResults() / 2)
        return rule->emitOpError()
               << "identity check boundary is outside Rule results";
      first = rule->getNumResults() - 2 * required.size();
    }
    for (uint64_t ordinal = first; ordinal < rule->getNumResults(); ++ordinal) {
      if (failed(charge(budget, rule, 1, sizeof(HardwareIdentityEndpoint))))
        return failure();
      auto endpoint = makeIdentityEndpoint(rule->getResult(ordinal), scope,
                                           analysis, budget);
      if (failed(endpoint))
        return failure();
      result.push_back(std::move(*endpoint));
    }
  }
  return result;
}
} // namespace

PreparedSampledBoundaries::PreparedSampledBoundaries(
    HardwareIdentityScope &&scope,
    SmallVector<HardwareIdentityEndpoint> &&boundaries,
    HardwareIdentityStopIndex &&stopIndex,
    std::unique_ptr<TransactionWiringView> &&wiring)
    : scope(std::move(scope)), boundaries(std::move(boundaries)),
      stopIndex(std::move(stopIndex)), wiring(std::move(wiring)) {}

LogicalResult
PreparedSampledBoundaries::verifyFor(ModuleOp definition,
                                     const HardwareBindings &bindings,
                                     SourceCheckBudget &budget) const {
  Operation *site = scope.root.operator->();
  if (failed(budget.debit(
          SourceCheckBudget::add(
              1, SourceCheckBudget::add(
                     SourceCheckBudget::bindings(bindings),
                     SourceCheckBudget::bindings(scope.rootBindings))),
          site)))
    return failure();
  if (!definition || scope.root != definition || !scope.path.empty() ||
      !sameHardwareBindings(bindings, scope.rootBindings))
    return site->emitOpError()
           << "prepared sampled boundaries differ from definition or bindings";
  return success();
}

FailureOr<std::optional<PreparedSampledBoundaries>>
prepareSampledBoundaries(ModuleOp definition, const HardwareAnalysis &analysis,
                         const HardwareBindings &bindings,
                         SourceCheckBudget &budget) {
  if (!definition || !isa<ModuleOp>(definition.operator->()))
    return analysis.getPackage().emitOpError()
           << "sampled boundary preparation requires a Module definition";
  if (bindings.owner != definition || definition->getNumRegions() != 1 ||
      !definition.getBody().hasOneBlock())
    return definition->emitOpError() << "sampled boundary preparation requires "
                                        "its owner and one graph block";
  bool sampledDefinition =
      definition->hasAttr("ac.transaction_wiring") ||
      llvm::any_of(
          definition.getBody().front().getOps<RuleOp>(),
          [](RuleOp rule) { return rule->hasAttr("ac.sampled_admission"); });
  if (!sampledDefinition)
    return std::optional<PreparedSampledBoundaries>();
  if (failed(budget.debit(
          SourceCheckBudget::add(
              SourceCheckBudget::add(1, SourceCheckBudget::bytes(
                                            sizeof(PreparedSampledBoundaries))),
              SourceCheckBudget::bindings(bindings)),
          definition)))
    return failure();
  HardwareIdentityScope scope{definition, bindings, {}};
  std::optional<TransactionWiringView> wiring;
  auto boundaries = localBoundaries(definition, scope, analysis, budget, wiring);
  if (failed(boundaries))
    return failure();
  HardwareIdentityStopIndex stopIndex;
  for (auto [ordinal, stop] : llvm::enumerate(*boundaries)) {
    if (failed(budget.debit(orderedLookupCost(stopIndex.size()), definition)) ||
        failed(charge(budget, definition, 1,
                      sizeof(HardwareIdentityStopIndex::value_type) +
                          4 * sizeof(void *))))
      return failure();
    stopIndex.emplace(stop.value.getAsOpaquePointer(), ordinal);
  }
  std::unique_ptr<TransactionWiringView> retainedWiring;
  if (wiring) {
    uint64_t moveWork = SourceCheckBudget::add(
        1, SourceCheckBudget::add(
               wiring->states.size(),
               SourceCheckBudget::add(wiring->incoming.size(),
                                      wiring->writers.size())));
    for (const auto &writer : wiring->writers)
      moveWork = SourceCheckBudget::add(moveWork, writer.candidates.size());
    if (failed(budget.debit(
            SourceCheckBudget::add(
                moveWork, SourceCheckBudget::add(
                              1, SourceCheckBudget::bytes(
                                     sizeof(TransactionWiringView)))),
            definition)))
      return failure();
    retainedWiring =
        std::make_unique<TransactionWiringView>(std::move(*wiring));
  }
  PreparedSampledBoundaries prepared(std::move(scope), std::move(*boundaries),
                                    std::move(stopIndex),
                                    std::move(retainedWiring));
  return std::optional<PreparedSampledBoundaries>(std::move(prepared));
}

#include "HardwareQueueProposalProof.inc"
#include "HardwareResourceDemandProof.inc"

LogicalResult proveSampledAdmission(const SampledAdmissionView &view,
                                    const PreparedSampledBoundaries &prepared,
                                    const HardwareAnalysis &analysis,
                                    const HardwareBindings &bindings,
                                    SourceCheckBudget &budget) {
  if (bindings.owner != view.definition)
    return analysis.getPackage().emitOpError()
           << "sampled proof bindings have the wrong owner";
  if (!view.definition || !view.rule || view.controls.empty())
    return analysis.getPackage().emitOpError()
           << "sampled proof requires a parsed nonempty control inventory";
  if (failed(prepared.verifyFor(view.definition, bindings, budget)))
    return failure();
  if (failed(charge(budget, view.rule, 1,
                    sizeof(const HardwareIdentityScope *) +
                        sizeof(const IdentityStopIndex *) +
                        sizeof(PrefixIndex))))
    return failure();
  OrderedPrefixProof proof(analysis, budget, prepared);
  auto cdcEffects = getAsyncFIFOEndpointEffects(view.rule);
  if (failed(cdcEffects))
    return failure();
  for (const auto &effect : *cdcEffects) {
    if (isa<CDCRefinementOp>(effect.resource) &&
        failed(verifyHardwareCDCComponent(effect.resource)))
      return failure();
    if (failed(proof.admitPredicate(effect.availability, effect.availability,
                                    KnownTest::One)))
      return failure();
  }
  Prefix cdcAdmission;
  for (const auto &effect : *cdcEffects) {
    auto available = proof.parse(effect.availability);
    if (failed(available))
      return failure();
    auto next = proof.conjunction(cdcAdmission, *available, view.rule);
    if (failed(next))
      return failure();
    cdcAdmission = std::move(*next);
  }
  auto metadata = view.rule->getAttrOfType<DictionaryAttr>("ac.sampled_admission");
  bool resetMasked = bool(metadata.getAs<BoolAttr>("reset_masked"));
  Value resetMask;
  if (resetMasked) {
    auto verifiedMask = getVerifiedTransactionResetMask(view.rule);
    if (failed(verifiedMask)) return failure();
    if (view.resets.empty()) return view.rule->emitOpError("reset mask requires a nonempty reset context");
    auto fireGate = view.fire.getDefiningOp<BitsBinaryOp>();
    if (!fireGate || fireGate.getOpcode() != "and") return view.rule->emitOpError("masked fire requires an inactive-reset gate");
    resetMask = fireGate.getRhs();
    SmallVector<Value> leaves(view.resets.size());
    Value cursor = resetMask;
    for (unsigned i = view.resets.size(); i > 1; --i) {
      auto join = cursor.getDefiningOp<BitsBinaryOp>();
      if (!join || join.getOpcode() != "and") return view.rule->emitOpError("reset mask omits an endpoint reset");
      leaves[i - 1] = join.getRhs(); cursor = join.getLhs();
    }
    leaves[0] = cursor;
    for (auto [reset, leaf] : llvm::zip(view.resets, leaves)) {
      auto invert = leaf.getDefiningOp<BitsUnaryOp>();
      auto active = invert ? invert.getInput().getDefiningOp<BitsCompareOp>() : BitsCompareOp();
      if (!invert || invert.getOpcode() != "not" || !active || active.getPredicate() != "case_eq")
        return view.rule->emitOpError("reset mask must negate a known-active reset test");
      auto actualReset = proof.normalize(active.getLhs());
      auto expectedReset = proof.normalize(reset.value);
      auto level = proof.normalize(active.getRhs());
      if (failed(actualReset) || failed(expectedReset) || failed(level) || !sameEndpoint(*actualReset, *expectedReset))
        return view.rule->emitOpError("reset mask uses a different raw reset");
      auto known = literal(*level, analysis, budget);
      bool high = reset.polarity == RegisterResetPolarity::High;
      if (failed(known) || !known->has_value() || bool(**known) != high)
        return view.rule->emitOpError("reset mask uses a different active polarity");
      if (failed(proof.admitPredicate(leaf, active.getResult(), KnownTest::Zero))) return failure();
    }
  }

  auto orderedReaches = verifyResourceDemandReach(view, analysis, budget, proof);
  if (failed(orderedReaches)) return failure();
  Prefix expected, root;
  SmallVector<ExpectedSelectionPaths, 0> selections;
  uint64_t count = llvm::count_if(view.controls, [](const auto &control) {
    return control.kind == SampledControlKind::BranchSelect;
  });
  if (count > selections.max_size() ||
      failed(charge(budget, view.rule, count, sizeof(ExpectedSelectionPaths))))
    return failure();
  if (count)
    selections.reserve(count);
  auto selectedPath = [&](SampledPathRef path) -> FailureOr<const Prefix *> {
    if (!path.selectionControl)
      return &root;
    if (failed(budget.debit(1, view.rule)))
      return failure();
    for (const auto &selection : selections) {
      if (failed(budget.debit(1, view.rule)))
        return failure();
      if (selection.control == *path.selectionControl)
        return path.whenTrue ? &selection.whenTrue : &selection.whenFalse;
    }
    return view.rule->emitOpError()
           << "sampled path has no established selection";
  };
  for (auto [i, control] : llvm::enumerate(view.controls)) {
    auto path = selectedPath(control.executionPath);
    if (failed(path))
      return failure();
    auto reached = proof.parse((*orderedReaches)[i]);
    if (failed(reached))
      return failure();
    if (control.executionPath.selectionControl) {
      auto expectedReached = proof.conjunction(expected, **path, view.rule);
      if (failed(expectedReached) ||
          failed(proof.equal(*reached, *expectedReached, view.rule)))
        return failure();
    } else if (failed(proof.equal(*reached, expected, view.rule)))
      return failure();
    auto raw = proof.normalize(control.raw);
    if (failed(raw))
      return failure();
    auto accepted = proof.knownValue(
        *raw,
        control.kind != SampledControlKind::BranchSelect ? KnownTest::One
                                                        : KnownTest::Either,
        view.rule);
    if (failed(accepted))
      return failure();
    if (control.kind == SampledControlKind::BranchSelect) {
      auto zero = proof.knownValue(*raw, KnownTest::Zero, view.rule);
      auto one = proof.knownValue(*raw, KnownTest::One, view.rule);
      if (failed(zero) || failed(one))
        return failure();
      auto whenTrue = proof.conjunction(**path, *one, view.rule);
      auto whenFalse = proof.conjunction(**path, *zero, view.rule);
      if (failed(whenTrue) || failed(whenFalse))
        return failure();
      selections.push_back({i, std::move(*whenTrue), std::move(*whenFalse)});
    }
    if (control.executionPath.selectionControl) {
      auto bypass = proof.conditional(**path, *accepted, view.rule);
      if (failed(bypass))
        return failure();
      accepted = std::move(*bypass);
    }
    auto next = proof.conjunction(expected, *accepted, view.rule);
    if (failed(next))
      return failure();
    expected = std::move(*next);
  }
  if (!cdcEffects->empty()) {
    auto next = proof.conjunction(expected, cdcAdmission, view.rule);
    if (failed(next))
      return failure();
    expected = std::move(*next);
  }
  if (resetMasked) {
    auto inactive = proof.parse(resetMask);
    if (failed(inactive)) return failure();
    auto next = proof.conjunction(expected, *inactive, view.rule);
    if (failed(next)) return failure();
    expected = std::move(*next);
  }
  auto fire = proof.parse(view.fire);
  if (failed(fire) || failed(proof.equal(*fire, expected, view.rule)))
    return failure();
  auto exactFire = proof.normalize(view.fire);
  if (failed(exactFire))
    return failure();
  auto effect = [&](Value value,
                    SampledPathRef executionPath) -> LogicalResult {
    auto endpoint = proof.normalize(value);
    if (failed(endpoint))
      return failure();
    if (!resetMasked) {
    if (executionPath.selectionControl) {
      auto binary = endpoint->value.getDefiningOp<BitsBinaryOp>();
      if (!binary || binary.getOpcode() != "and")
        return view.rule->emitOpError()
               << "sampled arm effect requires canonical final-fire AND path";
      endpoint = proof.normalize(binary.getLhs(), endpoint->scope);
      if (failed(endpoint))
        return failure();
    }
    if (failed(payScope(endpoint->scope, budget, view.rule)) ||
        failed(payScope(exactFire->scope, budget, view.rule)))
      return failure();
    if (!sameEndpoint(*endpoint, *exactFire))
      return view.rule->emitOpError()
             << "sampled effect requires exact internal final fire";
    }
    auto actual = proof.parse(value);
    if (failed(actual))
      return failure();
    if (!executionPath.selectionControl)
      return proof.equal(*actual, expected, view.rule);
    auto path = selectedPath(executionPath);
    if (failed(path))
      return failure();
    auto expectedEffect = proof.conjunction(expected, **path, view.rule);
    if (failed(expectedEffect))
      return failure();
    return proof.equal(*actual, *expectedEffect, view.rule);
  };
  for (const auto &check : view.bodyChecks)
    if (failed(effect(check.path, check.executionPath)))
      return failure();
  for (const auto &observation : view.observations)
    if (failed(effect(observation.path, observation.executionPath)))
      return failure();
  return proveQueueProposalPrefixes(view, analysis, budget, proof, cdcAdmission,
                                    resetMask);
}

struct SampledAdmissionValidation::Entry {
  explicit Entry(PreparedSampledBoundaries &&prepared)
      : prepared(std::move(prepared)) {}
  PreparedSampledBoundaries prepared;
  SmallVector<RuleOp, 0> provenRules;
  SmallVector<std::pair<RuleOp, std::unique_ptr<IntentProof>>, 0> intentProofs;
};

SampledAdmissionValidation::SampledAdmissionValidation(
    const HardwareAnalysis &analysis, SourceCheckBudget &budget)
    : analysis(analysis), budget(budget) {}

SampledAdmissionValidation::~SampledAdmissionValidation() = default;

uint64_t SampledAdmissionValidation::identityMemoEntryStorageBytes() {
  return IdentityMemo::entryStorageBytes();
}
uint64_t SampledAdmissionValidation::prefixIndexEntryStorageBytes() {
  return prefixIndexStorageBytes();
}
uint64_t SampledAdmissionValidation::prefixKnownAtomStorageBytes() {
  return sizeof(KnownAtom);
}
uint64_t SampledAdmissionValidation::prefixValueStorageBytes() {
  return sizeof(Prefix);
}
uint64_t SampledAdmissionValidation::prefixCacheStorageBytes() {
  return sizeof(PrefixCache);
}
uint64_t SampledAdmissionValidation::prefixConditionalStorageBytes() {
  return sizeof(ConditionalAtom);
}
uint64_t SampledAdmissionValidation::prefixFrameStorageBytes() {
  return sizeof(PrefixParseFrame);
}
uint64_t SampledAdmissionValidation::prefixSelectionPathsStorageBytes() {
  return sizeof(ExpectedSelectionPaths);
}

uint64_t SampledAdmissionValidation::entryStorageBytes() {
  return sizeof(Entry) + sizeof(std::unique_ptr<Entry>);
}

uint64_t SampledAdmissionValidation::intentProofStorageBytes() {
  return sizeof(IntentProof) +
         sizeof(std::pair<RuleOp, std::unique_ptr<IntentProof>>);
}
uint64_t SampledAdmissionValidation::intentNodeStorageBytes() {
  return IntentProof::nodeStorageBytes();
}
uint64_t SampledAdmissionValidation::intentRootStorageBytes() {
  return IntentProof::rootStorageBytes();
}
uint64_t SampledAdmissionValidation::intentFrameStorageBytes() {
  return IntentProof::frameStorageBytes();
}

LogicalResult
SampledAdmissionValidation::verifyInvocation(const HardwareAnalysis &analysis,
                                             SourceCheckBudget &budget) const {
  auto package = this->analysis.getPackage();
  if (failed(this->budget.debit(1, package)))
    return failure();
  if (&analysis != &this->analysis || &budget != &this->budget)
    return package.emitOpError()
           << "sampled validation differs from analysis or budget invocation";
  return success();
}

FailureOr<const PreparedSampledBoundaries *>
SampledAdmissionValidation::prepare(ModuleOp definition,
                                    const HardwareBindings &bindings) {
  Operation *site = definition ? definition.getOperation()
                               : analysis.getPackage().getOperation();
  if (failed(budget.debit(1, site)))
    return failure();
  if (!definition ||
      definition->getParentOp() != analysis.getPackage().getOperation())
    return site->emitOpError()
           << "sampled validation definition must belong to analyzed package";
  for (const auto &entry : entries) {
    if (failed(budget.debit(1, site)))
      return failure();
    const auto &scope = entry->prepared.getScope();
    if (scope.root != definition)
      continue;
    if (failed(
            budget.debit(SourceCheckBudget::add(
                             SourceCheckBudget::bindings(bindings),
                             SourceCheckBudget::bindings(scope.rootBindings)),
                         site)))
      return failure();
    if (sameHardwareBindings(bindings, scope.rootBindings))
      return &entry->prepared;
  }
  auto prepared =
      prepareSampledBoundaries(definition, analysis, bindings, budget);
  if (failed(prepared))
    return failure();
  if (!*prepared)
    return static_cast<const PreparedSampledBoundaries *>(nullptr);
  if (failed(charge(budget, site, 1, entryStorageBytes())))
    return failure();
  entries.push_back(std::make_unique<Entry>(std::move(**prepared)));
  return &entries.back()->prepared;
}

FailureOr<const TransactionWiringView *>
SampledAdmissionValidation::wiring(ModuleOp definition,
                                   const HardwareBindings &bindings) {
  auto prepared = prepare(definition, bindings);
  if (failed(prepared))
    return failure();
  if (!*prepared)
    return definition->emitOpError()
           << "wiring validation lacks complete definition boundaries";
  // Boundary preparation already parsed this exact immutable definition schema.
  // Live Rule queries and physical occurrence/root proofs remain separate.
  if (!(*prepared)->wiring)
    return definition->emitOpError()
           << "wiring validation requires a transaction wiring schema";
  return &*(*prepared)->wiring;
}

FailureOr<SampledAdmissionView>
SampledAdmissionValidation::verifySampledAdmissionImpl(
    RuleOp rule, const HardwareBindings &bindings) {
  Operation *site =
      rule ? rule.getOperation() : analysis.getPackage().getOperation();
  if (failed(budget.debit(1, site)))
    return failure();
  auto definition =
      rule ? dyn_cast_or_null<ModuleOp>(rule->getParentOp()) : ModuleOp();
  if (!definition)
    return site->emitOpError()
           << "sampled validation requires a Rule directly owned by a Module";
  auto prepared = prepare(definition, bindings);
  if (failed(prepared))
    return failure();
  if (!*prepared)
    return rule->emitOpError()
           << "sampled validation lacks prepared definition boundaries";
  // Parse current IR on every call. Only a completed prefix proof is reused,
  // under immutable IR, exact bindings and the prepared complete stop policy.
  auto sampled = parseSampledAdmission(rule, analysis, bindings, budget);
  if (failed(sampled))
    return failure();
  for (const auto &entry : entries) {
    if (failed(budget.debit(1, rule)))
      return failure();
    if (&entry->prepared != *prepared)
      continue;
    for (auto proven : entry->provenRules) {
      if (failed(budget.debit(1, rule)))
        return failure();
      if (proven == rule)
        return std::move(*sampled);
    }
    auto proven = proveSampledAdmission(*sampled, entry->prepared, analysis,
                                        bindings, budget);
    if (failed(proven) || failed(charge(budget, rule, 1, sizeof(RuleOp))))
      return failure();
    entry->provenRules.push_back(rule);
    return std::move(*sampled);
  }
  return rule->emitOpError()
         << "sampled validation has no entry for prepared boundaries";
}

FailureOr<SampledAdmissionView>
SampledAdmissionValidation::verify(RuleOp rule,
                                   const HardwareBindings &bindings) {
  auto sampled = verifySampledAdmissionImpl(rule, bindings);
  if (failed(sampled))
    return failure();
  if (sampled->definition->hasAttr("ac.transaction_wiring")) {
    auto view = wiring(sampled->definition, bindings);
    if (failed(view))
      return failure();
    const TransactionWriterView *writer = nullptr;
    for (const auto &candidate : (*view)->writers) {
      if (failed(budget.debit(1, rule)))
        return failure();
      if (candidate.rule == rule)
        writer = &candidate;
    }
    if (!writer)
      return rule->emitOpError() << "sampled Rule lacks its transaction writer";
    auto enables = verifyCandidateEnablesImpl(*writer, *sampled, bindings);
    if (failed(enables))
      return failure();
  }
  return std::move(*sampled);
}

FailureOr<SmallVector<CheckedCandidateEnable, 0>>
SampledAdmissionValidation::verifyCandidateEnables(
    const TransactionWriterView &writer, const HardwareBindings &bindings) {
  auto sampled = verifySampledAdmissionImpl(writer.rule, bindings);
  if (failed(sampled))
    return failure();
  return verifyCandidateEnablesImpl(writer, *sampled, bindings);
}

FailureOr<SmallVector<CheckedCandidateEnable, 0>>
SampledAdmissionValidation::verifyCandidateEnablesImpl(
    const TransactionWriterView &writer,
    const SampledAdmissionView &freshSampled,
    const HardwareBindings &bindings) {
  const SampledAdmissionView *sampled = &freshSampled;
  // Reparse this exact writer, not every unrelated inventory and writer in
  // the definition. Full wiring admission remains the caller's independent
  // owner; this typed query authenticates its current closed row and slots.
  auto wiring = sampled->definition->getAttrOfType<DictionaryAttr>(
      "ac.transaction_wiring");
  if (failed(exact(wiring, {"states", "incoming", "writers"}, writer.rule,
                   "ac.transaction_wiring")))
    return failure();
  auto rows = wiring.getAs<ArrayAttr>("writers");
  if (!rows || !wiring.getAs<ArrayAttr>("states") ||
      !wiring.getAs<ArrayAttr>("incoming"))
    return writer.rule->emitOpError()
           << "transaction wiring requires array inventories";
  DictionaryAttr actual;
  auto registration = writer.rule->getAttrOfType<DictionaryAttr>("occurrence");
  for (Attribute raw : rows) {
    if (failed(budget.debit(1, writer.rule)))
      return failure();
    auto row = dyn_cast<DictionaryAttr>(raw);
    if (!row || row.get("registration") != registration)
      continue;
    if (actual)
      return writer.rule->emitOpError()
             << "duplicate transaction writer registration";
    actual = row;
  }
  if (!actual || failed(payAttribute(actual, budget, writer.rule)) ||
      failed(exact(actual, {"registration", "ordinary_results", "candidates"},
                   writer.rule, "transaction writer")))
    return failure();
  auto ordinary = index(actual, "ordinary_results", writer.rule);
  auto candidates = actual.getAs<ArrayAttr>("candidates");
  if (failed(ordinary) || !candidates ||
      actual.get("registration") != writer.registration ||
      static_cast<uint64_t>(*ordinary) != writer.ordinaryResults ||
      candidates.size() != writer.candidates.size() ||
      SourceCheckBudget::add(
          *ordinary, SourceCheckBudget::multiply(2, candidates.size())) !=
          sampled->fireResult)
    return writer.rule->emitOpError()
           << "candidate enable writer differs from actual wiring";
  ClosedIdentityIndex candidateOwners;
  for (auto [i, raw] : llvm::enumerate(candidates)) {
    if (failed(budget.debit(1, writer.rule)))
      return failure();
    auto row = dyn_cast<DictionaryAttr>(raw);
    if (failed(exact(row, {"state", "data", "enable"}, writer.rule,
                     "transaction candidate")))
      return failure();
    auto state = row.getAs<DictionaryAttr>("state");
    auto data = index(row, "data", writer.rule);
    auto enable = index(row, "enable", writer.rule);
    uint64_t expected =
        SourceCheckBudget::add(*ordinary, SourceCheckBudget::multiply(2, i));
    if (failed(data) || failed(enable) ||
        failed(wholeStateID(state, writer.rule)))
      return failure();
    const auto &view = writer.candidates[i];
    if (expected == std::numeric_limits<uint64_t>::max() ||
        static_cast<uint64_t>(*data) != expected ||
        static_cast<uint64_t>(*enable) != SourceCheckBudget::add(expected, 1) ||
        static_cast<uint64_t>(*enable) >= sampled->fireResult ||
        state != view.stateID ||
        static_cast<uint64_t>(*data) != view.dataIndex ||
        static_cast<uint64_t>(*enable) != view.enableIndex ||
        writer.rule->getResult(*data) != view.data ||
        writer.rule->getResult(*enable) != view.enable)
      return writer.rule->emitOpError()
             << "candidate enable query differs from actual slots";
    if (failed(bitOne(view.enable, analysis, bindings, writer.rule, budget)))
      return failure();
    auto added = candidateOwners.insert(state, i, budget, writer.rule);
    if (failed(added))
      return failure();
    if (!*added)
      return writer.rule->emitOpError()
             << "duplicate candidate owner within transaction";
  }
  auto prepared = prepare(sampled->definition, bindings);
  if (failed(prepared) || !*prepared)
    return failure();
  IntentProof *proof = nullptr;
  for (auto &entry : entries) {
    if (failed(budget.debit(1, writer.rule)))
      return failure();
    if (&entry->prepared != *prepared)
      continue;
    for (auto &existing : entry->intentProofs) {
      if (failed(budget.debit(1, writer.rule)))
        return failure();
      if (existing.first == writer.rule)
        proof = existing.second.get();
    }
    if (!proof) {
      if (failed(charge(budget, writer.rule, 1, sizeof(IntentProof))))
        return failure();
      if (entry->intentProofs.size() == entry->intentProofs.capacity()) {
        uint64_t capacity = SourceCheckBudget::multiply(
            std::max(uint64_t(1), uint64_t(entry->intentProofs.capacity())), 2);
        uint64_t bytes = SourceCheckBudget::multiply(
            capacity - entry->intentProofs.capacity(),
            sizeof(std::pair<RuleOp, std::unique_ptr<IntentProof>>));
        if (capacity == std::numeric_limits<uint64_t>::max() ||
            bytes == std::numeric_limits<uint64_t>::max() ||
            capacity > entry->intentProofs.max_size())
          return budget.debit(std::numeric_limits<uint64_t>::max(),
                              writer.rule);
        if (failed(budget.debit(
                SourceCheckBudget::add(SourceCheckBudget::bytes(bytes),
                                       entry->intentProofs.size()),
                writer.rule)))
          return failure();
        entry->intentProofs.reserve(capacity);
      }
      if (failed(budget.debit(1, writer.rule)))
        return failure();
      entry->intentProofs.emplace_back(
          writer.rule, std::make_unique<IntentProof>(
                           analysis, budget, entry->prepared, writer.rule));
      proof = entry->intentProofs.back().second.get();
    }
    break;
  }
  if (!proof)
    return writer.rule->emitOpError()
           << "candidate intent lacks exact proof context";
  SmallVector<CheckedCandidateEnable, 0> result;
  if (writer.candidates.size() > result.max_size() ||
      failed(charge(budget, writer.rule, writer.candidates.size(),
                    sizeof(CheckedCandidateEnable))))
    return failure();
  result.reserve(writer.candidates.size());
  auto yielded =
      cast<YieldOp>(writer.rule->getRegion(0).front().getTerminator());
  auto fire = proof->normalize(sampled->fire);
  if (failed(fire))
    return failure();
  for (const auto &candidate : writer.candidates) {
    // Enter through the exact validated internal yield slot, before identity
    // normalization. Complete private D/E/fire boundaries remain unchanged.
    auto enabled = proof->normalize(yielded.getOperand(candidate.enableIndex));
    if (failed(enabled))
      return failure();
    auto binary = enabled->value.getDefiningOp<BitsBinaryOp>();
    if (!binary || binary.getOpcode() != "and")
      return writer.rule->emitOpError()
             << "candidate enable requires exact AND(final fire, intent)";
    if (failed(budget.debit(1, binary)) ||
        failed(analysis.verifyResolvedOperation(binary, bindings)))
      return failure();
    auto lhs = proof->normalize(binary.getLhs());
    if (failed(lhs) || failed(payScope(lhs->scope, budget, binary)) ||
        failed(payScope(fire->scope, budget, binary)))
      return failure();
    if (!sameEndpoint(*lhs, *fire))
      return binary->emitOpError()
             << "candidate enable left operand must be internal final fire";
    if (failed(budget.debit(1, binary)) ||
        failed(proof->prove(binary.getRhs())))
      return failure();
    result.push_back({enabled->value, binary.getRhs()});
  }
  return result;
}

namespace {
struct Occurrence {
  HardwareIdentityScope scope;
  HardwareBindings bindings;
  ModuleOp module;
  const TransactionWiringView *wiring = nullptr;
  std::optional<size_t> parent;
  InstanceOp allocation;
};
struct StateCandidate {
  RuleOp rule;
  uint64_t ordinal = 0;
  size_t occurrence = 0;
  HardwareIdentityEndpoint data, enable;
};
struct State {
  HardwareIdentityScope scope;
  Operation *storage = nullptr;
  Type payload;
  std::optional<HardwareIdentityEndpoint> data, enable;
  std::optional<HardwareIdentityEndpoint> clock, reset;
  RuleOp writer;
  bool external = false;
  SmallVector<StateCandidate, 0> candidates;
  bool commitProven = false;
  std::optional<bool> unordered;
  StateEndpoint endpoint;
  // The complete candidate set is immutable after writers(). This theorem is
  // state-wide; incoming-stage and physical D/E proofs remain per connection.
  bool writeDomainsProven = false;
};
struct PrivateRoute {
  HardwareIdentityEndpoint endpoint;
  size_t state = 0;
  enum Kind { Data, Enable, Mask, EffectOperand } kind;
  Operation *terminal = nullptr;
  unsigned operand = 0;
};
// The surrounding route invocation fixes state, role, terminal and operand;
// this index therefore stores only the exact endpoint identity.
using RouteVisitKey = std::tuple<const void *, const void *, size_t>;
struct EffectTerminalIndex {
  ModuleOp definition;
  HardwareBindings bindings;
  SmallVector<std::pair<DictionaryAttr, SourceExpectOp>, 0> checks;
  SmallVector<std::pair<DictionaryAttr, SourceObserveOp>, 0> observations;
};
struct EffectOwnerProof {
  ModuleOp definition;
  HardwareBindings bindings;
  RuleOp rule;
  Operation *terminal;
  ArrayAttr invocation;
  ResolvedSourceEffectOwner owner;
};
struct BoundWriterAdmission {
  ModuleOp definition;
  HardwareBindings bindings;
  RuleOp rule;
  SampledAdmissionView sampled;
};
struct EffectProofCache {
  explicit EffectProofCache(bool namedDomains) : namedDomains(namedDomains) {}
  bool namedDomains;
  SmallVector<EffectTerminalIndex, 0> terminals;
  SmallVector<EffectOwnerProof, 0> owners;
  // Complete definition/binding admission proofs belong to this one immutable
  // verification invocation. Actual occurrence/domain/route proofs stay local.
  SmallVector<std::unique_ptr<BoundWriterAdmission>, 0> admissions;
};
// A proof invocation owns one actual root. The catalog caller supplies every
// definition/binding root, including unselected definitions; no package closure
// or manifest parser is constructed here.
class WiringProof {
public:
  WiringProof(const HardwareAnalysis &analysis, SourceCheckBudget &budget,
              const llvm::DenseSet<Operation *> &relevant,
              SampledAdmissionValidation &validation,
              EffectProofCache &effectProofCache, bool &provedAvailability)
      : analysis(analysis), budget(budget), validation(validation),
        relevant(relevant), effectProofCache(effectProofCache),
        provedAvailability(provedAvailability) {}
  LogicalResult run(ModuleOp root, const HardwareBindings &bindings) {
    if (bindings.owner != root)
      return root->emitOpError()
             << "transaction proof bindings have the wrong owner";
    budget.setPhase("sampled wiring occurrence expansion");
    if (failed(budget.debit(SourceCheckBudget::bindings(bindings), root)))
      return failure();
    HardwareIdentityScope scope{root, bindings, {}};
    scope.rootBindings.owner = root;
    if (failed(expand(scope, std::nullopt, {})) ||
        failed(buildOccurrenceIndex()))
      return failure();
    budget.setPhase("sampled wiring state inventory");
    if (failed(inventory()))
      return failure();
    budget.setPhase("sampled wiring writers");
    if (failed(writers()))
      return failure();
    budget.setPhase("sampled wiring external inputs");
    if (failed(externalInputs()))
      return failure();
    budget.setPhase("sampled wiring connections");
    if (failed(connections()))
      return failure();
    budget.setPhase("sampled wiring private uses");
    if (failed(privateUses()))
      return failure();
    budget.setPhase("sampled transaction wiring proof");
    return success();
  }

private:
  static uint64_t occurrenceHash(const HardwareIdentityScope &scope) {
    llvm::hash_code hash = llvm::hash_value(scope.root.operator->());
    for (InstanceOp instance : scope.path)
      hash = llvm::hash_combine(hash, instance.operator->());
    return static_cast<uint64_t>(static_cast<size_t>(hash));
  }
  LogicalResult buildOccurrenceIndex() {
    for (auto [ordinal, entry] : llvm::enumerate(occurrences)) {
      if (failed(
              budget.debit(SourceCheckBudget::add(1, entry.scope.path.size()),
                           entry.module)))
        return failure();
      uint64_t hash = occurrenceHash(entry.scope);
      auto found = occurrenceIndex.find(hash);
      if (found == occurrenceIndex.end()) {
        if (failed(
                charge(budget, entry.module, 1,
                       sizeof(std::pair<uint64_t, SmallVector<size_t>>) + 64)))
          return failure();
        found = occurrenceIndex.try_emplace(hash).first;
      }
      for (size_t prior : found->second) {
        const auto &priorPath = occurrences[prior].scope.path;
        if (failed(budget.debit(
                SourceCheckBudget::add(
                    1, std::min(priorPath.size(), entry.scope.path.size())),
                entry.module)))
          return failure();
        if (priorPath == entry.scope.path)
          return entry.module->emitOpError()
                 << "duplicate actual module occurrence scope";
      }
      if (failed(charge(budget, entry.module, 1, sizeof(size_t))))
        return failure();
      found->second.push_back(ordinal);
    }
    return success();
  }
  LogicalResult expand(const HardwareIdentityScope &scope,
                       std::optional<size_t> parent, InstanceOp allocation) {
    ModuleOp module = scopeOwner(scope, analysis);
    if (!module || !module.getBody().hasOneBlock())
      return analysis.getPackage().emitOpError()
             << "transaction proof requires ordinary graph modules";
    for (auto ancestor = parent; ancestor;
         ancestor = occurrences[*ancestor].parent)
      if (occurrences[*ancestor].module == module)
        return module->emitOpError()
               << "cyclic ordinary instance transaction wiring";
    auto bound = scopeBindings(scope, analysis, budget, module);
    auto copied = copyScope(scope, budget, module);
    if (failed(bound) || failed(copied) ||
        failed(charge(budget, module, 1, sizeof(Occurrence))))
      return failure();
    Occurrence entry{std::move(*copied), std::move(*bound), module, {}, parent,
                     allocation};
    bool witness = false;
    if (module->hasAttr("ac.internal_ports")) {
      auto signature = module.getFunctionType();
      uint64_t ports = SourceCheckBudget::add(signature.getNumInputs(),
                                               signature.getNumResults());
      if (failed(budget.debit(ports, module)) ||
          failed(charge(budget, module, 1,
                        SourceCheckBudget::add(
                            sizeof(ModulePortLayout),
                            SourceCheckBudget::multiply(
                                ports, sizeof(int64_t) + 64)))))
        return failure();
      auto layout = getModulePortLayout(module);
      if (failed(layout))
        return failure();
      // Availability has an independently checked physical companion contract.
      // Exact coverage of both suffixes distinguishes that transport from
      // transaction proposal/capture routes; merely having validity metadata
      // cannot exempt an unexplained private port from its wiring witness.
      uint64_t validityInputs = llvm::count_if(
          layout->inputValidity, [](int64_t ordinal) { return ordinal >= 0; });
      uint64_t validityOutputs = llvm::count_if(
          layout->outputValidity, [](int64_t ordinal) { return ordinal >= 0; });
      witness = SourceCheckBudget::add(layout->sourceInputCount,
                                      validityInputs) != signature.getNumInputs() ||
                SourceCheckBudget::add(layout->sourceOutputCount,
                                      validityOutputs) != signature.getNumResults();
      // Direct wiring-proof entrypoints must establish the availability owner
      // proof too; a syntactically valid suffix map alone is not authority to
      // relabel an actual proposal data/enable route as availability.
      if (!witness && !provedAvailability) {
        if (failed(verifyHardwareValueAvailability(analysis)))
          return failure();
        provedAvailability = true;
      }
    }
    for (auto &operation : module.getBody().front()) {
      if (failed(budget.debit(1, &operation)))
        return failure();
      witness |= isa<acir::LogicalStateOpInterface>(operation);
      if (auto rule = dyn_cast<RuleOp>(operation)) {
        witness |= rule->hasAttr("ac.sampled_admission");
        if (auto required =
                rule->getAttrOfType<ArrayAttr>("ac.required_checks"))
          for (auto raw : required) {
            auto row = dyn_cast<DictionaryAttr>(raw);
            auto kind = row ? row.getAs<StringAttr>("kind") : StringAttr();
            witness |= kind && kind.getValue() == "guard_known";
          }
      }
      if (auto expect = dyn_cast<SourceExpectOp>(operation))
        witness |= expect.getKind() == "guard_known";
    }
    if (witness && !module->hasAttr("ac.transaction_wiring"))
      return module->emitOpError() << "sampled/check/internal-port witness "
                                      "requires transaction_wiring companion";
    if (module->hasAttr("ac.transaction_wiring")) {
      auto wiring = validation.wiring(module, entry.bindings);
      if (failed(wiring))
        return failure();
      if (!witness && (*wiring)->states.empty() &&
          (*wiring)->incoming.empty() && (*wiring)->writers.empty())
        return module->emitOpError() << "empty transaction_wiring has no "
                                        "sampled/check/internal-port witness";
      entry.wiring = *wiring;
    }
    size_t position = occurrences.size();
    occurrences.push_back(std::move(entry));
    for (auto instance : module.getBody().front().getOps<InstanceOp>()) {
      auto child = dyn_cast_or_null<ModuleOp>(analysis.resolveCallee(instance));
      if (failed(budget.debit(1, instance)))
        return failure();
      if (!child || !relevant.contains(child.operator->()))
        continue;
      auto nested = childScope(scope, instance, budget);
      if (failed(nested) || failed(expand(*nested, position, instance)))
        return failure();
    }
    return success();
  }
  FailureOr<size_t> target(const Occurrence &entry, DictionaryAttr id) {
    size_t entryOrdinal = &entry - occurrences.data();
    if (failed(budget.debit(1, entry.module)))
      return failure();
    std::pair<size_t, Attribute> key{entryOrdinal, id};
    auto proven = stateTargetProofs.find(key);
    if (proven != stateTargetProofs.end())
      return proven->second;
    auto relative =
        resolveTransactionStateOwner(entry.module, id, analysis, entry.bindings, budget);
    if (failed(relative))
      return failure();
    auto scope = copyScope(entry.scope, budget, entry.module);
    if (failed(scope) ||
        failed(charge(budget, entry.module, relative->path.size(),
                      sizeof(InstanceOp))))
      return failure();
    scope->path.append(relative->path);
    auto occurrence = occurrenceFor(*scope);
    if (failed(occurrence))
      return failure();
    const auto &terminal = occurrences[*occurrence];
    if (failed(budget.debit(SourceCheckBudget::add(
                                SourceCheckBudget::bindings(relative->bindings),
                                SourceCheckBudget::bindings(terminal.bindings)),
                            entry.module)))
      return failure();
    if (terminal.module != relative->definition ||
        !sameHardwareBindings(terminal.bindings, relative->bindings))
      return entry.module->emitOpError()
             << "transaction route target differs from its bound owner";
    if (!terminal.wiring)
      return terminal.module->emitOpError()
             << "StateID terminal owner is missing its matching inventory";
    auto declaration = terminal.wiring->stateDeclarations.find(
        id.getAs<DictionaryAttr>("declaration"), budget, terminal.module);
    if (failed(declaration))
      return failure();
    if (!*declaration)
      return terminal.module->emitOpError()
             << "StateID terminal owner is missing its matching inventory";
    // inventory() already proved the storage endpoint in this exact occurrence.
    Operation *storage = terminal.wiring->states[**declaration];
    if (failed(budget.debit(1, entry.module)))
      return failure();
    auto found = stateIndex.find({*occurrence, storage});
    if (found != stateIndex.end()) {
      const auto &state = states[found->second];
      if (failed(payScope(state.scope, budget, entry.module)) ||
          failed(payScope(*scope, budget, entry.module)))
        return failure();
      if (state.storage == storage &&
          sameScope(state.scope, *scope)) {
        if (failed(charge(budget, entry.module, 1,
                          sizeof(std::pair<decltype(key), size_t>) + 64)))
          return failure();
        stateTargetProofs.try_emplace(key, found->second);
        return found->second;
      }
    }
    return entry.module->emitOpError()
           << "transaction route target has no actual inventoried owner";
  }
  LogicalResult boundary(Value value, const HardwareIdentityScope &scope,
                         SmallVectorImpl<HardwareIdentityEndpoint> &out) {
    if (failed(charge(budget, valueSite(value), 1,
                      sizeof(HardwareIdentityEndpoint))))
      return failure();
    auto endpoint = makeIdentityEndpoint(value, scope, analysis, budget);
    if (failed(endpoint))
      return failure();
    out.push_back(std::move(*endpoint));
    return success();
  }
  LogicalResult inventory() {
    for (auto [occurrenceOrdinal, entry] : llvm::enumerate(occurrences)) {
      auto prepared = validation.prepare(entry.module, entry.bindings);
      if (failed(prepared))
        return failure();
      if (entry.wiring) {
        if (!*prepared)
          return entry.module->emitOpError()
                 << "transaction inventory lacks prepared boundaries";
        for (Operation *storage : entry.wiring->states) {
          if (failed(charge(budget, entry.module, 1, sizeof(State))))
            return failure();
          auto scope = copyScope(entry.scope, budget, entry.module);
          if (failed(scope) || failed(budget.debit(1, entry.module)))
            return failure();
          auto payload =
              analysis.resolveType(storage->getResult(0).getType(),
                                   entry.bindings, entry.module);
          if (failed(payload))
            return failure();
          states.push_back({std::move(*scope),
                            storage,
                            *payload,
                            {},
                            {},
                            {},
                            {},
                            {},
                            false, {}, false, {}, {}});
          if (failed(bindStateEndpoint(states.back().endpoint, storage,
                                       entry.module, entry.bindings, analysis, budget)))
            return failure();
          std::pair<size_t, Operation *> key{occurrenceOrdinal, storage};
          if (stateIndex.contains(key))
            return storage->emitOpError()
                   << "duplicate state terminal in actual occurrence";
          if (failed(charge(budget, storage, 1,
                            sizeof(std::pair<decltype(key), size_t>) + 64)))
            return failure();
          stateIndex.try_emplace(key, states.size() - 1);
        }
      }
      if (*prepared) {
        if (failed((*prepared)->verifyFor(entry.module, entry.bindings, budget)))
          return failure();
        // Preparation already resolved these exact definition-local values and
        // payload types under the complete bindings. Rebase only their scopes:
        // each physical occurrence still owns a separately charged stop record.
        for (const auto &endpoint : (*prepared)->getBoundaries()) {
          Operation *site = valueSite(endpoint.value);
          if (failed(charge(budget, site, 1, sizeof(HardwareIdentityEndpoint))))
            return failure();
          auto scope = copyScope(entry.scope, budget, site);
          if (failed(scope)) return failure();
          stops.push_back({endpoint.value, std::move(*scope), endpoint.resolvedType});
        }
        continue;
      }
      // Non-sampled check suffixes are also immutable identity boundaries.
      for (auto rule : entry.module->getRegion(0).front().getOps<RuleOp>()) {
        if (rule->hasAttr("ac.sampled_admission"))
          continue;
        auto required = rule->getAttrOfType<ArrayAttr>("ac.required_checks");
        if (!required)
          continue;
        if (required.size() > rule->getNumResults() / 2)
          return rule->emitOpError() << "check suffix is outside Rule results";
        uint64_t first = rule->getNumResults() - 2 * required.size();
        for (uint64_t ordinal = first; ordinal < rule->getNumResults();
             ++ordinal)
          if (failed(boundary(rule->getResult(ordinal), entry.scope, stops)))
            return failure();
      }
    }
    return success();
  }
  HardwareIdentityStopPolicy policy() const {
    return {HardwareIdentityTraversal::OrdinaryInstances, stops};
  }
  FailureOr<HardwareIdentityEndpoint>
  normal(Value value, const HardwareIdentityScope &scope) {
    if (!identity) {
      if (failed(charge(budget, valueSite(value), 1, sizeof(IdentityMemo))))
        return failure();
      for (const auto &stop : stops)
        if (failed(payScope(stop.scope, budget, valueSite(value))))
          return failure();
      identity.emplace(analysis, budget, policy());
    }
    return identity->normalize(value, scope);
  }
  FailureOr<unsigned> actualClock(const HardwareIdentityEndpoint &endpoint,
                                  const HardwareDomainOccurrence &base) {
    Value value = endpoint.value;
    auto argument = dyn_cast<BlockArgument>(value);
    auto owner =
        dyn_cast<ModuleOp>(value.getParentBlock()->getParentOp());
    if (!owner)
      return failure();
    SmallVector<DictionaryAttr> path(base.instancePath);
    for (auto instance : endpoint.scope.path)
      path.push_back(instance.getOccurrence());
    for (auto [index, actual] : llvm::enumerate(domainPlan->occurrences)) {
      if (failed(budget.debit(1 + path.size(), owner)))
        return failure();
      if (actual.definition != owner || !llvm::equal(actual.instancePath, path))
        continue;
      if (domainPlan->clockSources) {
        if (failed(budget.debit(256 + domainPlan->clockSources->sources.size(),
                                owner)))
          return failure();
        return resolveHardwareClockSource(*domainPlan->clockSources,
                                          endpoint.value, index);
      }
      if (!argument)
        return failure();
      auto clock = actual.inputClocks.find(argument.getArgNumber());
      if (clock == actual.inputClocks.end())
        return failure();
      return clock->second;
    }
    return failure();
  }
  LogicalResult equalClocks(const HardwareIdentityEndpoint &left,
                            const HardwareIdentityEndpoint &right) {
    if (sameEndpoint(left, right)) return success();
    if (!effectProofCache.namedDomains || left.scope.root != right.scope.root)
      return failure();
    if (!domainPlan) {
      auto plan = getHardwareDomainPlan(analysis.getPackage());
      if (failed(plan)) return failure();
      domainPlan = std::move(*plan);
    }
    // A template's distinct clock arguments may alias in an actual instance.
    // Correlate both endpoints under each occurrence of their common root;
    // comparing sets or selecting one occurrence would lose instance identity.
    auto resolve =
        [&](const HardwareIdentityEndpoint &endpoint,
            const HardwareDomainOccurrence &base) -> FailureOr<unsigned> {
      return actualClock(endpoint, base);
    };
    bool matched = false;
    for (const auto &base : domainPlan->occurrences) {
      if (failed(budget.debit(1, left.scope.root))) return failure();
      if (base.definition != left.scope.root) continue;
      auto a = resolve(left, base), b = resolve(right, base);
      if (failed(a) || failed(b) || *a != *b) return failure();
      matched = true;
    }
    return success(matched);
  }
  LogicalResult typeMatches(const HardwareIdentityEndpoint &endpoint, Type type,
                            Operation *site) {
    if (!areEquivalentHardwareTypes(endpoint.resolvedType, type))
      return site->emitOpError()
             << "transaction candidate/route payload differs from actual state";
    return success();
  }
  LogicalResult privateRoute(Value value, const HardwareIdentityScope &scope,
                             size_t state, PrivateRoute::Kind kind,
                             Operation *terminal = nullptr,
                             unsigned operand = 0) {
    if (failed(charge(budget, valueSite(value), 1, sizeof(PrivateRoute))))
      return failure();
    auto endpoint = makeIdentityEndpoint(value, scope, analysis, budget);
    if (failed(endpoint))
      return failure();
    privateRoutes.push_back(
        {std::move(*endpoint), state, kind, terminal, operand});
    return success();
  }
  LogicalResult effectDomain(const Occurrence &entry,
                             const ResolvedSourceEffectOwner &logical,
                             const HardwareIdentityEndpoint &clock,
                             const HardwareIdentityEndpoint &reset,
                             Operation *terminal, RuleOp endpointRule = {}) {
    auto receiver = copyScope(entry.scope, budget, terminal);
    if (failed(receiver) || failed(charge(budget, terminal, logical.path.size(),
                                          sizeof(InstanceOp))))
      return failure();
    receiver->path.append(logical.path.begin(), logical.path.end());
    if (effectProofCache.namedDomains) {
      if (!domainPlan) {
        auto plan = getHardwareDomainPlan(analysis.getPackage());
        if (failed(plan)) return failure();
        domainPlan = std::move(*plan);
      }
      bool resourceEndpointContext = false;
      if (endpointRule) {
        auto effects = getAsyncFIFOEndpointEffects(endpointRule);
        if (failed(effects)) return failure();
        resourceEndpointContext = !effects->empty();
        for (const auto &effect : *effects) {
          auto effectClock = normal(effect.clock, entry.scope);
          if (failed(effectClock) || failed(equalClocks(*effectClock, clock)))
            return terminal->emitOpError("resource endpoint sampling differs from actual effect clock");
        }
      }
      SmallVector<DictionaryAttr> relativePath;
      for (auto instance : receiver->path) relativePath.push_back(instance.getOccurrence());
      auto defaultName = logical.terminal->getAttrOfType<StringAttr>("ac.default_domain");
      auto argument = dyn_cast<BlockArgument>(clock.value);
      if (clock.scope.root != receiver->root ||
          (!domainPlan->clockSources &&
           (!argument ||
            argument.getOwner()->getParentOp() != clock.scope.root ||
            !clock.scope.path.empty())))
        return terminal->emitOpError("sampled effect clock lacks a definition-relative clock argument identity");
      bool matched = false;
      for (const auto &rootOccurrence : domainPlan->occurrences) {
        if (rootOccurrence.definition != receiver->root) continue;
        auto resolvedClock = actualClock(clock, rootOccurrence);
        if (failed(resolvedClock))
          return terminal->emitOpError("sampled effect clock is not a bound domain clock input");
        SmallVector<DictionaryAttr> actualPath(rootOccurrence.instancePath);
        actualPath.append(relativePath);
        bool ownerFound = false;
        for (const auto &owner : domainPlan->occurrences) {
          if (owner.definition != logical.terminal || !llvm::equal(owner.instancePath, actualPath)) continue;
          ownerFound = true;
          auto rootKind = logical.terminal->getAttrOfType<StringAttr>("ac.root_kind");
          bool system = rootKind && rootKind.getValue() == "system";
          bool matches = false;
          if (system || resourceEndpointContext)
            for (const auto &binding : owner.clocks)
              matches |= binding.second == *resolvedClock;
          else if (defaultName && owner.clocks.count(defaultName.getValue()))
            matches =
                owner.clocks.lookup(defaultName.getValue()) == *resolvedClock;
          if (!matches)
            return terminal->emitOpError("sampled effect owner has a different actual clock domain");
        }
        if (!ownerFound) return terminal->emitOpError("sampled effect owner occurrence is outside the resolved domain tree");
        matched = true;
      }
      if (!matched) return terminal->emitOpError("sampled effect template has no selected actual domain binding");
      return success();
    }
    auto domain =
        logical.terminal->getAttrOfType<DictionaryAttr>("ac.domain_inputs");
    auto clk = domain ? index(domain, "clock", terminal)
                      : FailureOr<int64_t>(failure());
    auto rst = domain ? index(domain, "reset", terminal)
                      : FailureOr<int64_t>(failure());
    if (failed(clk) || failed(rst) ||
        !logical.terminal->getRegion(0).hasOneBlock() ||
        *clk >= logical.terminal->getRegion(0).front().getNumArguments() ||
        *rst >= logical.terminal->getRegion(0).front().getNumArguments())
      return terminal->emitOpError() << "sampled effect logical owner requires "
                                        "declared clock/reset domain";
    auto receiverClock = normal(
        logical.terminal->getRegion(0).front().getArgument(*clk), *receiver);
    auto receiverReset = normal(
        logical.terminal->getRegion(0).front().getArgument(*rst), *receiver);
    if (failed(receiverClock) || failed(receiverReset))
      return failure();
    if (!sameEndpoint(*receiverClock, clock) ||
        !sameEndpoint(*receiverReset, reset))
      return terminal->emitOpError()
             << "sampled effect receiver domain differs from actual writer "
                "physical clock/reset";
    return success();
  }
  FailureOr<EffectTerminalIndex *> effectTerminals(const Occurrence &entry) {
    for (auto &index : effectProofCache.terminals) {
      if (failed(budget.debit(1, entry.module)))
        return failure();
      if (index.definition != entry.module)
        continue;
      if (failed(budget.debit(SourceCheckBudget::add(
                                  SourceCheckBudget::bindings(index.bindings),
                                  SourceCheckBudget::bindings(entry.bindings)),
                              entry.module)))
        return failure();
      if (sameHardwareBindings(index.bindings, entry.bindings))
        return &index;
    }
    if (failed(charge(budget, entry.module, 1, sizeof(EffectTerminalIndex))) ||
        failed(budget.debit(SourceCheckBudget::bindings(entry.bindings),
                            entry.module)))
      return failure();
    EffectTerminalIndex index{entry.module, entry.bindings, {}, {}};
    for (auto &operation : entry.module->getRegion(0).front()) {
      if (failed(budget.debit(1, &operation)))
        return failure();
      if (auto expect = dyn_cast<SourceExpectOp>(operation)) {
        auto id = expect->getAttrOfType<DictionaryAttr>("ac.check_id");
        if (!id)
          continue;
        if (failed(payAttribute(id, budget, expect)) ||
            failed(verifyCheckID(id, [&] { return expect->emitOpError(); })) ||
            failed(
                verifySourceExpectOperation(analysis, expect, entry.bindings)))
          return failure();
        for (const auto &[prior, terminal] : index.checks) {
          if (failed(budget.debit(1, expect)))
            return failure();
          if (prior == id)
            return expect->emitOpError()
                   << "duplicate expect for source CheckID";
        }
        if (failed(charge(budget, expect, 1,
                          sizeof(std::pair<DictionaryAttr, SourceExpectOp>))))
          return failure();
        index.checks.push_back({id, expect});
        continue;
      }
      auto observe = dyn_cast<SourceObserveOp>(operation);
      if (!observe)
        continue;
      auto id = observe->getAttrOfType<DictionaryAttr>("ac.observation_id");
      if (!id)
        continue;
      if (failed(payAttribute(id, budget, observe)) ||
          failed(
              verifyObservationID(id, [&] { return observe->emitOpError(); })))
        return failure();
      for (const auto &[prior, terminal] : index.observations) {
        if (failed(budget.debit(1, observe)))
          return failure();
        if (prior == id)
          return observe->emitOpError()
                 << "duplicate terminal for source ObservationID";
      }
      if (failed(charge(budget, observe, 1,
                        sizeof(std::pair<DictionaryAttr, SourceObserveOp>))))
        return failure();
      index.observations.push_back({id, observe});
    }
    effectProofCache.terminals.push_back(std::move(index));
    return &effectProofCache.terminals.back();
  }
  FailureOr<SourceExpectOp> checkTerminal(EffectTerminalIndex &index,
                                          DictionaryAttr id, Operation *site) {
    for (const auto &[candidate, terminal] : index.checks) {
      if (failed(budget.debit(1, site)))
        return failure();
      if (candidate == id)
        return terminal;
    }
    return site->emitOpError() << "sampled check has no matching expect";
  }
  FailureOr<SourceObserveOp> observationTerminal(EffectTerminalIndex &index,
                                                 DictionaryAttr id,
                                                 Operation *site) {
    for (const auto &[candidate, terminal] : index.observations) {
      if (failed(budget.debit(1, site)))
        return failure();
      if (candidate == id)
        return terminal;
    }
    return site->emitOpError()
           << "sampled observation has no matching terminal";
  }
  FailureOr<const ResolvedSourceEffectOwner *> effectOwner(
      const Occurrence &entry, RuleOp rule, Operation *terminal,
      ArrayAttr invocation,
      llvm::function_ref<FailureOr<ResolvedSourceEffectOwner>()> resolve) {
    for (const auto &proof : effectProofCache.owners) {
      if (failed(budget.debit(1, terminal)))
        return failure();
      if (proof.definition != entry.module || proof.rule != rule ||
          proof.terminal != terminal || proof.invocation != invocation)
        continue;
      if (failed(budget.debit(SourceCheckBudget::add(
                                  SourceCheckBudget::bindings(proof.bindings),
                                  SourceCheckBudget::bindings(entry.bindings)),
                              terminal)))
        return failure();
      if (sameHardwareBindings(proof.bindings, entry.bindings))
        return &proof.owner;
    }
    auto owner = resolve();
    if (failed(owner) ||
        failed(charge(budget, terminal, 1, sizeof(EffectOwnerProof))) ||
        failed(budget.debit(SourceCheckBudget::bindings(entry.bindings),
                            terminal)))
      return failure();
    effectProofCache.owners.push_back({entry.module, entry.bindings, rule,
                                       terminal, invocation,
                                       std::move(*owner)});
    return &effectProofCache.owners.back().owner;
  }
  LogicalResult checkOwner(const Occurrence &entry, DictionaryAttr id,
                           ArrayAttr invocation, DictionaryAttr location,
                           RuleOp rule, Operation *terminal,
                           const HardwareIdentityEndpoint &clock,
                           const HardwareIdentityEndpoint &reset) {
    // Registration and invocation determine the logical receiver independently
    // of an individual check site. The immutable invocation cache already owns
    // that complete receiver descent under these exact definition bindings.
    // Reuse it across sibling checks, while authenticating each new site's
    // origin/span and every physical occurrence's actual clock/reset below.
    for (const auto &proof : effectProofCache.owners) {
      if (failed(budget.debit(1, terminal)))
        return failure();
      if (proof.definition != entry.module || proof.rule != rule ||
          proof.invocation != invocation)
        continue;
      if (failed(budget.debit(SourceCheckBudget::add(
                                  SourceCheckBudget::bindings(proof.bindings),
                                  SourceCheckBudget::bindings(entry.bindings)),
                              terminal)))
        return failure();
      if (!sameHardwareBindings(proof.bindings, entry.bindings))
        continue;
      if (proof.terminal != terminal) {
        auto site = id.getAs<DictionaryAttr>("check");
        auto error = [&] { return terminal->emitOpError(); };
        if (failed(payAttribute(site, budget, terminal)) ||
            failed(payAttribute(location, budget, terminal)) ||
            failed(verifyOccurrence(site, error)) ||
            failed(verifySourceSpan(location, error)) ||
            failed(budget.debit(2, terminal)) ||
            failed(verifyOriginDefinition(
                site, FlatSymbolRefAttr::get(proof.owner.terminal->getAttrOfType<StringAttr>("sym_name")),
                "source effect site", error)))
          return failure();
        auto sourceOwner = proof.owner.terminal->getAttrOfType<DictionaryAttr>(
            "source_owner");
        if (failed(verifySourceEffectSpan(
                analysis, sourceOwner, invocation, location, terminal,
                [&](uint64_t cost, Operation *site) { return budget.debit(cost, site); })))
          return failure();
      }
      return effectDomain(entry, proof.owner, clock, reset, terminal, rule);
    }
    auto logical = effectOwner(entry, rule, terminal, invocation, [&] {
      return resolveSourceEffectOwner(analysis, entry.module, entry.bindings,
                                      id.getAs<DictionaryAttr>("registration"),
                                      id.getAs<DictionaryAttr>("check"),
                                      invocation, location, terminal,
                                      [&](uint64_t cost, Operation *site) {
                                        return budget.debit(cost, site);
                                      });
    });
    if (failed(logical))
      return failure();
    return effectDomain(entry, **logical, clock, reset, terminal, rule);
  }
  LogicalResult allowUse(const HardwareIdentityScope &scope, Operation *operation,
                         unsigned operand, size_t state, PrivateRoute::Kind kind) {
    auto occurrence = occurrenceFor(scope);
    if (failed(occurrence) || failed(budget.debit(1, operation))) return failure();
    allowedUses.emplace(*occurrence, operation, operand, state, kind);
    return success();
  }

#include "HardwareWriteDomainProof.inc"

  using IndexedWriteEndpoints =
      std::pair<HardwareIdentityEndpoint, HardwareIdentityEndpoint>;

  // Both producers retain the same raw ancestry/assignment path. Compare its
  // complete canonical tree; a false factor never erases a reached index use.
  FailureOr<bool> sameRequiredWritePath(
      const HardwareIdentityEndpoint &actual,
      const HardwareIdentityEndpoint &expected, Operation *site,
      unsigned depth = 0) {
    if (depth > 128)
      return site->emitOpError() << "indexed required-use raw path exceeds the structural depth bound";
    if (failed(charge(budget, site, 1,
                      2 * sizeof(HardwareIdentityEndpoint *) + sizeof(unsigned))) ||
        failed(payScope(actual.scope, budget, site)) ||
        failed(payScope(expected.scope, budget, site))) return failure();
    if (sameEndpoint(actual, expected)) return true;
    if (!sameScope(actual.scope, expected.scope) ||
        !areEquivalentHardwareTypes(actual.resolvedType, expected.resolvedType))
      return false;
    auto a = literal(actual, analysis, budget),
         e = literal(expected, analysis, budget);
    if (failed(a) || failed(e)) return failure();
    if (a->has_value() || e->has_value())
      return a->has_value() && e->has_value() && **a == **e;
    auto actualAnd = actual.value.getDefiningOp<BitsBinaryOp>();
    auto expectedAnd = expected.value.getDefiningOp<BitsBinaryOp>();
    if (actualAnd && expectedAnd && actualAnd.getOpcode() == "and" &&
        expectedAnd.getOpcode() == "and") {
      auto al = normal(actualAnd.getLhs(), actual.scope),
           el = normal(expectedAnd.getLhs(), expected.scope);
      if (failed(al) || failed(el)) return failure();
      auto left = sameRequiredWritePath(*al, *el, site, depth + 1);
      if (failed(left) || !*left) return left;
      auto ar = normal(actualAnd.getRhs(), actual.scope),
           er = normal(expectedAnd.getRhs(), expected.scope);
      if (failed(ar) || failed(er)) return failure();
      return sameRequiredWritePath(*ar, *er, site, depth + 1);
    }
    auto actualNot = actual.value.getDefiningOp<BitsUnaryOp>();
    auto expectedNot = expected.value.getDefiningOp<BitsUnaryOp>();
    if (actualNot && expectedNot && actualNot.getOpcode() == "not" &&
        expectedNot.getOpcode() == "not") {
      auto ai = normal(actualNot.getInput(), actual.scope),
           ei = normal(expectedNot.getInput(), expected.scope);
      if (failed(ai) || failed(ei)) return failure();
      return sameRequiredWritePath(*ai, *ei, site, depth + 1);
    }
    return false;
  }

  LogicalResult indexedWriteRequirements(
      const SampledAdmissionView &sampled, const HardwareIdentityScope &scope,
      ArrayRef<std::optional<IndexedWriteEndpoints>> domains) {
    // Total-availability lowering intentionally omits all required-use rows.
    if (sampled.requirements.empty()) return success();
    auto isIndex = [&](const SampledValueRequirement &requirement)
        -> FailureOr<bool> {
      if (failed(budget.debit(1, sampled.rule))) return failure();
      auto kind = requirement.kind.getValue();
      if ((kind == "state_write" && requirement.operand > 2) ||
          (kind == "formal_write" && requirement.operand > 3))
        return sampled.rule->emitOpError() << "indexed write requirement exceeds the admitted single address";
      return (kind == "state_write" && requirement.operand == 2) ||
             (kind == "formal_write" && requirement.operand == 3);
    };
    uint64_t next = 0;
    // Slots preserve the original whole-writer domain ordinal, including
    // interleaved owners and writes overwritten by later source statements.
    for (const auto &domain : domains) {
      if (failed(budget.debit(1, sampled.rule))) return failure();
      if (!domain) continue;
      bool found = false;
      while (next < sampled.requirements.size()) {
        auto index = isIndex(sampled.requirements[next]);
        if (failed(index)) return failure();
        if (*index) { found = true; break; }
        ++next;
      }
      if (!found)
        return sampled.rule->emitOpError() << "indexed write domain lacks its ordered required-use witness";
      const auto &requirement = sampled.requirements[next++];
      auto payload = normal(requirement.operation->getOperand(0), scope);
      auto path = normal(requirement.operation->getOperand(2), scope);
      if (failed(payload) || failed(path) ||
          failed(payScope(domain->first.scope, budget, sampled.rule)))
        return failure();
      auto samePath = sameRequiredWritePath(*path, domain->second, sampled.rule);
      if (failed(samePath)) return failure();
      if (!sameEndpoint(*payload, domain->first) || !*samePath)
        return sampled.rule->emitOpError() << "indexed write required-use address or raw path differs from actual selected write";
    }
    for (; next < sampled.requirements.size(); ++next) {
      auto index = isIndex(sampled.requirements[next]);
      if (failed(index)) return failure();
      if (*index)
        return sampled.rule->emitOpError() << "indexed write requirement lacks its ordered actual domain";
    }
    return success();
  }

  FailureOr<const SampledAdmissionView *>
  writerAdmission(const Occurrence &entry, RuleOp rule) {
    PrefixIndexKey key{rule.getOperation(),
                       static_cast<uint64_t>(&entry - occurrences.data())};
    if (failed(budget.debit(orderedLookupCost(writerAdmissions.size()), rule)))
      return failure();
    auto position = writerAdmissions.lower_bound(key);
    if (position != writerAdmissions.end() && position->first == key)
      return position->second;
    const SampledAdmissionView *sampled = nullptr;
    for (const auto &proof : effectProofCache.admissions) {
      if (failed(budget.debit(1, rule))) return failure();
      if (proof->definition != entry.module || proof->rule != rule) continue;
      if (failed(budget.debit(SourceCheckBudget::add(SourceCheckBudget::bindings(proof->bindings),
                                                    SourceCheckBudget::bindings(entry.bindings)), rule)))
        return failure();
      if (sameHardwareBindings(proof->bindings, entry.bindings)) {
        sampled = &proof->sampled; break;
      }
    }
    if (!sampled) {
      auto parsed = validation.verify(rule, entry.bindings);
      if (failed(parsed) || failed(charge(budget, rule, 1,
            sizeof(BoundWriterAdmission) + sizeof(std::unique_ptr<BoundWriterAdmission>))) ||
          failed(budget.debit(SourceCheckBudget::bindings(entry.bindings), rule))) return failure();
      auto proof = std::make_unique<BoundWriterAdmission>(BoundWriterAdmission{
          entry.module, entry.bindings, rule, std::move(*parsed)});
      sampled = &proof->sampled;
      effectProofCache.admissions.push_back(std::move(proof));
    }
    if (failed(charge(budget, rule, 1,
                      sizeof(decltype(writerAdmissions)::value_type) + 4 * sizeof(void *)))) return failure();
    writerAdmissions.emplace_hint(position, key, sampled);
    return sampled;
  }
  FailureOr<bool> guardedResultCapture(const Occurrence &entry,
      const TransactionWriterView &producer, size_t producerOccurrence,
      RuleOp consumer, unsigned capture, ArrayRef<StringAttr> captureFields) {
    if ((consumer == producer.rule &&
         size_t(&entry - occurrences.data()) == producerOccurrence) ||
        consumer->getParentOp() != entry.module ||
        consumer->hasAttr("ac.registration_path"))
      return false;
    const TransactionWriterView *writer = nullptr;
    if (entry.wiring)
      for (const auto &candidate : entry.wiring->writers) {
        if (failed(budget.debit(1, consumer))) return failure();
        if (candidate.rule == consumer) writer = &candidate;
      }
    if (capture >= consumer.getNumOperands()) return false;
    auto admission = writerAdmission(entry, consumer);
    if (failed(admission)) return failure();
    const auto &view = **admission;
    auto &body = consumer.getBody().front();
    Value payload = body.getArgument(capture);
    if (payload.use_empty())
      return true;
    auto isOne = [&](Value value) -> FailureOr<bool> {
      auto endpoint = normal(value, entry.scope);
      if (failed(endpoint)) return failure();
      auto known = literal(*endpoint, analysis, budget);
      if (failed(known)) return failure();
      return known->value_or(false);
    };
    auto samePath = [](SampledPathRef left, SampledPathRef right) {
      return left.selectionControl == right.selectionControl &&
             (!left.selectionControl || left.whenTrue == right.whenTrue);
    };
    auto matchesPath = [&](Value value, SampledPathRef path) -> FailureOr<bool> {
      if (!path.selectionControl)
        return isOne(value);
      while (path.selectionControl) {
        if (*path.selectionControl >= view.controls.size() || failed(budget.debit(1, consumer)))
          return failure();
        const auto &selection = view.controls[*path.selectionControl];
        Value predicate = value;
        if (selection.executionPath.selectionControl) {
          auto pair = value.getDefiningOp<BitsBinaryOp>();
          if (!pair || pair.getOpcode() != "and") return false;
          value = pair.getLhs();
          predicate = pair.getRhs();
        }
        auto compare = predicate.getDefiningOp<BitsCompareOp>();
        if (!compare || compare.getPredicate() != "case_eq") return false;
        auto actual = normal(compare.getLhs(), entry.scope);
        auto expected = normal(selection.raw, entry.scope);
        auto level = normal(compare.getRhs(), entry.scope);
        if (failed(actual) || failed(expected) || failed(level)) return failure();
        auto known = literal(*level, analysis, budget);
        if (failed(known)) return failure();
        if (!sameEndpoint(*actual, *expected) || !*known || **known != path.whenTrue)
          return false;
        path = selection.executionPath;
      }
      return true;
    };
    auto matchesIndexedPath = [&](Value value, const SampledValueRequirement &use)
        -> FailureOr<bool> {
      SmallVector<Value> factors;
      while (auto pair = value.getDefiningOp<BitsBinaryOp>()) {
        if (pair.getOpcode() != "and")
          break;
        if (failed(budget.debit(1, consumer)))
          return failure();
        factors.push_back(pair.getRhs());
        value = pair.getLhs();
      }
      auto initial = isOne(value);
      if (failed(initial) || !*initial)
        return initial;
      SmallVector<std::pair<Value, bool>> branches;
      for (auto path = view.controls[use.control].executionPath;
           path.selectionControl;) {
        if (failed(budget.debit(1, consumer)))
          return failure();
        const auto &branch = view.controls[*path.selectionControl];
        branches.emplace_back(branch.raw, path.whenTrue);
        path = branch.executionPath;
      }
      if (factors.size() <= branches.size())
        return false;
      auto guards = factors.size() - branches.size() - 1;
      auto end = isOne(factors[guards]);
      if (failed(end) || !*end)
        return end;
      for (Value guard : ArrayRef<Value>(factors).take_front(guards)) {
        if (failed(budget.debit(use.control, consumer)))
          return failure();
        if (llvm::none_of(ArrayRef<SampledControlView>(view.controls)
                             .take_front(use.control),
                         [&](const SampledControlView &control) {
              return control.kind == SampledControlKind::OrderedGuard &&
                     !control.executionPath.selectionControl &&
                     control.invocation.empty() && control.raw == guard;
            }))
          return false;
      }
      for (auto [factor, branch] : llvm::zip_equal(
               ArrayRef<Value>(factors).drop_front(guards + 1),
               llvm::reverse(branches))) {
        Value actual = factor;
        if (!branch.second) {
          auto negated = actual.getDefiningOp<BitsUnaryOp>();
          if (!negated || negated.getOpcode() != "not")
            return false;
          actual = negated.getInput();
        }
        if (actual != branch.first)
          return false;
      }
      return true;
    };
    auto capturedAvailability = [&](Value root) -> FailureOr<bool> {
      SmallVector<Value> pending{root};
      llvm::DenseSet<Value> visited;
      while (!pending.empty()) {
        Value value = pending.pop_back_val();
        if (failed(budget.debit(1, consumer))) return failure();
        if (!visited.insert(value).second) continue;
        if (auto argument = dyn_cast<BlockArgument>(value)) {
          if (argument.getOwner() != &body) return false;
          continue;
        }
        Operation *producer = value.getDefiningOp();
        if (!producer || producer->getParentOp() != consumer)
          return false;
        if (auto conjunction = dyn_cast<BitsBinaryOp>(producer);
            conjunction && conjunction.getOpcode() == "and") {
          llvm::append_range(pending, conjunction->getOperands());
        } else if (auto select = dyn_cast<BitsSelectOp>(producer)) {
          // The raw selector is authenticated against the payload SSA by
          // verifyHardwareValueAvailability, together with both validity arms.
          pending.append({select.getTrueValue(), select.getFalseValue()});
        } else if (isa<BitsConstantOp, BitsConstant4Op>(producer)) {
          auto one = isOne(value);
          if (failed(one) || !*one)
            return one;
        } else {
          return false;
        }
      }
      return true;
    };
    // Admission parsing authenticated these prefix outputs. Track their
    // selection operators separately from ordinary data computation, and
    // stop at raw controls: those still need their own payload witness.
    llvm::DenseSet<unsigned> prefixSlots;
    if (llvm::any_of(view.requirements, [](const auto &requirement) {
          return requirement.kind.getValue() == "branch";
        })) {
      SmallVector<Value> prefixes;
      auto prefix = [&](unsigned slot) {
        if (prefixSlots.insert(slot).second)
          prefixes.push_back(body.getTerminator()->getOperand(slot));
      };
      prefix(view.fireResult);
      llvm::DenseSet<Value> rawInputs;
      for (const auto &control : view.controls) {
        if (failed(budget.debit(1, consumer))) return failure();
        prefix(control.reachedResult);
        rawInputs.insert(control.raw);
      }
      for (const auto &check : view.bodyChecks) prefix(check.pathResult);
      for (const auto &observation : view.observations) prefix(observation.pathResult);
      if (writer)
        for (const auto &candidate : writer->candidates) prefix(candidate.enableIndex);
      llvm::DenseSet<Value> visited;
      while (!prefixes.empty()) {
        Value value = prefixes.pop_back_val();
        if (failed(budget.debit(1, consumer))) return failure();
        if (rawInputs.contains(value) || !visited.insert(value).second) continue;
        auto *op = value.getDefiningOp();
        if (!op || op->getParentOp() != consumer) continue;
        if (!isa<BitsSelectOp>(op) && !isStrictBitsOperation(op)) continue;
        llvm::append_range(prefixes, op->getOperands());
      }
    }

    // A checked data consumer may use an unavailable capture only through
    // the exact statement and payload certified by its requirement.
    auto wholeValueMerge = [](Operation *operation) -> ValueMergeOp {
      auto merge = dyn_cast_or_null<ValueMergeOp>(operation);
      if (merge && merge.getGuards().size() == 1 &&
          merge.getValues().size() == 1 && merge.getPaths().size() == 1 &&
          cast<ArrayAttr>(merge.getPaths()[0]).empty())
        return merge;
      return {};
    };
    llvm::DenseSet<Operation *> dataRequirements;
    llvm::DenseSet<unsigned> dataSlots;
    llvm::DenseSet<Value> dataValues;
    llvm::DenseSet<Operation *> computations;
    DenseMap<Value, SmallVector<FieldPath>> propagated;
    SmallVector<std::pair<Value, FieldPath>> work;
    work.emplace_back(payload, FieldPath(captureFields.begin(), captureFields.end()));
    dataValues.insert(payload);
    while (!work.empty()) {
      auto [value, path] = work.pop_back_val();
      auto &paths = propagated[value];
      if (failed(budget.debit(1 + path.size() * (1 + paths.size()) + paths.size(), consumer)))
        return failure();
      if (llvm::is_contained(paths, path))
        continue;
      paths.push_back(path);
      for (OpOperand &use : value.getUses()) {
        Operation *user = use.getOwner();
        if (failed(budget.debit(1, user))) return failure();
        if (user->getParentOp() != consumer)
          continue;
        if (auto get = dyn_cast<StructGetOp>(user)) {
          computations.insert(user);
          if (path.empty() || path.front() == get.getFieldAttr()) {
            auto rest = ArrayRef<StringAttr>(path).drop_front(path.empty() ? 0 : 1);
            dataValues.insert(get.getResult());
            work.emplace_back(get.getResult(), FieldPath(rest.begin(), rest.end()));
          }
          continue;
        }
        if (auto create = dyn_cast<StructCreateOp>(user)) {
          auto shape = analysis.lookupStruct(create.getResult().getType());
          if (!shape || use.getOperandNumber() >= shape.getFields().size())
            return false;
          auto field = cast<DictionaryAttr>(shape.getFields()[use.getOperandNumber()])
                           .getAs<StringAttr>("name");
          FieldPath fieldPath{field};
          fieldPath.append(path);
          computations.insert(user);
          dataValues.insert(create.getResult());
          work.emplace_back(create.getResult(), std::move(fieldPath));
          continue;
        }
        if (auto merge = wholeValueMerge(user)) {
          computations.insert(user);
          dataValues.insert(merge.getNext());
          work.emplace_back(merge.getNext(), path);
          if (use.getOperandNumber() == 1 && !merge->getResult(1).use_empty()) {
            dataValues.insert(merge->getResult(1));
            work.emplace_back(merge->getResult(1), FieldPath{});
          }
          continue;
        }
        if (!path.empty() ||
            (!isStrictBitsOperation(user) && !isa<BitsSelectOp>(user)))
          continue;
        computations.insert(user);
        for (Value result : user->getResults()) {
          dataValues.insert(result);
          work.emplace_back(result, FieldPath{});
        }
      }
    }
    auto *terminator = body.getTerminator();
    llvm::DenseSet<Value> admittedPredicates;
    for (const auto &requirement : view.requirements) {
      auto operation = requirement.operation;
      Value requiredPayload = operation.getPayload();
      if (!dataValues.contains(requiredPayload))
        continue;
      auto kind = requirement.kind.getValue();
      bool memoryArgument = kind == "memory_argument" &&
                            !analysis.getPackage()->hasAttr("ac.routed_contract");
      if (kind != "state_write" && kind != "call_argument" && kind != "return" && kind != "log" &&
          kind != "assert" && kind != "branch" && !memoryArgument)
        continue;
      if (failed(budget.debit(1, consumer))) return failure();
      const auto &control = view.controls[requirement.control];
      auto available = capturedAvailability(operation.getAvailability());
      bool indexedAddress = kind == "state_write" && requirement.operand == 2;
      // A Memory witness uses the proposal's raw path. The independent
      // proposal proof checks this path and the reached or committing prefix.
      auto reached = memoryArgument ? FailureOr<bool>(true)
          : indexedAddress ? matchesIndexedPath(operation.getPath(), requirement)
                           : matchesPath(operation.getPath(), control.executionPath);
      if (failed(reached) || failed(available)) return failure();
      if (!*reached || !*available ||
          (kind != "state_write" && kind != "call_argument" && !memoryArgument &&
           !control.invocation.empty()) ||
          (kind == "return" && control.executionPath.selectionControl))
        return false;
      bool matched = false;
      if (memoryArgument) {
        for (const auto &proposal : view.memoryProposals) {
          if (failed(budget.debit(1, consumer))) return failure();
          if (proposal.occurrence != requirement.occurrence ||
              proposal.location != requirement.location ||
              requirement.operand >= proposal.arguments.size() ||
              proposal.arguments[requirement.operand] != requiredPayload)
            continue;
          dataSlots.insert(proposal.argumentResults[requirement.operand]);
          matched = true;
        }
      } else if (kind == "call_argument" && !analysis.getPackage()->hasAttr("ac.routed_contract")) {
        matched = true; // The admission parser has checked the actual entry.
      } else if (indexedAddress && writer) {
        // indexedWriteRequirements binds this witness to the exact selected
        // address and mask in the ordered write domains.
        matched = true;
      } else if (kind == "state_write" && requirement.operand == 1 && writer) {
        // A reached write retains its demand after a later write replaces D.
        // A surviving output must still be the exact demanded payload.
        for (const auto &candidate : writer->candidates) {
          if (failed(budget.debit(1, consumer))) return failure();
          Value data = terminator->getOperand(candidate.dataIndex);
          Type type = data.getType();
          auto table = dyn_cast<TableType>(type);
          if (!areEquivalentHardwareTypes(type, requiredPayload.getType()) &&
              !(table && table.getShape().size() == 1 &&
                areEquivalentHardwareTypes(table.getElementType(),
                                           requiredPayload.getType())))
            continue;
          matched = true;
          if (data == requiredPayload && !control.executionPath.selectionControl)
            dataSlots.insert(candidate.dataIndex);
        }
      } else if (kind == "return") {
        uint64_t count = writer ? writer->ordinaryResults : view.fireResult;
        // A discarded return still demands its payload when reached. With no
        // ordinary slots, this witness authorizes only the internal check.
        matched = writer && count == 0;
        if (requirement.operand < count &&
            terminator->getOperand(requirement.operand) == requiredPayload) {
          dataSlots.insert(requirement.operand);
          matched = true;
        }
      } else if (kind == "branch") {
        if (requirement.operand != 0 || requirement.control + 1 >= view.controls.size())
          return false;
        const auto &selection = view.controls[requirement.control + 1];
        matched = selection.kind == SampledControlKind::BranchSelect &&
                  selection.raw == requiredPayload && selection.invocation.empty() &&
                  selection.id.get("check") == requirement.occurrence &&
                  samePath(selection.executionPath, control.executionPath);
        if (matched) {
          dataSlots.insert(selection.rawResult);
          admittedPredicates.insert(requiredPayload);
        }
      } else if (kind == "assert") {
        if (requirement.operand != 0)
          return false;
        for (const auto &check : view.bodyChecks) {
          if (failed(budget.debit(1, consumer)))
            return failure();
          if (check.id.get("check") != requirement.occurrence ||
              !samePath(check.executionPath, control.executionPath) ||
              !check.invocation.empty() || check.condition != requiredPayload)
            continue;
          dataSlots.insert(check.conditionResult);
          matched = true;
        }
      } else if (kind == "log") {
        for (const auto &observation : view.observations) {
          if (failed(budget.debit(1, consumer))) return failure();
          // Bind this demand to the actual ordered observation instance and
          // operand, not merely another equal payload in the Rule's suffix.
          if (observation.id.get("site") != requirement.occurrence ||
              !samePath(observation.executionPath, control.executionPath) ||
              observation.id.getAs<ArrayAttr>("invocation").size() ||
              requirement.operand >= observation.values.size()) continue;
          if (observation.values[requirement.operand] != requiredPayload) continue;
          dataSlots.insert(observation.firstValueResult + requirement.operand);
          matched = true;
        }
      }
      if (!matched) return false;
      dataRequirements.insert(requirement.operation);
    }
    DenseMap<Value, SmallVector<const SampledValueRequirement *>> callCoverage;
    for (const auto &requirement : view.requirements) {
      if (requirement.kind.getValue() != "call_argument" ||
          !dataRequirements.contains(requirement.operation))
        continue;
      auto operation = requirement.operation;
      SmallVector<Value> pending{operation.getPayload()};
      DenseSet<Value> visited;
      while (!pending.empty()) {
        Value value = pending.pop_back_val();
        if (failed(budget.debit(1, consumer)))
          return failure();
        if (!dataValues.contains(value) || !visited.insert(value).second)
          continue;
        callCoverage[value].push_back(&requirement);
        for (Operation *user : value.getUsers())
          if (computations.contains(user))
            llvm::append_range(pending, user->getResults());
      }
    }
    auto coverCallEffect = [&](Value value, ArrayAttr invocation,
                               SampledPathRef path, unsigned slot) -> LogicalResult {
      if (failed(budget.debit(1, consumer)))
        return failure();
      auto found = callCoverage.find(value);
      if (found == callCoverage.end())
        return success();
      for (const auto *requirement : found->second) {
        const auto &control = view.controls[requirement->control];
        size_t callerDepth = control.invocation.size();
        if (failed(budget.debit(callerDepth + 1, consumer)))
          return failure();
        if (callerDepth >= invocation.size() ||
            !llvm::equal(control.invocation, invocation.getValue().take_front(callerDepth)))
          continue;
        auto frame = dyn_cast<DictionaryAttr>(invocation[callerDepth]);
        if (!frame || frame.get("call") != requirement->occurrence)
          continue;
        auto effectPath = path;
        while (!samePath(effectPath, control.executionPath) &&
               effectPath.selectionControl) {
          if (failed(budget.debit(1, consumer)))
            return failure();
          effectPath = view.controls[*effectPath.selectionControl].executionPath;
        }
        if (samePath(effectPath, control.executionPath)) {
          dataSlots.insert(slot);
          break;
        }
      }
      return success();
    };
    // The checked actual is available throughout its authenticated Method
    // invocation. An observation of that actual does not need a second guard.
    if (!callCoverage.empty()) {
      for (const auto &check : view.bodyChecks)
        if (failed(coverCallEffect(check.condition, check.invocation,
                                   check.executionPath, check.conditionResult)))
          return failure();
      for (const auto &observation : view.observations)
        for (auto [index, value] : llvm::enumerate(observation.values))
          if (failed(coverCallEffect(value, observation.id.getAs<ArrayAttr>("invocation"),
                                     observation.executionPath,
                                     observation.firstValueResult + index)))
            return failure();
    }
    // Table updates and candidate merges carry the scalar through an
    // aggregate. Follow the actual candidate expression before permitting
    // a capture use at a row update. Every path that can publish that value
    // must imply a reached demand of the exact replacement operand.
    llvm::DenseSet<OpOperand *> candidateUses;
    SmallVector<std::pair<Value, bool>> selected;
    auto covers = [&](Value value, unsigned writeOperand = 1) -> FailureOr<bool> {
      auto pathCovered = [&](const SampledValueRequirement &requirement)
          -> FailureOr<bool> {
        auto path = view.controls[requirement.control].executionPath;
        while (path.selectionControl) {
          if (failed(budget.debit(selected.size() + 1, consumer)))
            return failure();
          const auto &selection = view.controls[*path.selectionControl];
          if (!llvm::is_contained(selected, std::pair{selection.raw, path.whenTrue}))
            return false;
          path = selection.executionPath;
        }
        return true;
      };
      for (const auto *entry : callCoverage.lookup(value)) {
        auto covered = pathCovered(*entry);
        if (failed(covered) || *covered)
          return covered;
      }
      for (const auto &requirement : view.requirements) {
        if (failed(budget.debit(1, consumer)))
          return failure();
        auto operation = requirement.operation;
        if (!dataRequirements.contains(operation) ||
            requirement.kind.getValue() != "state_write" ||
            requirement.operand != writeOperand || operation.getPayload() != value)
          continue;
        auto covered = pathCovered(requirement);
        if (failed(covered) || *covered)
          return covered;
      }
      return false;
    };
    auto candidateData = [&](auto &&self, OpOperand &edge) -> FailureOr<bool> {
      if (failed(budget.debit(1, consumer)))
        return failure();
      Value value = edge.get();
      bool tracked = dataValues.contains(value);
      if (tracked) {
        auto accepted = covers(value);
        if (failed(accepted))
          return failure();
        if (*accepted) {
          candidateUses.insert(&edge);
          return true;
        }
      }
      auto *operation = value.getDefiningOp();
      if (!operation || operation->getParentOp() != consumer)
        return !tracked;
      if (auto update = dyn_cast<TableMapOp>(operation)) {
        bool compact = update.getTables().size() == 1 &&
                       update.getCaptures().size() == 2;
        bool indexed = update.getTables().size() == 4 &&
                       update.getCaptures().empty() &&
                       update->getNumResults() == 2;
        if (!compact && !indexed)
          return true;
        auto previous = self(self, update->getOpOperand(0));
        if (failed(previous) || !*previous)
          return previous;
        if (compact)
          return self(self, update->getOpOperand(2));
        if (failed(budget.debit(view.writeDomains.size(), consumer)))
          return failure();
        if (llvm::none_of(view.writeDomains, [&](const SampledWriteDomainView &domain) {
              return domain.table && domain.mask == update->getResult(1);
            }))
          return true;
        auto index = update.getOperand(1).getDefiningOp<TableSplatOp>();
        auto replacement = update.getOperand(2).getDefiningOp<TableSplatOp>();
        if (!index || !replacement)
          return false;
        if (dataValues.contains(index.getInput())) {
          auto accepted = covers(index.getInput(), /*writeOperand=*/2);
          if (failed(accepted) || !*accepted)
            return accepted;
          candidateUses.insert(&index->getOpOperand(0));
        }
        return self(self, replacement->getOpOperand(0));
      }
      auto merge = wholeValueMerge(operation);
      if (!merge || merge.getNext() != value)
        return !tracked;
      Value predicate = merge.getGuards().front();
      if (dataValues.contains(predicate) && !admittedPredicates.contains(predicate))
        return false;
      if (failed(budget.debit(view.controls.size(), consumer)))
        return failure();
      bool branch = llvm::any_of(view.controls, [&](const auto &control) {
        return control.kind == SampledControlKind::BranchSelect && control.raw == predicate;
      });
      auto predicateEndpoint = normal(predicate, entry.scope);
      if (failed(predicateEndpoint))
        return failure();
      auto known = literal(*predicateEndpoint, analysis, budget);
      if (failed(known))
        return failure();
      for (bool whenTrue : {false, true}) {
        // An authenticated branch still has syntactic uses in both arms
        // when a particular instance binds its input to a constant.
        if (!branch && *known && bool(**known) != whenTrue)
          continue;
        if (branch)
          selected.emplace_back(predicate, whenTrue);
        auto result = self(self, merge->getOpOperand(whenTrue ? 2 : 0));
        if (branch)
          selected.pop_back();
        if (failed(result) || !*result)
          return result;
      }
      if (tracked)
        candidateUses.insert(&edge);
      return true;
    };
    if (writer && !dataRequirements.empty())
      for (const auto &candidate : writer->candidates) {
        auto &edge = terminator->getOpOperand(candidate.dataIndex);
        if (!dataValues.contains(edge.get()) && !isa<TableType>(edge.get().getType()) &&
            !edge.get().getDefiningOp<ValueMergeOp>())
          continue;
        auto accepted = candidateData(candidateData, edge);
        if (failed(accepted) || !*accepted)
          return accepted;
      }
    llvm::DenseSet<Operation *> requirements;
    llvm::DenseSet<unsigned> rawSlots;
    auto required = consumer->getAttrOfType<ArrayAttr>("ac.required_checks");
    for (const auto &requirement : view.requirements) {
      if (failed(budget.debit(1, consumer))) return failure();
      auto operation = requirement.operation;
      if (operation.getPayload() != payload) continue;
      if (dataRequirements.contains(operation)) continue;
      unsigned ordinal = requirement.control;
      if (requirement.kind.getValue() != "guard" || requirement.operand != 0 ||
          ordinal + 1 >= view.controls.size()) return false;
      const auto &available = view.controls[ordinal];
      const auto &guard = view.controls[ordinal + 1];
      auto location = cast<DictionaryAttr>(required[ordinal + 1]).get("location");
      auto availability = dyn_cast<BlockArgument>(operation.getAvailability());
      if (available.kind != SampledControlKind::ValueAvailable ||
          guard.kind != SampledControlKind::OrderedGuard || guard.raw != payload ||
          available.executionPath.selectionControl || guard.executionPath.selectionControl ||
          !available.invocation.empty() || !guard.invocation.empty() ||
          available.id.get("check") != guard.id.get("check") ||
          requirement.occurrence != guard.id.get("check") || requirement.location != location ||
          !availability || availability.getOwner() != &body)
        return false;
      auto path = isOne(operation.getPath());
      if (failed(path)) return failure();
      if (!*path) return false;
      if (failed(charge(budget, consumer, 1, sizeof(Operation *) + sizeof(unsigned))))
        return failure();
      requirements.insert(operation);
      rawSlots.insert(guard.rawResult);
    }
    if (requirements.empty() && dataRequirements.empty()) return false;
    // writers() independently verifies all actual availability formulas.
    // Identify the direct guard's known-one prefix separately from the strict
    // data cone. An authored comparison can also be an ordinary payload.
    llvm::DenseSet<Value> guardValues;
    llvm::SmallDenseSet<unsigned> guardSlots;
    if (!requirements.empty()) {
      if (!writer) return false;
      SmallVector<Value> pending;
      for (Operation *user : payload.getUsers()) {
        if (failed(budget.debit(1, user))) return failure();
        auto compare = dyn_cast<BitsCompareOp>(user);
        if (!compare || compare->getParentOp() != consumer ||
            compare.getPredicate() != "case_eq" || compare.getLhs() != payload)
          continue;
        auto one = isOne(compare.getRhs());
        if (failed(one)) return failure();
        if (*one) pending.push_back(compare.getResult());
      }
      while (!pending.empty()) {
        Value value = pending.pop_back_val();
        if (failed(budget.debit(1, consumer))) return failure();
        if (!guardValues.insert(value).second) continue;
        for (Operation *user : value.getUsers()) {
          if (failed(budget.debit(1, user))) return failure();
          if (auto conjunction = dyn_cast<BitsBinaryOp>(user);
              conjunction && conjunction->getParentOp() == consumer &&
              conjunction.getOpcode() == "and")
            pending.push_back(conjunction.getResult());
        }
      }
      if (failed(budget.debit(1 + view.controls.size() + writer->candidates.size() +
                                  view.bodyChecks.size() + view.observations.size(),
                              consumer)))
        return failure();
      guardSlots.insert(view.fireResult);
      for (const auto &control : view.controls)
        guardSlots.insert(control.reachedResult);
      for (const auto &candidate : writer->candidates)
        guardSlots.insert(candidate.enableIndex);
      for (const auto &check : view.bodyChecks)
        guardSlots.insert(check.pathResult);
      for (const auto &observation : view.observations)
        guardSlots.insert(observation.pathResult);
    }
    bool livePrefix = false;
    for (Value value : dataValues) for (OpOperand &use : value.getUses()) {
      auto *owner = use.getOwner();
      unsigned operand = use.getOperandNumber();
      if (failed(budget.debit(1, owner))) return failure();
      if (computations.contains(owner)) continue;
      if (candidateUses.contains(&use)) continue;
      if (operand == 0 && (requirements.contains(owner) ||
                           dataRequirements.contains(owner)))
        continue;
      if ((operand == 1 || operand == 2) && dataRequirements.contains(owner))
        continue;
      if (owner != terminator) return false;
      if (dataSlots.contains(operand) ||
          (value == payload && rawSlots.contains(operand)))
        continue;
      if (guardValues.contains(value) && guardSlots.contains(operand)) {
        livePrefix = true;
        continue;
      }
      if (admittedPredicates.empty() || !prefixSlots.contains(operand))
        return false;
    }
    return requirements.empty() || livePrefix;
  }

  // Follow every conditional export through each actual allocation. A catalog
  // root may stop at a companion-backed public port; an instantiated export
  // must also prove all uses of that occurrence's result in its parent.
  FailureOr<bool> proveConditionalResultUses(const Occurrence &entry,
                                    const TransactionWriterView &writer) {
    if (writer.rule->hasAttr("ac.registration_path"))
      return false;
    bool provedUse = false;
    SmallVector<std::tuple<size_t, Value, FieldPath>> pending;
    DenseMap<std::pair<size_t, Value>, SmallVector<FieldPath>> visited;
    DenseMap<Operation *, DenseMap<unsigned, unsigned>> companionPorts;
    size_t root = &entry - occurrences.data();
    for (Value value : writer.rule->getResults().take_front(writer.ordinaryResults))
      pending.emplace_back(root, value, FieldPath{});
    while (!pending.empty()) {
      auto [occurrence, value, path] = pending.pop_back_val();
      const auto &at = occurrences[occurrence];
      auto module = at.module;
      auto *yield = module.getBody().front().getTerminator();
      auto &paths = visited[{occurrence, value}];
      if (failed(budget.debit(1 + path.size() * (1 + paths.size()) + paths.size(),
                              writer.rule)))
        return failure();
      if (llvm::is_contained(paths, path))
        continue;
      paths.push_back(path);
      for (OpOperand &use : value.getUses()) {
        auto *owner = use.getOwner();
        unsigned operand = use.getOperandNumber();
        if (failed(budget.debit(1 + path.size(), owner)))
          return failure();
        if (owner == yield) {
          auto found = companionPorts.find(module);
          if (found == companionPorts.end()) {
            auto count = SourceCheckBudget::add(module.getFunctionType().getNumInputs(),
                                                module.getFunctionType().getNumResults());
            if (failed(charge(budget, module, 1, sizeof(ModulePortLayout))) ||
                failed(charge(budget, module, count, 2 * sizeof(int64_t)))) return failure();
            auto parsed = getModulePortLayout(module);
            if (failed(parsed)) return failure();
            auto &ports = companionPorts[module];
            for (auto [payload, control] : llvm::enumerate(parsed->outputValidity))
              if (control >= 0) ports.try_emplace(payload, control);
            for (auto [payload, control] : parsed->routedOutputValidity) {
              if (failed(charge(budget, module, 1, 2 * sizeof(unsigned)))) return failure();
              ports.try_emplace(payload, control);
            }
            found = companionPorts.find(module);
          }
          auto companion = found->second.find(operand);
          if (companion == found->second.end()) return false;
          if (at.parent) {
            if (!at.allocation || operand >= at.allocation->getNumResults() ||
                companion->second >= at.allocation->getNumResults())
              return false;
            if (failed(charge(budget, owner, 1, sizeof(decltype(pending)::value_type) +
                                      path.size() * sizeof(StringAttr)))) return failure();
            pending.emplace_back(*at.parent, at.allocation->getResult(operand), path);
          }
          provedUse = true;
        } else if (auto require = dyn_cast<ValueRequireOp>(owner);
                   require && operand == 0 && require->getParentOp() == module) {
          // This payload association is a proof edge, not a live data use.
          // Every actual consumer is visited separately.
          continue;
        } else if (auto instance = dyn_cast<InstanceOp>(owner)) {
          if (isQueueInstance(instance) && operand >= 2 && operand <= 4 &&
              !analysis.getPackage()->hasAttr("ac.routed_contract") &&
              instance.getInputs().size() == 5) {
            // The availability verifier authenticates every gate and its
            // actual pin. Payload must be covered by a gate on write-valid.
            Value control = instance.getInputs()[operand == 4 ? 4 : 2];
            bool protectedPin = false;
            while (auto selection = control.getDefiningOp<BitsSelectOp>()) {
              auto require = rawFifoAvailabilityGate(selection);
              if (!require)
                break;
              if (failed(budget.debit(1, instance)))
                return failure();
              if (operand != 3 || require.getPayload() == value) {
                protectedPin = true;
                break;
              }
              control = selection.getTrueValue();
            }
            if (!protectedPin)
              return false;
            provedUse = true;
            continue;
          }
          auto target = dyn_cast_or_null<ModuleOp>(analysis.resolveCallee(instance));
          if (!target || !target.getBody().hasOneBlock()) return false;
          auto ports = getModulePortLayout(target);
          if (failed(ports) || operand >= ports->inputValidity.size() ||
              ports->inputValidity[operand] < 0) return false;
          std::optional<size_t> child;
          for (auto [index, nested] : llvm::enumerate(occurrences)) {
            if (failed(budget.debit(1, instance))) return failure();
            if (nested.parent == occurrence && nested.allocation == instance) {
              if (child) return false;
              child = index;
            }
          }
          if (!child || operand >= target.getBody().front().getNumArguments()) return false;
          pending.emplace_back(*child, target.getBody().front().getArgument(operand), path);
        } else if (auto consumer = dyn_cast<RuleOp>(owner)) {
          auto guarded = guardedResultCapture(at, writer, root, consumer, operand, path);
          if (failed(guarded)) return failure();
          if (!*guarded) return false;
          provedUse = true;
        } else if (auto create = dyn_cast<StructCreateOp>(owner)) {
          auto structure = analysis.lookupStruct(create.getResult().getType());
          if (!structure || operand >= structure.getFields().size())
            return false;
          auto name = cast<DictionaryAttr>(structure.getFields()[operand])
                          .getAs<StringAttr>("name");
          FieldPath field{name};
          field.append(path);
          pending.emplace_back(occurrence, create.getResult(), std::move(field));
        } else if (auto get = dyn_cast<StructGetOp>(owner)) {
          if (path.empty())
            pending.emplace_back(occurrence, get.getResult(), FieldPath{});
          else if (path.front() == get.getFieldAttr())
            pending.emplace_back(occurrence, get.getResult(), FieldPath(path.begin() + 1, path.end()));
        } else if (isStrictBitsOperation(owner) || isa<BitsSelectOp>(owner)) {
          if (!path.empty() || owner->getParentOp() != module)
            return false;
          pending.emplace_back(occurrence, owner->getResult(0), FieldPath{});
        } else {
          return false;
        }
      }
    }
    return provedUse;
  }

  LogicalResult verifyEffectFootprint(
      const Occurrence &entry, const TransactionWriterView &writer,
      const SampledAdmissionView &sampled, const HardwareIdentityEndpoint &clock,
      ArrayRef<HardwareCDCEndpointEffect> cdcEffects) {
    auto commitsMemory = [](const SampledMemoryProposalView &proposal) {
      return proposal.kind.getValue() != "read";
    };
    // A read-only transaction retains its explicit sampling context. A
    // committing transaction uses the exact reset set of its effects.
    if (writer.candidates.empty() && sampled.queueProposals.empty() &&
        !llvm::any_of(sampled.memoryProposals, commitsMemory) && cdcEffects.empty())
      return success();
    struct ResetRequirement {
      HardwareIdentityEndpoint endpoint;
      RegisterResetKind kind;
      RegisterResetPolarity polarity;
    };
    SmallVector<ResetRequirement> expectedResets;
    auto matches = [&](const ResetRequirement &expected,
                       const HardwareIdentityEndpoint &reset,
                       RegisterResetKind kind, RegisterResetPolarity polarity) {
      return expected.kind == kind && expected.polarity == polarity &&
             sameEndpoint(expected.endpoint, reset);
    };
    auto includeEvent = [&](Value clockPin, RegisterEdge edge, Value resetPin,
                            RegisterResetKind kind, RegisterResetPolarity polarity,
                            const HardwareIdentityScope &scope) -> LogicalResult {
      auto actualClock = normal(clockPin, scope);
      if (failed(actualClock))
        return failure();
      if (edge != sampled.edge || failed(equalClocks(*actualClock, clock)))
        return writer.rule->emitOpError("transaction effect has a different clock or edge");
      if (kind == RegisterResetKind::None)
        return success();
      auto reset = normal(resetPin, scope);
      if (failed(reset))
        return failure();
      for (const auto &prior : expectedResets) {
        if (failed(budget.debit(1, writer.rule)))
          return failure();
        if (matches(prior, *reset, kind, polarity))
          return success();
      }
      if (failed(charge(budget, writer.rule, 1, sizeof(ResetRequirement))))
        return failure();
      expectedResets.push_back({std::move(*reset), kind, polarity});
      return success();
    };
    for (const auto &candidate : writer.candidates) {
      auto targetIndex = target(entry, candidate.stateID);
      if (failed(targetIndex))
        return failure();
      const auto &state = states[*targetIndex];
      const auto &endpoint = state.endpoint;
      if (failed(includeEvent(endpoint.clock, endpoint.policy.edge, endpoint.reset,
                              endpoint.policy.resetKind, endpoint.policy.resetPolarity,
                              state.scope)))
        return failure();
    }
    auto includeResource = [&](DictionaryAttr identity, bool memory) -> LogicalResult {
      auto scope = copyScope(entry.scope, budget, writer.rule);
      if (failed(scope))
        return failure();
      auto findAllocation = [&](ModuleOp owner, Attribute occurrence)
          -> FailureOr<InstanceOp> {
        InstanceOp found;
        for (auto instance : owner.getBody().front().getOps<InstanceOp>()) {
          if (failed(budget.debit(1, instance)))
            return failure();
          if (instance.getOccurrence() != occurrence)
            continue;
          if (found)
            return writer.rule->emitOpError("ambiguous resource effect allocation");
          found = instance;
        }
        if (!found)
          return writer.rule->emitOpError("resource effect lacks an actual allocation");
        return found;
      };
      ModuleOp owner = entry.module;
      auto path = identity.getAs<DictionaryAttr>("owner").getAs<ArrayAttr>("instance_path");
      if (failed(charge(budget, writer.rule, path.size(), sizeof(InstanceOp))))
        return failure();
      for (Attribute occurrence : path) {
        auto child = findAllocation(owner, occurrence);
        if (failed(child))
          return failure();
        owner = dyn_cast_or_null<ModuleOp>(analysis.resolveCallee(*child));
        if (!owner)
          return writer.rule->emitOpError("invalid resource effect owner path");
        scope->path.push_back(*child);
      }
      auto allocation = findAllocation(owner, identity.get("declaration"));
      if (failed(allocation))
        return failure();
      if (allocation->getInputs().size() < 2 ||
          !(memory ? isMemoryInstance(*allocation) : isQueueInstance(*allocation)))
        return writer.rule->emitOpError("resource effect must resolve its native allocation");
      return includeEvent(allocation->getInputs()[0], RegisterEdge::Posedge,
                          allocation->getInputs()[1], RegisterResetKind::Sync,
                          RegisterResetPolarity::High, *scope);
    };
    // Proposals identify writes, pushes, pops and synchronous read requests.
    // Peek, result and asynchronous read demand observe committed storage.
    for (const auto &proposal : sampled.queueProposals)
      if (failed(includeResource(proposal.queue, false)))
        return failure();
    for (const auto &proposal : sampled.memoryProposals)
      if (commitsMemory(proposal) && failed(includeResource(proposal.memory, true)))
        return failure();
    for (const auto &effect : cdcEffects)
      for (const auto &reset : effect.resets)
        if (failed(includeEvent(effect.clock, effect.edge, reset.value,
                                reset.kind, reset.polarity, entry.scope)))
          return failure();
    if (expectedResets.size() != sampled.resets.size())
      return writer.rule->emitOpError("sampled reset set differs from transitive effect footprint");
    if (failed(charge(budget, writer.rule, sampled.resets.size(),
                      sizeof(HardwareIdentityEndpoint))))
      return failure();
    SmallVector<HardwareIdentityEndpoint> actualResets;
    for (const auto &binding : sampled.resets) {
      auto reset = normal(binding.value, entry.scope);
      if (failed(reset))
        return failure();
      actualResets.push_back(std::move(*reset));
    }
    for (const auto &expected : expectedResets) {
      bool present = false;
      for (auto [actual, binding] : llvm::zip(actualResets, sampled.resets)) {
        if (failed(budget.debit(1, writer.rule)))
          return failure();
        if (matches(expected, actual, binding.kind, binding.polarity)) {
          present = true;
          break;
        }
      }
      if (!present)
        return writer.rule->emitOpError("missing effect reset from sampled reset set");
    }
    return success();
  }

  LogicalResult writers() {
    for (const auto &entry : occurrences) {
      for (auto rule : entry.module->getRegion(0).front().getOps<RuleOp>()) {
        auto effects = getAsyncFIFOEndpointEffects(rule);
        if (failed(effects)) return failure();
        if (effects->empty()) continue;
        bool listed = false;
        if (entry.wiring)
          for (const auto &writer : entry.wiring->writers) listed |= writer.rule == rule;
        if (!listed) return rule.emitOpError("CDC endpoint Rule requires authenticated transaction writer inventory");
      }
      if (!entry.wiring)
        continue;
      auto terminals = effectTerminals(entry);
      if (failed(terminals))
        return failure();
      for (const auto &writer : entry.wiring->writers) {
        auto parsed = writerAdmission(entry, writer.rule);
        if (failed(parsed))
          return failure();
        const auto *sampled = *parsed;
        const bool eventPolicy = !sampled->legacyReset;
        auto clock = normal(sampled->clock, entry.scope);
        FailureOr<HardwareIdentityEndpoint> reset = HardwareIdentityEndpoint{};
        if (!eventPolicy)
          reset = normal(sampled->legacyReset, entry.scope);
        if (failed(clock) || failed(reset))
          return failure();
        // A lifted callback's public values still belong to its lexical
        // definition. Its physical host may be a stateless entry boundary
        // without a source-call signature. Authenticate the complete actual
        // allocation route before consulting that lexical policy; the stored
        // owner symbol alone is never availability authority.
        ModuleOp resultOwner = entry.module;
        if (writer.ordinaryResults &&
            writer.rule->hasAttr("ac.registration_path")) {
          if (failed(verifyRoutedRegistration(analysis, writer.rule,
                  [&](uint64_t units, Operation *site) {
                    return budget.debit(units, site);
                  }))) return failure();
          auto lexical = writer.rule->getAttrOfType<FlatSymbolRefAttr>(
              "ac.registration_owner");
          resultOwner = dyn_cast_or_null<ModuleOp>(
              analysis.lookupDefinition(lexical.getValue()));
          if (!resultOwner)
            return writer.rule->emitOpError("routed result policy owner is unresolved");
        }
        bool managed = resultOwner->getAttrOfType<ArrayAttr>("ac.result_availability") &&
                       !sampled->requirements.empty();
        if (writer.ordinaryResults && !managed) {
          auto exports = proveConditionalResultUses(entry, writer);
          if (failed(exports))
            return failure();
          managed = *exports;
        }
        if (writer.ordinaryResults && managed && !provedAvailability) {
          if (failed(verifyHardwareValueAvailability(analysis))) return failure();
          provedAvailability = true;
        }
        if (writer.ordinaryResults && !managed) {
          using StaticPathFact =
              std::pair<std::optional<bool>, std::optional<bool>>;
          SmallVector<StaticPathFact, 0> facts;
          if (sampled->controls.size() > facts.max_size() ||
              failed(charge(budget, writer.rule, sampled->controls.size(),
                            sizeof(StaticPathFact))))
            return failure();
          facts.reserve(sampled->controls.size());
          auto conjunction =
              [](std::optional<bool> lhs,
                 std::optional<bool> rhs) -> std::optional<bool> {
            if ((lhs && !*lhs) || (rhs && !*rhs))
              return false;
            if (lhs && rhs)
              return true;
            return std::nullopt;
          };
          std::optional<bool> prefix = true;
          for (const auto &control : sampled->controls) {
            auto raw = normal(control.raw, entry.scope);
            if (failed(raw))
              return failure();
            auto known = literal(*raw, analysis, budget);
            if (failed(known))
              return failure();
            std::optional<bool> path = true;
            if (auto selection = control.executionPath.selectionControl) {
              const auto &parent = facts[*selection];
              std::optional<bool> arm;
              if (parent.first)
                arm = *parent.first == control.executionPath.whenTrue;
              path = conjunction(parent.second, arm);
            }
            std::optional<bool> accepted = *known;
            if (control.kind == SampledControlKind::BranchSelect)
              accepted =
                  known->has_value() ? std::optional<bool>(true) : std::nullopt;
            std::optional<bool> bypass;
            if ((path && !*path) || (accepted && *accepted))
              bypass = true;
            else if (path && *path)
              bypass = accepted;
            prefix = conjunction(prefix, bypass);
            facts.push_back({*known, path});
          }
          if (!prefix || !*prefix)
            return writer.rule->emitOpError()
                   << "ordinary transaction results require structured final "
                      "admission proven true";
        }
        if (writer.candidates.empty() && !eventPolicy) {
          auto domain =
              entry.module->getAttrOfType<DictionaryAttr>("ac.domain_inputs");
          auto clk = domain ? index(domain, "clock", entry.module)
                            : FailureOr<int64_t>(failure());
          auto rst = domain ? index(domain, "reset", entry.module)
                            : FailureOr<int64_t>(failure());
          if (failed(clk) || failed(rst) ||
              *clk >= entry.module->getRegion(0).front().getNumArguments() ||
              *rst >= entry.module->getRegion(0).front().getNumArguments())
            return entry.module->emitOpError()
                   << "statefree transaction requires its module domain_inputs "
                      "clock/reset";
          auto physicalClock =
              normal(entry.module->getRegion(0).front().getArgument(*clk),
                     entry.scope);
          auto physicalReset =
              normal(entry.module->getRegion(0).front().getArgument(*rst),
                     entry.scope);
          if (failed(physicalClock) || failed(physicalReset))
            return failure();
          if (failed(equalClocks(*clock, *physicalClock)) ||
              !sameEndpoint(*reset, *physicalReset))
            return writer.rule->emitOpError()
                   << "statefree sampled pins differ from its owning module "
                      "domain";
        }
        SmallVector<std::optional<IndexedWriteEndpoints>, 0> indexedDomains;
        if (!sampled->requirements.empty()) {
          if (failed(charge(budget, writer.rule, sampled->writeDomains.size(),
                            sizeof(std::optional<IndexedWriteEndpoints>))))
            return failure();
          indexedDomains.resize(sampled->writeDomains.size());
        }
        for (auto [candidateOrdinal, candidate] : llvm::enumerate(writer.candidates)) {
          auto stateIndex = target(entry, candidate.stateID);
          auto data = normal(candidate.data, entry.scope);
          auto enable = normal(candidate.enable, entry.scope);
          if (failed(stateIndex) || failed(data) || failed(enable))
            return failure();
          auto &state = states[*stateIndex];
          uint64_t position = state.candidates.size();
          for (const auto &prior : state.candidates) {
            if (failed(budget.debit(1, writer.rule))) return failure();
            if (prior.occurrence == size_t(&entry - occurrences.data()) &&
                prior.rule == writer.rule && prior.ordinal == candidateOrdinal)
              return writer.rule->emitOpError() << "duplicate actual transaction contributor";
            state.unordered = true;
          }
          if (state.clock && (failed(equalClocks(*state.clock, *clock)) ||
                              (!eventPolicy && !sameEndpoint(*state.reset, *reset))))
            return writer.rule->emitOpError() << "independent writers have different physical domains";
          if (failed(typeMatches(*data, state.payload, writer.rule)))
            return failure();
          if (failed(payScope(data->scope, budget, writer.rule)) ||
              failed(payScope(enable->scope, budget, writer.rule)) ||
              failed(payScope(clock->scope, budget, writer.rule)) ||
              (!eventPolicy && failed(payScope(reset->scope, budget, writer.rule))))
            return failure();
          state.candidates.insert(state.candidates.begin() + position,
                                  StateCandidate{writer.rule, candidateOrdinal,
                                                 size_t(&entry - occurrences.data()),
                                                 *data, *enable});
          state.writer = state.candidates.back().rule;
          state.data = state.candidates.back().data;
          state.enable = state.candidates.back().enable;
          state.clock = *clock;
          if (!eventPolicy)
            state.reset = *reset;
          bool rootIndexedCandidate = isa<TableType>(state.payload);
          SmallVector<Value> indexedWrites;
          for (auto [ordinal, domain] : llvm::enumerate(sampled->writeDomains)) {
            if (domain.candidate != candidateOrdinal) continue;
            auto checked = finalWriteDomain(domain, writer.rule, entry.scope, *stateIndex);
            if (failed(checked) || failed(privateRoute(writer.rule->getResult(domain.maskResult),
                  entry.scope, *stateIndex, PrivateRoute::Mask))) return failure();
            rootIndexedCandidate &= bool(checked->indexedData) && domain.prefix.empty();
            if (rootIndexedCandidate)
              indexedWrites.push_back(checked->indexedData);
            if (!indexedDomains.empty() && checked->index) {
              if (failed(payScope(checked->index->scope, budget, writer.rule)) ||
                  failed(payScope(checked->path.scope, budget, writer.rule)))
                return failure();
              indexedDomains[ordinal] = IndexedWriteEndpoints{*checked->index, checked->path};
            }
          }
          if (rootIndexedCandidate &&
              failed(verifyIndexedCandidateHistory(writer.rule, candidate.dataIndex,
                                                   indexedWrites)))
            return failure();
          bool dff = state.endpoint.form == StateEndpointForm::DFF;
          if (failed(privateRoute(candidate.data, entry.scope, *stateIndex,
                                  PrivateRoute::Data)))
            return failure();
          // A plain DFF has no enable pin, so its logical enable has no
          // private physical route. The final composed enable is independently
          // proven constant-true in connections().
          if (!dff &&
              failed(privateRoute(candidate.enable, entry.scope, *stateIndex,
                                  PrivateRoute::Enable)))
            return failure();
        }
        auto cdcEffects = getAsyncFIFOEndpointEffects(writer.rule);
        if (failed(cdcEffects)) return failure();
        if (eventPolicy &&
            failed(verifyEffectFootprint(entry, writer, *sampled, *clock, *cdcEffects)))
          return failure();
        if (failed(indexedWriteRequirements(*sampled, entry.scope, indexedDomains)))
          return failure();
        for (const auto &guard : sampled->controls) {
          auto found = checkTerminal(**terminals, guard.id, writer.rule);
          if (failed(found))
            return failure();
          SourceExpectOp match = *found;
          auto condition = normal(match.getCondition(), entry.scope);
          auto reached = normal(match.getPath(), entry.scope);
          auto expectedCondition =
              normal(writer.rule->getResult(guard.rawResult), entry.scope);
          auto expectedReached =
              normal(writer.rule->getResult(guard.reachedResult), entry.scope);
          auto required =
              writer.rule->getAttrOfType<ArrayAttr>("ac.required_checks");
          auto record = cast<DictionaryAttr>(
              required[(guard.rawResult - sampled->checkBase) / 2]);
          if (failed(condition) || failed(reached) ||
              failed(expectedCondition) || failed(expectedReached))
            return failure();
          if (match.getKind() != "guard_known" ||
              match.getLocationAttr() !=
                  record.getAs<DictionaryAttr>("location") ||
              !sameEndpoint(*condition, *expectedCondition) ||
              !sameEndpoint(*reached, *expectedReached) ||
              match.getSampling().size() != (eventPolicy ? 1 + sampled->resets.size() : 2))
            return match->emitOpError()
                   << "sampled expect differs from corresponding guard "
                      "suffix/kind/span";
          auto sampleClock = normal(match.getSampling()[0], entry.scope);
          if (failed(sampleClock) || failed(equalClocks(*sampleClock, *clock))) return match.emitOpError("sampled clock mismatch");
          if (eventPolicy) {
            if (failed(checkOwner(entry, guard.id, guard.invocation, match.getLocationAttr(),
                                  writer.rule, match, *clock, *reset))) return failure();
            for (auto [index, resetBinding] : llvm::enumerate(sampled->resets)) {
              auto actual = normal(match.getSampling()[index + 1], entry.scope);
              auto expected = normal(resetBinding.value, entry.scope);
              if (failed(actual) || failed(expected) || !sameEndpoint(*actual, *expected))
                return match.emitOpError("sampled reset operand mismatch");
            }
          } else {
            auto sampleReset = normal(match.getSampling()[1], entry.scope);
            if (failed(sampleReset) || !sameEndpoint(*sampleReset, *reset))
              return match.emitOpError("sampled reset mismatch");
            if (failed(checkOwner(entry, guard.id, guard.invocation,
                                  match.getLocationAttr(), writer.rule, match, *clock, *reset))) return failure();
          }
          if (failed(privateRoute(writer.rule->getResult(guard.rawResult),
                                  entry.scope, 0, PrivateRoute::EffectOperand,
                                  match, 0)) ||
              failed(privateRoute(writer.rule->getResult(guard.reachedResult),
                                  entry.scope, 0, PrivateRoute::EffectOperand,
                                  match, 1)))
            return failure();
        }
        for (const auto &body : sampled->bodyChecks) {
          auto found = checkTerminal(**terminals, body.id, writer.rule);
          if (failed(found))
            return failure();
          SourceExpectOp match = *found;
          auto condition = normal(match.getCondition(), entry.scope);
          auto path = normal(match.getPath(), entry.scope);
          auto expectedCondition =
              normal(writer.rule->getResult(body.conditionResult), entry.scope);
          auto expectedPath =
              normal(writer.rule->getResult(body.pathResult), entry.scope);
          auto required =
              writer.rule->getAttrOfType<ArrayAttr>("ac.required_checks");
          auto record = cast<DictionaryAttr>(
              required[(body.conditionResult - sampled->checkBase) / 2]);
          if (failed(condition) || failed(path) || failed(expectedCondition) ||
              failed(expectedPath))
            return failure();
          if (match.getKind() != "assert" || !match.getSampling().empty() ||
              match.getLocationAttr() !=
                  record.getAs<DictionaryAttr>("location") ||
              !sameEndpoint(*condition, *expectedCondition) ||
              !sameEndpoint(*path, *expectedPath))
            return match->emitOpError() << "sampled body assertion differs "
                                           "from designated suffix/kind/span";
          if (failed(checkOwner(entry, body.id, body.invocation,
                                match.getLocationAttr(), writer.rule, match,
                                *clock, *reset)) ||
              failed(privateRoute(writer.rule->getResult(body.conditionResult),
                                  entry.scope, 0, PrivateRoute::EffectOperand,
                                  match, 0)) ||
              failed(privateRoute(writer.rule->getResult(body.pathResult),
                                  entry.scope, 0, PrivateRoute::EffectOperand,
                                  match, 1)))
            return failure();
        }
        for (const auto &observation : sampled->observations) {
          auto found =
              observationTerminal(**terminals, observation.id, writer.rule);
          if (failed(found))
            return failure();
          SourceObserveOp match = *found;
          auto logical =
              effectOwner(entry, writer.rule, match,
                          observation.id.getAs<ArrayAttr>("invocation"), [&] {
                            return resolveObservationOwner(
                                analysis, match, entry.bindings,
                                [&](uint64_t cost, Operation *site) {
                                  return budget.debit(cost, site);
                                });
                          });
          if (failed(logical) ||
              failed(effectDomain(entry, **logical, *clock, *reset, match, writer.rule)))
            return failure();
          if (match->getNumOperands() != observation.valueCount + 1)
            return match->emitOpError()
                   << "sampled observation value count differs from inventory";
          for (uint64_t ordinal = 0; ordinal <= observation.valueCount;
               ++ordinal) {
            uint64_t slot = observation.pathResult + ordinal;
            auto actual = normal(match->getOperand(ordinal), entry.scope);
            auto expected = normal(writer.rule->getResult(slot), entry.scope);
            if (failed(actual) || failed(expected))
              return failure();
            if (!sameEndpoint(*actual, *expected))
              return match->emitOpError() << "sampled observation must consume "
                                             "its designated operand slot";
            if (failed(privateRoute(writer.rule->getResult(slot), entry.scope,
                                    0, PrivateRoute::EffectOperand, match,
                                    ordinal)))
              return failure();
          }
        }
        for (const auto &[id, observe] : (**terminals).observations) {
          if (failed(payComparison(id.get("registration"), writer.registration,
                                   budget, observe)))
            return failure();
          if (!identical(id.get("registration"), writer.registration))
            continue;
          bool present = false;
          for (const auto &observation : sampled->observations) {
            if (failed(payComparison(id, observation.id, budget, observe)))
              return failure();
            present |= identical(id, observation.id);
          }
          if (!present)
            return observe->emitOpError()
                   << "observation claims sampled registration absent from "
                      "inventory";
        }
      }
    }
    return success();
  }
  LogicalResult externalInputs() {
    if (occurrences.empty() || !occurrences.front().wiring)
      return success();
    const auto &entry = occurrences.front();
    // A catalog definition is also checked as a standalone root. Its hidden
    // incoming pair has the authenticated root default, never an invented
    // external writer. Actual instances are proved through their parent wiring.
    for (const auto &incoming : entry.wiring->incoming) {
      if (failed(rootIncomingZero(entry, incoming)))
        return failure();
    }
    return success();
  }
  FailureOr<bool> declaredIncomingHold(Value dataValue, Value enableValue,
                                       const HardwareIdentityScope &scope,
                                       size_t stateIndex) {
    auto ownerIndex = occurrenceFor(scope);
    if (failed(ownerIndex))
      return failure();
    const auto &owner = occurrences[*ownerIndex];
    if (!owner.wiring)
      return false;
    HardwareIdentityStopPolicy local{HardwareIdentityTraversal::DefinitionLocal,
                                     stops};
    auto data = normalized(dataValue, scope, local, analysis, budget);
    auto enable = normalized(enableValue, scope, local, analysis, budget);
    if (failed(data) || failed(enable))
      return failure();
    for (const auto &incoming : owner.wiring->incoming) {
      auto targetIndex = target(owner, incoming.stateID);
      if (failed(targetIndex))
        return failure();
      if (*targetIndex != stateIndex)
        continue;
      auto expectedData =
          normalized(incoming.data, scope, local, analysis, budget);
      auto expectedEnable =
          normalized(incoming.enable, scope, local, analysis, budget);
      if (failed(expectedData) || failed(expectedEnable))
        return failure();
      if (sameEndpoint(*data, *expectedData) &&
          sameEndpoint(*enable, *expectedEnable))
        return true;
    }
    return false;
  }
  LogicalResult samePair(Value dataValue, Value enableValue,
                         const HardwareIdentityScope &scope, size_t stateIndex,
                         bool storage, Operation *site,
                         std::optional<size_t> stageOccurrence = {}) {
    auto data = normal(dataValue, scope);
    auto enable = normal(enableValue, scope);
    if (failed(data) || failed(enable))
      return failure();
    auto &state = states[stateIndex];
    if (failed(typeMatches(*data, state.payload, site)))
      return failure();
    auto stage = stageOccurrence ? FailureOr<size_t>(*stageOccurrence)
                                 : occurrenceFor(scope);
    if (failed(stage)) return failure();
    auto staged = hasIncomingStage(*stage, stateIndex);
    if (failed(staged)) return failure();
    if (*staged) {
      // Independent contributors require disjoint write domains even when
      // their owner is reached through a child incoming route.
      if (state.unordered.value_or(false) &&
          failed(proveWriteDomainsDisjoint(stateIndex))) return failure();
      return proveStagedCommit(*data, *enable, *stage, stateIndex, storage);
    }
    // Appended child ports may remain an unused zero pair while a descendant
    // Rule owns its state. Such a pair is never counted as a writer.
    auto enLiteral = literal(*enable, analysis, budget);
    if (failed(enLiteral))
      return failure();
    if (enLiteral->has_value() && !**enLiteral) {
      if (storage && (state.writer || state.external))
        return site->emitOpError()
               << "transaction writer has a missing live D/E route";
      if (storage) {
        auto q = normal(state.storage->getResult(0), state.scope);
        if (failed(q))
          return failure();
        if (!sameEndpoint(*data, *q)) {
          if (state.endpoint.form == StateEndpointForm::Logical)
            return site->emitOpError() << "unwritten logical state requires candidate Q and false intent";
          auto dataLiteral = literal(*data, analysis, budget);
          if (failed(dataLiteral))
            return failure();
          auto incomingHold =
              declaredIncomingHold(dataValue, enableValue, scope, stateIndex);
          if (failed(incomingHold))
            return failure();
          if (!dataLiteral->has_value() || **dataLiteral || !*incomingHold)
            return site->emitOpError()
                   << "unwritten hold requires local D=Q or declared unused "
                      "incoming D=zero, with E=zero";
        }
      } else {
        auto q = normal(state.storage->getResult(0), state.scope);
        if (failed(q)) return failure();
        if (sameEndpoint(*data, *q)) return success();
        auto dataLiteral = literal(*data, analysis, budget);
        if (failed(dataLiteral))
          return failure();
        if (!dataLiteral->has_value() || **dataLiteral)
          return site->emitOpError()
                 << "unused external route requires D=zero and E=zero";
      }
      return success();
    }
    if (state.candidates.size() > 1)
      return proveUnorderedCommit(*data, *enable, stateIndex);
    if (state.candidates.size() == 1 &&
        state.candidates.front().occurrence != *stage)
      return proveSingleCandidate(*data, *enable, stateIndex,
                                  state.candidates.front());
    if (!state.data || !state.enable || !sameEndpoint(*data, *state.data) ||
        !sameEndpoint(*enable, *state.enable))
      return site->emitOpError()
             << "transaction D/E origin differs from corresponding "
                "candidate D/E or incoming pair";
    return success();
  }
  LogicalResult connections() {
    for (const auto &entry : occurrences) {
      if (!entry.wiring)
        continue;
      for (const auto &incoming : entry.wiring->incoming) {
        auto stateIndex = target(entry, incoming.stateID);
        auto endpoint = normal(incoming.data, entry.scope);
        if (failed(stateIndex) || failed(endpoint) ||
            failed(typeMatches(*endpoint, states[*stateIndex].payload,
                               entry.module)))
          return failure();
        if (entry.parent) {
          const auto &parent = occurrences[*entry.parent];
          if (incoming.enableInput >= entry.allocation->getNumOperands())
            return entry.allocation->emitOpError()
                   << "child incoming ordinal is outside actual operands";
          if (failed(
                  samePair(entry.allocation->getOperand(incoming.dataInput),
                           entry.allocation->getOperand(incoming.enableInput),
                           parent.scope, *stateIndex, false, entry.allocation,
                           *entry.parent)))
            return failure();
        }
        if (failed(privateRoute(incoming.data, entry.scope, *stateIndex,
                                PrivateRoute::Data)) ||
            failed(privateRoute(incoming.enable, entry.scope, *stateIndex,
                                PrivateRoute::Enable)))
          return failure();
      }
    }
    for (auto [ordinal, state] : llvm::enumerate(states)) {
      const auto &endpoint = state.endpoint;
      bool dff = endpoint.form == StateEndpointForm::DFF;
      if (dff) {
        // A plain DFF has no enable pin. Its candidate data must still match
        // the verified composition, and at least one actual contributor must
        // have a literal-true enable; otherwise the leaf would update on a
        // held epoch and the structural choice is invalid.
        if (!state.writer || state.external || !state.enable)
          return state.storage->emitOpError()
                 << "plain DFF storage requires a live local writer";
        auto bindings = scopeBindings(state.enable->scope, analysis, budget,
                                      state.storage);
        auto unconditional = failed(bindings)
                                 ? FailureOr<std::optional<llvm::APSInt>>(failure())
                                 : knownBit(state.enable->value, *bindings);
        if (failed(unconditional) || !*unconditional ||
            !(**unconditional).getBoolValue())
          return state.storage->emitOpError()
                 << "plain DFF storage requires a proven unconditional writer "
                 << "(enable defining op "
                 << state.enable->value.getDefiningOp()->getName() << ", known "
                 << (failed(unconditional) ? -1 : *unconditional ? 1 : 0) << ")";
        if (failed(samePair(endpoint.data, state.enable->value,
                            state.scope, ordinal, true, state.storage)))
          return failure();
      } else {
        if (failed(samePair(endpoint.data, endpoint.enable, state.scope,
                            ordinal, true, state.storage)))
          return failure();
      }
      if (state.writer) {
        auto clock = normal(endpoint.clock, state.scope);
        bool eventPolicy = state.writer->getAttrOfType<DictionaryAttr>("ac.sampled_admission") .get("resets") ? true : false;
        auto reset = normal(endpoint.reset ? endpoint.reset : endpoint.clock, state.scope);
        if (failed(clock) || failed(reset))
          return failure();
        if (failed(equalClocks(*clock, *state.clock)) ||
            (!eventPolicy && !sameEndpoint(*reset, *state.reset)))
          return state.storage->emitOpError()
                 << "transaction sampled domain differs from target storage "
                    "physical pins";
      }
    }
    return success();
  }
  bool stateTerminal(const HardwareIdentityScope &scope, Operation *instance,
                     size_t expected) const {
    return expected < states.size() && states[expected].storage == instance &&
           sameScope(states[expected].scope, scope);
  }
  /// Evaluate an admitted Bits1 SSA expression whose operands are all closed
  /// static constants. This is a local proof for plain-DFF admission only; an
  /// unknown, multi-bit or unsupported operation returns nullopt rather than a
  /// guessed value. It never executes design behavior.
  FailureOr<std::optional<llvm::APSInt>> knownBit(
      Value value, const HardwareBindings &bindings, unsigned depth = 0) {
    Operation *site = valueSite(value);
    if (depth > 64 || failed(budget.debit(1, site)))
      return failure();
    auto type = analysis.resolveType(value.getType(), bindings, site);
    if (failed(type) || !isa<BitsType>(*type))
      return std::optional<llvm::APSInt>();
    auto width = analysis.getPackedWidth(*type, bindings, site);
    if (failed(width) || *width != 1)
      return std::optional<llvm::APSInt>();
    auto known = [&](Value operand)
        -> FailureOr<std::optional<llvm::APSInt>> {
      return knownBit(operand, bindings, depth + 1);
    };
    if (auto rule = value.getDefiningOp<RuleOp>()) {
      // Transaction candidate enables are yielded Rule results. Follow the
      // actual yield operand rather than treating the rule result as opaque.
      auto *terminator = rule.getBody().front().getTerminator();
      auto yielded = dyn_cast_or_null<YieldOp>(terminator);
      auto result = dyn_cast<OpResult>(value);
      if (!yielded || !result || result.getResultNumber() >= yielded.getNumOperands())
        return std::optional<llvm::APSInt>();
      return knownBit(yielded.getOperand(result.getResultNumber()), bindings,
                      depth + 1);
    }
    if (auto constant = value.getDefiningOp<BitsConstantOp>()) {
      auto evaluated = analysis.evaluateStatic(constant.getValue(), bindings, constant);
      if (failed(evaluated))
        return failure();
      auto integer = dyn_cast<MathIntAttr>(*evaluated);
      if (!integer)
        return std::optional<llvm::APSInt>();
      return std::optional<llvm::APSInt>(llvm::APSInt(integer.getCanonicalValue()));
    }
    if (auto unary = value.getDefiningOp<BitsUnaryOp>()) {
      if (unary.getOpcode() != "not")
        return std::optional<llvm::APSInt>();
      auto input = known(unary.getInput());
      if (failed(input) || !*input)
        return std::optional<llvm::APSInt>();
      return std::optional<llvm::APSInt>(llvm::APSInt::get((**input).isZero() ? 1 : 0));
    }
    if (auto binary = value.getDefiningOp<BitsBinaryOp>()) {
      StringRef opcode = binary.getOpcode();
      if (opcode != "and" && opcode != "or" && opcode != "xor")
        return std::optional<llvm::APSInt>();
      auto lhs = known(binary.getLhs());
      if (failed(lhs))
        return failure();
      if (*lhs && opcode == "and" && (**lhs).isZero())
        return std::optional<llvm::APSInt>(llvm::APSInt::get(0));
      if (*lhs && opcode == "or" && !(**lhs).isZero())
        return std::optional<llvm::APSInt>(llvm::APSInt::get(1));
      auto rhs = known(binary.getRhs());
      if (failed(rhs))
        return failure();
      // Four-state OR is known one when either operand is known one. The
      // materializer can recognize that condition on either side; final
      // admission must independently establish the same unconditional write.
      if (*rhs && opcode == "or" && !(**rhs).isZero())
        return std::optional<llvm::APSInt>(llvm::APSInt::get(1));
      if (!*lhs || !*rhs)
        return std::optional<llvm::APSInt>();
      llvm::APSInt result = llvm::APSInt::get(0);
      if (opcode == "and")
        result = llvm::APSInt::get((**lhs).getBoolValue() && (**rhs).getBoolValue() ? 1 : 0);
      else if (opcode == "or")
        result = llvm::APSInt::get((**lhs).getBoolValue() || (**rhs).getBoolValue() ? 1 : 0);
      else
        result = llvm::APSInt::get((**lhs).getBoolValue() != (**rhs).getBoolValue() ? 1 : 0);
      return std::optional<llvm::APSInt>(std::move(result));
    }
    if (auto compare = value.getDefiningOp<BitsCompareOp>()) {
      auto lhs = known(compare.getLhs());
      auto rhs = known(compare.getRhs());
      if (failed(lhs) || failed(rhs) || !*lhs || !*rhs)
        return std::optional<llvm::APSInt>();
      StringRef predicate = compare.getPredicate();
      bool result = false;
      if (predicate == "eq" || predicate == "case_eq")
        result = **lhs == **rhs;
      else if (predicate == "ne")
        result = **lhs != **rhs;
      else if (predicate == "ult")
        result = (**lhs).ult(**rhs);
      else if (predicate == "ule")
        result = (**lhs).ule(**rhs);
      else if (predicate == "ugt")
        result = (**lhs).ugt(**rhs);
      else if (predicate == "uge")
        result = (**lhs).uge(**rhs);
      else if (predicate == "slt")
        result = (**lhs).slt(**rhs);
      else if (predicate == "sle")
        result = (**lhs).sle(**rhs);
      else if (predicate == "sgt")
        result = (**lhs).sgt(**rhs);
      else if (predicate == "sge")
        result = (**lhs).sge(**rhs);
      else
        return std::optional<llvm::APSInt>();
      return std::optional<llvm::APSInt>(llvm::APSInt::get(result ? 1 : 0));
    }
    if (auto select = value.getDefiningOp<BitsSelectOp>()) {
      auto condition = known(select.getCondition());
      if (failed(condition) || !*condition)
        return std::optional<llvm::APSInt>();
      return known((**condition).getBoolValue() ? select.getTrueValue()
                                                : select.getFalseValue());
    }
    return std::optional<llvm::APSInt>();
  }

  FailureOr<bool> enableTarget(const PrivateRoute &route, size_t candidate) {
    if (route.state == candidate)
      return true;
    if (candidate >= states.size() || !states[candidate].enable)
      return false;
    auto origin = normal(route.endpoint.value, route.endpoint.scope);
    if (failed(origin))
      return failure();
    for (const auto &writer : states[candidate].candidates)
      if (sameEndpoint(*origin, writer.enable)) return true;
    return sameEndpoint(*origin, *states[candidate].enable);
  }
  FailureOr<size_t> occurrenceFor(const HardwareIdentityScope &scope) {
    if (occurrences.empty())
      return scope.root->emitOpError()
             << "private route has no actual module occurrences";
    const auto &root = occurrences.front().scope;
    // Every scope reaching this private helper was created from this
    // WiringProof's already-paid exact root bindings (copyScope/childScope).
    // Recheck the root handle and exact path here without rescanning the same
    // immutable bindings for every SSA use.
    if (failed(budget.debit(1, scope.root)))
      return failure();
    if (root.root != scope.root)
      return scope.root->emitOpError()
             << "private route scope differs from its proof root";
    if (failed(budget.debit(SourceCheckBudget::add(1, scope.path.size()),
                            scope.root)))
      return failure();
    auto found = occurrenceIndex.find(occurrenceHash(scope));
    if (found != occurrenceIndex.end())
      for (size_t ordinal : found->second) {
        const auto &path = occurrences[ordinal].scope.path;
        if (failed(
                budget.debit(SourceCheckBudget::add(
                                 1, std::min(path.size(), scope.path.size())),
                             scope.root)))
          return failure();
        if (path == scope.path)
          return ordinal;
      }
    return scope.root->emitOpError()
           << "private route has no actual module occurrence";
  }
  LogicalResult visitPrivate(const HardwareIdentityEndpoint &endpoint,
                             const PrivateRoute &route,
                             std::set<RouteVisitKey> &seen,
                             std::optional<size_t> knownOccurrence = {}) {
    Operation *site = valueSite(endpoint.value);
    if (failed(budget.debit(1, site)))
      return failure();
    if (endpoint.value.use_empty()) {
      if (route.kind == PrivateRoute::Mask) return success();
      return site->emitOpError()
             << "private transaction/check route has a dead end before its "
                "corresponding D/E or expect";
    }
    FailureOr<size_t> resolvedOccurrence =
        knownOccurrence ? FailureOr<size_t>(*knownOccurrence)
                        : occurrenceFor(endpoint.scope);
    if (failed(resolvedOccurrence))
      return failure();
    size_t currentOccurrence = *resolvedOccurrence;
    RouteVisitKey key{endpoint.value.getAsOpaquePointer(),
                      endpoint.resolvedType.getAsOpaquePointer(),
                      currentOccurrence};
    uint64_t comparisons = 1;
    for (uint64_t nodes = seen.size() + 1; nodes > 1; nodes = (nodes + 1) / 2)
      comparisons = SourceCheckBudget::add(comparisons, 2);
    if (failed(budget.debit(comparisons, site)))
      return failure();
    auto insertion = seen.lower_bound(key);
    if (insertion != seen.end() && *insertion == key)
      return success();
    if (failed(charge(budget, site, 1,
                      sizeof(RouteVisitKey) + 4 * sizeof(void *))))
      return failure();
    seen.emplace_hint(insertion, std::move(key));
    const auto &owner = occurrences[currentOccurrence];
    for (auto &use : endpoint.value.getUses()) {
      if (failed(budget.debit(1, use.getOwner())))
        return failure();
      Operation *consumer = use.getOwner();
      if ((route.kind == PrivateRoute::Enable || route.kind == PrivateRoute::Data) && route.state < states.size()) {
        if (!cdcComponentOwners) {
          auto owners = getVerifiedCDCComponentOwners(analysis.getPackage());
          if (failed(owners)) return failure();
          cdcComponentOwners = std::move(*owners);
        }
        auto owner = cdcComponentOwners->find(consumer);
        if (owner != cdcComponentOwners->end()) {
          bool approved = false;
          for (const auto &candidate : states[route.state].candidates) {
            auto effects = getAsyncFIFOEndpointEffects(candidate.rule);
            if (failed(effects)) return failure();
            approved |= llvm::any_of(*effects, [&](const auto &effect) { return effect.resource == owner->second; });
          }
          if (approved) continue;
        }
      }
      unsigned operand = use.getOperandNumber();
      bool sanctioned = false;
      if (route.kind != PrivateRoute::EffectOperand) {
        auto first = allowedUses.lower_bound(
            {currentOccurrence, consumer, operand, 0, PrivateRoute::Data});
        for (; first != allowedUses.end(); ++first) {
          const auto &allowed = *first;
          if (std::get<0>(allowed) != currentOccurrence || std::get<1>(allowed) != consumer ||
              std::get<2>(allowed) != operand) break;
          if (failed(budget.debit(1, consumer))) return failure();
          if (std::get<4>(allowed) != route.kind) continue;
          if (std::get<3>(allowed) == route.state) { sanctioned = true; break; }
          if (route.kind == PrivateRoute::Enable) {
            auto shared = enableTarget(route, std::get<3>(allowed));
            if (failed(shared)) return failure();
            if (*shared) { sanctioned = true; break; }
          }
        }
      }
      if (sanctioned) continue;
      if (route.kind == PrivateRoute::Mask)
        return consumer->emitOpError() << "private write-domain mask escapes its verified composition";

      if (auto extract = dyn_cast<BitsExtractOp>(consumer)) {
        auto next = makeIdentityEndpoint(extract->getResult(0), endpoint.scope,
                                         analysis, budget);
        if (failed(next))
          return failure();
        auto canonical = normal(extract->getResult(0), endpoint.scope);
        auto original = normal(endpoint.value, endpoint.scope);
        if (failed(canonical) || failed(original))
          return failure();
        if (!sameEndpoint(*canonical, *original))
          return extract->emitOpError() << "private transaction value escapes "
                                           "through nonidentity extract";
        if (failed(visitPrivate(*next, route, seen, currentOccurrence)))
          return failure();
        continue;
      }
      if (isa<SourceExpectOp, SourceObserveOp>(consumer)) {
        if (route.kind == PrivateRoute::EffectOperand &&
            consumer == route.terminal && operand == route.operand)
          continue;
        return consumer->emitOpError()
               << "private transaction/effect value escapes to unrelated "
                  "terminal operand";
      }
      if (auto splat = dyn_cast<TableSplatOp>(consumer)) {
        if (route.kind != PrivateRoute::Enable)
          return splat->emitOpError() << "private transaction data escapes through splat";
        auto next = makeIdentityEndpoint(splat.getResult(), endpoint.scope, analysis, budget);
        if (failed(next) || failed(visitPrivate(*next, route, seen, currentOccurrence)))
          return failure();
        continue;
      }
      if (isCDCInstance(dyn_cast<InstanceOp>(consumer)) || isa<CDCRefinementOp>(consumer)) {
        Operation *resource = consumer;
        bool intentPin = false, dataPin = false;
        if (auto instance = dyn_cast<InstanceOp>(consumer)) {
          auto layout = getCDCPrimitiveLayout(instance, owner.bindings);
          if (failed(layout)) return failure();
          if (layout->isFIFO()) {
            unsigned payload = layout->hasIndependentReset() ? 4 : 3;
            intentPin = operand == payload + 1 || operand == payload + 2;
            dataPin = operand == payload;
          }
        } else {
          auto kind = consumer->getAttrOfType<StringAttr>("logical_kind");
          if (kind && kind.getValue() == "async_fifo") {
            unsigned payload = getCDCRefinementPayloadOperand(
                cast<CDCRefinementOp>(consumer));
            intentPin = operand == payload + 1 || operand == payload + 2;
            dataPin = operand == payload;
          }
        }
        bool approved = false;
        if (((route.kind == PrivateRoute::Enable && intentPin) ||
             (route.kind == PrivateRoute::Data && dataPin)) && route.state < states.size()) {
          for (const auto &candidate : states[route.state].candidates) {
            auto effects = getAsyncFIFOEndpointEffects(candidate.rule);
            if (failed(effects)) return failure();
            approved |= llvm::any_of(*effects, [&](const auto &effect) { return effect.resource == resource; });
          }
        }
        if (approved) continue;
        return consumer->emitOpError("private transaction value reaches an unrelated CDC endpoint");
      }
      if (auto update = dyn_cast<acir::LogicalStateUpdateOpInterface>(consumer)) {
        auto logical =
            update.getUpdatedStateQ()
                .getDefiningOp<acir::LogicalStateOpInterface>();
        if (route.kind == PrivateRoute::Data && operand == 1 && logical &&
            stateTerminal(endpoint.scope, logical.getOperation(), route.state))
          continue;
        if (route.kind == PrivateRoute::Enable && operand == 2 && logical) {
          auto found = stateIndex.find({currentOccurrence, logical.getOperation()});
          if (found != stateIndex.end() &&
              stateTerminal(endpoint.scope, logical.getOperation(), found->second)) {
            auto allowed = enableTarget(route, found->second);
            if (failed(allowed)) return failure();
            if (*allowed) continue;
          }
        }
        return update.emitOpError() << "private candidate reaches unrelated logical state update";
      }
      if (auto collection = dyn_cast<CollectionOp>(consumer)) {
        if (analysis.getPrimitiveKind(analysis.resolveCallee(collection)) == "dffe") {
          if (route.kind == PrivateRoute::Data && operand == 3 &&
              stateTerminal(endpoint.scope, collection, route.state))
            continue;
          if (route.kind == PrivateRoute::Enable && operand == 2) {
            auto control = getPhysicalStateControl(collection, 2);
            auto found = stateIndex.find({currentOccurrence, collection});
            if (failed(control)) return failure();
            if (found != stateIndex.end() &&
                stateTerminal(endpoint.scope, collection, found->second)) {
              auto allowed = enableTarget(route, found->second);
              if (failed(allowed)) return failure();
              if (*allowed) continue;
            }
          }
        }
        return collection->emitOpError()
               << "private candidate reaches unrelated Collection pin or owner";
      }
      if (auto instance = dyn_cast<InstanceOp>(consumer)) {
        if (route.kind == PrivateRoute::EffectOperand)
          return instance->emitOpError()
                 << "check suffix escapes its corresponding expect";
        StringRef primitive =
            analysis.getPrimitiveKind(analysis.resolveCallee(instance));
        if (primitive == "dff") {
          // Plain DFF has no enable pin: only the verified candidate data may
          // reach operand 2, and no private enable/mask route is admissible.
          if (route.kind == PrivateRoute::Data && operand == 2 &&
              stateTerminal(endpoint.scope, instance, route.state))
            continue;
          return instance->emitOpError()
                 << "private candidate reaches a plain DFF pin that has no "
                    "verified transaction role";
        }
        if (primitive == "dffe") {
          if (route.kind == PrivateRoute::Data && operand == 3 &&
              stateTerminal(endpoint.scope, instance, route.state))
            continue;
          if (route.kind == PrivateRoute::Enable && operand == 2) {
            if (failed(budget.debit(1, instance)))
              return failure();
            auto found = stateIndex.find({currentOccurrence, instance});
            if (found != stateIndex.end()) {
              size_t ordinal = found->second;
              if (failed(payScope(states[ordinal].scope, budget, instance)) ||
                  failed(payScope(endpoint.scope, budget, instance)))
                return failure();
              if (!stateTerminal(endpoint.scope, instance, ordinal))
                return instance->emitOpError()
                       << "state terminal index differs from actual scope";
              auto allowed = enableTarget(route, ordinal);
              if (failed(allowed))
                return failure();
              if (*allowed)
                continue;
            }
          }
          return instance->emitOpError() << "private candidate D/E reaches "
                                            "unrelated primitive pin or owner";
        }
        auto child =
            dyn_cast_or_null<ModuleOp>(analysis.resolveCallee(instance));
        if (!child)
          return instance->emitOpError() << "private transaction value reaches "
                                            "undeclared primitive/import pin";
        auto nested = childScope(endpoint.scope, instance, budget);
        if (failed(nested))
          return failure();
        auto childIndex = occurrenceFor(*nested);
        if (failed(childIndex))
          return failure();
        const auto &childEntry = occurrences[*childIndex];
        if (!childEntry.wiring)
          return instance->emitOpError()
                 << "private transaction route requires declared child "
                    "incoming pair";
        const TransactionIncomingView *matched = nullptr;
        for (const auto &incoming : childEntry.wiring->incoming)
          if ((route.kind == PrivateRoute::Data &&
               incoming.dataInput == operand) ||
              (route.kind == PrivateRoute::Enable &&
               incoming.enableInput == operand)) {
            matched = &incoming;
            break;
          }
        if (!matched)
          return instance->emitOpError()
                 << "private transaction value escapes through "
                    "public/unrelated child input";
        auto targetIndex = target(childEntry, matched->stateID);
        if (failed(targetIndex))
          return failure();
        bool allowed = *targetIndex == route.state;
        if (route.kind == PrivateRoute::Enable) {
          auto admitted = enableTarget(route, *targetIndex);
          if (failed(admitted))
            return failure();
          allowed = *admitted;
        }
        if (!allowed)
          return instance->emitOpError() << "private transaction route is "
                                            "connected to wrong state owner";
        Value next = route.kind == PrivateRoute::Data ? Value(matched->data)
                                                      : Value(matched->enable);
        auto nextEndpoint =
            makeIdentityEndpoint(next, *nested, analysis, budget);
        if (failed(nextEndpoint) ||
            failed(visitPrivate(*nextEndpoint, route, seen, *childIndex)))
          return failure();
        continue;
      }
      if (auto yielded = dyn_cast<YieldOp>(consumer)) {
        if (route.kind == PrivateRoute::EffectOperand ||
            yielded->getParentOp() != owner.module.operator->() ||
            !owner.wiring || operand < owner.wiring->ports.sourceOutputCount ||
            !owner.parent || operand >= owner.allocation->getNumResults())
          return yielded->emitOpError()
                 << "private transaction value escapes through "
                    "public/unterminated Module or Rule output";
        const auto &parent = occurrences[*owner.parent];
        auto next = makeIdentityEndpoint(owner.allocation->getResult(operand),
                                         parent.scope, analysis, budget);
        if (failed(next) ||
            failed(visitPrivate(*next, route, seen, *owner.parent)))
          return failure();
        continue;
      }
      return consumer->emitOpError()
             << "private transaction value escapes through unrelated Rule "
                "capture or nonidentity operation";
    }
    return success();
  }
  LogicalResult privateUses() {
    for (const auto &route : privateRoutes) {
      std::set<RouteVisitKey> seen;
      if (failed(visitPrivate(route.endpoint, route, seen)))
        return failure();
    }
    return success();
  }
  const HardwareAnalysis &analysis;
  SourceCheckBudget &budget;
  SampledAdmissionValidation &validation;
  const llvm::DenseSet<Operation *> &relevant;
  SmallVector<Occurrence, 0> occurrences;
  SmallVector<State, 0> states;
  SmallVector<HardwareIdentityEndpoint> stops;
  SmallVector<PrivateRoute> privateRoutes;
  llvm::DenseMap<uint64_t, SmallVector<size_t>> occurrenceIndex;
  llvm::DenseMap<std::pair<size_t, Operation *>, size_t> stateIndex;
  llvm::DenseMap<std::pair<size_t, Attribute>, size_t> stateTargetProofs;
  std::set<std::tuple<size_t, Operation *, unsigned, size_t, PrivateRoute::Kind>> allowedUses;
  EffectProofCache &effectProofCache;
  std::optional<HardwareDomainPlan> domainPlan;
  std::optional<llvm::DenseMap<Operation *, Operation *>> cdcComponentOwners;
  bool &provedAvailability;
  std::optional<IdentityMemo> identity;
  std::map<PrefixIndexKey, const SampledAdmissionView *, PrefixIndexLess> writerAdmissions;
};
bool localWitness(ModuleOp module) {
  if (module->hasAttr("ac.sampled_admission") ||
      module->hasAttr("ac.transaction_wiring") ||
      module->hasAttr("ac.internal_ports"))
    return true;
  for (auto &operation : module.getBody().front()) {
    if (isa<acir::LogicalStateOpInterface>(operation) ||
        operation.hasAttr("ac.sampled_admission") ||
        operation.hasAttr("ac.transaction_wiring"))
      return true;
    if (auto expect = dyn_cast<SourceExpectOp>(operation))
      if (expect.getKind() == "guard_known")
        return true;
    if (auto required =
            operation.getAttrOfType<ArrayAttr>("ac.required_checks"))
      for (auto raw : required) {
        auto row = dyn_cast<DictionaryAttr>(raw);
        auto kind = row ? row.getAs<StringAttr>("kind") : StringAttr();
        if (kind && kind.getValue() == "guard_known")
          return true;
      }
  }
  return false;
}
} // namespace
LogicalResult
verifyTransactionWiring(const HardwareAnalysis &analysis,
                        ArrayRef<std::pair<ModuleOp, HardwareBindings>> scopes,
                        SampledAdmissionValidation &validation,
                        SourceCheckBudget &budget) {
  if (failed(validation.verifyInvocation(analysis, budget)))
    return failure();
  // Unrelated ordinary hardware retains its existing analysis limits. This
  // inexpensive witness scan deliberately precedes transaction allocations.
  bool hasWitness = llvm::any_of(scopes, [](const auto &entry) {
    auto module = entry.first;
    return module.getBody().hasOneBlock() && localWitness(module);
  });
  if (!hasWitness)
    return success();
  if (failed(verifyTransactionReturns(analysis,
          [&](uint64_t units, Operation *site) { return budget.debit(units, site); })))
    return failure();
  budget.setPhase("sampled transaction wiring proof");
  llvm::DenseSet<Operation *> relevant, writerRelevant, scanned;
  llvm::DenseMap<Operation *, SmallVector<ModuleOp>> parents;
  SmallVector<ModuleOp> pending, writerPending;
  SmallVector<std::pair<CollectionOp, Operation *>> collections;
  auto mark = [&](ModuleOp module, llvm::DenseSet<Operation *> &selected,
                  SmallVectorImpl<ModuleOp> &worklist) -> LogicalResult {
    if (failed(budget.debit(1, module)))
      return failure();
    if (selected.contains(module.operator->()))
      return success();
    if (failed(charge(budget, module, 1, sizeof(Operation *) + 64)) ||
        failed(charge(budget, module, 1, sizeof(ModuleOp))))
      return failure();
    selected.insert(module.operator->());
    worklist.push_back(module);
    return success();
  };
  // Build reverse ordinary-instance adjacency once from the supplied catalog.
  // Bound roots of one definition share this relation; actual bindings remain
  // distinct in WiringProof. Every scan, set/map operation and allocation pays
  // the same invocation budget before work or mutation.
  for (const auto &entry : scopes) {
    auto module = entry.first;
    if (failed(budget.debit(1, module)))
      return failure();
    if (scanned.contains(module.operator->()))
      continue;
    if (failed(charge(budget, module, 1, sizeof(Operation *) + 64)))
      return failure();
    scanned.insert(module.operator->());
    if (!module.getBody().hasOneBlock())
      return module->emitOpError()
             << "transaction catalog requires one graph block";
    // The initial witness scan performed no allocations; account this catalog
    // scan before using its result to seed the worklist. This query reads only
    // the array handle and emptiness, so it does not traverse nested CheckIDs.
    // Their semantic validators retain their own metadata accounting.
    bool hasCheckBoundary = false;
    for (auto &operation : module.getBody().front()) {
      if (failed(budget.debit(1, &operation)))
        return failure();
      if (isa<RuleOp>(operation))
        if (auto required =
                operation.getAttrOfType<ArrayAttr>("ac.required_checks"))
          hasCheckBoundary |= !required.empty();
    }
    // Totality identity follows ordinary instances. Their check-only suffixes
    // remain private boundaries without requiring transaction companions.
    if ((localWitness(module) || hasCheckBoundary) &&
        failed(mark(module, relevant, pending)))
      return failure();
    if (module->hasAttr("ac.transaction_wiring")) {
      auto wiring = validation.wiring(module, entry.second);
      if (failed(wiring))
        return failure();
      for (const auto &writer : (*wiring)->writers) {
        if (failed(budget.debit(1, writer.rule)))
          return failure();
        // Ownership records preserve write intent even when fire is known
        // false or the candidate is an identity write. Do not infer absence of
        // a writer from unused results or from lowered data expressions.
        if (!writer.candidates.empty() &&
            failed(mark(module, writerRelevant, writerPending)))
          return failure();
      }
    }
    for (auto collection : module.getBody().front().getOps<CollectionOp>()) {
      if (failed(budget.debit(1, collection)))
        return failure();
      auto *callee = analysis.resolveCallee(collection);
      if (!callee)
        return collection->emitOpError()
               << "transaction collection callee must resolve in the catalog";
      if (failed(charge(budget, collection, 1,
                        sizeof(std::pair<CollectionOp, Operation *>))))
        return failure();
      collections.push_back({collection, callee});
    }
    for (auto instance : module.getBody().front().getOps<InstanceOp>()) {
      if (failed(budget.debit(1, instance)))
        return failure();
      auto child = dyn_cast_or_null<ModuleOp>(analysis.resolveCallee(instance));
      if (!child)
        continue;
      if (failed(budget.debit(1, instance)))
        return failure();
      if (!parents.contains(child.operator->())) {
        if (failed(charge(budget, instance, 1,
                          sizeof(Operation *) + sizeof(SmallVector<ModuleOp>) +
                              64)))
          return failure();
        parents.try_emplace(child.operator->());
      }
      if (failed(charge(budget, instance, 1, sizeof(ModuleOp))))
        return failure();
      parents.find(child.operator->())->second.push_back(module);
    }
  }
  auto propagate = [&](llvm::DenseSet<Operation *> &selected,
                       SmallVectorImpl<ModuleOp> &worklist) -> LogicalResult {
    while (!worklist.empty()) {
      auto module = worklist.pop_back_val();
      if (failed(budget.debit(1, module)))
        return failure();
      auto found = parents.find(module.operator->());
      if (found == parents.end())
        continue;
      for (auto parent : found->second)
        if (failed(mark(parent, selected, worklist)))
          return failure();
    }
    return success();
  };
  if (failed(propagate(relevant, pending)) ||
      failed(propagate(writerRelevant, writerPending)))
    return failure();
  for (const auto &[collection, callee] : collections) {
    if (failed(budget.debit(2, collection)))
      return failure();
    if (callee->hasAttr("ac.internal_ports"))
      return collection->emitOpError() << "transaction Collection callee "
                                          "cannot have internal routing ports";
    if (writerRelevant.contains(callee))
      return collection->emitOpError()
             << "transaction Collection callee cannot contain a local or "
                "descendant writer";
  }
  SmallVector<const std::pair<ModuleOp, HardwareBindings> *, 0> verifiedRoots;
  EffectProofCache effectProofCache(usesNamedHardwareDomains(analysis.getPackage()));
  bool provedAvailability = false;
  for (const auto &entry : scopes) {
    const auto &[module, bindings] = entry;
    if (failed(budget.debit(1, module)))
      return failure();
    if (!relevant.contains(module.operator->()))
      continue;
    // Catalog entries describe shared templates. Schema preparation above is
    // not an executable occurrence verdict; the mandatory bound-definition
    // inventory supplies separate complete actuals for every reachable owner.
    bool concrete = true;
    auto definition = module;
    for (Attribute raw : definition.getParameters()) {
      auto name = cast<DictionaryAttr>(raw).getAs<StringAttr>("name");
      auto found = bindings.integers.find(name.getValue());
      if (found == bindings.integers.end() ||
          (isa<StaticExprAttr>(found->second) &&
           !analysis.isStaticEvaluable(found->second, bindings))) concrete = false;
    }
    if (!concrete) continue;
    bool verified = false;
    for (const auto *prior : verifiedRoots) {
      if (failed(budget.debit(1, module)))
        return failure();
      if (prior->first != module)
        continue;
      if (failed(budget.debit(SourceCheckBudget::add(
                                  SourceCheckBudget::bindings(bindings),
                                  SourceCheckBudget::bindings(prior->second)),
                              module)))
        return failure();
      if (sameHardwareBindings(prior->second, bindings)) {
        verified = true;
        break;
      }
    }
    if (verified)
      continue;
    WiringProof proof(analysis, budget, relevant, validation, effectProofCache,
                      provedAvailability);
    if (failed(proof.run(module, bindings)))
      return failure();
    // Record only completed root proofs; child visits do not prove that child
    // as a root with its own complete occurrence and private-use checks.
    if (failed(charge(budget, module, 1, sizeof(&entry))))
      return failure();
    verifiedRoots.push_back(&entry);
  }
  return success();
}
} // namespace acir::ac::detail
