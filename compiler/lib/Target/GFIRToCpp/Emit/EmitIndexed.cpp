// SPDX-License-Identifier: BSD-3-Clause
#include "Target/GFIRToCpp/Emit/Scheduled.h"
#include "pycircuit/Analysis/GFIR/ConnectionPlan.h"
#include "pycircuit/Analysis/GFIR/ConstructionPlan.h"

using namespace mlir;
namespace acir::gfir_to_cpp {
namespace {
// These tables come from verified endpoint bindings. The physical lane of
// an edge may differ from both its public bit number and loop coordinate.
template <class Range> std::string lookup(const Range &values) {
  if (llvm::all_equal(values))
    return std::to_string(values.front());
  if (llvm::all_of(llvm::enumerate(values), [](const auto &item) {
        return item.index() == unsigned(item.value());
      }))
    return "lane";
  std::vector<std::string> entries;
  for (auto value : values)
    entries.push_back(std::to_string(value));
  return "::std::array<unsigned, " + std::to_string(entries.size()) + ">{" +
         target::join(entries, ", ") + "}[lane]";
}

// A scalar selector of the first element also has an identity map, but
// executes outside a lane loop. A broadcast maps every lane to one index.
std::string providerLane(const gfir::StaticIndexMap &mapping, unsigned count) {
  if (count == 1)
    return std::to_string(mapping.lane(0));
  return mapping.identity() ? "lane" : lookup(mapping.indices);
}

std::string providerMember(const Instance &provider,
                           const gfir::StaticIndexMap &mapping, unsigned count) {
  return provider.coordinates.empty()
             ? provider.member
             : provider.bankName + "[" + providerLane(mapping, count) + "]";
}

std::string literal(StringRef type, Attribute attr) {
  llvm::APSInt value(cast<ac::MathIntAttr>(attr).getCanonicalValue());
  if (value.getActiveBits() <= 64)
    return type.str() + "(" + std::to_string(value.getZExtValue()) + "ULL)";
  std::vector<std::string> words;
  for (unsigned i = 0; i < value.getActiveWords(); ++i)
    words.push_back(std::to_string(value.getRawData()[i]) + "ULL");
  return type.str() + "{" + target::join(words, ", ") + "}";
}
} // namespace

// Bind each reference once, before entering any child Bind(). A forwarded
// formal already points to its physical instance in the enclosing module.
void ScheduledModule::emitReferences() {
  if (!def.connections)
    return;
  const auto &connections = *def.connections;
  for (const auto &child : module.instances) {
    auto slots = connections.references(child.declaration);
    if (slots.empty())
      continue;
    bool bank = !child.coordinates.empty();
    if (bank)
      init += "    for (unsigned lane = 0; lane < " +
              std::to_string(child.multiplicity()) + "; ++lane) {\n";
    for (auto slot : slots) {
      const auto &actual = connections.reference(slot);
      const auto &ref = plan.bindings[child.definition].references[actual.input];
      std::string source;
      if (auto local = actual.local) {
        auto id = module.instanceByName.at(local.getSymName());
        source = "&" + providerMember(module.instances[id], connections.mapping(slot),
                                     child.multiplicity());
      } else {
        source = bindings.references[*actual.formal].member;
      }
      init += (bank ? "        " : "    ") + child.member + "." + ref.member +
              " = " + source + ";\n";
    }
    if (bank)
      init += "    }\n";
  }
}

std::string ScheduledModule::indexedChildField(ac::StaticGetOp read, unsigned source) const {
  auto &wire = def.wires[source];
  auto *call = wire.endpoint.value.getDefiningOp();
  auto &child = module.instances[bindings.graphCalls.at(call)];
  auto receiver = providerMember(child, def.connections->selection(read),
                                 def.construction->lanes(read));
  return receiver + ".read_field_" + std::to_string(wire.call->output) + "()";
}

std::string ScheduledModule::indexedValue(ac::StaticGetOp read) const {
  auto &type = plan.type(read.getResult().getType());
  if (read.getKind() == "literal") {
    std::vector<std::string> elements;
    for (auto value : read.getValues())
      elements.push_back(literal(type, value));
    return "[] (unsigned i) { static const ::std::array<" + type + ", " +
           std::to_string(elements.size()) + "> data{" +
           target::join(elements, ", ") + "}; return data[i]; }(lane)";
  }
  if (read.getKind() == "extract")
    return "gfsim::extract<" + type + "::kWidth>(" + get(read.getDrivers().front()) +
           ", " + lookup(read.getIndices()) + ")";

  const auto &mapping = def.connections->selection(read);
  auto index = providerLane(mapping, def.construction->lanes(read));
  auto source = mapping.sources.empty() ? "0" : lookup(mapping.sources);
  std::string expr;
  for (auto [i, v] : llvm::enumerate(read.getDrivers())) {
    auto &demand = def.valueWires.at(read.getResult());
    auto &live = plan.schedule.live[defIndex];
    bool whole = llvm::all_of(demand, [&](unsigned i) { return live[i]; });
    auto value = whole ? get(v) : assemble(v.getType(), def.valueWires.at(v), demand);
    if (def.construction->domain(v.getDefiningOp())) {
      // Only a selected producer is read. A different lane may be unavailable.
      value = "([&]([[maybe_unused]] unsigned lane) { return " + value + "; })(" +
              index + ")";
    }
    if (i + 1 != read.getDrivers().size())
      expr += source + " == " + std::to_string(i) + " ? " + value + " : ";
    else
      expr += value;
  }
  return expr;
}

void ScheduledModule::emitSchedule(llvm::function_ref<void(const WorkSegment &)> emit) {
  auto &schedule = plan.schedule;
  auto emitNode = [&](unsigned node, unsigned depth) {
    auto start = files.source.size();
    emit(segments[schedule.steps[*schedule.nodeStep[node]].rootSegment]);
    // Reuse the ordinary statement writer. Each nested loop or mask adds
    // one indentation level to that segment, including its exception paths.
    if (depth && files.source.size() != start) {
      auto body = files.source.substr(start);
      files.source.resize(start);
      StringRef lines(body);
      while (!lines.empty()) {
        auto [line, rest] = lines.split('\n');
        out.indent(4 * depth) << line << '\n';
        lines = rest;
      }
    }
  };
  for (auto &group : schedule.indexedSchedule.groups) {
    if (group.axes.empty()) {
      for (unsigned node : group.body)
        if (schedule.nodeStep[node])
          emitNode(node, 0);
      continue;
    }
    SmallVector<unsigned> nodes;
    for (unsigned node : group.body)
      if (schedule.nodeStep[node])
        nodes.push_back(node);
    if (nodes.empty())
      continue;
    auto &graph = plan.program.dependencies->indexedGraph;
    auto &active = graph.nodes[nodes.front()].active;
    unsigned size = 1;
    for (auto &axis : group.axes)
      size *= axis.extent;
    // A common sparse mask is already in row-major order. Walking its
    // lanes directly skips every inactive coordinate with no runtime search.
    bool forward = llvm::none_of(group.axes, [](auto &axis) {
      return axis.direction == gfir::LoopDirection::Reverse;
    });
    if (forward && !active.empty() && (group.axes.size() == 1 || size != active.size()) &&
        llvm::all_of(nodes, [&](unsigned n) { return graph.nodes[n].active == active; })) {
      out << "    for (unsigned lane = 0; lane < " << active.size() << "; ++lane) {\n";
      for (unsigned node : nodes)
        emitNode(node, 1);
      out << "    }\n";
      continue;
    }
    std::string coordinate;
    unsigned level = 1;
    for (auto [axis, dim] : llvm::enumerate(group.axes)) {
      auto var = "i" + std::to_string(axis);
      auto bound = std::to_string(dim.extent);
      out.indent(4 * level++) << "for (unsigned " << var << " = ";
      if (dim.direction == gfir::LoopDirection::Reverse)
        out << bound << "; " << var << "-- > 0;) {\n";
      else
        out << "0; " << var << " < " << bound << "; ++" << var << ") {\n";
      coordinate = coordinate.empty() ? var : "(" + coordinate + " * " + bound + " + " + var + ")";
    }
    const std::vector<unsigned> *mask = nullptr;
    bool sparse = false;
    auto closeMask = [&] {
      if (!mask)
        return;
      if (sparse)
        out.indent(4 * --level) << "}\n";
      out.indent(4 * --level) << "}\n";
    };
    for (unsigned node : nodes) {
      auto &site = graph.nodes[node];
      if (!mask || *mask != site.active) {
        closeMask();
        mask = &site.active;
        sparse = !mask->empty() && size != mask->size();
        out.indent(4 * level++) << "{\n";
        if (sparse) {
          // Mixed masks and reversed axes must retain the scheduled order.
          out.indent(4 * level) << "static constexpr unsigned coordinates[] = {";
          llvm::interleaveComma(*mask, out);
          out << "};\n";
          out.indent(4 * level) << "const auto pos = ::std::lower_bound(::std::begin(coordinates), "
                                   "::std::end(coordinates), " << coordinate << ");\n";
          out.indent(4 * level++) << "if (pos != ::std::end(coordinates) && *pos == "
                                  << coordinate << ") {\n";
          out.indent(4 * level) << "const unsigned lane = pos - ::std::begin(coordinates);\n";
        } else {
          out.indent(4 * level) << "[[maybe_unused]] const unsigned lane = " << coordinate << ";\n";
        }
      }
      emitNode(node, level - 1);
    }
    closeMask();
    while (level > 1)
      out.indent(4 * --level) << "}\n";
  }
}
} // namespace acir::gfir_to_cpp
