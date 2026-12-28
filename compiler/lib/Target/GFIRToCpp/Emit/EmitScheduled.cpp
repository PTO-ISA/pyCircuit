#include "Target/GFIRToCpp/Emit/Scheduled.h"
#include "Target/GFIRToCpp/Analysis/ChildBatching.h"

#include <algorithm>
#include <vector>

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

std::string ScheduledModule::segmentFor(unsigned definition, unsigned part) const {
  return plan.schedule.segments[definition].size() == 1
             ? "Work"
             : "Work_" + std::to_string(part);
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
  out << indent << receiver << "." << segmentFor(definition, part);
  out << "(" << failureName << ");\n";
}

void ScheduledModule::emitEntry(const WorkSegment &entry, StringRef failureName) {
  for (const WorkSegment &item : entry.items)
    emitEntry(item, failureName);
  if (entry.child) {
    auto instance = cast<gfir::InstanceOp>(entry.child);
    auto &child = module.instances[module.instanceByName.lookup(instance.getSymName())];
    invoke(child.definition, child.member, entry.childSegment, failureName, "    ");
  }
  for (const auto &action : entry.compute)
    evaluate(action);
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
}

void ScheduledModule::work() {
  auto cls = module.className;
  if (!root) {
    for (auto [i, entry] : llvm::enumerate(segments)) {
      h << "    void " << segment(i) << "(gfsim::SimFailureInfo&);\n";
      out << "void " << cls << "::" << segment(i) << "([[maybe_unused]] gfsim::SimFailureInfo& detail) {\n";
      emitEntry(entry, "detail");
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
  if (def.construction)
    indexedCalls([&](const WorkSegment &s) { emitEntry(s, "failure"); });
  else if (model.parallelWaves)
    parallelWork();
  else
    for (const auto &step : plan.schedule.steps)
      emitEntry(segments[step.rootSegment], "failure");
  for (unsigned i = 0; i < signature(module.op).getNumResults(); ++i)
    out << "    try { output_" << i << " = read_output_" << i << "(); available_" << i
        << " = true; }\n    catch (pyc_model::Unavailable&) { available_" << i << " = false; }\n";
  out << "    prepared = " << (module.collectsQueues ? "Collect()" : "true")
      << ";\n}\n";
}

void ScheduledModule::parallelWork() {
  struct Call {
    unsigned child, definition, part, task, slot;
  };
  struct Task {
    unsigned child;
    std::vector<unsigned> calls;
  };
  std::vector<Call> calls;
  std::vector<Task> tasks;
  std::vector<unsigned> taskByChild(module.instances.size(), ~0u);
  auto reset = [&] {
    calls.clear();
    tasks.clear();
    std::fill(taskByChild.begin(), taskByChild.end(), ~0u);
  };
  auto flush = [&] {
    if (calls.empty())
      return;
    if (tasks.size() < kMinParallelTasks) {
      for (const Call &call : calls)
        invoke(call.definition, module.instances[call.child].member, call.part,
               "failure", "    ");
      reset();
      return;
    }
    out << "    {\n"
        << "        static thread_local pyc_model::WaveGate pyc_gate{};\n"
        << "        const unsigned pyc_workers = executor_ ? static_cast<unsigned>(executor_->workers()) : 1u;\n"
        << "        if (!pyc_gate.parallel || pyc_workers <= 1) {\n"
        << "            const auto pyc_start = std::chrono::steady_clock::now();\n";
    for (const Call &call : calls)
      invoke(call.definition, module.instances[call.child].member, call.part,
             "failure", "            ");
    out << "            pyc_gate.record(std::chrono::duration<double, std::micro>(\n"
        << "                std::chrono::steady_clock::now() - pyc_start).count(),\n"
        << "                false, pyc_workers);\n"
        << "        } else {\n"
        << "            const auto pyc_start = std::chrono::steady_clock::now();\n";
    for (auto [taskIndex, task] : llvm::enumerate(tasks)) {
      const std::string child = model.modules[module.instances[task.child].definition].qualifiedName();
      out << "            pyc_model::ParallelTask< " << child << ", " << task.calls.size()
          << "> pyc_task_" << taskIndex << "{&" << module.instances[task.child].member << "};\n";
    }
    out << "            std::array<pyc_model::WaveItem, " << tasks.size() << "> pyc_items{{\n";
    for (auto [taskIndex, task] : llvm::enumerate(tasks)) {
      const std::string child = model.modules[module.instances[task.child].definition].qualifiedName();
      out << "                {&pyc_task_" << taskIndex << ", +[](void *pyc_ptr) {\n"
          << "                    auto &pyc_task = *static_cast<pyc_model::ParallelTask< "
          << child << ", " << task.calls.size() << "> *>(pyc_ptr);\n";
      for (unsigned callIndex : task.calls) {
        const Call &call = calls[callIndex];
        out << "                    pyc_task.child->"
            << segmentFor(call.definition, call.part)
            << "(pyc_task.failure[" << call.slot << "]);\n";
      }
      out << "                }},\n";
    }
    out << "            }};\n"
        << "            executor_->run(pyc_items);\n"
        << "            std::array<const gfsim::SimFailureInfo *, " << calls.size()
        << "> pyc_failures{{\n";
    for (const Call &call : calls)
      out << "                &pyc_task_" << call.task << ".failure[" << call.slot << "],\n";
    out << "            }};\n"
        << "            for (const gfsim::SimFailureInfo *pyc_detail : pyc_failures)\n"
        << "                if (pyc_detail->phase != gfsim::SimFailurePhase::None &&\n"
        << "                    failure.phase == gfsim::SimFailurePhase::None)\n"
        << "                    failure = *pyc_detail;\n"
        << "            pyc_gate.record(std::chrono::duration<double, std::micro>(\n"
        << "                std::chrono::steady_clock::now() - pyc_start).count(),\n"
        << "                true, pyc_workers);\n"
        << "        }\n"
        << "    }\n";
    reset();
  };
  for (const auto &step : plan.schedule.steps) {
    const WorkSegment &entry = segments[step.rootSegment];
    if (entry.child && entry.compute.empty() && entry.rules.empty() &&
        entry.items.empty()) {
      auto instance = cast<gfir::InstanceOp>(entry.child);
      unsigned childIndex = module.instanceByName.lookup(instance.getSymName());
      if (childIndex < module.instances.size() &&
          module.instances[childIndex].bankName.empty()) {
        unsigned taskIndex = taskByChild[childIndex];
        if (taskIndex == ~0u) {
          taskIndex = tasks.size();
          taskByChild[childIndex] = taskIndex;
          tasks.push_back({childIndex, {}});
        }
        unsigned slot = tasks[taskIndex].calls.size();
        tasks[taskIndex].calls.push_back(calls.size());
        calls.push_back({childIndex,
                         module.instances[childIndex].definition,
                         entry.childSegment, taskIndex, slot});
        continue;
      }
    }
    flush();
    emitEntry(entry, "failure");
  }
  flush();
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
      collect += "    valid &= req_" + name + ".prepare(queue_" + name + ");\n";
      if (indexed != bindings.layout.indexedQueues.end())
        collect += "    }\n";
    }
  }
  if (module.collectsQueues)
    h << "    bool Collect();\n";
  h << "    void Bind();\n    void Discard() noexcept;\n"
    << "    void Reset() noexcept;\n    void Xfer() noexcept;\n";
  out << cls << "::" << cls << "(pyc_model::ObservationSink* observer, unsigned base, ::std::string name";
  if (root && model.parallelWaves)
    out << ", pyc_model::WavePool* executor";
  out << ")\n"
      << "    : sink(observer), site_base(base), path(::std::move(name))";
  if (root && model.parallelWaves)
    out << ", executor_(executor)";
  out << " {\n";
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
       " ::std::string path = \"root\"";
  if (root && model.parallelWaves)
    h << ", pyc_model::WavePool* executor = nullptr";
  h << ");\n"
    << "    " << cls << "(const " << cls << "&) = delete;\n"
    << "    " << cls << "& operator=(const " << cls << "&) = delete;\n"
    << "    pyc_model::ObservationSink* sink;\n    unsigned site_base;\n"
    << "    ::std::string path;\n";
  if (root && model.parallelWaves)
    h << "    pyc_model::WavePool* executor_ = nullptr;\n";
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
