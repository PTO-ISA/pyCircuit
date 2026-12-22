// SPDX-License-Identifier: BSD-3-Clause
#include "Target/GFIRToCpp/Emit/Scheduled.h"

using namespace mlir;
namespace acir::gfir_to_cpp {
namespace {
std::string loopHeader(const LoopRun &run) {
  return "    for (unsigned offset = 0; offset < " + std::to_string(run.count) +
         "; ++offset) {\n        const unsigned lane = " + std::to_string(run.lane) +
         (run.reverse ? " - offset;\n" : " + offset;\n");
}

// Walk exactly the original order, including interleaved banks. A collector
// is allowed to skip children without queues, but not to regroup the others.
template <class Visit>
void lifecycleCalls(std::string &text, const BankLayout &layout, unsigned size,
                    Visit visit) {
  if (layout.banks.empty()) {
    for (unsigned i = 0; i < size; ++i)
      text += visit(i, "", "    ");
    return;
  }
  std::vector<std::optional<LaneEvent>> events(size);
  for (auto [i, lane] : llvm::enumerate(layout.lanes))
    if (lane)
      events[i] = LaneEvent{{LaneOp::Visit, lane->bank}, lane->index};
  for (const auto &run : groupScheduledLanes(events, false)) {
    if (run.count == 1) {
      for (unsigned i = 0; i < std::max<size_t>(1, run.body.size()); ++i)
        text += visit(run.first + i, "", "    ");
      continue;
    }
    std::string body;
    for (auto [i, op] : llvm::enumerate(run.body))
      body += visit(run.first + i, layout.banks[op.bank].name + "[lane]", "        ");
    if (!body.empty())
      text += loopHeader(run) + body + "    }\n";
  }
}
} // namespace

void ScheduledModule::emitChildren() {
  const auto &layout = bindings.layout.children;
  const auto &children = module.instances;
  // Observation indices belong to the original instance tree, independently
  // of storage layout. Constructors just initialize their own subtree.
  std::vector<unsigned> bases;
  unsigned base = module.ownSites;
  for (const auto &child : children) {
    bases.push_back(base);
    base += model.modules[child.definition].subtreeSites;
  }
  auto initializer = [&](unsigned i) {
    h << "{sink, site_base + " << bases[i] << ", path + "
      << cppString("/" + pathComponent(children[i].symbol)) << "}";
  };
  for (auto [i, child] : llvm::enumerate(children)) {
    auto type = model.modules[child.definition].qualifiedName();
    if (layout.lanes.empty() || !layout.lanes[i]) {
      h << "    " << type << " " << child.member;
      initializer(i);
      h << ";\n";
      continue;
    }
    auto lane = *layout.lanes[i];
    if (lane.index)
      continue;
    const auto &bank = layout.banks[lane.bank];
    h << "    ::std::array<" << type << ", " << bank.members.size() << "> "
      << bank.name << "{\n";
    for (auto member : bank.members) {
      h << "        " << type;
      initializer(member);
      h << ",\n";
    }
    h << "    };\n";
  }
  auto calls = [&](std::string &text, const std::string &method, bool queues = false) {
    lifecycleCalls(text, layout, children.size(),
        [&](unsigned i, const std::string &bank, const std::string &indent) {
          const auto &child = children[i];
          if (queues && !model.modules[child.definition].collectsQueues)
            return std::string();
          return indent + (queues ? "valid &= " : "") +
                 (bank.empty() ? child.member : bank) + "." + method + "();\n";
        });
  };
  calls(init, "Bind");
  calls(clear, "Discard");
  calls(reset, "Reset");
  calls(commit, "Xfer");
  calls(collect, "Collect", true);
}

void ScheduledModule::emitQueues() {
  const auto &layout = bindings.layout.queues;
  const auto &queues = def.clocked->fifos;
  for (auto [i, fifo] : llvm::enumerate(queues)) {
    auto lane = layout.lanes.empty() ? std::optional<Lane>() : layout.lanes[i];
    if (lane && lane->index)
      continue;
    const auto *bank = lane ? &layout.banks[lane->bank] : nullptr;
    auto key = bank ? bank->name : qname(fifo);
    const auto &type = plan.type(fifo.element);
    gfir::InstanceOp inst = fifo.instance;
    unsigned capacity = std::max(1u, plan.writers.lookup(inst));
    auto declare = [&](StringRef prefix, const std::string &storage) {
      h << "    ";
      if (bank)
        h << "::std::array<" << storage << ", " << bank->members.size() << ">";
      else
        h << storage;
      h << " " << prefix << key << ";\n";
    };
    declare("queue_", "gfsim::SimQueue<" + type + ", " + std::to_string(fifo.depth) +
                      ", " + std::to_string(fifo.latency) + ">");
    declare("req_", "gfsim::QueueSlot<" + type + ", " + std::to_string(capacity) + ">");
  }
  auto calls = [&](std::string &text, const std::string &method, bool discard = false) {
    lifecycleCalls(text, layout, queues.size(),
        [&](unsigned i, const std::string &bank, const std::string &indent) {
          auto key = bank.empty() ? qname(queues[i]) : bank;
          std::string action = indent + "queue_" + key + "." + method + "();\n";
          if (discard)
            action += indent + "req_" + key + ".clear();\n";
          return action;
        });
  };
  calls(clear, "discard", true);
  calls(reset, "reset");
  calls(commit, "commit");
}

void ScheduledModule::scheduledCalls(
    ArrayRef<const WorkSegment *> entries, StringRef failureName,
    llvm::function_ref<void(const WorkSegment &)> scalar) {
  const auto &layout = bindings.layout.children;
  if (layout.banks.empty()) {
    for (const auto *entry : entries)
      scalar(*entry);
    return;
  }
  auto laneFor = [&](Operation *inst) -> std::optional<Lane> {
    if (!inst)
      return {};
    auto name = cast<gfir::InstanceOp>(inst).getSymName();
    return layout.lanes[module.instanceByName.at(name)];
  };

  // Every event corresponds to exactly one original statement. A scalar
  // computation (including an availability check or a reduction) splits runs.
  struct Original {
    const WorkSegment *entry;
    const Evaluation *evaluation;
  };
  std::vector<Original> original;
  std::vector<std::optional<LaneEvent>> events;
  for (const auto *entry : entries) {
    if (entry->child || !entry->rules.empty()) {
      original.push_back({entry, nullptr});
      auto lane = laneFor(entry->child);
      if (lane && entry->rules.empty() && entry->compute.empty())
        events.push_back(LaneEvent{{LaneOp::Work, lane->bank, entry->childSegment}, lane->index});
      else
        events.push_back(std::nullopt);
      continue;
    }
    for (const auto &action : entry->compute) {
      original.push_back({entry, &action});
      auto dest = laneFor(action.child);
      if (!dest) {
        events.push_back(std::nullopt);
        continue;
      }
      LaneOp op{LaneOp::Input, dest->bank, action.destination, action.field};
      op.aggregateDepth = action.aggregateDepth;
      const auto &wire = def.wires[action.field];
      if (wire.call) {
        auto source = bindings.graphCalls.at(wire.endpoint.value.getDefiningOp());
        auto lane = layout.lanes[source];
        if (lane && lane->index == dest->index)
          op = {LaneOp::Transfer, dest->bank, action.destination, lane->bank, wire.call->output};
      }
      events.push_back(LaneEvent{op, dest->index});
    }
  }
  auto body = [&](const LoopRun &run) {
    for (const auto &op : run.body) {
      const auto &bank = layout.banks[op.bank];
      auto receiver = bank.name + "[lane]";
      auto definition = module.instances[bank.members.front()].definition;
      if (op.kind == LaneOp::Work) {
        invoke(definition, receiver, op.port, failureName, "        ");
        continue;
      }
      auto value = op.kind == LaneOp::Transfer
          ? layout.banks[op.source].name + "[lane].read_field_" +
                std::to_string(op.output) + "()"
          : transferValue(op.source, op.aggregateDepth);
      emitInput(definition, receiver, op.port, value, "        ", op.aggregateDepth);
    }
  };
  llvm::DenseSet<unsigned> defined;
  for (const auto &run : groupScheduledLanes(events, true)) {
    if (!run.helper && run.count == 1) {
      for (unsigned i = 0; i < std::max<size_t>(1, run.body.size()); ++i) {
        const auto &item = original[run.first + i];
        if (item.evaluation)
          evaluate(*item.evaluation);
        else
          scalar(*item.entry);
      }
      continue;
    }
    if (run.helper && defined.insert(*run.helper).second) {
      out << "    auto run_lane_" << *run.helper << " = [&](unsigned lane) {\n";
      body(run);
      out << "    };\n";
    }
    if (run.count == 1) {
      out << "    run_lane_" << *run.helper << "(" << run.lane << ");\n";
      continue;
    }
    out << loopHeader(run);
    if (run.helper)
      out << "        run_lane_" << *run.helper << "(lane);\n";
    else
      body(run);
    out << "    }\n";
  }
}
} // namespace acir::gfir_to_cpp
