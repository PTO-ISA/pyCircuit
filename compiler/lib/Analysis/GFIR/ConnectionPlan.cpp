// SPDX-License-Identifier: BSD-3-Clause
#include "pycircuit/Analysis/GFIR/ConnectionPlan.h"
#include "pycircuit/Analysis/GFIR/ConstructionPlan.h"
#include "pycircuit/Dialect/GFIR/StructuredProgram.h"
#include "llvm/ADT/Hashing.h"
#include "llvm/ADT/STLExtras.h"

using namespace mlir;

namespace acir::gfir {

ArrayRef<ConnectionPlan::Slot>
ConnectionPlan::references(InstanceGroupId child) const {
  auto it = ports.find(child);
  if (it == ports.end())
    return {};
  return it->second.refs;
}

Value ConnectionPlan::input(InstanceGroupId child, unsigned ordinal) const {
  auto it = ports.find(child);
  if (it == ports.end() || ordinal >= it->second.values.size())
    return {};
  auto slot = it->second.values[ordinal];
  return groups[slot.group].values[slot.offset].value();
}

LogicalResult resolveReferences(ModuleOp module, ac::HardwareAnalysis &hardware,
                                const llvm::StringMap<InstanceOp> &instances,
                                SmallVectorImpl<ReferenceActual> &out) {
  DenseMap<StringAttr, unsigned> forwarded;
  if (auto formals = module.getRefFormalsAttr())
    for (auto [i, row] : llvm::enumerate(formals))
      forwarded.try_emplace(cast<DictionaryAttr>(row).getAs<StringAttr>("name"), i);
  for (auto child : module.getBody().front().getOps<InstanceOp>()) {
    auto callee = dyn_cast_or_null<ModuleOp>(
        hardware.lookupDefinition(child.getCalleeAttr().getValue()));
    if (!callee)
      continue; // Native resources have no module reference formals.
    auto formals = callee.getRefFormalsAttr();
    auto actuals = child.getRefActualsAttr();
    if ((actuals ? actuals.size() : 0) != (formals ? formals.size() : 0))
      return child.emitOpError(
          "reference actuals must cover exactly the callee's reference formals");
    if (!actuals)
      continue;
    for (auto [position, raw] : llvm::enumerate(actuals)) {
      auto actual = cast<DictionaryAttr>(raw);
      auto formal = cast<DictionaryAttr>(formals[position]);
      if (actual.getAs<StringAttr>("formal") != formal.getAs<StringAttr>("name"))
        return child.emitOpError("reference actuals must follow the callee's formal order");
      auto symbol = actual.getAs<SymbolRefAttr>("symbol").getRootReference();
      auto target = formal.getAs<FlatSymbolRefAttr>("target");
      auto kind = actual.getAs<StringAttr>("kind").getValue();
      ReferenceConnection binding{unsigned(position), {}, {}};
      if (kind == "forwarded_formal") {
        auto it = forwarded.find(symbol);
        if (it != forwarded.end()) {
          auto row = cast<DictionaryAttr>(module.getRefFormalsAttr()[it->second]);
          if (row.getAs<SymbolRefAttr>("target") == target)
            binding.formal = it->second;
        }
      } else {
        auto local = instances.lookup(symbol.getValue());
        if (local == child)
          return child.emitOpError("an instance cannot be its own module reference");
        if (local && local.getCalleeAttr() == target)
          binding.local = local;
      }
      if (!binding.local && !binding.formal)
        return child.emitOpError("reference actual must name an instance or formal "
                                 "that accepts the callee formal's definition");
      out.push_back({child, binding, actual.getAs<ArrayAttr>("indices")});
    }
  }
  return success();
}

struct ConnectionBuilder {
  ConnectionPlan &plan;
  const ConstructionPlan *construction;
  const StructuredProgram &program;
  ModuleOp module;
  DenseMap<StringAttr, InstanceOp> instances;
  DenseMap<size_t, SmallVector<unsigned, 1>> byHash;
  using Key = std::pair<std::pair<InstanceGroupId, InstanceGroupId>, StaticIndexMapId>;
  DenseMap<Key, unsigned> byEndpoints;

  unsigned intern(StaticIndexMap map, bool sameSize = true) {
    if (llvm::all_of(map.sources, [](unsigned s) { return s == 0; }))
      map.sources.clear();
    if (sameSize && llvm::all_of(llvm::enumerate(map.indices),
                                [](auto i) { return i.index() == i.value(); }))
      map.indices.clear();
    size_t key = llvm::hash_combine(
        llvm::hash_combine_range(map.sources.begin(), map.sources.end()),
        llvm::hash_combine_range(map.indices.begin(), map.indices.end()));
    auto &ids = byHash[key];
    for (unsigned id : ids)
      if (plan.maps[id] == map)
        return id;
    ids.push_back(plan.maps.size());
    plan.maps.push_back(std::move(map));
    return ids.back();
  }

  unsigned group(InstanceGroupId consumer, InstanceGroupId provider,
                 StaticIndexMapId mapping) {
    auto [it, fresh] = byEndpoints.try_emplace(Key{{consumer, provider}, mapping},
                                               plan.groups.size());
    if (fresh)
      plan.groups.push_back({consumer, provider, mapping, {}, {}});
    return it->second;
  }

  unsigned lanes(Operation *op) const {
    return construction ? construction->lanes(op) : 1;
  }

  LogicalResult bind(const ReferenceActual &actual) {
    auto child = actual.child;
    const auto &binding = actual.binding;
    InstanceGroupId provider = binding.local;
    if (!provider)
      provider = module;
    StaticIndexMap map;
    if (auto indices = actual.indices) {
      if (indices.size() != lanes(child))
        return child.emitOpError("reference index count must match the consumer domain");
      for (auto value : indices) {
        unsigned lane = cast<IntegerAttr>(value).getInt();
        if (lane >= lanes(provider))
          return child.emitOpError("reference lane outside the provider domain");
        map.indices.push_back(lane);
      }
    } else if (lanes(provider) == 1 && lanes(child) > 1) {
      map.indices.resize(lanes(child), 0);
    } else if (lanes(provider) != lanes(child) ||
               (construction && construction->domain(provider) &&
                (!construction->domain(child) ||
                 *construction->domain(provider) != *construction->domain(child)))) {
      return child.emitOpError("cross-domain reference requires an explicit lane mapping");
    }
    // Even a prefix [0..k) must retain its length for composition with
    // another borrowed route whose domain is larger.
    unsigned mapping = intern(std::move(map), lanes(child) == lanes(provider));
    unsigned id = group(child, provider, mapping);
    auto &refs = plan.groups[id].references;
    plan.ports[child].refs.push_back({id, unsigned(refs.size())});
    refs.push_back(binding);
    return success();
  }

  void bind(CallOp call, InstanceOp child, bool native = false) {
    for (auto [ordinal, value] : llvm::enumerate(call.getInputs())) {
      // A computed value belongs to the enclosing graph. A direct child
      // result (including a single-driver selection) names its provider.
      Value source = value;
      auto select = value.getDefiningOp<ac::StaticGetOp>();
      unsigned mapping = 0;
      if (select && select.getKind() == "select") {
        mapping = plan.selections.at(select);
        if (select.getDrivers().size() == 1)
          source = select.getDrivers().front();
      } else if (lanes(child) > 1 && lanes(source.getDefiningOp()) == 1) {
        StaticIndexMap broadcast;
        broadcast.indices.resize(lanes(child), 0);
        mapping = intern(std::move(broadcast));
      }
      InstanceGroupId provider = module;
      if (auto producer = source.getDefiningOp<CallOp>())
        if (auto receiver = producer.getReceiverAttr())
          if (auto local = instances.lookup(receiver.getRootReference()))
            provider = local;
      unsigned id = group(child, provider, mapping);
      auto &values = plan.groups[id].values;
      if (!native)
        plan.ports[child].values.push_back({id, unsigned(values.size())});
      values.push_back({call, unsigned(ordinal)});
    }
  }

  LogicalResult run(ArrayRef<ReferenceActual> actuals) {
    auto &body = module.getBody().front();
    intern({}); // 0 is the shared identity, including for scalar definitions.
    for (auto instance : body.getOps<InstanceOp>())
      instances.try_emplace(instance.getSymNameAttr(), instance);
    for (auto get : body.getOps<ac::StaticGetOp>()) {
      if (get.getKind() != "select")
        continue;
      StaticIndexMap map;
      llvm::append_range(map.indices, get.getIndices());
      llvm::append_range(map.sources, get.getSources());
      bool sameSize = get.getDrivers().size() == 1 &&
                      lanes(get.getDrivers().front().getDefiningOp()) == lanes(get);
      plan.selections.try_emplace(get, intern(std::move(map), sameSize));
    }
    for (const auto &actual : actuals)
      if (failed(bind(actual)))
        return failure();
    for (auto call : body.getOps<CallOp>())
      if (auto child = program.graphReceivers.lookup(call))
        bind(call, child);
    return success();
  }
};

LogicalResult bindConnections(StructuredDefinition &definition,
                              const StructuredProgram &program,
                              ArrayRef<ReferenceActual> actuals) {
  auto plan = std::make_shared<ConnectionPlan>();
  ConnectionBuilder builder{*plan, definition.construction.get(), program,
                            definition.module};
  if (failed(builder.run(actuals)))
    return failure();
  if (definition.clocked)
    for (const auto &fifo : definition.clocked->fifos)
      for (auto call : {fifo.rawInput, fifo.rawOutput})
        if (call)
          builder.bind(call, fifo.instance, true);
  definition.connections = std::move(plan);
  return success();
}
} // namespace acir::gfir
