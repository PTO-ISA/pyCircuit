// SPDX-License-Identifier: BSD-3-Clause
#include "Target/GFIRToCpp/Model/TypedPlan.h"
#include "llvm/ADT/MapVector.h"
#include "llvm/ADT/StringSet.h"
#include "mlir/IR/Builders.h"
#include <map>

using namespace mlir;
namespace acir::gfir_to_cpp {
namespace {
// Optional compact source records. Missing, ambiguous or stale hints can
// only lose a candidate. No operand, execution order or bound comes from them.
using Sites = llvm::StringMap<ArrayAttr>;

Sites instanceSites(const Module &module, ArrayAttr group) {
  Builder b(module.op->getContext());
  llvm::DenseMap<ArrayAttr, uint64_t> extents;
  for (auto raw : module.op->getAttrOfType<ArrayAttr>("ac.static_loops")) {
    auto loop = cast<DictionaryAttr>(raw); // checked by GFIR verification
    extents[loop.getAs<ArrayAttr>("path")] = loop.getAs<IntegerAttr>("count").getInt();
  }
  auto prefix = dyn_cast<ArrayAttr>(group[1]);
  auto rows = dyn_cast<ArrayAttr>(group[2]);
  Sites sites;
  if (!prefix || !rows)
    return sites;
  for (Attribute item : rows) {
    auto row = dyn_cast<ArrayAttr>(item);
    if (!row || row.size() != 5 || row[0] != b.getStringAttr("ac.instance"))
      continue;
    auto tail = dyn_cast<ArrayAttr>(row[1]);
    auto name = dyn_cast<StringAttr>(row[3]);
    auto frames = dyn_cast<ArrayAttr>(row[4]);
    if (!tail || !name || !frames || frames.empty())
      continue;
    SmallVector<Attribute> path(prefix.begin(), prefix.end());
    path.append(tail.begin(), tail.end());
    size_t previous = 0;
    auto matches = [&](Attribute raw) {
      auto frame = dyn_cast<DictionaryAttr>(raw);
      if (!frame || frame.get("kind") != b.getStringAttr("iteration"))
        return false;
      auto ordinal = frame.getAs<IntegerAttr>("ordinal");
      auto site = frame.getAs<DictionaryAttr>("site");
      if (!ordinal || !ordinal.getType().isSignlessInteger(64) ||
          !site || site.get("definition") != group[0])
        return false;
      auto steps = site.getAs<ArrayAttr>("ast_path");
      if (!steps || steps.size() <= previous || steps.size() >= path.size())
        return false;
      previous = steps.size();
      for (auto [i, step] : llvm::enumerate(steps)) {
        auto elem = dyn_cast<DictionaryAttr>(step);
        if (!elem || elem.get(isa<StringAttr>(path[i]) ? "name" : "value") != path[i])
          return false;
      }
      auto key = b.getArrayAttr(ArrayRef<Attribute>(path).take_front(previous));
      return uint64_t(ordinal.getInt()) < extents.lookup(key);
    };
    if (!llvm::all_of(frames, matches))
      continue;
    auto [entry, first] = sites.try_emplace(name.getValue(), b.getArrayAttr(path));
    if (!first)
      entry->second = {};
  }
  return sites;
}

// One bank per authored occurrence. Enumerate real declarations in their
// original order so a sparse boundary or a forward binding cannot make holes.
template <typename Compatible, typename Name>
void buildBanks(BankLayout &layout, const llvm::MapVector<ArrayAttr, std::vector<unsigned>> &groups,
                unsigned size, Compatible compatible, Name name) {
  for (const auto &[site, members] : groups) {
    if (members.size() < 2 || !llvm::all_of(members, [&](unsigned i) {
          return compatible(members.front(), i);
        }))
      continue;
    if (layout.lanes.empty())
      layout.lanes.resize(size);
    unsigned bank = layout.banks.size();
    layout.banks.push_back({name(members.front(), bank), members});
    for (auto [lane, member] : llvm::enumerate(members))
      layout.lanes[member] = Lane{bank, unsigned(lane)};
  }
}
} // namespace

LoopSources indexLoopSources(const CppModel &model) {
  LoopSources sources;
  if (!model.staticLoopReuse || !model.sourceSites)
    return sources;
  for (auto item : model.sourceSites) {
    auto unit = dyn_cast<ArrayAttr>(item);
    if (!unit || unit.size() != 3)
      continue;
    auto groups = dyn_cast<ArrayAttr>(unit[1]);
    if (!groups)
      continue;
    for (auto raw : groups) {
      auto group = dyn_cast<ArrayAttr>(raw);
      if (!group || group.size() != 3)
        continue;
      auto symbol = dyn_cast<FlatSymbolRefAttr>(group[0]);
      if (!symbol)
        continue;
      auto found = model.bySymbol.find(symbol.getValue());
      if (found == model.bySymbol.end())
        continue;
      auto *op = model.modules[found->second].op;
      if (!op->hasAttr("ac.static_loops") || op->getAttr("source_owner") != unit[0])
        continue;
      auto [it, unique] = sources.try_emplace(op, group);
      if (!unique)
        it->second = {};
    }
  }
  return sources;
}

std::string BankLayout::access(Lane lane) const {
  return banks[lane.bank].name + "[" + std::to_string(lane.index) + "]";
}

void planStaticStorage(CppModel &model, unsigned index,
                       const gfir::StructuredDefinition &def, ArrayAttr group) {
  auto &module = model.modules[index];
  auto &layout = model.hierarchy->bindings[index].layout;
  auto sites = instanceSites(module, group);
  llvm::MapVector<ArrayAttr, std::vector<unsigned>> groups;
  auto &children = module.instances;
  for (auto [i, child] : llvm::enumerate(children))
    if (auto source = sites.lookup(child.symbol))
      groups[source].push_back(i);
  buildBanks(layout.children, groups, children.size(),
      [&](unsigned a, unsigned b) { return children[a].definition == children[b].definition; },
      [&](unsigned a, unsigned id) {
        auto name = "bank_" + model.modules[children[a].definition].className + "_" +
                    std::to_string(id);
        return name == module.className ? name + "_items" : name;
      });
  // Resolve method receivers, aliases and ports through the same layout.
  for (auto [i, lane] : llvm::enumerate(layout.children.lanes))
    if (lane)
      children[i].member = layout.children.access(*lane);

  if (!def.clocked)
    return;
  const auto &queues = def.clocked->fifos;
  groups.clear();
  llvm::StringSet<> keys;
  for (auto [i, fifo] : llvm::enumerate(queues)) {
    gfir::InstanceOp op = fifo.instance;
    keys.insert(identifier(op.getSymName()));
    // A raw handshake has a single driver. Transactional ports keep their
    // individually sized slots, including Method-bound writers.
    if (fifo.rawInput && fifo.rawOutput && fifo.producers.empty() && fifo.consumers.empty())
      if (auto source = sites.lookup(op.getSymName()))
        groups[source].push_back(i);
  }
  buildBanks(layout.queues, groups, queues.size(), [&](unsigned a, unsigned b) {
    const auto &x = queues[a], &y = queues[b];
    return x.element == y.element && x.depth == y.depth &&
           x.latency == y.latency && x.downstreamPop == y.downstreamPop;
  }, [&](unsigned, unsigned id) {
    auto key = "bank_" + std::to_string(id);
    while (!keys.insert(key).second)
      key += "_q";
    return key;
  });
  for (auto [i, lane] : llvm::enumerate(layout.queues.lanes))
    if (lane)
      layout.queueIndex.try_emplace(queues[i].instance, i);
}

// Form maximal straight-line sequences on each lane, then fold ONLY
// consecutive equal sequences with unit stride in the original schedule.
// A global calculation, Rule, other owner or incomplete boundary ends a run.
// Shared helpers may be called on either side of a barrier, never across it.
std::vector<LoopRun> groupScheduledLanes(
    ArrayRef<std::optional<LaneEvent>> events, bool shareBodies) {
  std::vector<LoopRun> runs;
  for (unsigned pos = 0; pos < events.size();) {
    unsigned start = pos;
    if (!events[pos]) {
      runs.push_back({pos++, 0, 1, false, {}, {}});
      continue;
    }
    unsigned lane = events[pos]->lane;
    std::vector<LaneOp> body;
    do {
      body.push_back(events[pos++]->op);
    } while (pos < events.size() && events[pos] && events[pos]->lane == lane);
    if (!runs.empty() && runs.back().body == body) {
      auto &run = runs.back();
      bool reverse = run.lane > lane;
      unsigned delta = reverse ? run.lane - lane : lane - run.lane;
      if (delta == run.count && (run.count == 1 || reverse == run.reverse)) {
        run.reverse = reverse;
        ++run.count;
        continue;
      }
    }
    runs.push_back({start, lane, 1, false, std::move(body), {}});
  }
  if (shareBodies) {
    std::map<std::vector<LaneOp>, unsigned> first;
    unsigned next = 0;
    for (auto [i, run] : llvm::enumerate(runs)) {
      if (run.body.size() < 3)
        continue;
      auto [it, unique] = first.try_emplace(run.body, i);
      if (unique)
        continue;
      auto &original = runs[it->second];
      if (!original.helper)
        original.helper = next++;
      run.helper = original.helper;
    }
  }
  return runs;
}
} // namespace acir::gfir_to_cpp
