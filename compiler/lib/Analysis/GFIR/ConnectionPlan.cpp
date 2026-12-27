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

ArrayRef<ConnectionPlan::Slot>
ConnectionPlan::inputs(InstanceGroupId child) const {
  auto it = ports.find(child);
  if (it == ports.end())
    return {};
  return it->second.values;
}

Value ConnectionPlan::input(InstanceGroupId child, unsigned ordinal) const {
  auto slots = inputs(child);
  return ordinal < slots.size() ? value(slots[ordinal]) : Value{};
}

RawQueuePins ConnectionPlan::rawQueue(InstanceGroupId child) const {
  auto it = rawQueues.find(child);
  if (it == rawQueues.end())
    return {};
  const auto &pins = it->second;
  auto read = [&](std::optional<Slot> slot) {
    return slot ? value(*slot) : Value{};
  };
  return {read(pins.valid), read(pins.data), read(pins.take)};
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
  StructuredDefinition &definition;
  const StructuredProgram &program;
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
    return definition.construction ? definition.construction->lanes(op) : 1;
  }

  LogicalResult bind(const ReferenceActual &actual) {
    auto child = actual.child;
    const auto &binding = actual.binding;
    InstanceGroupId provider = binding.local;
    if (!provider)
      provider = definition.module;
    const auto &construction = definition.construction;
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

  InstanceGroupId provider(Value source) const {
    auto call = source.getDefiningOp<CallOp>();
    if (!call)
      return definition.module;
    if (auto receiver = program.graphReceivers.lookup(call))
      return receiver;
    if (const auto &clocked = definition.clocked) {
      auto fifo = clocked->fifoCalls.find(call);
      if (fifo != clocked->fifoCalls.end())
        return clocked->fifos[fifo->second.fifo].instance;
      auto memory = clocked->memoryCalls.find(call);
      if (memory != clocked->memoryCalls.end())
        return clocked->memories[memory->second].instance;
    }
    return definition.module;
  }

  ConnectionPlan::Slot bind(CallOp call, InstanceOp child, unsigned ordinal) {
    Value value = call.getInputs()[ordinal];
    Value source = value;
    StaticIndexMapId mapping = 0;
    // Only a single driver names one provider. A multi-driver select is
    // an expression in the enclosing module with its own selection map.
    if (auto get = value.getDefiningOp<ac::StaticGetOp>();
        get && get.getKind() == "select" && get.getDrivers().size() == 1) {
      source = get.getDrivers().front();
      mapping = plan.selections.at(get);
    }
    // A scalar selector may itself feed an entire bank. Compose the
    // broadcast without changing the shared selector's one-lane map.
    if (lanes(child) > 1 && lanes(value.getDefiningOp()) == 1) {
      StaticIndexMap broadcast;
      broadcast.indices.resize(lanes(child), plan.maps[mapping].lane(0));
      mapping = intern(std::move(broadcast));
    }
    unsigned id = group(child, provider(source), mapping);
    auto &values = plan.groups[id].values;
    values.push_back({call, ordinal});
    return {id, unsigned(values.size() - 1)};
  }

  LogicalResult run(ArrayRef<ReferenceActual> actuals) {
    auto &body = definition.module.getBody().front();
    intern({}); // 0 is the shared identity, including for scalar definitions.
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
        for (unsigned i = 0; i < call.getInputs().size(); ++i)
          plan.ports[child].values.push_back(bind(call, child, i));
    if (definition.clocked)
      for (const auto &fifo : definition.clocked->fifos) {
        if (!fifo.rawInput && !fifo.rawOutput)
          continue;
        auto &pins = plan.rawQueues[fifo.instance];
        if (fifo.rawInput) {
          pins.valid = bind(fifo.rawInput, fifo.instance, 0);
          pins.data = bind(fifo.rawInput, fifo.instance, 1);
        }
        if (fifo.rawOutput)
          pins.take = bind(fifo.rawOutput, fifo.instance, 0);
      }
    return success();
  }
};

LogicalResult bindConnections(StructuredDefinition &definition,
                              const StructuredProgram &program,
                              ArrayRef<ReferenceActual> actuals) {
  auto plan = std::make_shared<ConnectionPlan>();
  ConnectionBuilder builder{*plan, definition, program};
  if (failed(builder.run(actuals)))
    return failure();
  definition.connections = std::move(plan);
  return success();
}
} // namespace acir::gfir
