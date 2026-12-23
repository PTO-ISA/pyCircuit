#include "Target/GFIRToCpp/Emit/Scheduled.h"

using namespace mlir;
namespace acir::gfir_to_cpp {

ScheduledModule::ScheduledModule(const CppModel &model, unsigned index)
    : model(model), module(model.modules[index]), plan(*model.hierarchy),
      bindings(plan.bindings[index]),
      def(plan.program.definitions[plan.definition.at(module.op)]),
      segments(plan.schedule.segments[plan.definition.at(module.op)]),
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
  unsigned base = module.ownSites;
  for (auto &instance : module.instances) {
    const Module &child = model.modules[instance.definition];
    h << "    " << child.qualifiedName() << " " << instance.member
      << "{sink, site_base + " << base << ", path + "
      << cppString("/" + pathComponent(instance.symbol)) << "};\n";
    base += child.subtreeSites;
    init += "    " + instance.member + ".Bind();\n";
    clear += "    " + instance.member + ".Discard();\n";
    reset += "    " + instance.member + ".Reset();\n";
    commit += "    " + instance.member + ".Xfer();\n";
    if (child.collectsQueues)
      collect += "    valid &= " + instance.member + ".Collect();\n";
  }
  if (def.clocked) {
    for (auto &fifo : def.clocked->fifos) {
      std::string key = qname(fifo);
      auto &type = plan.type(fifo.element);
      gfir::InstanceOp inst = fifo.instance;
      auto capacity = std::max(1u, plan.writers.lookup(inst));
      h << "    gfsim::SimQueue<" << type << ", " << fifo.depth << ", "
        << fifo.latency << "> queue_" << key << ";\n"
        << "    gfsim::QueueSlot<" << type << ", " << capacity << "> req_" << key << ";\n";
      clear += "    queue_" + key + ".discard();\n    req_" + key + ".clear();\n";
      reset += "    queue_" + key + ".reset();\n";
      commit += "    queue_" + key + ".commit();\n";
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
    if (auto rule = dyn_cast<gfir::RuleOp>(op)) {
      auto name = nameOf(rule);
      h << "    bool fire_" << name << " = false;\n";
      clear += "    fire_" + name + " = false;\n";
      for (auto [i, type] : llvm::enumerate(signature(rule).getResults()))
        h << "    " << plan.type(type) << " result_" << name << "_" << i << "{};\n";
    }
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

void ScheduledModule::work() {
  auto cls = module.className;
  auto call = [&](const WorkSegment &entry, StringRef failureName) {
    if (entry.child) {
      auto instance = cast<gfir::InstanceOp>(entry.child);
      auto &child = module.instances[module.instanceByName.lookup(instance.getSymName())];
      auto defIndex = plan.definition.at(model.modules[child.definition].op);
      out << "    " << child.member << ".Work";
      if (plan.schedule.segments[defIndex].size() > 1)
        out << "_" << entry.childSegment;
      out << "(" << failureName << ");\n";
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
  for (const auto &step : plan.schedule.steps)
    call(segments[step.rootSegment], "failure");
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
  out << "#include \"" << module.headerPath << "\"\n";
  for (auto &instance : module.instances)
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
  if (def.clocked)
    for (auto method : def.clocked->methods)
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
