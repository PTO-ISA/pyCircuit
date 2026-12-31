// SPDX-License-Identifier: BSD-3-Clause
#include "Target/GFIRToCpp/Emit/Scheduled.h"

using namespace mlir;
namespace acir::gfir_to_cpp {
void ScheduledModule::emitChildren() {
  const auto &children = module.instances;
  // Observation indices belong to the original instance tree, independently
  // of storage layout. Constructors just initialize their own subtree.
  std::vector<std::vector<unsigned>> bases(children.size());
  for (auto [i, child] : llvm::enumerate(children))
    bases[i].resize(child.multiplicity());
  unsigned base = module.ownSites;
  module.forEachOccurrence([&](unsigned i, unsigned lane) {
    bases[i][lane] = base;
    base += model.modules[children[i].definition].subtreeSites;
  });
  auto initializer = [&](unsigned i) {
    h << "{sink, site_base + " << bases[i].front() << ", path + "
      << cppString("/" + pathComponent(children[i].symbol)) << "}";
  };
  for (auto [i, child] : llvm::enumerate(children)) {
    auto type = model.modules[child.definition].qualifiedName();
    if (!child.coordinates.empty()) {
      h << "    ::std::array<" << type << ", " << child.multiplicity() << "> " << child.bankName << "{\n";
      for (unsigned lane = 0; lane < child.multiplicity(); ++lane)
        h << "        " << type << "{sink, site_base + "
          << bases[i][lane]
          << ", path + " << cppString("/" + pathComponent(child.laneSymbol(lane))) << "},\n";
      h << "    };\n";
      continue;
    }
    h << "    " << type << " " << child.member;
    initializer(i);
    h << ";\n";
  }
  auto calls = [&](std::string &text, const std::string &method, bool queues = false) {
    for (const auto &child : children) {
      if (queues && !model.modules[child.definition].collectsQueues)
        continue;
      text += "    ";
      if (root && plan.program.clocks && (queues || method == "Xfer"))
        text += "if (" + active(child.declaration) + ") ";
      if (!child.coordinates.empty())
        text += "for (auto& child : " + child.bankName + ") ";
      if (queues)
        text += "valid &= ";
      text += (child.coordinates.empty() ? child.member : "child") + "." + method + "();\n";
    }
  };
  calls(init, "Bind");
  calls(clear, "Discard");
  calls(reset, "Reset");
  calls(commit, "Xfer");
  calls(collect, "Collect", true);
}

void ScheduledModule::emitQueues() {
  for (const auto &fifo : def.clocked->fifos) {
    auto indexed = bindings.layout.indexedQueues.find(fifo.instance);
    auto key = qname(fifo);
    unsigned count = 0;
    if (indexed != bindings.layout.indexedQueues.end()) {
      key = indexed->second.name;
      count = indexed->second.count;
    }
    const auto &type = plan.type(fifo.element);
    gfir::InstanceOp inst = fifo.instance;
    unsigned capacity = std::max(1u, plan.writers.lookup(inst));
    auto declare = [&](StringRef prefix, const std::string &storage) {
      h << "    ";
      if (count)
        h << "::std::array<" << storage << ", " << count << ">";
      else
        h << storage;
      h << " " << prefix << key << ";\n";
    };
    if (inst->hasAttr("ac.async_endpoint"))
      declare("queue_", "gfsim::SimAsyncFIFO<" + type + ">*");
    else
      declare("queue_", "gfsim::SimQueue<" + type + ", " + std::to_string(fifo.depth) +
                        ", " + std::to_string(fifo.latency) + ">");
    declare("req_", "gfsim::QueueSlot<" + type + ", " + std::to_string(capacity) + ">");
  }
  auto calls = [&](std::string &text, const std::string &method, bool discard = false) {
    for (const auto &queue : def.clocked->fifos) {
      auto key = qname(queue);
      auto entry = bindings.layout.indexedQueues.find(queue.instance);
      bool bank = entry != bindings.layout.indexedQueues.end();
      if (bank)
        text += "    for (unsigned lane = 0; lane < " +
                std::to_string(entry->second.count) + "; ++lane) {\n";
      std::string indent = bank ? "        " : "    ";
      if (!queue.instance->hasAttr("ac.async_endpoint"))
        text += indent + "queue_" + key + "." + method + "();\n";
      if (discard)
        text += indent + "req_" + key + ".clear();\n";
      if (bank)
        text += "    }\n";
    }
  };
  calls(clear, "discard", true);
  calls(reset, "reset");
  calls(commit, "commit");
}
} // namespace acir::gfir_to_cpp
