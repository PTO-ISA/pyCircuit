#include "ACIRSourceContracts.h"
#include "SourceCheckBudget.h"
#include "HardwareSourceChecks.h"
#include "pycircuit/Dialect/ACIR/HardwareAnalysis.h"
#include "pycircuit/Dialect/ACIR/SourceUnitValidation.h"
#include "llvm/ADT/ScopeExit.h"
#include "llvm/ADT/StringSet.h"
#include <map>
#include <optional>
using namespace mlir;
namespace acir::ac {
namespace {
Type dependencyPayload(Type type) {
  while (auto table = dyn_cast<TableType>(type))
    type = table.getElementType();
  return type;
}
bool prefix(ArrayRef<StringAttr> a, ArrayRef<StringAttr> b) {
  return a.size() <= b.size() && std::equal(a.begin(), a.end(), b.begin());
}
struct Engine {
  using Budget = detail::SourceCheckBudget;

  const HardwareAnalysis &analysis;
  llvm::DenseSet<Operation *> active;
  // Validation consumes dependency summaries and cycle checks, not schedules.
  // Retain the full ModuleAnalysis only for public scheduling requests.
  bool validationOnly = false;
  std::function<LogicalResult(uint64_t, Operation *)> debit;
  LogicalResult charge(uint64_t units, Operation *site) const {
    return debit ? debit(units, site) : success();
  }
  struct LocalReport {
    SourceObserveOp observe;
    StringAttr name;
    ArrayAttr flattenedPath;
    SmallVector<InstanceOp, 0> ownerPath;
  };
  struct CompletedModule {
    HardwareBindings bindings;
    ModuleAnalysis result;
    SmallVector<LocalReport, 0> reports;
  };
  // A result depends on the definition and its full binding environment, not on
  // the parent occurrence. Keep it only for this immutable analysis traversal.
  std::multimap<Operation *, CompletedModule> completed;
  struct CompletedImport {
    HardwareBindings bindings;
    SmallVector<OutputDependency> dependencies;
  };
  std::multimap<Operation *, CompletedImport> importedSummaries;
  FailureOr<const CompletedModule *>
  findCompleted(ModuleOp module, const HardwareBindings &bindings,
                Operation *site) const {
    if (failed(charge(Budget::orderedLookupCost(completed.size()), site)))
      return failure();
    for (auto it = completed.lower_bound(module);
         it != completed.end() && it->first == module; ++it) {
      const auto &cached = it->second;
      if (failed(charge(Budget::add(1, Budget::add(Budget::bindings(bindings),
                                                  Budget::bindings(cached.bindings))),
                        site)))
        return failure();
      if (detail::sameHardwareBindings(cached.bindings, bindings))
        return &cached;
    }
    return nullptr;
  }
  uint64_t resultCost(const ModuleAnalysis &result) const {
    uint64_t size = Budget::add(
        sizeof(ModuleAnalysis),
        Budget::multiply(result.schedule.size() + result.storageWork.size(),
                         sizeof(Operation *)));
    for (const auto &wire : result.wireSchedule)
      size = Budget::add(size,
                         Budget::add(sizeof(WireStep),
                                     Budget::multiply(wire.output.path.size(),
                                                      sizeof(StringAttr))));
    for (const auto &dependency : result.dependencies) {
      size = Budget::add(
          size, Budget::add(sizeof(OutputDependency),
                            Budget::multiply(dependency.output.path.size(),
                                             sizeof(StringAttr))));
      for (const auto &input : dependency.inputs)
        size = Budget::add(size,
                           Budget::add(sizeof(PortEndpoint),
                                       Budget::multiply(input.path.size(),
                                                        sizeof(StringAttr))));
    }
    return Budget::bytes(size);
  }
  FailureOr<SmallVector<FieldPath>>
  computePaths(Type type, const HardwareBindings &bindings, Operation *site,
               FieldPath base = {}) {
    if (failed(charge(detail::SourceCheckBudget::add(1, base.size()), site)))
      return failure();
    auto resolved = analysis.resolveType(type, bindings, site);
    if (failed(resolved))
      return failure();
    SmallVector<FieldPath> out;
    if (auto table = dyn_cast<TableType>(*resolved))
      return computePaths(table.getElementType(), bindings, site, base);
    if (auto record = dyn_cast<StructType>(*resolved)) {
      auto decl = analysis.lookupStruct(record);
      if (!decl)
        return failure();
      for (Attribute raw : decl.getFields()) {
        auto field = cast<DictionaryAttr>(raw);
        if (failed(
                charge(detail::SourceCheckBudget::add(1, base.size()), site)))
          return failure();
        auto path = base;
        path.push_back(field.getAs<StringAttr>("name"));
        auto children = computePaths(field.getAs<TypeAttr>("type").getValue(),
                                     bindings, site, path);
        if (failed(children))
          return failure();
        for (const auto &child : *children)
          if (failed(charge(
                  detail::SourceCheckBudget::add(
                      detail::SourceCheckBudget::bytes(sizeof(FieldPath)),
                      child.size()),
                  site)))
            return failure();
        llvm::append_range(out, *children);
      }
    } else if (failed(charge(
                   detail::SourceCheckBudget::add(
                       detail::SourceCheckBudget::bytes(sizeof(FieldPath)),
                       base.size()),
                   site)))
      return failure();
    else
      out.push_back(base);
    return out;
  }
  // Repeated operands share a resolved layout within this immutable
  // invocation. Both aggregate field paths and the scalar empty path stay
  // borrowed; parameterized occurrences keep their bound resolution path.
  using FieldLayout = SmallVector<FieldPath>;
  llvm::DenseMap<std::pair<Operation *, Type>, std::unique_ptr<FieldLayout>>
      pathLayouts{};
  static bool hasSharedLayout(const HardwareBindings &bindings) {
    return bindings.integers.empty() && bindings.types.empty();
  }
  FailureOr<const FieldLayout *>
  sharedLayout(Type type, const HardwareBindings &bindings, Operation *site) {
    if (failed(charge(4, site)))
      return failure();
    auto key = std::make_pair(bindings.owner, type);
    if (auto found = pathLayouts.find(key); found != pathLayouts.end())
      return found->second.get();
    auto result = computePaths(type, bindings, site);
    if (failed(result))
      return failure();
    using Budget = detail::SourceCheckBudget;
    using Bucket = decltype(pathLayouts)::value_type;
    uint64_t old = pathLayouts.getMemorySize() / sizeof(Bucket),
             capacity = std::max(uint64_t(64), old);
    while ((pathLayouts.size() + 1) * 4 >= capacity * 3) {
      if (failed(charge(1, site)))
        return failure();
      capacity = Budget::multiply(capacity, 2);
    }
    uint64_t copy = 16 + Budget::bytes(sizeof(FieldLayout));
    if (capacity > old)
      copy = Budget::add(
          copy, Budget::add(old, Budget::bytes(Budget::multiply(
                                     capacity - old, sizeof(Bucket)))));
    if (failed(charge(copy, site)))
      return failure();
    auto inserted = pathLayouts.try_emplace(
        key, std::make_unique<FieldLayout>(std::move(*result)));
    return inserted.first->second.get();
  }
  FailureOr<FieldLayout>
  paths(Type type, const HardwareBindings &bindings, Operation *site) {
    if (!hasSharedLayout(bindings))
      return computePaths(type, bindings, site);
    auto layout = sharedLayout(type, bindings, site);
    if (failed(layout))
      return failure();
    uint64_t cost = Budget::bytes(sizeof(FieldLayout));
    for (const auto &path : **layout)
      cost = Budget::add(cost, Budget::add(path.size(), Budget::bytes(
          sizeof(FieldPath) + path.size() * sizeof(StringAttr))));
    if (failed(charge(cost, site)))
      return failure();
    return **layout;
  }

  LogicalResult withPaths(Type type, const HardwareBindings &bindings,
                          Operation *site,
                          llvm::function_ref<LogicalResult(const FieldPath &)> use) {
    auto each = [&](ArrayRef<FieldPath> paths) {
      for (const FieldPath &path : paths)
        if (failed(use(path)))
          return failure();
      return success();
    };
    if (hasSharedLayout(bindings)) {
      auto layout = sharedLayout(type, bindings, site);
      // The field layout has stable ownership if recursing into a newly
      // encountered type grows the cache.
      return failed(layout) ? failure() : each(**layout);
    }
    auto resolved = computePaths(type, bindings, site);
    return failed(resolved) ? failure() : each(*resolved);
  }

  FailureOr<Type> subtree(Type type, ArrayRef<StringAttr> path,
                          const HardwareBindings &bindings, Operation *site) {
    auto resolved = analysis.resolveType(type, bindings, site);
    if (failed(resolved))
      return failure();
    type = *resolved;
    for (auto name : path) {
      if (auto table = dyn_cast<TableType>(type))
        type = table.getElementType();
      auto record = dyn_cast<StructType>(type);
      if (!record)
        return site->emitOpError()
               << "dependency path projects a non-struct payload";
      auto decl = analysis.lookupStruct(record);
      bool found = false;
      for (auto raw : decl.getFields()) {
        auto field = cast<DictionaryAttr>(raw);
        if (field.getAs<StringAttr>("name") != name)
          continue;
        type = field.getAs<TypeAttr>("type").getValue();
        found = true;
        break;
      }
      if (!found)
        return site->emitOpError() << "dependency path names unknown field";
    }
    return type;
  }
  FailureOr<PortEndpoint> endpoint(Attribute raw, TypeRange types,
                                   const HardwareBindings &bindings,
                                   Operation *site) {
    auto dict = dyn_cast<DictionaryAttr>(raw);
    auto port = dict ? dict.getAs<IntegerAttr>("port") : IntegerAttr();
    auto path = dict ? dict.getAs<ArrayAttr>("path") : ArrayAttr();
    if (!dict || dict.size() != 2 || !port || port.getValue().isNegative() ||
        port.getValue().getActiveBits() > 32 ||
        port.getValue().getZExtValue() >= types.size() || !path)
      return site->emitOpError()
             << "dependency endpoint requires valid port and field path";
    PortEndpoint out;
    out.port = port.getValue().getZExtValue();
    if (failed(
            charge(detail::SourceCheckBudget::add(
                       detail::SourceCheckBudget::bytes(sizeof(PortEndpoint)),
                       path.size()),
                   site)))
      return failure();
    for (auto item : path) {
      auto name = dyn_cast<StringAttr>(item);
      if (!name || name.getValue().empty())
        return site->emitOpError() << "dependency path requires field names";
      out.path.push_back(name);
    }
    if (failed(subtree(types[out.port], out.path, bindings, site)))
      return failure();
    return out;
  }
  FailureOr<SmallVector<OutputDependency>>
  summary(ModuleImportOp imported, const HardwareBindings &bindings) {
    if (failed(detail::verifyModuleImportSummarySelection(imported)))
      return failure();
    if (imported.getSemanticKind() != "hardware")
      return imported.emitOpError()
             << "hardware dependencies cannot consume a transactions import";
    auto sig = imported.getFunctionType();
    SmallVector<OutputDependency> out;
    for (Attribute raw : imported.getDependencySummaryAttr()) {
      if (failed(
              charge(detail::SourceCheckBudget::bytes(sizeof(OutputDependency)),
                     imported)))
        return failure();
      auto item = dyn_cast<DictionaryAttr>(raw);
      auto inputs = item ? item.getAs<ArrayAttr>("inputs") : ArrayAttr();
      if (!item || item.size() != 2 || !inputs)
        return imported.emitOpError()
               << "dependency entry requires output and inputs";
      auto output =
          endpoint(item.get("output"), sig.getResults(), bindings, imported);
      if (failed(output))
        return failure();
      auto outputType = subtree(sig.getResult(output->port), output->path,
                                bindings, imported);
      if (failed(outputType))
        return failure();
      Type outputPayload = dependencyPayload(*outputType);
      auto outputPaths = paths(*outputType, bindings, imported);
      if (failed(outputPaths))
        return failure();
      for (auto suffix : *outputPaths) {
        if (failed(charge(
                detail::SourceCheckBudget::add(
                    detail::SourceCheckBudget::bytes(sizeof(OutputDependency)),
                    output->path.size() + suffix.size()),
                imported)))
          return failure();
        OutputDependency entry;
        entry.output = *output;
        llvm::append_range(entry.output.path, suffix);
        for (auto rawInput : inputs) {
          if (failed(charge(detail::SourceCheckBudget::add(
                                1, detail::SourceCheckBudget::bytes(
                                       sizeof(PortEndpoint))),
                            imported)))
            return failure();
          auto input = endpoint(rawInput, sig.getInputs(), bindings, imported);
          if (failed(input))
            return failure();
          auto inputType = subtree(sig.getInput(input->port), input->path,
                                   bindings, imported);
          if (failed(inputType))
            return failure();
          Type inputPayload = dependencyPayload(*inputType);
          if (!isa<BitsType, EnumType>(inputPayload)) {
            if (inputPayload != outputPayload)
              return imported.emitOpError()
                     << "aggregate dependency endpoint types must match";
            llvm::append_range(input->path, suffix);
          }
          if (failed(charge(detail::SourceCheckBudget::add(input->path.size(),
                                                           entry.inputs.size()),
                            imported)))
            return failure();
          if (llvm::is_contained(entry.inputs, *input))
            return imported.emitOpError()
                   << "duplicate dependency input endpoint";
          entry.inputs.push_back(*input);
        }
        if (failed(charge(out.size(), imported)))
          return failure();
        for (const auto &previous : out)
          if (previous.output == entry.output)
            return imported.emitOpError()
                   << "overlapping dependency output prefixes";
        out.push_back(entry);
      }
    }
    for (auto [port, type] : llvm::enumerate(sig.getResults())) {
      auto leaves = paths(type, bindings, imported);
      if (failed(leaves))
        return failure();
      for (auto path : *leaves)
        if (llvm::count_if(out, [&](auto &e) {
              return e.output.port == port && e.output.path == path;
            }) != 1)
          return imported.emitOpError() << "dependency summary must cover "
                                           "every output leaf exactly once";
    }
    return out;
  }
  FailureOr<ArrayRef<OutputDependency>>
  boundImportSummary(ModuleImportOp imported, const HardwareBindings &bindings) {
    if (failed(charge(Budget::orderedLookupCost(importedSummaries.size()),
                      imported)))
      return failure();
    for (auto it = importedSummaries.lower_bound(imported);
         it != importedSummaries.end() && it->first == imported; ++it) {
      const auto &cached = it->second;
      uint64_t cost = Budget::add(Budget::bindings(bindings),
                                  Budget::bindings(cached.bindings));
      if (failed(charge(Budget::add(1, cost), imported)))
        return failure();
      if (detail::sameHardwareBindings(cached.bindings, bindings))
        return ArrayRef<OutputDependency>(cached.dependencies);
    }
    auto dependencies = summary(imported, bindings);
    if (failed(dependencies))
      return failure();
    using Entry = decltype(importedSummaries)::value_type;
    uint64_t insert =
        Budget::orderedInsertCost(importedSummaries.size(), sizeof(Entry));
    if (failed(charge(Budget::add(insert, Budget::bindings(bindings)), imported)))
      return failure();
    auto it = importedSummaries.emplace(
        imported, CompletedImport{bindings, std::move(*dependencies)});
    return ArrayRef<OutputDependency>(it->second.dependencies);
  }

  FailureOr<SmallVector<WireEndpoint>>
  dependencies(WireEndpoint endpoint, const HardwareBindings &bindings) {
    if (failed(charge(detail::SourceCheckBudget::add(1, endpoint.path.size()),
                      endpoint.value.getParentRegion()->getParentOp())))
      return failure();
    Value value = endpoint.value;
    Operation *op = value.getDefiningOp();
    SmallVector<WireEndpoint> out;
    if (auto arg = dyn_cast<BlockArgument>(value)) {
      if (auto rule = dyn_cast_or_null<RuleOp>(arg.getOwner()->getParentOp()))
        out.push_back({rule.getCaptures()[arg.getArgNumber()], endpoint.path});
      else if (auto map = dyn_cast_or_null<TableMapOp>(
                   arg.getOwner()->getParentOp())) {
        unsigned i = arg.getArgNumber();
        if (i)
          out.push_back({map.getOperand(i - 1), endpoint.path});
      } else if (auto match = dyn_cast_or_null<TableMatchOp>(
                     arg.getOwner()->getParentOp()))
        out.push_back({match.getOperand(arg.getArgNumber()), endpoint.path});
      return out;
    }
    if (!op)
      return failure();
    auto addAll = [&](Value input) -> LogicalResult {
      return withPaths(input.getType(), bindings, op, [&](const FieldPath &path) {
        out.push_back({input, path});
        return success();
      });
    };
    if (isa<BitsConstantOp, BitsConstant4Op, EnumCreateOp,
             acir::LogicalStateOpInterface, ValueZeroOp>(op))
      return out;
    if (isa<EnumToBitsOp, EnumFromBitsOp>(op)) {
      out.push_back({op->getOperand(0), {}});
      return out;
    }
    if (auto get = dyn_cast<StructGetOp>(op)) {
      FieldPath path{get.getFieldAttr()};
      llvm::append_range(path, endpoint.path);
      out.push_back({get.getValue(), path});
      return out;
    }
    if (auto create = dyn_cast<StructCreateOp>(op)) {
      if (endpoint.path.empty())
        return create.emitOpError() << "struct dependency requires leaf path";
      auto decl = analysis.lookupStruct(create.getResult().getType());
      for (auto [index, raw] : llvm::enumerate(decl.getFields()))
        if (cast<DictionaryAttr>(raw).getAs<StringAttr>("name") ==
            endpoint.path.front()) {
          out.push_back(
              {create.getValues()[index],
               FieldPath(endpoint.path.begin() + 1, endpoint.path.end())});
          return out;
        }
      return create.emitOpError() << "unknown struct dependency field";
    }
    if (auto rule = dyn_cast<RuleOp>(op)) {
      auto yield = cast<YieldOp>(rule.getBody().front().back());
      out.push_back({yield.getValues()[cast<OpResult>(value).getResultNumber()],
                     endpoint.path});
      return out;
    }
    if (auto queue = dyn_cast<InstanceOp>(op); queue && isQueueInstance(queue)) {
      if (failed(analysis.verifyQueueOperation(queue, bindings)))
        return failure();
      // Committed capacity is a state read even for downstream-pop queues.
      // Only physical ready follows the current accepted pop request. The
      // outer walk still checks every Queue input for genuine cycles.
      if (value == queue.getOutputs()[3])
        return out;
      auto config = getQueueConfiguration(queue);
      if (failed(config))
        return failure();
      if (value == queue.getOutputs()[0] &&
          config->getAs<StringAttr>("ready_policy").getValue() ==
              "downstream_pop")
        out.push_back({queue.getInputs()[4], {}});
      return out;
    }
    if (isa<InstanceOp, CollectionOp>(op)) {
      Operation *instance = op;
      auto binding =
          isa<InstanceOp>(op)
              ? analysis.bindInstance(cast<InstanceOp>(op), bindings)
              : analysis.bindInstance(cast<CollectionOp>(op), bindings);
      if (failed(binding))
        return failure();
      ArrayRef<OutputDependency> entries;
      if (auto imported = dyn_cast<ModuleImportOp>(binding->owner)) {
        auto deps = boundImportSummary(imported, *binding);
        if (failed(deps))
          return failure();
        entries = *deps;
      } else {
        auto module = cast<ModuleOp>(binding->owner);
        auto proof = analyze(module, *binding);
        if (failed(proof))
          return failure();
        entries = (*proof)->result.dependencies;
      }
      unsigned port = cast<OpResult>(value).getResultNumber();
      for (const auto &entry : entries) {
        if (failed(charge(1 + endpoint.path.size(), instance)))
          return failure();
        if (entry.output.port == port && entry.output.path == endpoint.path) {
          for (const auto &input : entry.inputs) {
            if (failed(charge(
                    detail::SourceCheckBudget::bytes(sizeof(WireEndpoint)) +
                        input.path.size(),
                    instance)))
              return failure();
            out.push_back({instance->getOperand(input.port), input.path});
          }
          return out;
        }
      }
      return instance->emitOpError() << "missing resolved field dependency";
    }
    if (auto map = dyn_cast<TableMapOp>(op)) {
      auto yield = cast<YieldOp>(map.getBody().front().back());
      out.push_back({yield.getValues()[cast<OpResult>(value).getResultNumber()],
                     endpoint.path});
      return out;
    }
    if (auto match = dyn_cast<TableMatchOp>(op)) {
      auto yield = cast<YieldOp>(match.getBody().front().back());
      out.push_back({yield.getValues()[0], {}});
      return out;
    }
    if (auto merge = dyn_cast<ValueMergeOp>(op)) {
      if (cast<OpResult>(value).getResultNumber() == 1) {
        for (Value guard : merge.getGuards())
          out.push_back({guard, {}});
        return out;
      }
      out.push_back({merge.getBase(), endpoint.path});
      for (auto [i, raw] : llvm::enumerate(merge.getPaths())) {
        FieldPath path;
        for (auto n : cast<ArrayAttr>(raw))
          path.push_back(cast<StringAttr>(n));
        if (prefix(path, endpoint.path)) {
          out.push_back({merge.getGuards()[i], {}});
          out.push_back({merge.getValues()[i],
                         FieldPath(endpoint.path.begin() + path.size(),
                                   endpoint.path.end())});
        }
      }
      return out;
    }
    if (auto create = dyn_cast<TableCreateOp>(op)) {
      for (Value input : create.getInputs())
        out.push_back({input, endpoint.path});
      return out;
    }
    if (auto splat = dyn_cast<TableSplatOp>(op)) {
      out.push_back({splat.getInput(), endpoint.path});
      return out;
    }
    if (auto view = dyn_cast<TableViewOp>(op)) {
      out.push_back({view.getInput(), endpoint.path});
      return out;
    }
    if (auto read = dyn_cast<TableReadOp>(op)) {
      out.push_back({read.getInput(), endpoint.path});
      out.push_back({read.getIndex(), {}});
      return out;
    }
    if (auto get = dyn_cast<TableGetOp>(op)) {
      if (cast<OpResult>(value).getResultNumber() == 0)
        out.push_back({get.getInput(), endpoint.path});
      out.push_back({get.getIndex(), {}});
      return out;
    }
    if (auto index = dyn_cast<TableIndexOp>(op)) {
      for (Value coord : index.getCoords())
        out.push_back({coord, {}});
      return out;
    }
    if (auto choose = dyn_cast<TableChooseOp>(op)) {
      out.push_back({choose.getMask(), {}});
      return out;
    }
    if (auto fold = dyn_cast<TableFoldOp>(op)) {
      out.push_back({fold.getInput(), {}});
      return out;
    }
    if (auto require = dyn_cast<ValueRequireOp>(op)) {
      out.push_back({require.getAvailability(), {}});
      out.push_back({require.getPath(), {}});
      return out;
    }
    if (!isa<BitsUnaryOp, BitsBinaryOp, BitsCompareOp, BitsSelectOp,
             BitsConcatOp, BitsExtractOp, BitsResizeOp, ClockSourceOp>(op))
      return op->emitOpError() << "operation outside closed hardware graph";
    for (Value input : op->getOperands())
      if (failed(addAll(input)))
        return failure();
    return out;
  }
  FailureOr<const CompletedModule *>
  analyze(ModuleOp module, const HardwareBindings &bindings) {
    if (active.contains(module))
      return module.emitOpError() << "recursive hardware instance hierarchy";
    auto proof = findCompleted(module, bindings, module);
    if (failed(proof) || *proof)
      return proof;
    active.insert(module);
    llvm::scope_exit cleanup([&] { active.erase(module); });
    // Only completed exact-binding proofs may skip declaration resolution in
    // this immutable invocation. Every miss authenticates all observation
    // kinds.
    SmallVector<LocalReport, 0> reports;
    for (auto observe : module.getBody().front().getOps<SourceObserveOp>()) {
      auto owner = detail::resolveObservationOwner(
          analysis, observe, bindings,
          [&](uint64_t units, Operation *site) { return charge(units, site); });
      if (failed(owner))
        return failure();
      if (observe.getKind() != "report")
        continue;
      auto name = observe.getSpec().getAs<StringAttr>("name");
      auto flattenedPath = observe->getAttrOfType<DictionaryAttr>("ac.observation_id")
                               .getAs<ArrayAttr>("flattened_owner");
      for (const auto &prior : reports) {
        if (failed(charge(
                detail::SourceCheckBudget::add(
                    2, std::max(prior.ownerPath.size(), owner->path.size())),
                observe)))
          return failure();
        if (prior.name == name && prior.flattenedPath == flattenedPath &&
            ArrayRef<InstanceOp>(prior.ownerPath) ==
                                      ArrayRef<InstanceOp>(owner->path))
          return observe.emitOpError()
                 << "duplicate report name at logical owner";
      }
      if (failed(charge(
              detail::SourceCheckBudget::add(
                  detail::SourceCheckBudget::bytes(sizeof(LocalReport)),
                  detail::SourceCheckBudget::multiply(
                      owner->path.size(),
                      detail::SourceCheckBudget::bytes(sizeof(InstanceOp)))),
              observe)))
        return failure();
      reports.push_back(
          {observe, name, flattenedPath,
           SmallVector<InstanceOp, 0>(owner->path.begin(), owner->path.end())});
    }
    if (failed(charge(detail::SourceCheckBudget::add(
                          1, detail::SourceCheckBudget::bindings(bindings)),
                      module)))
      return failure();
    ModuleAnalysis result;
    // Reuse the same compact key to mark an endpoint active or complete.
    // The stack preserves the exact cycle path for diagnostics.
    using EndpointKey = std::pair<Value, ArrayAttr>;
    SmallVector<EndpointKey> visiting;
    llvm::DenseMap<EndpointKey, size_t> activeEndpoints, doneEndpoints;
    llvm::DenseMap<StringAttr, ArrayAttr> singleFieldPaths;
    auto reserveEndpoint = [&](auto &map) -> LogicalResult {
      using Budget = detail::SourceCheckBudget;
      using Bucket =
          typename std::remove_reference_t<decltype(map)>::value_type;
      uint64_t old = map.getMemorySize() / sizeof(Bucket),
               capacity = std::max(uint64_t(64), old);
      while ((map.size() + 1) * 4 >= capacity * 3) {
        if (failed(charge(1, module)))
          return failure();
        capacity = Budget::multiply(capacity, 2);
      }
      if (failed(charge(2, module)) ||
          (capacity > old &&
           failed(charge(Budget::add(old, Budget::bytes(Budget::multiply(
                                              capacity - old, sizeof(Bucket)))),
                         module))))
        return failure();
      map.reserve(map.size() + 1);
      return success();
    };
    using InputIndices = SmallVector<size_t, 0>;
    SmallVector<PortEndpoint> inputEndpoints;
    // Each distinct module input field is interned once. Per-wire dependency
    // caches carry only its index, rather than copying the full field path at
    // every computation and cache lookup.
    SmallVector<InputIndices> inputSets(1);
    llvm::DenseSet<Operation *> scheduled;
    std::function<FailureOr<size_t>(WireEndpoint)> visit;
    visit = [&](WireEndpoint e) -> FailureOr<size_t> {
      if (failed(charge(1, module)))
        return failure();
      ArrayAttr keyPath;
      if (e.path.size() == 1) {
        if (failed(charge(2, module)))
          return failure();
        StringAttr field = e.path.front();
        if (auto found = singleFieldPaths.find(field);
            found != singleFieldPaths.end()) {
          keyPath = found->second;
        } else {
          if (failed(reserveEndpoint(singleFieldPaths)) ||
              failed(charge(Budget::bytes(sizeof(Attribute)), module)))
            return failure();
          keyPath = ArrayAttr::get(module.getContext(), {field});
          singleFieldPaths.try_emplace(field, keyPath);
        }
      } else if (!e.path.empty()) {
        if (failed(charge(4 + 3 * e.path.size(), module)))
          return failure();
        SmallVector<Attribute> path(e.path.begin(), e.path.end());
        keyPath = ArrayAttr::get(module.getContext(), path);
      }
      EndpointKey key{e.value, keyPath};
      if (auto found = doneEndpoints.find(key); found != doneEndpoints.end())
        return found->second;
      if (auto found = activeEndpoints.find(key); found != activeEndpoints.end()) {
        bool tableSummary = llvm::any_of(ArrayRef<EndpointKey>(visiting).drop_front(found->second),
                                       [](const EndpointKey &node) {
          return isa<TableType>(node.first.getType());
        });
        return module.emitOpError()
               << (tableSummary
                       ? "cannot prove absence of combinational cycle "
                         "in compact table field dependencies"
                       : "combinational cycle in hardware field dependencies");
      }
      if (failed(reserveEndpoint(activeEndpoints)) ||
          failed(charge(Budget::bytes(sizeof(EndpointKey)), module)))
        return failure();
      activeEndpoints.try_emplace(key, visiting.size());
      visiting.push_back(key);
      llvm::scope_exit pop([&] {
        visiting.pop_back();
        activeEndpoints.erase(key);
      });
      size_t firstInputSet = 0;
      InputIndices ports;
      std::optional<llvm::DenseSet<size_t>> portMembership;
      if (auto argument = dyn_cast<BlockArgument>(e.value);
          argument && argument.getOwner() == &module.getBody().front()) {
        if (failed(charge(detail::SourceCheckBudget::add(
                              detail::SourceCheckBudget::bytes(
                                  sizeof(PortEndpoint) + sizeof(size_t)),
                              e.path.size()),
                          module)))
          return failure();
        // The done endpoint cache already guarantees uniqueness of this
        // (argument Value, field path) pair within this module invocation.
        ports.push_back(inputEndpoints.size());
        inputEndpoints.push_back({argument.getArgNumber(), e.path});
      } else {
        auto deps = dependencies(e, bindings);
        if (failed(deps))
          return failure();
        for (auto dependency : *deps) {
          auto nested = visit(dependency);
          if (failed(nested))
            return failure();
          // Set zero represents no dependencies. Projections and other
          // aliases can reuse the first nonempty set without copying it.
          if (!*nested || *nested == firstInputSet)
            continue;
          if (!firstInputSet) {
            firstInputSet = *nested;
            continue;
          }
          if (ports.empty()) {
            const auto &first = inputSets[firstInputSet];
            if (failed(charge(Budget::bytes(first.size() * sizeof(size_t)),
                              module)))
              return failure();
            ports.append(first.begin(), first.end());
          }
          for (size_t p : inputSets[*nested]) {
            bool present;
            if (ports.size() < 32) {
              if (failed(charge(ports.size() + 1, module)))
                return failure();
              present = llvm::is_contained(ports, p);
            } else {
              // Keep first-encounter order for canonical dependency summaries,
              // but avoid a linear scan for every repeated transitive input.
              if (!portMembership) {
                if (failed(charge(16 + 128 + ports.size(), module)))
                  return failure();
                portMembership.emplace();
                portMembership->reserve(ports.size() + 1);
                portMembership->insert(ports.begin(), ports.end());
              }
              if (failed(charge(2, module)))
                return failure();
              present = portMembership->contains(p);
              if (!present) {
                uint64_t bytes = portMembership->getMemorySize();
                uint64_t capacity = bytes / sizeof(size_t);
                if ((portMembership->size() + 1) * 4 >= capacity * 3 &&
                    failed(
                        charge(detail::SourceCheckBudget::add(
                                   capacity,
                                   detail::SourceCheckBudget::bytes(bytes * 2)),
                               module)))
                  return failure();
                portMembership->insert(p);
              }
            }
            if (!present) {
              if (failed(
                      charge(detail::SourceCheckBudget::bytes(sizeof(size_t)),
                             module)))
                return failure();
              ports.push_back(p);
            }
          }
        }
        if (Operation *op = e.value.getDefiningOp(); op && !validationOnly) {
          if (failed(
                  charge(detail::SourceCheckBudget::add(
                             detail::SourceCheckBudget::bytes(sizeof(WireStep)),
                             e.path.size() + 1),
                         module)))
            return failure();
          result.wireSchedule.push_back({e, op});
          if (scheduled.insert(op).second)
            result.schedule.push_back(op);
        }
      }
      if (failed(reserveEndpoint(doneEndpoints)))
        return failure();
      size_t index = firstInputSet;
      if (!ports.empty()) {
        uint64_t cacheCost = Budget::bytes(
            sizeof(InputIndices) + ports.capacity() * sizeof(size_t));
        if (failed(charge(cacheCost, module)))
          return failure();
        index = inputSets.size();
        inputSets.push_back(std::move(ports));
      }
      doneEndpoints.try_emplace(key, index);
      return index;
    };
    auto visitFields = [&](Value value, Operation *site) {
      return withPaths(value.getType(), bindings, site, [&](const FieldPath &path) {
        return success(succeeded(visit({value, path})));
      });
    };
    auto yield = cast<YieldOp>(module.getBody().front().back());
    for (auto [port, value] : llvm::enumerate(yield.getValues())) {
      auto leaves = paths(value.getType(), bindings, module);
      if (failed(leaves))
        return failure();
      for (auto path : *leaves) {
        auto inputs = visit({value, path});
        if (failed(inputs))
          return failure();
        if (failed(charge(
                detail::SourceCheckBudget::add(
                    detail::SourceCheckBudget::bytes(sizeof(OutputDependency)),
                    path.size()),
                module)))
          return failure();
        OutputDependency dependency;
        dependency.output = {static_cast<unsigned>(port), path};
        for (size_t index : inputSets[*inputs]) {
          const auto &input = inputEndpoints[index];
          if (failed(charge(
                  detail::SourceCheckBudget::add(
                      detail::SourceCheckBudget::bytes(sizeof(PortEndpoint)),
                      input.path.size()),
                  module)))
            return failure();
          dependency.inputs.push_back(input);
        }
        result.dependencies.push_back(std::move(dependency));
      }
    }
    // Check unobserved computations and every storage input too. Dead cycles
    // are still invalid hardware; a temporal cut only applies at Q outputs.
    for (Operation &op : module.getBody().front().without_terminator()) {
      if (failed(charge(1, &op)))
        return failure();
      if (isa<SourceObserveOp, SourceExpectOp, acir::LogicalStateUpdateOpInterface, CDCRefinementOp>(op)) {
        for (auto operand : op.getOperands()) {
          if (failed(visitFields(operand, &op)))
            return failure();
        }
        if (!validationOnly)
          result.schedule.push_back(&op);
        continue;
      }
      for (Value value : op.getResults()) {
        if (failed(visitFields(value, &op)))
          return failure();
      }
      if (isa<acir::LogicalStateOpInterface>(op)) {
        for (Value input : op.getOperands()) {
          if (failed(visitFields(input, &op)))
            return failure();
        }
      }
      if (validationOnly && op.getNumRegions()) {
        // A dead operation within a normalized Rule/Table body must not hide a
        // cycle simply because no yield or update reads its result.
        auto nested = op.walk([&](Operation *inner) {
          if (inner == &op) return WalkResult::advance();
          if (failed(charge(1, inner))) return WalkResult::interrupt();
          for (Value value : inner->getResults()) {
            if (failed(visitFields(value, inner)))
              return WalkResult::interrupt();
          }
          return WalkResult::advance();
        });
        if (nested.wasInterrupted()) return failure();
      }
      if (isa<InstanceOp, CollectionOp>(op)) {
        Operation *instance = &op;
        auto binding =
            isa<InstanceOp>(op)
                ? analysis.bindInstance(cast<InstanceOp>(op), bindings)
                : analysis.bindInstance(cast<CollectionOp>(op), bindings);
        if (failed(binding))
          return failure();
        // Result-free instances still carry their complete semantic closure.
        // Reuse this engine's cache and recursion budget instead of relying on
        // output wire traversal to discover a transaction import below them.
        if (auto child = dyn_cast<ModuleOp>(binding->owner)) {
          if (failed(analyze(child, *binding)))
            return failure();
        } else if (auto imported = dyn_cast<ModuleImportOp>(binding->owner)) {
          if (failed(boundImportSummary(imported, *binding)))
            return failure();
        }
        if (failed(isa<InstanceOp>(op)
                       ? analysis.verifyInstance(cast<InstanceOp>(op), bindings)
                       : analysis.verifyInstance(cast<CollectionOp>(op),
                                                 bindings)))
          return failure();
        for (auto input : instance->getOperands()) {
          if (failed(visitFields(input, instance)))
            return failure();
        }
        // A result-free occurrence can still own checks or state. Retain its
        // Work after preparing inputs even when no output wire roots it.
        if (!validationOnly && scheduled.insert(instance).second)
          result.schedule.push_back(instance);
        auto primitive = analysis.getPrimitiveKind(binding->owner);
        if (!primitive.empty() && !validationOnly)
          result.storageWork.push_back(&op);

      }
    }
    // A local downward owner can collide only with a direct report declared
    // at one of its ancestor-prefix children. Child proofs already establish
    // their complete subtrees, including each Collection once per bindings.
    for (const auto &report : reports) {
      if (failed(charge(detail::SourceCheckBudget::bindings(bindings),
                        report.observe)))
        return failure();
      HardwareBindings bound = bindings;
      for (size_t index = 0; index < report.ownerPath.size(); ++index) {
        auto instance = report.ownerPath[index];
        if (failed(charge(detail::SourceCheckBudget::add(
                              1, detail::SourceCheckBudget::bindings(bound)),
                          instance)))
          return failure();
        auto childBindings = analysis.bindInstance(instance, bound);
        if (failed(childBindings))
          return failure();
        auto child = dyn_cast<ModuleOp>(childBindings->owner);
        if (!child)
          return report.observe->emitOpError()
                 << "report child definition is unresolved";
        auto childProof = findCompleted(child, *childBindings, instance);
        if (failed(childProof))
          return failure();
        if (!*childProof)
          return report.observe->emitOpError()
                 << "report child proof is incomplete";
        ArrayRef<InstanceOp> suffix(report.ownerPath.data() + index + 1,
                                    report.ownerPath.size() - index - 1);
        for (const auto &local : (*childProof)->reports) {
          if (failed(charge(
                  detail::SourceCheckBudget::add(
                      2, std::max(local.ownerPath.size(), suffix.size())),
                  report.observe)))
            return failure();
          if (local.name == report.name &&
              local.flattenedPath == report.flattenedPath &&
              ArrayRef<InstanceOp>(local.ownerPath) == suffix)
            return report.observe->emitOpError()
                   << "duplicate report name at logical owner across instances";
        }
        bound = std::move(*childBindings);
      }
    }
    if (failed(charge(Budget::add(
                          Budget::orderedInsertCost(
                              completed.size(), sizeof(decltype(completed)::value_type)),
                          Budget::add(Budget::bindings(bindings), resultCost(result))),
                      module)))
      return failure();
    auto it = completed.emplace(
        module, CompletedModule{bindings, std::move(result), std::move(reports)});
    return &it->second;
  }
};
} // namespace
FailureOr<SmallVector<FieldPath>> HardwareAnalysis::getFieldPaths(
    Type type, const HardwareBindings &bindings, Operation *site,
    const std::function<LogicalResult(uint64_t, Operation *)> &debit) const {
  Engine engine{*this, {}};
  engine.debit = debit;
  return engine.paths(type, bindings, site);
}
FailureOr<SmallVector<OutputDependency>>
HardwareAnalysis::getImportDependencies(
    ModuleImportOp imported, const HardwareBindings &bindings) const {
  Engine engine{*this, {}};
  return engine.summary(imported, bindings);
}
FailureOr<SmallVector<WireEndpoint>> HardwareAnalysis::getDependencies(
    Value value, ArrayRef<StringAttr> path, const HardwareBindings &bindings,
    const std::function<LogicalResult(uint64_t, Operation *)> &debit) const {
  Engine engine{*this, {}};
  engine.debit = debit;
  return engine.dependencies({value, FieldPath(path.begin(), path.end())},
                             bindings);
}
FailureOr<ModuleAnalysis>
HardwareAnalysis::analyzeModule(ModuleOp module,
                                const HardwareBindings &bindings) const {
  Engine engine{*this, {}};
  auto proof = engine.analyze(module, bindings);
  if (failed(proof))
    return failure();
  return (*proof)->result;
}
namespace detail {
LogicalResult verifySourceCheckDependencies(
    const HardwareAnalysis &analysis,
    ArrayRef<std::pair<ModuleOp, HardwareBindings>> scopes,
    const std::function<LogicalResult(uint64_t, Operation *)> &debit) {
  // Byte memory's pure committed read follows the verified raddr dependency.
  // Every input is still visited; write pins are sampled once after pure SSA.
  Engine combinational{analysis, {}};
  combinational.validationOnly = true;
  combinational.debit = debit;
  for (const auto &[module, bindings] : scopes)
    if (failed(combinational.analyze(module, bindings)))
      return failure();
  return success();
}
} // namespace detail
} // namespace acir::ac
