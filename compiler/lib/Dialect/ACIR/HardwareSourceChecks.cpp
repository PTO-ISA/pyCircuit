#include "HardwareSourceChecks.h"
#include "HardwarePhysicalEvents.h"
#include "ACIRSourceContracts.h"
#include "HardwareSampledAdmission.h"
#include "HardwareSourceCheckPreflight.h"
#include "SourceProvenance.h"
#include "pycircuit/Dialect/ACIR/HardwareDomains.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/Verifier.h"
#include "llvm/ADT/APSInt.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/ScopeExit.h"
#include <algorithm>
#include <functional>
#include <limits>
#include <map>
#include <set>

using namespace mlir;
namespace acir::ac {
namespace {
// Author observers are distinguished from compiler-internal case equality by
// retained body provenance. Helpers are expanded into this definition before
// publication; the source-unit contract authenticates their actual bodies.
// Follow every use, including branch control, before any generic folding can
// remove a diagnostic/functional mixed use. Field paths and ordinary operation
// dependencies come from the same analysis as hardware scheduling.
LogicalResult verifyObserverUses(const HardwareAnalysis &analysis,
                                 ModuleOp definition,
                                 const HardwareBindings &bindings,
                                 const llvm::DenseMap<Operation *, detail::SampledAdmissionView>
                                     &sampledRules,
                                 detail::SourceCheckBudget &budget) {
  using Budget = detail::SourceCheckBudget;
  llvm::DenseMap<Value, SmallVector<FieldPath, 0>> seen;
  SmallVector<WireEndpoint, 0> pending;
  auto debit = [&](uint64_t units, Operation *site) {
    return budget.debit(units, site);
  };
  auto push = [&](Value value, ArrayRef<StringAttr> path,
                  Operation *site) -> LogicalResult {
    if (failed(debit(Budget::add(1, path.size()), site)))
      return failure();
    auto &paths = seen[value];
    for (const auto &prior : paths) {
      if (failed(debit(Budget::add(1, path.size()), site)))
        return failure();
      if (ArrayRef<StringAttr>(prior) == path)
        return success();
    }
    if (failed(
            debit(Budget::bytes(Budget::add(
                      4 * sizeof(WireEndpoint),
                      Budget::multiply(4 * sizeof(StringAttr), path.size()))),
                  site)))
      return failure();
    paths.emplace_back(path.begin(), path.end());
    pending.push_back({value, FieldPath(path.begin(), path.end())});
    return success();
  };
  auto results = [&](Operation *operation) -> LogicalResult {
    for (Value result : operation->getResults()) {
      auto paths =
          analysis.getFieldPaths(result.getType(), bindings, operation, debit);
      if (failed(paths))
        return failure();
      for (const auto &path : *paths)
        if (failed(push(result, path, operation)))
          return failure();
    }
    return success();
  };
  auto scan = definition.walk([&](Operation *operation) {
    if (failed(debit(1, operation)))
      return WalkResult::interrupt();
    auto marker = operation->getAttr("ac.verification_observer");
    if (!marker)
      return WalkResult::advance();
    auto name = dyn_cast<StringAttr>(marker);
    auto compare = dyn_cast<BitsCompareOp>(operation);
    auto origin = operation->getAttrOfType<DictionaryAttr>("ac.origin");
    if (!name ||
        (name.getValue() != "case_eq" && name.getValue() != "is_known") ||
        !compare || compare.getPredicate() != "case_eq" || !origin ||
        failed(detail::verifyOccurrence(
            origin, [&] { return operation->emitOpError(); }))) {
      operation->emitOpError() << "four-state observer requires authenticated "
                                  "source comparison provenance";
      return WalkResult::interrupt();
    }
    return failed(results(operation)) ? WalkResult::interrupt()
                                      : WalkResult::advance();
  });
  if (scan.wasInterrupted())
    return failure();
  auto reject = [](Operation *operation) -> LogicalResult {
    return operation->emitOpError()
           << "four-state observer is verification-only; its data or control "
              "dependency reaches a functional use";
  };
  auto diagnosticBranch = [&](Operation *branch) -> LogicalResult {
    auto checked = branch->walk([&](Operation *operation) {
      if (failed(debit(1, operation)))
        return WalkResult::interrupt();
      if (operation == branch)
        return WalkResult::advance();
      // SourceExpect's own verifier authenticates authored assertions and the
      // generated range/knownness obligations. They are all diagnostic sinks.
      if (isa<SourceExpectOp, SourceObserveOp, YieldOp>(operation) ||
          operation->getName().getStringRef() == "scf.yield" ||
          operation->getName().getStringRef() == "scf.if" ||
          detail::isCombinationalHardwareOperation(operation))
        return WalkResult::advance();
      (void)reject(operation);
      return WalkResult::interrupt();
    });
    if (checked.wasInterrupted())
      return failure();
    // An unchanged SSA yield in both arms has no control dependence.
    for (auto [index, result] : llvm::enumerate(branch->getResults())) {
      bool unchanged = branch->getNumRegions() == 2;
      Value common;
      for (Region &region : branch->getRegions()) {
        if (!region.hasOneBlock() || region.front().empty()) {
          unchanged = false;
          break;
        }
        Operation *terminator = region.front().getTerminator();
        if (index >= terminator->getNumOperands()) {
          unchanged = false;
          break;
        }
        Value yielded = terminator->getOperand(index);
        if (common && common != yielded)
          unchanged = false;
        common = yielded;
      }
      if (unchanged)
        continue;
      auto paths =
          analysis.getFieldPaths(result.getType(), bindings, branch, debit);
      if (failed(paths))
        return failure();
      for (const auto &path : *paths)
        if (failed(push(result, path, branch)))
          return failure();
    }
    return success();
  };
  // Memoize only direct dependency edges within this immutable invocation.
  // Common Struct/ValueMerge/Table rules preserve unrelated field authority.
  struct ResultEdges {
    WireEndpoint output;
    SmallVector<WireEndpoint> inputs;
  };
  llvm::DenseMap<Operation *, SmallVector<ResultEdges, 0>> edges;
  auto propagate = [&](Operation *operation,
                       const WireEndpoint &input) -> LogicalResult {
    auto found = edges.find(operation);
    if (found == edges.end()) {
      SmallVector<ResultEdges, 0> described;
      for (Value result : operation->getResults()) {
        auto paths = analysis.getFieldPaths(result.getType(), bindings,
                                            operation, debit);
        if (failed(paths))
          return failure();
        for (const auto &path : *paths) {
          auto dependencies =
              analysis.getDependencies(result, path, bindings, debit);
          if (failed(dependencies))
            return failure();
          uint64_t storage = sizeof(ResultEdges);
          for (const auto &endpoint : *dependencies)
            storage = Budget::add(
                storage, Budget::add(sizeof(WireEndpoint),
                                     Budget::multiply(endpoint.path.size(),
                                                      sizeof(StringAttr))));
          if (failed(debit(Budget::bytes(Budget::multiply(4, storage)),
                           operation)))
            return failure();
          described.push_back({{result, path}, std::move(*dependencies)});
        }
      }
      found = edges.try_emplace(operation, std::move(described)).first;
    }
    for (const auto &edge : found->second)
      for (const auto &dependency : edge.inputs) {
        if (failed(debit(Budget::add(1, dependency.path.size()), operation)))
          return failure();
        if (dependency == input &&
            failed(push(edge.output.value, edge.output.path, operation)))
          return failure();
      }
    return success();
  };
  while (!pending.empty()) {
    WireEndpoint endpoint = pending.pop_back_val();
    Value value = endpoint.value;
    for (OpOperand &use : value.getUses()) {
      Operation *user = use.getOwner();
      unsigned index = use.getOperandNumber();
      if (failed(debit(1, user)))
        return failure();
      if (isa<SourceExpectOp>(user)) {
        if (index < 2)
          continue;
        return reject(user);
      }
      if (isa<SourceObserveOp>(user))
        continue;
      if (user->getName().getStringRef() == "scf.if") {
        if (failed(diagnosticBranch(user)))
          return failure();
        continue;
      }
      if (isa<RuleOp>(user)) {
        for (Region &region : user->getRegions()) {
          if (!region.hasOneBlock() ||
              index >= region.front().getNumArguments())
            return reject(user);
          if (failed(push(region.front().getArgument(index), endpoint.path,
                          user)))
            return failure();
        }
        continue;
      }
      if (isa<YieldOp>(user) || user->getName().getStringRef() == "scf.yield") {
        Operation *owner = user->getParentOp();
        if (auto sampled = sampledRules.find(owner); sampled != sampledRules.end()) {
          const auto &view = sampled->second;
          // A guard owns the raw half of its verified check pair. A selected
          // diagnostic branch can use an observer without admitting a Rule.
          if (index >= view.checkBase) {
            uint64_t offset = index - view.checkBase;
            if (offset % 2 == 0 && offset / 2 < view.controls.size()) {
              auto kind = view.controls[offset / 2].kind;
              if (kind == detail::SampledControlKind::CallableGuard ||
                  kind == detail::SampledControlKind::OrderedGuard)
                return reject(user);
            }
          }
        }
        if (!isa<RuleOp, TableMapOp, TableMatchOp>(owner) &&
            owner->getName().getStringRef() != "scf.if")
          return reject(user);
        if (index >= owner->getNumResults())
          return reject(user);
        if (failed(push(owner->getResult(index), endpoint.path, user)))
          return failure();
        continue;
      }
      // Index/admission/resource/call operands remain functional boundaries.
      if ((isa<TableReadOp, TableGetOp>(user) && index != 0) || isa<TableIndexOp>(user))
        return reject(user);
      if (detail::isCombinationalHardwareOperation(user)) {
        if (failed(propagate(user, endpoint)))
          return failure();
        // The common dependency analysis specifies Table region bindings too.
        for (Region &region : user->getRegions())
          for (Block &block : region)
            for (BlockArgument argument : block.getArguments()) {
              auto paths = analysis.getFieldPaths(argument.getType(), bindings,
                                                  user, debit);
              if (failed(paths))
                return failure();
              for (const auto &path : *paths) {
                auto dependencies =
                    analysis.getDependencies(argument, path, bindings, debit);
                if (failed(dependencies))
                  return failure();
                for (const auto &dependency : *dependencies)
                  if (dependency == endpoint &&
                      failed(push(argument, path, user)))
                    return failure();
              }
            }
        continue;
      }
      return reject(user);
    }
  }
  return success();
}

LogicalResult predicate(const HardwareAnalysis &analysis, Value value,
                        const HardwareBindings &bindings, Operation *site) {
  if (!isa<BitsType>(value.getType()))
    return site->emitOpError() << "source check operand requires one-bit Bits";
  auto width = analysis.getPackedWidth(value.getType(), bindings, site);
  if (failed(width))
    return failure();
  if (*width != 1)
    return site->emitOpError() << "source check operand must have width one";
  return success();
}
FailureOr<Value> carrier(const HardwareAnalysis &analysis, Value value,
                         const HardwareBindings &bindings,
                         detail::SourceCheckBudget &budget) {
  llvm::DenseSet<Value> seen;
  while (auto extract = value.getDefiningOp<BitsExtractOp>()) {
    if (failed(budget.debit(1 + detail::SourceCheckBudget::bytes(sizeof(Value)),
                            extract)))
      return failure();
    if (!seen.insert(value).second)
      return extract.emitOpError() << "cyclic source check carrier association";
    if (failed(analysis.verifyResolvedOperation(extract, bindings)))
      return failure();
    auto low = analysis.evaluateStatic(extract.getLow(), bindings, extract);
    auto input = analysis.getPackedWidth(extract.getInput().getType(), bindings,
                                         extract);
    auto output = analysis.getPackedWidth(value.getType(), bindings, extract);
    if (failed(low) || failed(input) || failed(output))
      return failure();
    auto integer = dyn_cast<MathIntAttr>(*low);
    if (!integer || !llvm::APSInt(integer.getCanonicalValue()).isZero() ||
        *input != *output)
      break;
    value = extract.getInput();
  }
  return value;
}
// Debit every metadata node and string traversal. The iterative work stack
// retains capacity while visiting siblings, and prepays only actual growth.
LogicalResult payEffectMetadata(
    Attribute attribute, Operation *site,
    const std::function<LogicalResult(uint64_t, Operation *)> &debit) {
  using Budget = detail::SourceCheckBudget;
  auto pay = [&](uint64_t units) {
    return debit ? debit(units, site) : success();
  };
  if (failed(pay(1)))
    return failure();
  if (!attribute)
    return success();
  if (auto text = dyn_cast<StringAttr>(attribute))
    return pay(Budget::bytes(text.getValue().size()));
  if (!isa<ArrayAttr, DictionaryAttr>(attribute))
    return success();
  SmallVector<Attribute, 0> pending;
  auto push = [&](Attribute value) -> LogicalResult {
    if (failed(pay(1)))
      return failure();
    if (pending.size() == pending.capacity()) {
      uint64_t capacity = Budget::multiply(
          std::max(uint64_t(1), uint64_t(pending.capacity())), 2);
      uint64_t storage =
          Budget::multiply(capacity - pending.capacity(), sizeof(Attribute));
      if (capacity == std::numeric_limits<uint64_t>::max() ||
          storage == std::numeric_limits<uint64_t>::max() ||
          capacity > pending.max_size())
        return site->emitOpError()
               << "source effect metadata exceeds host stack capacity";
      if (failed(pay(Budget::bytes(storage))))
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
        if (failed(push(item.getName())) || failed(push(item.getValue())))
          return failure();
    }
    return success();
  };
  if (failed(children(attribute)))
    return failure();
  while (!pending.empty()) {
    Attribute value = pending.pop_back_val();
    if (auto text = dyn_cast_or_null<StringAttr>(value)) {
      if (failed(pay(Budget::bytes(text.getValue().size()))))
        return failure();
    } else if (failed(children(value)))
      return failure();
  }
  return success();
}
// Only statement arms extend a callable body; the shared placement walk is
// detail::sourceEffectCallable, defined with the observation grammar in the
// operations layer.
int compareCheckWithinRegistration(DictionaryAttr lhs, DictionaryAttr rhs) {
  for (StringRef key : {"check", "obligation"})
    if (int order =
            detail::compareClosedSourceStructure(lhs.get(key), rhs.get(key)))
      return order;
  return 0;
}
} // namespace
// The observation grammar (structure, spec and module identity duplicates)
// lives in the operations layer (ACIRModuleOps.cpp) so the native verifiers
// keep it; this tier keeps the source-placement path-width predicate the
// native verifier used to run with empty bindings, now under the caller's
// actual bindings (B2 step-2 design r7 diagnostic-site move).
LogicalResult detail::verifySourceObservationWidths(
    const HardwareAnalysis &analysis, SourceObserveOp observe,
    const HardwareBindings &bindings) {
  if (!detail::sourceEffectCallable(observe))
    return success();
  return predicate(analysis, observe->getOperand(0), bindings, observe);
}

#include "HardwareTransactionReturns.inc"

LogicalResult detail::verifyRoutedRegistration(
    const HardwareAnalysis &analysis, RuleOp rule,
    const std::function<LogicalResult(uint64_t, Operation *)> &debit) {
  auto error = [&] { return rule.emitOpError(); };
  auto pay = [&](uint64_t units) {
    return debit ? debit(units, rule) : success();
  };
  auto metadata = [&](Attribute value) {
    return payEffectMetadata(value, rule, debit);
  };
  auto path = rule->getAttrOfType<ArrayAttr>("ac.registration_path");
  auto original = rule->getAttrOfType<DictionaryAttr>("ac.lexical_registration");
  auto lexical = rule->getAttrOfType<FlatSymbolRefAttr>("ac.registration_owner");
  auto physical = dyn_cast<ModuleOp>(rule->getParentOp());
  if (!physical || !rule->hasAttr("ac.sampled_admission") || !path ||
      path.empty() || path.size() > 128 || !original || !lexical)
    return error() << "routed registration requires its complete lexical identity";
  for (Attribute value : {Attribute(path), Attribute(original),
                         Attribute(lexical), rule->getAttr("occurrence")})
    if (failed(metadata(value)))
      return failure();
  if (failed(verifyOccurrence(original, error)))
    return failure();
  Builder builder(rule.getContext());
  SmallVector<Attribute> expansion, prefix, invocation;
  ModuleOp current = physical;
  auto appendExpansion = [&](DictionaryAttr occurrence,
                             ModuleOp callee) -> LogicalResult {
    auto frames = occurrence.getAs<ArrayAttr>("expansion");
    if (failed(pay(SourceCheckBudget::multiply(frames.size() + 1,
                                               1 + sizeof(Attribute)))))
      return failure();
    llvm::append_range(expansion, frames);
    expansion.push_back(builder.getDictionaryAttr({
        builder.getNamedAttr("kind", builder.getStringAttr("call")),
        builder.getNamedAttr("site", occurrence.get("site")),
        builder.getNamedAttr("callee",
                             FlatSymbolRefAttr::get(callee.getSymNameAttr()))}));
    return success();
  };
  for (Attribute raw : path) {
    auto occurrence = dyn_cast<DictionaryAttr>(raw);
    if (!occurrence || failed(verifyOccurrence(occurrence, error)) ||
        failed(verifyOriginDefinition(
            occurrence, FlatSymbolRefAttr::get(current.getSymNameAttr()),
            "routed registration allocation", error)))
      return failure();
    InstanceOp selected;
    for (auto instance : current.getBody().front().getOps<InstanceOp>()) {
      if (failed(pay(1)) || failed(metadata(instance.getOccurrence())))
        return failure();
      if (instance.getOccurrence() != occurrence)
        continue;
      if (selected)
        return error() << "routed registration allocation is ambiguous";
      selected = instance;
    }
    auto child = selected
                     ? dyn_cast_or_null<ModuleOp>(analysis.resolveCallee(selected))
                     : ModuleOp();
    if (!child || !child.getBody().hasOneBlock() ||
        !analysis.getPrimitiveKind(child).empty())
      return error() << "routed registration path must identify ordinary instances";
    if (failed(appendExpansion(occurrence, child)) ||
        failed(pay(SourceCheckBudget::multiply(prefix.size() + 1, 4))))
      return failure();
    prefix.push_back(occurrence);
    invocation.push_back(builder.getDictionaryAttr({
        builder.getNamedAttr("call", occurrence),
        builder.getNamedAttr("receiver", builder.getDictionaryAttr({
            builder.getNamedAttr("instance_path", builder.getArrayAttr(prefix))}))}));
    current = child;
  }
  if (lexical.getValue() != current.getSymName() ||
      failed(verifyOriginDefinition(original, lexical,
                                    "routed lexical registration", error)) ||
      failed(appendExpansion(original, current)))
    return error() << "routed registration lexical owner differs from its allocation";
  auto expected = builder.getDictionaryAttr({
      builder.getNamedAttr("site", cast<DictionaryAttr>(path[0]).get("site")),
      builder.getNamedAttr("expansion", builder.getArrayAttr(expansion))});
  if (rule->getAttr("occurrence") != expected)
    return error() << "routed registration identity differs from its lexical path";

  // Only the three declared identity carriers contain invocation frames.
  // Their complete closed schemas remain with sampled admission validation.
  if (failed(pay(SourceCheckBudget::add(1, rule->getAttrs().size()))))
    return failure();
  auto sampled = rule->getAttrOfType<DictionaryAttr>("ac.sampled_admission");
  if (!sampled || sampled.size() < 6 || sampled.size() > 11)
    return error() << "routed registration requires sampled identity carriers";
  auto checkPrefix = [&](DictionaryAttr carrier,
                    uint64_t fields) -> LogicalResult {
    if (!carrier || carrier.size() != fields)
      return error() << "routed registration requires a typed identity carrier";
    // Bound the field lookup before reading the invocation array. The grammar
    // owner separately checks every frame and all non-invocation fields.
    if (failed(pay(fields + 1)))
      return failure();
    auto frames = carrier.getAs<ArrayAttr>("invocation");
    if (!frames || frames.size() < invocation.size())
      return error() << "routed invocation omits or changes its lexical allocation prefix";
    if (failed(pay(invocation.size())))
      return failure();
    if (!llvm::equal(frames.getValue().take_front(invocation.size()), invocation))
      return error() << "routed invocation omits or changes its lexical allocation prefix";
    return success();
  };
  for (StringRef key : {"controls", "body_checks", "observations"}) {
    if (failed(pay(sampled.size() + 1)))
      return failure();
    auto rows = sampled.getAs<ArrayAttr>(key);
    if (!rows)
      return error() << "routed registration requires sampled identity arrays";
    for (Attribute raw : rows) {
      if (failed(pay(1)))
        return failure();
      auto carrier = dyn_cast<DictionaryAttr>(raw);
      if (key == "observations") {
        if (!carrier || carrier.size() != 3)
          return error() << "routed registration requires an observation row";
        if (failed(pay(carrier.size() + 1)))
          return failure();
        carrier = carrier.getAs<DictionaryAttr>("id");
      }
      if (failed(checkPrefix(carrier, key == "body_checks" ? 3 : 5)))
        return failure();
    }
  }
  return success();
}

LogicalResult detail::verifySourceEffectSpan(
    const HardwareAnalysis &analysis, DictionaryAttr sourceOwner,
    ArrayAttr invocation, DictionaryAttr location, Operation *site,
    const std::function<LogicalResult(uint64_t, Operation *)> &debit) {
  auto error = [&] { return site->emitOpError(); };
  auto reference = site->getAttr("ac.source_site");
  if (!reference) {
    if (location.getAs<StringAttr>("path") != sourceOwner.getAs<StringAttr>("path"))
      return error() << "source effect span must match logical owner SourceOwner";
    return success();
  }
  StringRef kind;
  if (auto observation = dyn_cast<SourceObserveOp>(site)) {
    auto id = observation->getAttrOfType<DictionaryAttr>("ac.observation_id");
    if (id && id.get("flattened_owner"))
      kind = "ac.observe";
  } else if (auto assertion = dyn_cast<SourceExpectOp>(site);
             assertion && assertion.getKind() == "assert") {
    kind = "ac.expect";
  }
  auto index = dyn_cast<DenseI32ArrayAttr>(reference);
  if (kind.empty() || !invocation.empty() || !index ||
      failed(payEffectMetadata(reference, site, debit)))
    return error() << "authored source reference requires a flattened effect";
  auto package = analysis.getPackage();
  auto records = package->getAttrOfType<ArrayAttr>(sourceSitesAttr);
  auto authored = lookupAuthoredSiteLocation(records, index, kind);
  if (!authored || authoredSiteSpan(authored) != location)
    return error() << "flattened effect span must equal its authored source reference";
  auto lexicalOwner = cast<DictionaryAttr>(cast<ArrayAttr>(records[index[0]])[0]);
  auto owners = package->getAttrOfType<ArrayAttr>("ac.source_units");
  if (!owners || (debit && failed(debit(owners.size(), site))) ||
      !llvm::is_contained(owners, lexicalOwner) ||
      failed(verifySourceOwner(lexicalOwner, error)))
    return error() << "flattened effect requires an admitted lexical SourceOwner";
  return success();
}

FailureOr<detail::ResolvedSourceEffectOwner> detail::resolveSourceEffectOwner(
    const HardwareAnalysis &analysis, ModuleOp physical,
    const HardwareBindings &physicalBindings, DictionaryAttr registration,
    DictionaryAttr site, ArrayAttr invocation, DictionaryAttr location,
    Operation *diagnosticSite,
    const std::function<LogicalResult(uint64_t, Operation *)> &debit) {
  using Budget = SourceCheckBudget;
  auto pay = [&](uint64_t cost, Operation *operation) {
    return debit ? debit(cost, operation) : success();
  };
  auto metadata = [&](Attribute attr) {
    return payEffectMetadata(attr, diagnosticSite, debit);
  };
  auto error = [&] { return diagnosticSite->emitOpError(); };
  for (Attribute attr : {Attribute(registration), Attribute(site),
                         Attribute(invocation), Attribute(location)})
    if (failed(metadata(attr)))
      return failure();
  if (!physical || physicalBindings.owner != physical ||
      physical->getParentOp() != analysis.getPackage().getOperation() ||
      !physical.getBody().hasOneBlock())
    return error()
           << "source effect bindings require its analyzed physical Module";
  if (failed(verifyOccurrence(registration, error)) ||
      failed(verifyOccurrence(site, error)) ||
      failed(verifySourceSpan(location, error)) || !invocation)
    return failure();
  for (Attribute raw : invocation) {
    auto frame = dyn_cast<DictionaryAttr>(raw);
    if (!frame || frame.size() != 2 ||
        failed(verifyOccurrence(frame.getAs<DictionaryAttr>("call"), error)) ||
        failed(verifyOwnerRef(frame.getAs<DictionaryAttr>("receiver"), error)))
      return error()
             << "source effect invocation requires exact call/receiver frames";
  }
  if (failed(pay(Budget::add(Budget::bytes(sizeof(ResolvedSourceEffectOwner)),
                             Budget::bindings(physicalBindings)),
                 diagnosticSite)))
    return failure();
  ResolvedSourceEffectOwner result{physical, physicalBindings, {}};
  auto origin = [&](DictionaryAttr occurrence, ModuleOp module,
                    StringRef description) -> LogicalResult {
    if (failed(metadata(occurrence)))
      return failure();
    return verifyOriginDefinition(
        occurrence, FlatSymbolRefAttr::get(module.getSymNameAttr()),
        description, [&] { return diagnosticSite->emitOpError(); });
  };
  if (failed(origin(registration, physical, "source effect registration")))
    return failure();
  // Each receiver is relative to the physical routing definition. A statically
  // bound Module reference may cross to a sibling; the preceding frame still
  // authenticates the call's lexical origin before the new path is resolved.
  // Restart at the routing root so aliases and distinct allocations keep their
  // actual identity rather than being interpreted as a suffix of the caller.
  auto descend = [&](ArrayAttr path) -> LogicalResult {
    if (failed(pay(Budget::bindings(physicalBindings), diagnosticSite)))
      return failure();
    result.terminal = physical;
    result.bindings = physicalBindings;
    result.path.clear();
    for (size_t index = 0; index < path.size(); ++index) {
      InstanceOp found;
      for (auto &op : result.terminal.getBody().front()) {
        if (!isa<InstanceOp, CollectionOp>(op))
          continue;
        if (failed(pay(1, &op)) || failed(metadata(op.getAttr("occurrence"))))
          return failure();
        if (failed(
                verifyOccurrence(op.getAttrOfType<DictionaryAttr>("occurrence"),
                                 [&] { return op.emitOpError(); })))
          return failure();
        if (op.getAttr("occurrence") != path[index])
          continue;
        if (isa<CollectionOp>(op) || found)
          return diagnosticSite->emitOpError()
                 << "source effect owner requires unique ordinary instances";
        found = cast<InstanceOp>(op);
      }
      auto child =
          found ? dyn_cast_or_null<ModuleOp>(analysis.resolveCallee(found))
                : ModuleOp();
      if (!child || !child.getBody().hasOneBlock() ||
          !analysis.getPrimitiveKind(child).empty())
        return diagnosticSite->emitOpError()
               << "source effect owner path must resolve ordinary definitions";
      if (failed(origin(found->getAttrOfType<DictionaryAttr>("occurrence"),
                        result.terminal, "source effect owner allocation")))
        return failure();
      if (failed(pay(Budget::add(Budget::bytes(sizeof(InstanceOp)),
                                 Budget::bindings(result.bindings)),
                     diagnosticSite)))
        return failure();
      auto bindings = analysis.bindInstance(found, result.bindings);
      if (failed(bindings))
        return failure();
      if (failed(pay(Budget::bindings(*bindings), diagnosticSite)))
        return failure();
      result.path.push_back(found);
      result.terminal = child;
      result.bindings = std::move(*bindings);
    }
    return success();
  };
  for (auto raw : invocation) {
    auto frame = cast<DictionaryAttr>(raw);
    if (failed(origin(frame.getAs<DictionaryAttr>("call"), result.terminal,
                      "source effect invocation call")) ||
        failed(descend(frame.getAs<DictionaryAttr>("receiver")
                           .getAs<ArrayAttr>("instance_path"))))
      return failure();
  }
  if (failed(origin(site, result.terminal, "source effect site")))
    return failure();
  auto sourceOwner =
      result.terminal->getAttrOfType<DictionaryAttr>("source_owner");
  if (failed(metadata(sourceOwner)) ||
      failed(verifySourceOwner(sourceOwner,
                               [&] { return diagnosticSite->emitOpError(); })))
    return failure();
  if (failed(verifySourceEffectSpan(analysis, sourceOwner, invocation, location,
                                    diagnosticSite, debit)))
    return failure();
  return std::move(result);
}

FailureOr<detail::ResolvedSourceEffectOwner> detail::resolveObservationOwner(
    const HardwareAnalysis &analysis, SourceObserveOp observe,
    const HardwareBindings &physicalBindings,
    const std::function<LogicalResult(uint64_t, Operation *)> &debit) {
  using Budget = SourceCheckBudget;
  auto pay = [&](uint64_t cost) {
    return debit ? debit(cost, observe) : success();
  };
  // Pay actual terminal shape/spec validation before using its typed identity.
  for (StringRef key : {"ac.observation_id", "ac.location", "spec", "kind"})
    if (failed(payEffectMetadata(observe->getAttr(key), observe, debit)))
      return failure();
  if (failed(pay(
          Budget::add(8, Budget::multiply(2, observe->getNumOperands())))) ||
      failed(verifySourceObservationStructure(observe)) ||
      failed(predicate(analysis, observe->getOperand(0), physicalBindings,
                       observe)))
    return failure();
  auto id = observe->getAttrOfType<DictionaryAttr>("ac.observation_id");
  return resolveSourceEffectOwner(
      analysis, dyn_cast<ModuleOp>(observe->getParentOp()), physicalBindings,
      id.getAs<DictionaryAttr>("registration"),
      id.getAs<DictionaryAttr>("site"), id.getAs<ArrayAttr>("invocation"),
      observe->getAttrOfType<DictionaryAttr>("ac.location"), observe, debit);
}

FailureOr<SmallVector<HardwareCheckBinding>>
detail::definitionSourceChecks(const HardwareAnalysis &analysis,
                               ModuleOp definition,
                               const HardwareBindings &bindings,
                               detail::SampledAdmissionValidation &validation,
                               detail::SourceCheckBudget &budget) {
  if (failed(validation.verifyInvocation(analysis, budget)))
    return failure();
  if (!definition)
    return analysis.getPackage().emitOpError()
           << "source checks require a Module definition";
  if (definition->getNumRegions() != 1 || !definition.getBody().hasOneBlock())
    return definition.emitOpError()
           << "source checks require one definition graph block";
  SmallVector<HardwareCheckBinding> result;
  // Keep registration ordering once per registration. IDs within a group
  // have already proved that registration and compare only the remaining
  // semantic fields. Integer widths/signedness still use the closed-source
  // comparator rather than Attribute pointer identity.
  struct CheckLess {
    bool operator()(DictionaryAttr lhs, DictionaryAttr rhs) const {
      return compareCheckWithinRegistration(lhs, rhs) < 0;
    }
  };
  struct RegistrationLess {
    bool operator()(DictionaryAttr lhs, DictionaryAttr rhs) const {
      return detail::compareClosedSourceStructure(lhs, rhs) < 0;
    }
  };
  using CheckMap = std::map<DictionaryAttr, size_t, CheckLess>;
  struct CheckGroup {
    CheckMap identities;
    RuleOp sampled;
    SmallVector<size_t, 0> direct;
  };
  std::map<DictionaryAttr, CheckGroup, RegistrationLess> registrations;
  llvm::DenseMap<Operation *, detail::SampledAdmissionView> sampledRules;
  auto prepared = validation.prepare(definition, bindings);
  if (failed(prepared))
    return failure();
  if (definition->hasAttr("ac.transaction_wiring")) {
    auto wiring = validation.wiring(definition, bindings);
    if (failed(wiring))
      return failure();
  }
  for (auto rule : definition.getBody().front().getOps<RuleOp>()) {
    auto error = [&] { return rule.emitOpError(); };
    if (failed(mlir::verify(rule)) ||
        failed(detail::verifyOccurrence(rule.getOccurrence(), error)))
      return failure();
    auto required = rule->getAttrOfType<ArrayAttr>("ac.required_checks");
    if (rule->hasAttr("ac.required_checks") && !required)
      return error() << "ac.required_checks must be an array";
    if (rule->hasAttr("ac.sampled_admission")) {
      auto sampled = validation.verify(rule, bindings);
      if (failed(sampled))
        return failure();
      if (!required || required.size() != detail::SourceCheckBudget::add(
                                              sampled->controls.size(),
                                              sampled->bodyChecks.size()))
        return error() << "sampled Rule requires exactly its ordered "
                          "guard/assert obligations";
      if (failed(budget.debit(
              detail::SourceCheckBudget::bytes(
                  sizeof(std::pair<Operation *, detail::SampledAdmissionView>)),
              rule)))
        return failure();
      sampledRules.try_emplace(rule, std::move(*sampled));
    }
    if (!required)
      continue;
    if (required.size() > rule.getNumResults() / 2)
      return error()
             << "source check suffix requires two results per obligation";
    uint64_t first = rule.getNumResults() - 2 * required.size();
    // Sampled Rules may append resource proposal witnesses after checks.
    // The authenticated inventory, rather than the total result count, owns
    // the check base in that case.
    if (auto sampled = sampledRules.find(rule); sampled != sampledRules.end())
      first = sampled->second.checkBase;
    CheckGroup *group = nullptr;
    if (!required.empty()) {
      auto [position, inserted] =
          registrations.try_emplace(rule.getOccurrence());
      group = &position->second;
      if (inserted && sampledRules.count(rule)) {
        group->sampled = rule;
        if (failed(budget.debit(
                detail::SourceCheckBudget::multiply(
                    required.size(),
                    detail::SourceCheckBudget::bytes(sizeof(size_t))),
                rule)))
          return failure();
        group->direct.reserve(required.size());
      } else if (group->sampled) {
        // Several Rules may share a semantic registration. Such groups use
        // the general structural map, preserving cross-Rule duplicate checks
        // and the same global ordering as ordinary Rules.
        for (size_t index : group->direct)
          group->identities.emplace(result[index].checkID, index);
        group->direct.clear();
        group->sampled = {};
      }
    }
    for (auto [index, raw] : llvm::enumerate(required)) {
      auto record = dyn_cast<DictionaryAttr>(raw);
      auto id = record ? record.getAs<DictionaryAttr>("id") : DictionaryAttr();
      auto kind = record ? record.getAs<StringAttr>("kind") : StringAttr();
      auto location =
          record ? record.getAs<DictionaryAttr>("location") : DictionaryAttr();
      if (!record || record.size() != 3 || !kind ||
          !llvm::is_contained(
              ArrayRef<StringRef>{"assert", "range", "guard_known"},
              kind.getValue()))
        return error() << "RequiredCheck requires exact id, kind and location";
      if (failed(detail::verifyCheckID(id, error)) ||
          failed(detail::verifySourceSpan(location, error)))
        return failure();
      if (detail::compareClosedSourceStructure(id.get("registration"),
                                               rule.getOccurrence()) != 0)
        return error() << "RequiredCheck registration must equal owning rule "
                          "occurrence";
      uint64_t conditionResult = first + 2 * index;
      uint64_t pathResult = conditionResult + 1;
      auto sampled = sampledRules.find(rule);
      if (kind.getValue() == "guard_known") {
        if (sampled == sampledRules.end())
          return error() << "guard_known requires sampled admission";
        if (index >= sampled->second.controls.size())
          return error() << "guard_known is outside sampled control inventory";
        const auto &guard = sampled->second.controls[index];
        if (id != guard.id || conditionResult != guard.rawResult ||
            pathResult != guard.reachedResult)
          return error() << "guard_known differs from sampled control suffix";
      } else if (sampled != sampledRules.end()) {
        uint64_t controlCount = sampled->second.controls.size();
        if (kind.getValue() != "assert" || index < controlCount ||
            index - controlCount >= sampled->second.bodyChecks.size())
          return error() << "sampled admission only permits ordered "
                            "guard_known/assert checks";
        const auto &body = sampled->second.bodyChecks[index - controlCount];
        if (id != body.id || conditionResult != body.conditionResult ||
            pathResult != body.pathResult)
          return error() << "assert differs from sampled body check suffix";
      }
      if (failed(budget.debit(detail::SourceCheckBudget::bytes(
                                  sizeof(HardwareCheckBinding) +
                                  sizeof(std::pair<DictionaryAttr, size_t>) +
                                  3 * sizeof(void *)),
                              rule)))
        return failure();
      if (group->sampled) {
        // validation.verify above proves each ID's obligation equals its
        // RequiredCheck row ordinal, so this is an exact, duplicate-free key.
        group->direct.push_back(result.size());
      } else if (!group->identities.emplace(id, result.size()).second)
        return error() << "duplicate full source CheckID";
      if (failed(predicate(analysis, rule.getResult(conditionResult), bindings,
                           rule)) ||
          failed(
              predicate(analysis, rule.getResult(pathResult), bindings, rule)))
        return failure();
      result.push_back({definition,
                        rule,
                        {},
                        id,
                        kind,
                        location,
                        {},
                        {},
                        {},
                        index,
                        conditionResult,
                        pathResult});
    }
  }
  if (failed(verifyObserverUses(analysis, definition, bindings, sampledRules, budget)))
    return failure();
  for (auto expect : definition.getBody().front().getOps<SourceExpectOp>()) {
    if (failed(detail::verifySourceExpectOperation(analysis, expect, bindings)))
      return failure();
    auto id = expect->getAttrOfType<DictionaryAttr>("ac.check_id");
    auto registration =
        registrations.find(id.getAs<DictionaryAttr>("registration"));
    if (registration == registrations.end())
      return expect.emitOpError()
             << "orphan source check without RequiredCheck owner";
    auto &group = registration->second;
    size_t foundIndex;
    if (group.sampled) {
      auto ordinal = detail::decodeU64(id.getAs<IntegerAttr>("obligation"),
                                       "CheckID obligation",
                                       [&] { return expect.emitOpError(); });
      if (failed(ordinal))
        return failure();
      if (*ordinal >= group.direct.size() ||
          compareCheckWithinRegistration(
              id, result[group.direct[*ordinal]].checkID) != 0)
        return expect.emitOpError()
               << "orphan source check without RequiredCheck owner";
      foundIndex = group.direct[*ordinal];
    } else {
      auto position = group.identities.find(id);
      if (position == group.identities.end())
        return expect.emitOpError()
               << "orphan source check without RequiredCheck owner";
      foundIndex = position->second;
    }
    auto &found = result[foundIndex];
    if (found.expect)
      return expect.emitOpError() << "duplicate expect for source CheckID";
    if (found.kind != expect.getKindAttr() ||
        found.location != expect.getLocationAttr())
      return expect.emitOpError()
             << "expect kind/location differs from RequiredCheck";
    auto condition = carrier(analysis, expect.getCondition(), bindings, budget);
    auto path = carrier(analysis, expect.getPath(), bindings, budget);
    if (failed(condition) || failed(path))
      return failure();
    if (*condition != found.rule.getResult(found.conditionResult) ||
        *path != found.rule.getResult(found.pathResult))
      return expect.emitOpError()
             << "expect operands must match owning rule check suffix";
    if (found.kind.getValue() == "guard_known") {
      auto sampled = sampledRules.find(found.rule);
      if (sampled == sampledRules.end())
        return expect.emitOpError() << "guard_known has no sampled Rule";
      detail::HardwareIdentityStopPolicy stops{
          detail::HardwareIdentityTraversal::DefinitionLocal,
          (*prepared)->getBoundaries()};
      SmallVector<Value> captures{sampled->second.clock};
      for (const auto &reset : sampled->second.resets) captures.push_back(reset.value);
      if (expect.getSampling().size() != captures.size())
        return expect.emitOpError("check sampling operands differ from owning event context");
      for (auto [actual, capture] : llvm::zip(expect.getSampling(), captures)) {
        auto lhs = detail::makeIdentityEndpoint(actual, (*prepared)->getScope(),
                                                analysis, budget);
        auto rhs = detail::makeIdentityEndpoint(
            capture, (*prepared)->getScope(), analysis, budget);
        if (failed(lhs) || failed(rhs))
          return failure();
        auto normalizedActual =
            detail::normalizeIdentityEndpoint(*lhs, stops, analysis, budget);
        auto normalizedCapture =
            detail::normalizeIdentityEndpoint(*rhs, stops, analysis, budget);
        if (failed(normalizedActual) || failed(normalizedCapture))
          return failure();
        if (normalizedActual->value != normalizedCapture->value ||
            normalizedActual->resolvedType != normalizedCapture->resolvedType)
          return expect.emitOpError()
                 << "expect sampling pins differ from owning Rule captures";
      }
    }
    found.expect = expect;
    found.condition = expect.getCondition();
    found.path = expect.getPath();
    found.message = expect->getAttrOfType<StringAttr>("ac.message");
  }
  for (const auto &binding : result)
    if (!binding.expect)
      return definition.emitOpError() << "RequiredCheck has no matching expect";
  // Reuse the structural map order instead of sorting/recomparing the IDs.
  SmallVector<HardwareCheckBinding> ordered;
  if (failed(budget.debit(detail::SourceCheckBudget::multiply(
                              result.size(), detail::SourceCheckBudget::bytes(
                                                 sizeof(HardwareCheckBinding))),
                          definition)))
    return failure();
  ordered.reserve(result.size());
  // Structural order establishes registration ordering and uniqueness. Within
  // each sampled registration replay the authenticated RequiredCheck order.
  llvm::DenseSet<Operation *> emitted;
  if (failed(budget.debit(
          detail::SourceCheckBudget::multiply(
              sampledRules.size(),
              detail::SourceCheckBudget::bytes(sizeof(Operation *))),
          definition)))
    return failure();
  for (const auto &[registration, group] : registrations) {
    if (group.sampled) {
      for (size_t index : group.direct)
        ordered.push_back(result[index]);
      continue;
    }
    for (const auto &[id, index] : group.identities) {
      const auto &binding = result[index];
      if (!sampledRules.count(binding.rule)) {
        ordered.push_back(binding);
        continue;
      }
      if (!emitted.insert(binding.rule).second)
        continue;
      const auto &sampled = sampledRules.find(binding.rule)->second;
      uint64_t count = detail::SourceCheckBudget::add(
          sampled.controls.size(), sampled.bodyChecks.size());
      if (index < binding.requiredIndex)
        return definition.emitOpError()
               << "sampled check ordering lost its first obligation";
      uint64_t first = index - binding.requiredIndex;
      if (first > result.size() || count > result.size() - first)
        return definition.emitOpError()
               << "sampled check ordering exceeds catalog";
      for (uint64_t ordinal = 0; ordinal < count; ++ordinal) {
        if (failed(budget.debit(1, definition)))
          return failure();
        const auto &found = result[first + ordinal];
        if (found.rule != binding.rule || found.requiredIndex != ordinal)
          return definition.emitOpError()
                 << "sampled check ordering lost an obligation";
        ordered.push_back(found);
      }
    }
  }
  return ordered;
}
bool detail::sameHardwareBindings(const HardwareBindings &lhs,
                                  const HardwareBindings &rhs) {
  if (lhs.owner != rhs.owner || lhs.integers.size() != rhs.integers.size() ||
      lhs.types.size() != rhs.types.size())
    return false;
  for (const auto &entry : lhs.integers) {
    auto found = rhs.integers.find(entry.first());
    if (found == rhs.integers.end() || found->second != entry.second)
      return false;
  }
  for (const auto &entry : lhs.types) {
    auto found = rhs.types.find(entry.first());
    if (found == rhs.types.end() || found->second != entry.second)
      return false;
  }
  return true;
}
namespace detail {
LogicalResult verifySourceExpectOperation(const HardwareAnalysis &analysis,
                                          SourceExpectOp expect,
                                          const HardwareBindings &bindings) {
  auto error = [&] { return expect.emitOpError(); };
  auto *parent = detail::sourceEffectCallable(expect);
  bool source = parent != nullptr;
  if (!source)
    parent = expect->getParentOp();
  if (source) {
    if (expect.getKind() != "assert" || expect->hasAttr("ac.check_id") ||
        expect->hasAttr("ac.observation_id") || !expect.getSampling().empty())
      return error()
             << "source assertion requires statement Method/transaction "
                "body placement, assert kind, no sampling and no final "
                "identity";
    if (failed(verifySourceEffectMetadata(
            expect->getAttrOfType<DictionaryAttr>("occurrence"),
            expect.getLocationAttr(), parent->getParentOp(), error)))
      return failure();
  } else {
    if (!isa<ModuleOp>(parent) ||
        !llvm::is_contained(
            ArrayRef<StringRef>{"assert", "range", "guard_known"},
            expect.getKind()))
      return error() << "check requires module placement and known kind";
    if (failed(verifyCheckID(
            expect->getAttrOfType<DictionaryAttr>("ac.check_id"), error)) ||
        failed(verifySourceSpan(expect.getLocationAttr(), error)))
      return failure();
  }
  if (expect->hasAttr("ac.message") &&
      !expect->getAttrOfType<StringAttr>("ac.message"))
    return error() << "source check message must be a static string";
  auto sampling = expect.getSampling();
  bool validSampling = expect.getKind() == "guard_known"
      ? sampling.size() == 2 ||
            (!sampling.empty() && usesNamedHardwareDomains(analysis.getPackage()))
      : sampling.empty();
  if (!validSampling)
    return error() << "guard_known requires clock/reset sampling operands; "
                      "assert/range require no sampling operands";
  for (Value pin : expect.getSampling())
    if (failed(predicate(analysis, pin, bindings, expect)))
      return failure();
  if (failed(predicate(analysis, expect.getCondition(), bindings, expect)) ||
      failed(predicate(analysis, expect.getPath(), bindings, expect)))
    return failure();
  return success();
}
FailureOr<HardwareBindings>
resolveHardwareRootBindings(const HardwareAnalysis &analysis) {
  auto package = analysis.getPackage();
  auto systems = package.getOps<SystemOp>();
  if (!llvm::hasSingleElement(systems))
    return package.emitOpError()
           << "executable hardware package requires exactly one ac.system";
  auto system = *systems.begin();
  return resolveHardwareEntryBindings(analysis, system.getEntry());
}
FailureOr<HardwareBindings> resolveHardwareLogicalRootBindings(
    const HardwareAnalysis &analysis) {
  auto systems = analysis.getPackage().getOps<SystemOp>();
  if (!llvm::hasSingleElement(systems))
    return analysis.getPackage().emitOpError("executable package requires one ac.system");
  auto system = *systems.begin();
  auto boundary = system->getAttrOfType<DictionaryAttr>("ac.entry_boundary");
  return resolveHardwareEntryBindings(analysis, boundary
      ? boundary.getAs<DictionaryAttr>("logical_entry") : system.getEntry());
}
FailureOr<HardwareBindings> resolveHardwareEntryBindings(
    const HardwareAnalysis &analysis, DictionaryAttr entry) {
  auto package = analysis.getPackage();
  auto systems = package.getOps<SystemOp>();
  if (!llvm::hasSingleElement(systems))
    return package.emitOpError("executable package requires one ac.system");
  auto system = *systems.begin();
  if (!entry || entry.size() != 3 ||
      !entry.getAs<ArrayAttr>("parameters") ||
      !entry.getAs<ArrayAttr>("type_arguments"))
    return system.emitOpError("entry requires exact callee, parameters and type_arguments");
  auto callee = entry.getAs<FlatSymbolRefAttr>("callee");
  auto root = callee ? dyn_cast_or_null<ModuleOp>(
                           analysis.lookupDefinition(callee.getValue()))
                     : ModuleOp();
  if (!root)
    return system.emitOpError()
           << "system entry must resolve to module definition";
  HardwareBindings bindings;
  bindings.owner = root;
  auto parameters = entry.getAs<ArrayAttr>("parameters");
  auto types = entry.getAs<ArrayAttr>("type_arguments");
  if (!parameters)
    parameters = ArrayAttr::get(package.getContext(), {});
  if (!types)
    types = ArrayAttr::get(package.getContext(), {});
  if (types.size() != root.getTypeParameters().size() ||
      parameters.size() > root.getParameters().size())
    return system.emitOpError() << "system entry parameter arity mismatch";
  for (auto [name, type] : llvm::zip(root.getTypeParameters(), types)) {
    auto attr = dyn_cast<TypeAttr>(type);
    if (!attr)
      return system.emitOpError() << "system type argument must be TypeAttr";
    bindings.types[cast<StringAttr>(name).getValue()] = attr.getValue();
    if (failed(analysis.getPackedWidth(attr.getValue(), {}, system)))
      return failure();
  }
  for (auto [index, raw] : llvm::enumerate(root.getParameters())) {
    auto formal = cast<DictionaryAttr>(raw);
    auto expr = index < parameters.size()
                    ? dyn_cast<StaticExprAttr>(parameters[index])
                    : formal.getAs<StaticExprAttr>("default");
    if (!expr)
      return system.emitOpError() << "missing root integer parameter";
    auto value = analysis.evaluateStatic(expr, bindings, system);
    if (failed(value))
      return failure();
    if (!isa<MathIntAttr>(*value))
      return system.emitOpError()
             << "root integer parameter requires math integer";
    bindings.integers[formal.getAs<StringAttr>("name").getValue()] = *value;
  }
  return bindings;
}
} // namespace detail

thread_local detail::NativeSourceCheckScope
    *detail::NativeSourceCheckScope::active = nullptr;

detail::NativeSourceCheckScope::NativeSourceCheckScope(
    const HardwareAnalysis &analysis, SampledAdmissionValidation &validation,
    SourceCheckBudget &budget, Definitions &definitions)
    : previous(active), analysis(analysis), validation(validation),
      budget(budget), definitions(definitions) {
  active = this;
}
detail::NativeSourceCheckScope::~NativeSourceCheckScope() { active = previous; }

std::optional<LogicalResult>
detail::NativeSourceCheckScope::verify(ModuleOp definition) {
  if (!active || !definition ||
      definition->getParentOp() != active->analysis.getPackage().getOperation())
    return std::nullopt;
  auto &scope = *active;
  if (failed(scope.budget.debit(1, definition)))
    return failure();
  // No transform can run inside this synchronous MLIR verification scope.
  // This catalog holds current default-binding checks, never an edited-IR or
  // occurrence verdict; bound occurrence checks still use their existing owner.
  if (scope.definitions.contains(definition))
    return success();
  HardwareBindings bindings;
  bindings.owner = definition;
  auto checks = definitionSourceChecks(scope.analysis, definition, bindings,
                                       scope.validation, scope.budget);
  if (failed(checks) ||
      failed(scope.budget.debit(
          SourceCheckBudget::bytes(sizeof(Definitions::value_type)),
          definition)))
    return failure();
  scope.definitions.try_emplace(definition, std::move(*checks));
  return success();
}

LogicalResult
HardwareAnalysis::verifyDefinitionSourceChecks(ModuleOp definition) const {
  if (!definition || definition->getParentOp() != package.getOperation())
    return package.emitOpError()
           << "source check definition must belong to analyzed package";
  if (auto shared = detail::NativeSourceCheckScope::verify(definition))
    return *shared;
  HardwareBindings bindings;
  bindings.owner = definition;
  detail::SourceCheckBudget budget(HardwareSourceCheckLimits{});
  budget.setPhase("definition source checks");
  detail::SampledAdmissionValidation validation(*this, budget);
  return success(succeeded(detail::definitionSourceChecks(
      *this, definition, bindings, validation, budget)));
}

FailureOr<HardwareSourceCheckPlan>
HardwareAnalysis::getSourceCheckPlan(HardwareSourceCheckLimits limits) const {
  return detail::buildSourceCheckPlan(*this, limits);
}

LogicalResult HardwareAnalysis::verifySourceCheckPlan(
    const HardwareSourceCheckPlan &plan,
    HardwareSourceCheckLimits limits) const {
  if (!package)
    return failure();
  // Recompute from current SSA, attributes and bindings; no saved plan grants
  // authority to an edited package or a removed check/commit endpoint.
  HardwareAnalysis current(package);
  auto fresh = current.getSourceCheckPlan(limits);
  if (failed(fresh))
    return failure();
  auto mismatch = [&] {
    return package.emitOpError()
           << "source check plan differs from current hardware package";
  };
  if (plan.resetSemantics != fresh->resetSemantics ||
      plan.managedSampling != fresh->managedSampling ||
      plan.bindings.size() != fresh->bindings.size() ||
      plan.owners.size() != fresh->owners.size() ||
      plan.checks.size() != fresh->checks.size() ||
      plan.commits.size() != fresh->commits.size() ||
      plan.samplingBindings.size() != fresh->samplingBindings.size() ||
      plan.samplingOccurrences.size() != fresh->samplingOccurrences.size())
    return mismatch();
  for (auto [lhs, rhs] : llvm::zip(plan.bindings, fresh->bindings))
    if (lhs.definition != rhs.definition || lhs.rule != rhs.rule ||
        lhs.expect != rhs.expect || lhs.checkID != rhs.checkID ||
        lhs.kind != rhs.kind || lhs.location != rhs.location ||
        lhs.message != rhs.message || lhs.condition != rhs.condition ||
        lhs.path != rhs.path || lhs.requiredIndex != rhs.requiredIndex ||
        lhs.conditionResult != rhs.conditionResult ||
        lhs.pathResult != rhs.pathResult ||
        lhs.samplingBindingIndex != rhs.samplingBindingIndex)
      return mismatch();
  for (auto [lhs, rhs] : llvm::zip(plan.owners, fresh->owners)) {
    if (lhs.definition != rhs.definition || lhs.parent != rhs.parent ||
        lhs.ordinal != rhs.ordinal ||
        !detail::sameHardwareBindings(lhs.bindings, rhs.bindings) ||
        lhs.path.size() != rhs.path.size())
      return mismatch();
    for (auto [left, right] : llvm::zip(lhs.path, rhs.path))
      if (left.allocation != right.allocation ||
          left.coordinates != right.coordinates)
        return mismatch();
  }
  for (auto [lhs, rhs] : llvm::zip(plan.checks, fresh->checks))
    if (lhs.bindingIndex != rhs.bindingIndex ||
        lhs.ownerOccurrence != rhs.ownerOccurrence ||
        lhs.ordinal != rhs.ordinal || lhs.reset.kind != rhs.reset.kind ||
        lhs.reset.ownerOccurrence != rhs.reset.ownerOccurrence ||
        lhs.reset.inputOrdinal != rhs.reset.inputOrdinal ||
        lhs.samplingOccurrenceIndex != rhs.samplingOccurrenceIndex)
      return mismatch();
  for (auto [lhs, rhs] : llvm::zip(plan.commits, fresh->commits))
    if (lhs.ownerOccurrence != rhs.ownerOccurrence ||
        lhs.allocation != rhs.allocation ||
        lhs.coordinates != rhs.coordinates ||
        lhs.primitiveKind != rhs.primitiveKind || lhs.form != rhs.form)
      return mismatch();
  for (auto [lhs, rhs] :
       llvm::zip(plan.samplingBindings, fresh->samplingBindings))
    if (lhs.definition != rhs.definition || lhs.clock != rhs.clock ||
        lhs.reset != rhs.reset || lhs.localOrdinal != rhs.localOrdinal || lhs.edge != rhs.edge ||
        lhs.resets.size() != rhs.resets.size() ||
        !llvm::equal(lhs.resets, rhs.resets, [](const auto &a, const auto &b) {
          return a.value == b.value && a.kind == b.kind && a.polarity == b.polarity;
        }))
      return mismatch();
  for (auto [lhs, rhs] :
       llvm::zip(plan.samplingOccurrences, fresh->samplingOccurrences))
    if (lhs.bindingIndex != rhs.bindingIndex ||
        lhs.ownerOccurrence != rhs.ownerOccurrence ||
        lhs.ordinal != rhs.ordinal)
      return mismatch();
  return success();
}
} // namespace acir::ac
