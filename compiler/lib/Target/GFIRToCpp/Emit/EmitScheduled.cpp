#include "Target/GFIRToCpp/Emit/Scheduled.h"

using namespace mlir;
namespace acir::gfir_to_cpp {

ScheduledModule::ScheduledModule(const CppModel &model, unsigned index)
    : model(model), defIndex(index), module(model.modules[index]),
      plan(*model.hierarchy), bindings(plan.bindings[index]),
      def(plan.program.definitions[index]), segments(plan.schedule.segments[index]),
      root(index == model.rootModule), h(files.header), out(files.source) {}

std::string ScheduledModule::resultType(Operation *op) const {
  auto results = signature(op).getResults();
  if (results.empty())
    return "void";
  if (results.size() == 1)
    return plan.type(results.front());
  std::vector<std::string> types;
  for (Type type : results)
    types.push_back(plan.type(type));
  return "::std::tuple<" + target::join(types, ", ") + ">";
}

std::string ScheduledModule::segment(unsigned index) const {
  return !root && segments.size() == 1 ? "Work" : "Work_" + std::to_string(index);
}

LogicalResult ScheduledModule::declarations() {
  if (root) {
    for (auto [i, type] : llvm::enumerate(signature(module.op).getInputs()))
      h << "    " << plan.type(type) << " input_" << i << "{};\n";
    for (auto [i, type] : llvm::enumerate(signature(module.op).getResults()))
      h << "    " << plan.type(type) << " read_output_" << i << "();\n"
        << "    " << plan.type(type) << " output_" << i << "{};\n"
        << "    bool available_" << i << " = false;\n";
  }
  for (const auto &ref : bindings.references)
    h << "    " << model.modules[ref.definition].qualifiedName()
      << "* " << ref.member << " = nullptr;\n";
  for (const auto &[formal, actual] : bindings.links)
    init += "    " + formal + " = " + actual + ";\n";
  emitChildren();
  if (root && plan.program.clocks)
    emitClocks();
  if (def.clocked) {
    emitQueues();
    for (const auto &memory : def.clocked->memories) {
      auto name = memoryName(memory);
      auto slots = plan.memorySlots.lookup(memory.instance);
      h << "    gfsim::SimMemory<" << plan.type(memory.element) << ", "
        << memory.depth << ", " << slots.requesters << ", " << slots.writers
        << "> " << name << ";\n";
      clear += "    " + name + ".discard();\n";
      reset += "    " + name + ".reset();\n";
      // Even an idle committed cycle ages a live read response.
      commit += "    " + name + ".commit();\n";
    }
  }
  for (Operation &op : module.op->getRegion(0).front()) {
    if (auto var = dyn_cast<gfir::VarOp>(op)) {
      if (history)
        continue;
      auto name = nameOf(var);
      auto &type = plan.type(var.getInitial().getType());
      if (isa<ac::TableType>(var.getInitial().getType())) {
        h << "    gfsim::BoundTable<" << type << ", " << plan.writers.lookup(var)
          << "> state_" << name << ";\n";
        clear += "    state_" + name + ".discard();\n";
        commit += "    state_" + name + ".commit();\n";
        continue;
      }
      h << "    " << type << " state_" << name << "{};\n";
      if (auto capacity = plan.writers.lookup(var)) {
        h << (isa<ac::StructType>(var.getInitial().getType()) ?
              "    gfsim::FieldCandidates<" : "    gfsim::Candidates<") << type << ", " << capacity
          << "> next_" << name << ";\n";
        clear += "    next_" + name + ".clear();\n";
        commit += "    next_" + name + ".commit(state_" + name + ");\n";
      }
    }
  }
  for (const auto &rule : module.rules) {
    h << "    bool fire_" << rule.name << " = false;\n";
    clear += "    fire_" + rule.name + " = false;\n";
    for (auto [i, type] : llvm::enumerate(signature(rule.op).getResults()))
      h << "    " << plan.type(type) << " result_" << rule.name << "_" << i << "{};\n";
  }
  return success();
}

std::string ScheduledModule::active(Operation *op) const {
  const auto &clocks = *plan.program.clocks;
  if (isa<gfir::InstanceOp>(op))
    return "edge_schedule.active(" + std::to_string(clocks.domains.at(op)) + ")";
  auto found = clocks.computations.find(op);
  if (found == clocks.computations.end())
    return {}; // A constant expression is independent of all domains.
  return "edge_schedule.active(" + std::to_string(found->second) + ")";
}

void ScheduledModule::emitClocks() {
  const auto &clocks = *plan.program.clocks;
  h << "    gfsim::EdgeSchedule<" << clocks.rates.size() << "> edge_schedule{{";
  llvm::interleaveComma(clocks.rates, h, [&](uint64_t rate) { h << rate << "ULL"; });
  h << "}};\n";
  reset += "    edge_schedule.reset();\n";
  for (auto [i, channel] : llvm::enumerate(clocks.channels)) {
    std::string name = "async_fifo_" + std::to_string(i);
    h << "    gfsim::SimAsyncFIFO<" << plan.type(channel.element) << "> "
      << name << "{" << channel.depth << "};\n";
    auto bind = [&](gfir::InstanceOp child, gfir::InstanceOp endpoint) {
      const auto &member = module.instances[module.instanceByName.at(child.getSymName())].member;
      init += "    " + member + ".queue_" + nameOf(endpoint) + " = &" + name + ";\n";
    };
    bind(channel.writer, channel.push);
    bind(channel.reader, channel.pop);
    clear += "    " + name + ".discard();\n";
    reset += "    " + name + ".reset();\n";
    commit += "    " + name + ".commit(" + active(channel.writer) + ", " +
              active(channel.reader) + ");\n";
  }
  commit += "    edge_schedule.commit();\n";
}

std::string ScheduledModule::rawPop(const gfir::StructuredFifo &q) const {
  gfir::CallOp pop = q.rawOutput;
  if (!pop)
    return "req_" + qname(q) + ".pop";
  return "(queue_" + qname(q) + ".valid() && pyc_model::take([&] { return " +
         get(pop->getOperand(0)) + ".toBool(); }))";
}

std::string ScheduledModule::rawReady(const gfir::StructuredFifo &q) const {
  return "(queue_" + qname(q) + ".space()" +
         (q.downstreamPop ? " || " + rawPop(q) : "") + ")";
}

void ScheduledModule::invoke(unsigned definition, StringRef receiver, unsigned part,
                             StringRef failureName, StringRef indent) {
  out << indent << receiver << ".Work";
  if (plan.schedule.segments[definition].size() > 1)
    out << "_" << part;
  out << "(" << failureName << ");\n";
}

void ScheduledModule::work() {
  auto cls = module.className;
  const auto &clocks = plan.program.clocks;
  // Preserve the existing static order. Only adjacent actions in the same
  // domain share a guard, and the entire child subtree inherits that guard.
  std::string guard;
  auto select = [&](Operation *op) {
    if (!root || !clocks)
      return;
    auto next = op ? active(op) : std::string();
    if (next != guard) {
      if (!guard.empty())
        out << "    }\n";
      if (!next.empty())
        out << "    if (" << next << ") {\n";
      guard = std::move(next);
    }
    if (!guard.empty())
      out << "    ";
  };
  auto call = [&](const WorkSegment &entry, StringRef failureName) {
    if (entry.child) {
      auto instance = cast<gfir::InstanceOp>(entry.child);
      auto &child = module.instances[module.instanceByName.lookup(instance.getSymName())];
      select(instance);
      invoke(child.definition, child.member, entry.childSegment, failureName, "    ");
    }
    for (const auto &action : entry.compute) {
      select(action.child ? action.child : def.wires[action.field].endpoint.value.getDefiningOp());
      evaluate(action);
    }
    for (Operation *rule : entry.rules) {
      std::string name = nameOf(rule);
      out << "    {\n        pyc_model::Frame tx(fire_" << name << ");\n"
          << "        try { rule_" << name << "(tx); }\n"
          << "        catch (pyc_model::Unavailable&) { tx.ok = false; }\n"
          << "        tx.finish(" << failureName << ");\n";
      auto r = llvm::find_if(module.rules, [&](const Rule &item) { return item.op == rule; });
      for (auto &log : r->observations) {
        out << "        if (tx.fire && sink && reached[" << log.firstSlot << "]) {\n";
        for (unsigned j = 0; j < log.groupSize(); ++j) {
          unsigned site = log.firstSlot + j;
          out << "            sink->observe(site_base + " << site << ", logged[" << site << "]);\n";
        }
        out << "        }\n";
      }
      out << "    }\n";
    }
  };
  if (!root) {
    for (auto [i, entry] : llvm::enumerate(segments)) {
      h << "    void " << segment(i) << "(gfsim::SimFailureInfo&);\n";
      out << "void " << cls << "::" << segment(i) << "([[maybe_unused]] gfsim::SimFailureInfo& detail) {\n";
      call(entry, "detail");
      out << "}\n";
    }
    return;
  }
  h << "    gfsim::SimFailureInfo failure{};\n"
    << "    bool prepared = false;\n    void Work();\n"
    << "    bool CanXfer() const noexcept;\n";
  clear += "    prepared = false;\n    failure = {};\n";
  out << "bool " << cls << "::CanXfer() const noexcept {\n"
      << "    return prepared && failure.phase == gfsim::SimFailurePhase::None;\n}\n"
      << "void " << cls << "::Work() {\n    Discard();\n";
  if (clocks)
    out << "    edge_schedule.select();\n";
  if (def.construction)
    indexedCalls([&](const WorkSegment &s) { call(s, "failure"); });
  else
    for (const auto &step : plan.schedule.steps)
      call(segments[step.rootSegment], "failure");
  select(nullptr);
  for (unsigned i = 0; i < signature(module.op).getNumResults(); ++i)
    out << "    try { output_" << i << " = read_output_" << i << "(); available_" << i
        << " = true; }\n    catch (pyc_model::Unavailable&) { available_" << i << " = false; }\n";
  out << "    prepared = " << (module.collectsQueues ? "Collect()" : "true")
      << ";\n}\n";
}

void ScheduledModule::lifecycle() {
  auto cls = module.className;
  if (def.clocked) {
    for (const auto &q : def.clocked->fifos) {
      auto name = qname(q);
      auto indexed = bindings.layout.indexedQueues.find(q.instance);
      if (indexed != bindings.layout.indexedQueues.end())
        collect += "    for (unsigned lane = 0; lane < " +
                   std::to_string(indexed->second.count) + "; ++lane) {\n";
      if (q.rawOutput)
        collect += "    req_" + name + ".pop = " + rawPop(q) + ";\n";
      if (gfir::CallOp input = q.rawInput) {
        // An unavailable raw input closes this direction only.
        collect += "    try {\n        if (" + get(input->getOperand(0)) + ".toBool() && " +
                   rawReady(q) + ") {\n            auto payload = " +
                   get(input->getOperand(1)) + ";\n            req_" + name +
                   ".input.edit(driven, {}) = payload;\n        }\n"
                   "    } catch (const pyc_model::Unavailable&) {}\n";
      }
      collect += "    valid &= req_" + name + ".prepare(" + queueObject(q) + ");\n";
      if (indexed != bindings.layout.indexedQueues.end())
        collect += "    }\n";
    }
  }
  if (module.collectsQueues)
    h << "    bool Collect();\n";
  h << "    void Bind();\n    void Discard() noexcept;\n"
    << "    void Reset() noexcept;\n    void Xfer() noexcept;\n";
  out << cls << "::" << cls << "(pyc_model::ObservationSink* observer, unsigned base, ::std::string name)\n"
      << "    : sink(observer), site_base(base), path(::std::move(name)) {\n";
  if (root)
    out << "    Bind();\n    Reset();\n";
  out << "}\nvoid " << cls << "::Bind() {\n" << init << "}\n";
  if (module.collectsQueues)
    out << "bool " << cls << "::Collect() {\n    bool valid = true;\n"
        << "    [[maybe_unused]] static constexpr bool driven = true;\n"
        << collect << "    return valid;\n}\n";
  out << "void " << cls << "::Discard() noexcept {\n" << clear << "}\n"
      << "void " << cls << "::Reset() noexcept {\n    Discard();\n" << reset << "}\n"
      << "void " << cls << "::Xfer() noexcept {\n";
  if (root)
    out << "    if (!CanXfer()) { Discard(); return; }\n    prepared = false;\n";
  out << commit << "}\n";
}

LogicalResult ScheduledModule::run() {
  const auto &cls = module.className;
  h << "#pragma once\n#include \"" << kSupportPath << "\"\n";
  if (def.construction)
    h << "#include <array>\n";
  out << "#include \"" << module.headerPath << "\"\n";
  if (def.construction)
    out << "#include <algorithm>\n#include <iterator>\n";
  llvm::DenseSet<unsigned> included;
  for (auto &instance : module.instances)
    if (included.insert(instance.definition).second)
      h << "#include \"" << model.modules[instance.definition].headerPath << "\"\n";
  for (const auto &ref : bindings.references)
    if (model.modules[ref.definition].op != module.op)
      h << "#include \"" << model.modules[ref.definition].headerPath << "\"\n";
  std::string ns = target::join(module.namespaces, "::");
  if (!ns.empty()) {
    h << "namespace " << ns << " {\n";
    out << "namespace " << ns << " {\n";
  }
  h << "struct " << cls << " {\n"
    << "    explicit " << cls << "(pyc_model::ObservationSink* sink = nullptr, unsigned base = 0,"
       " ::std::string path = \"root\");\n"
    << "    " << cls << "(const " << cls << "&) = delete;\n"
    << "    " << cls << "& operator=(const " << cls << "&) = delete;\n"
    << "    pyc_model::ObservationSink* sink;\n    unsigned site_base;\n"
    << "    ::std::string path;\n";
  if (module.ownSites) {
    h << "    ::std::array<::std::uint64_t, " << module.ownSites << "> logged{};\n"
      << "    ::std::array<bool, " << module.ownSites << "> reached{};\n";
    clear += "    reached.fill(false);\n";
  }
  if (failed(planHistory()) || failed(declarations()) || failed(graphValues()))
    return failure();
  for (auto *method : module.methods)
    if (failed(body(method, nullptr)))
      return failure();
  for (auto &rule : module.rules)
    if (failed(body(rule.op, &rule)))
      return failure();
  work();
  lifecycle();
  h << "};\n";
  if (!ns.empty()) {
    h << "}\n";
    out << "}\n";
  }
  return success();
}

FailureOr<ModuleFiles> emitScheduled(const CppModel &model, unsigned index) {
  ScheduledModule writer(model, index);
  if (failed(writer.run()))
    return failure();
  return std::move(writer.files);
}
} // namespace acir::gfir_to_cpp
