// SPDX-License-Identifier: BSD-3-Clause

bool BehavioralEmitter::planFifoWindow(
    const gfir::StructuredDefinition &definition,
    SmallVectorImpl<WindowPartition> &partitions) const {
  auto root = program.root;
  if (root.getKind() != "module" || !definition.clocked ||
      definition.explicitDomains || definition.hasChecks() ||
      !definition.clockedCalls.empty() || !definition.childStates.empty() ||
      !definition.incomingStates.empty() ||
      !definition.inputAvailability.empty() || !definition.outputAvailability.empty())
    return false;
  const auto &plan = *definition.clocked;
  if (plan.fifos.empty() || !plan.variables.empty() || !plan.rules.empty() ||
      !plan.memories.empty())
    return false;

  // Only resource edges may connect independently evaluated pure instances.
  // Calls within a pure callee remain within that callee's partition.
  SmallVector<Operation *> producers(plan.fifos.size(), nullptr);
  SmallVector<Operation *> consumers(plan.fifos.size(), nullptr);
  llvm::DenseMap<Operation *, unsigned> actorPartitions;
  for (auto [wireIndex, wire] : llvm::enumerate(definition.wires)) {
    if (wire.call) {
      Operation *receiver = wire.call->receiver;
      const auto &callee = program.definitions[wire.call->definition];
      if (isClocked(callee) || callee.hasChecks() || !callee.inputAvailability.empty() ||
          !callee.outputAvailability.empty())
        return false;
      auto [partition, inserted] = actorPartitions.try_emplace(receiver, partitions.size());
      if (inserted)
        partitions.emplace_back();
      partitions[partition->second].results.push_back(wireIndex);
      const auto inputs = wireClosure(definition, wire.dependencies);
      for (unsigned index : inputs.set_bits()) {
        const auto &input = definition.wires[index];
        if (input.call)
          return false;
        if (input.fifoQuery) {
          auto [fifo, query] = *input.fifoQuery;
          auto *&reader = query == gfir::StructuredFifoQuery::Ready
                              ? producers[fifo]
                              : consumers[fifo];
          if (reader && reader != receiver)
            return false;
          reader = receiver;
        }
      }
    }
  }

  auto hasSingleOwner = [&](gfir::CallOp endpoint, Operation *reader) {
    SmallVector<unsigned> inputs;
    for (Value value : endpoint.getInputs())
      inputs.append(definition.valueWires.find(value)->second);
    const auto closure = wireClosure(definition, inputs, [&](unsigned index, unsigned) {
      return definition.wires[index].call.has_value();
    });
    Operation *owner = nullptr;
    for (unsigned index : closure.set_bits()) {
      const auto &wire = definition.wires[index];
      // An endpoint can see a FIFO view through its partition only.
      if (wire.fifoQuery)
        return false;
      if (const auto &call = wire.call) {
        Operation *receiver = call->receiver;
        if (owner && owner != receiver)
          return false;
        owner = receiver;
      }
    }
    return !reader || reader == owner;
  };
  for (const auto &[index, fifo] : llvm::enumerate(plan.fifos)) {
    if (fifo.downstreamPop || !fifo.rawInput || !fifo.rawOutput ||
        !hasSingleOwner(fifo.rawInput, producers[index]) ||
        !hasSingleOwner(fifo.rawOutput, consumers[index]))
      return false;
    if (auto *reader = consumers[index])
      partitions[actorPartitions.find(reader)->second].consumers.push_back(index);
  }
  return true;
}

// Both phases of a replay row drive the same module arguments. Its generated
// clock changes, but a low sample does not change a FIFO's head or occupancy.
// Calls recorded by the preview read the same immutable row in both getters.
llvm::BitVector pairedWindowOutputs(const gfir::StructuredDefinition &definition,
                                    const llvm::BitVector &previewedCalls) {
  auto module = definition.module;
  auto *arguments = &module.getBody().front();
  llvm::BitVector stable(definition.wires.size());
  for (unsigned index : definition.order) {
    if (index >= stable.size())
      continue;
    const auto &wire = definition.wires[index];
    if (!isa<ac::BitsType>(wire.type) ||
        (!definition.wireAvailability.empty() && !definition.wireAvailability[index].empty()) ||
        !llvm::all_of(wire.dependencies, [&](unsigned dep) {
          return dep < stable.size() && stable.test(dep);
        }))
      continue;
    auto argument = dyn_cast<BlockArgument>(wire.endpoint.value);
    auto *op = wire.endpoint.value.getDefiningOp();
    if ((argument && argument.getOwner() == arguments) || previewedCalls.test(index) ||
        (wire.fifoQuery && !definition.clocked->fifos[wire.fifoQuery->first].downstreamPop) ||
        isTotalBitOperation(op) || isa_and_nonnull<ac::StructCreateOp, ac::StructGetOp>(op))
      stable.set(index);
  }
  llvm::BitVector outputs(definition.outputs.size());
  for (auto [index, output] : llvm::enumerate(definition.outputs))
    if (!output.requiresPreparation && stable.test(output.wire))
      outputs.set(index);
  return outputs;
}

LogicalResult BehavioralEmitter::declareFifoReplay(
    raw_ostream &out, const gfir::StructuredDefinition &definition) {
  auto module = definition.module;
  auto field = [&](StringRef name, Type type) -> LogicalResult {
    auto port = legalizeIdentifier(name, [&] { return module.emitOpError(); });
    if (failed(port))
      return failure();
    auto wire = typedWire(type, module);
    if (failed(wire))
      return failure();
    out << "    " << *wire << ' ' << *port << ";\n";
    return success();
  };
  out << "  struct WindowInputs {\n";
  for (auto [name, type] :
       llvm::zip(module.getInputNames(), module.getFunctionType().getInputs()))
    if (failed(field(cast<StringAttr>(name).getValue(), type)))
      return failure();
  for (StringRef name : {"pyc_clk", "pyc_rst"}) {
    auto port = legalizeIdentifier(name, [&] { return module.emitOpError(); });
    if (failed(port))
      return failure();
    out << "    pyc_behavior::Level " << *port << ";\n";
  }
  out << "  };\n  using WindowLoader = void (*)(WindowInputs &, const void *, std::size_t);\n"
         "  std::size_t pyc_plan_window(std::size_t, const void *, WindowLoader, gfsim::WorkExecutor &);\n"
         "  void pyc_use_window(std::size_t cycle) noexcept { pyc_active_window = &pyc_window_rows[cycle]; }\n"
         "  void pyc_clear_window() noexcept { pyc_active_window = nullptr; }\n"
         "private:\n  struct WindowSample {\n";
  for (const auto &partition : fifoWindowPartitions)
    for (unsigned index : partition.results) {
      const auto type = graphType(definition.wires[index], tableWireTypes);
      out << "    " << type << ' ' << wireName(index) << " = "
          << type << "::unknown();\n";
    }
  out << "  };\n  std::vector<WindowInputs> pyc_window_inputs;\n"
         "  std::vector<WindowSample> pyc_window_rows;\n"
         "  const WindowSample *pyc_active_window = nullptr;\n";
  for (unsigned lane = 0; lane < fifoWindowPartitions.size(); ++lane)
    out << "  void pyc_preview_" << lane
        << "(std::span<const WindowInputs>, std::span<WindowSample>) const;\n";
  out << "public:\n";
  return success();
}

LogicalResult BehavioralEmitter::emitFifoReplay(raw_ostream &out, unsigned index) {
  const auto &definition = program.definitions[index];
  auto module = definition.module;
  const auto &fifos = definition.clocked->fifos;
  const auto name = moduleName(index);
  for (auto [lane, partition] : llvm::enumerate(fifoWindowPartitions)) {
    out << "void " << name << "::pyc_preview_" << lane
        << "(std::span<const WindowInputs> inputs, std::span<WindowSample> rows) const {\n";
    llvm::DenseMap<unsigned, std::string> reads;
    SmallVector<unsigned> needed(partition.results);
    SmallVector<std::pair<std::string, std::string>> advances;
    for (unsigned fifoIndex : partition.consumers) {
      const auto &fifo = fifos[fifoIndex];
      auto member = instanceName(fifo.instance);
      if (failed(member))
        return failure();
      const auto cursor = "cursor_" + std::to_string(fifoIndex);
      out << "  auto " << cursor << " = " << *member << ".consumerWindow(rows.size());\n";
      auto rawOutput = fifo.rawOutput;
      auto take = rawOutput.getInputs().front();
      needed.append(definition.valueWires.find(take)->second);
      auto value = graphWire(take, definition, rawOutput);
      if (failed(value))
        return failure();
      advances.emplace_back(cursor, std::move(*value));
      for (auto [wireIndex, wire] : llvm::enumerate(definition.wires)) {
        if (!wire.fifoQuery || wire.fifoQuery->first != fifoIndex)
          continue;
        if (wire.fifoQuery->second == gfir::StructuredFifoQuery::Data)
          reads.try_emplace(wireIndex, graphLeaf(wire, cursor + "->data()"));
        if (wire.fifoQuery->second == gfir::StructuredFifoQuery::Valid)
          reads.try_emplace(wireIndex, cursor + "->valid().packed()");
      }
    }
    out << "  for (std::size_t cycle = 0; cycle < rows.size(); ++cycle) {\n";
    const auto neededWires = wireClosure(definition, needed);
    for (unsigned wireIndex : neededWires.set_bits()) {
      const auto &wire = definition.wires[wireIndex];
      auto argument = dyn_cast<BlockArgument>(wire.endpoint.value);
      if (!argument)
        continue;
      auto raw = cast<StringAttr>(module.getInputNames()[argument.getArgNumber()]);
      auto port = legalizeIdentifier(raw.getValue(), [&] { return module.emitOpError(); });
      if (failed(port))
        return failure();
      out << "    const auto " << (isa<ac::TableType>(wire.type) ? "&" : "")
          << wireName(wireIndex) << " = "
          << graphLeaf(wire, "inputs[cycle]." + *port) << ";\n";
    }
    if (failed(emitWires(out, definition, needed, {}, false, nullptr, false,
                         std::nullopt, &reads)))
      return failure();
    for (unsigned wireIndex : partition.results)
      out << "    rows[cycle]." << wireName(wireIndex) << " = " << wireName(wireIndex) << ";\n";
    for (const auto &[cursor, take] : advances)
      out << "    " << cursor << "->advance(" << take << ");\n";
    out << "  }\n}\n";
  }
  out << "std::size_t " << name
      << "::pyc_plan_window(std::size_t requested, const void *source, WindowLoader load,"
         " gfsim::WorkExecutor &executor) {\n"
         "  pyc_clear_window();\n"
         "  const auto count = fifoWindowLimit<true>(requested);\n"
         "  if (!count) return 0;\n"
         "  try {\n"
         "    pyc_window_inputs.resize(count);\n"
         "    pyc_window_rows.resize(count);\n"
         "    for (std::size_t i = 0; i < count; ++i) load(pyc_window_inputs[i], source, i);\n"
         "    const auto *body = this;\n"
         "    struct Tasks { const " << name << " *body; std::span<const WindowInputs> inputs;"
         " std::span<WindowSample> rows; };\n"
         "    Tasks context{body, pyc_window_inputs, pyc_window_rows};\n"
         "    const std::array<gfsim::WorkItem, " << fifoWindowPartitions.size() << "> tasks{{\n";
  for (unsigned lane = 0; lane < fifoWindowPartitions.size(); ++lane)
    out << "      {&context, +[](void *opaque) {\n"
           "        const auto &item = *static_cast<const Tasks *>(opaque);\n"
           "        item.body->pyc_preview_" << lane << "(item.inputs, item.rows);\n"
           "      }},\n";
  out << "    }};\n"
         "    executor.run(tasks);\n"
         "    return count;\n"
         "  } catch (...) {\n"
         "    // Replay through Work so speculative failures cannot choose the first error.\n"
         "    return 0;\n"
         "  }\n}\n";
  return success();
}

FailureOr<FinalCppSourceGroup *> BehavioralEmitter::getGroup(gfir::ModuleOp module) {
  auto owner = module.getSourceOwner();
  auto diagnostic = [&] { return module.emitOpError(); };
  auto names = sourceOwnerComponents(owner, diagnostic);
  if (failed(names))
    return failure();
  auto path = sourcePathName(names->filePath, ".hpp", diagnostic);
  if (failed(path))
    return failure();
  auto [entry, inserted] = groups.try_emplace(*path, parts.sourceGroups.size());
  if (inserted) {
    auto source = sourcePathName(names->filePath, ".cpp", diagnostic);
    if (failed(source))
      return failure();
    parts.sourceGroups.push_back(
        {owner, *path, *source,
         "#pragma once\n#include \"pycircuit_support.hpp\"\n",
         "#include \"" + *path + "\"\n"});
  }
  auto &group = parts.sourceGroups[entry->second];
  if (group.sourceOwner != owner)
    return module.emitOpError("C++ source owner header path collision");
  return &group;
}

FailureOr<std::string> BehavioralEmitter::emitObservationMetadata(
    const gfir::StructuredDefinition &definition) {
  if (!hasObservations(definition)) {
    parts.systemHeader += "inline std::span<const gfsim::RunnerObservation> "
                          "pyc_observation_metadata() { return {}; }\n";
    return std::string("observations_.Configure({}, 0)");
  }
  std::string descriptors, metadata;
  llvm::raw_string_ostream descriptorStream(descriptors), metadataStream(metadata);
  uint64_t registration = 0, site = 0, events = 0, slots = 0;
  for (const auto &rule : definition.clocked->rules) {
    if (rule.observations.empty())
      continue;
    for (const auto &observation : rule.observations) {
      auto effect = observation.operation;
      bool gauge = effect.getKind() == "report";
      bool carriesValue = !effect.getValues().empty();
      unsigned count = std::max<std::size_t>(1, effect.getValues().size());
      for (unsigned index = 0; index < count; ++index) {
        uint64_t width = 1;
        if (carriesValue) {
          auto payload = analysis.getPackedWidth(effect.getValues()[index].getType(), {}, effect);
          if (failed(payload))
            return failure();
          width = *payload;
        }
        uint64_t slot = observation.firstSlot + index;
        appendCppObservationDescriptor(descriptorStream,
            {slot, 0, registration, site, gauge ? 1u : 0u}, index, count, width);
        if (failed(appendCppObservationMetadata(metadataStream, effect, observation.id,
                effect.getSpecAttr(), effect.getKind(), "root", slot, carriesValue, index, count)))
          return failure();
      }
      slots += count;
      if (!gauge)
        events += count;
      ++site;
    }
    ++registration;
  }
  llvm::raw_string_ostream header(parts.systemHeader);
  header << "static constexpr gfsim::ObservationDescriptor pyc_observation_descriptors["
         << slots << "] = {" << descriptors << "\n};\n"
         << "inline std::span<const gfsim::RunnerObservation> "
            "pyc_observation_metadata() {\n"
            "  static const gfsim::RunnerObservation entries[] = {\n"
         << metadata << "  };\n  return entries;\n}\n";
  return "observations_.Configure(pyc_observation_descriptors, " +
         std::to_string(events) + ")";
}

// The native entry is an additive ABI for a complete, effect-free scalar
// result group. Work remains the four-state boundary for ordinary callers.
LogicalResult BehavioralEmitter::emitKnownPureRoot(raw_ostream &header, raw_ostream &work,
                                                   ArrayRef<std::string> inputs,
                                                   ArrayRef<std::string> outputs) {
  const auto &definition = program.definitions[program.rootIndex];
  auto module = definition.module;
  auto type = module.getFunctionType();
  auto entry = program.root;
  if (entry.getKind() != "module" || isClocked(definition) || definition.hasChecks() ||
      !definition.inputAvailability.empty() || !definition.outputAvailability.empty())
    return module.emitOpError("known-pure requires a combinational root without checks or availability ports");
  auto scalarWidth = [&](Type type) -> std::optional<unsigned> {
    if (!isa<ac::BitsType>(type))
      return std::nullopt;
    auto width = analysis.getPackedWidth(type, {}, module);
    if (failed(width) || !*width || *width > 64)
      return std::nullopt;
    return unsigned(*width);
  };
  auto rejectPort = [&]() -> LogicalResult {
    return module.emitOpError("known-pure requires scalar Bits ports of up to 64 bits "
                              "or one-dimensional Bits table inputs");
  };
  SmallVector<std::string> known, actuals;
  OutputGroup group;
  header << "  struct pyc_known_inputs {\n";
  for (auto [i, input] : llvm::enumerate(type.getInputs())) {
    auto name = inputs[i];
    auto wires = definition.valueWires.find(module.getBody().front().getArgument(i));
    if (wires == definition.valueWires.end() || wires->second.size() != 1)
      return rejectPort();
    group.inputs.push_back(wires->second.front());
    if (auto table = dyn_cast<ac::TableType>(input)) {
      if (table.getShape().size() != 1 || !scalarWidth(table.getElementType()))
        return rejectPort();
      header << "    const " << tableWireTypes.lookup(table) << " &" << name << ";\n";
      actuals.push_back(name);
    } else {
      auto width = scalarWidth(input);
      if (!width) return rejectPort();
      header << "    " << nativeInteger(*width) << ' ' << name << ";\n";
      known.push_back(name + ".isFullyKnown()");
      actuals.push_back("static_cast<" + nativeInteger(*width).str() + ">(" +
                        name + ".packed().value().value())");
    }
  }
  SmallVector<unsigned> roots(type.getNumResults());
  header << "  };\n  struct pyc_known_outputs {\n";
  for (auto [i, result] : llvm::enumerate(type.getResults())) {
    auto width = scalarWidth(result);
    if (!width) return rejectPort();
    header << "    " << nativeInteger(*width) << ' ' << outputs[i] << ";\n";
  }
  for (const auto &output : definition.outputs)
    roots[output.port.port] = output.wire;
  header << "  };\n  static bool pyc_try_evaluate_known(const pyc_known_inputs &pyc_inputs, "
            "pyc_known_outputs &pyc_results) noexcept {\n";
  SmallVector<unsigned> scalars, tables;
  auto emitted = emitKnownOutputGroup(header, definition, group, roots, &scalars, &tables,
                                      /*scalarResult=*/false, inputs);
  if (failed(emitted)) return failure();
  if (!*emitted)
    return module.emitOpError("known-pure cannot represent the root's complete result dataflow");
  header << "  }\n";
  work << "  if (" << (known.empty() ? "true" : join(known, " && ")) << ") {\n"
       << "    pyc_known_outputs pyc_out;\n"
       << "    if (pyc_try_evaluate_known({" << join(actuals, ", ") << "}, pyc_out)) {\n";
  for (auto [i, result] : llvm::enumerate(type.getResults())) {
    auto name = outputs[i];
    work << "      " << name << " = decltype(" << name << ")::known(gfsim::Bits<"
         << *scalarWidth(result) << ">{pyc_out." << name << "});\n";
  }
  work << "      return;\n    }\n  }\n";
  return success();
}

static void emitObservedReplay(
    raw_ostream &out, ArrayRef<std::string> outputs, ArrayRef<uint64_t> widths,
    ArrayRef<std::pair<unsigned, std::string>> companions) {
  out << "class pyc_dut::ObservedReplay final {\n"
      << "  using Demand = std::bitset<" << widths.size() << ">;\n"
      << "  using Availability = gfsim::wire<gfsim::Bits<1>>;\n"
      << "  static constexpr std::array<unsigned, " << widths.size() << "> widths{";
  llvm::interleaveComma(widths, out, [&](uint64_t width) { out << width; });
  out << "};\n"
      << "  static constexpr std::array<bool, " << widths.size() << "> conditional{";
  llvm::interleaveComma(llvm::seq<unsigned>(0, widths.size()), out, [&](unsigned result) {
    out << (llvm::any_of(companions, [&](const auto &entry) { return entry.first == result; })
                ? "true" : "false");
  });
  out << "};\n";
  out << R"cpp(public:
  explicit ObservedReplay(std::size_t workers = 1) : dut_(workers) {
    dut_.system_.Build();
    dut_.system_.Reset();
  }

  void reset() noexcept { dut_.system_.Reset(); }
  gfsim::SimFailureInfo failureInfo() const noexcept { return dut_.system_.failureInfo(); }

  template<unsigned Result, unsigned Low = 0, unsigned Width = widths.at(Result)>
  struct Projection {
    static_assert(Result < widths.size() && Width > 0 && Width <= widths[Result] &&
                  Low <= widths[Result] - Width);
    static_assert(!conditional[Result] || (Low == 0 && Width == widths[Result]),
                  "partial observations require a root result without an availability companion");
    static constexpr unsigned result = Result, low = Low, width = Width;
    struct Record {
      std::uint64_t epoch = 0;
      gfsim::FourState<Width> value = gfsim::FourState<Width>::unknown();
      Availability available;
    };
    std::span<const std::size_t> rows;
    std::span<Record> records;
  };

  // Inputs and row indices remain immutable, and writable columns are
  // disjoint, until the entire replay has returned.
  template<unsigned... R, unsigned... L, unsigned... W>
  gfsim::SimWindowResult run(std::span<const Inputs> samples,
                            Projection<R, L, W>... projections) {
    const auto valid = [&](const auto &column) {
      return column.rows.size() == column.records.size() &&
             (column.rows.empty() || column.rows.back() < samples.size()) &&
             std::adjacent_find(column.rows.begin(), column.rows.end(),
                                std::greater_equal<>{}) == column.rows.end();
    };
    if (!(valid(projections) && ...))
      throw std::invalid_argument("invalid observed replay rows or record capacity");
    if (!dut_.system_.OwnsOnly(*dut_.root_))
      throw std::logic_error("observed replay requires a single generated root");
    Demand demand;
    struct ClearDemand {
      const Demand *&slot;
      ~ClearDemand() { slot = nullptr; }
    } clear{dut_.root_->pyc_replay_demand};
    auto columns = std::make_tuple(std::pair{projections, std::size_t{0}}...);
    const auto requested = [](const auto &column, std::size_t row) {
      return column.second < column.first.rows.size() && column.first.rows[column.second] == row;
    };
    return dut_.system_.Replay(samples.size(), [&](std::size_t row) {
      demand.reset();
      std::apply([&](const auto &...column) {
        const auto select = [&](const auto &entry) {
          if (requested(entry, row))
            demand.set(entry.first.result);
        };
        (select(column), ...);
      }, columns);
      dut_.root_->pyc_replay_demand = &demand;
      dut_.drive(samples[row]);
    }, [&](std::size_t row) noexcept {
      std::apply([&](auto &...column) {
        const auto capture = [&](auto &entry) noexcept {
          if (!requested(entry, row))
            return;
          const auto &projection = entry.first;
          constexpr unsigned result = std::remove_cvref_t<decltype(projection)>::result;
          constexpr unsigned low = std::remove_cvref_t<decltype(projection)>::low;
          constexpr unsigned width = std::remove_cvref_t<decltype(projection)>::width;
          const auto &root = *dut_.root_;
          const auto &port = std::get<result>(std::tie()cpp";
  llvm::interleaveComma(ArrayRef<std::string>(outputs).take_front(widths.size()), out,
                        [&](const std::string &port) { out << "root." << port; });
  out << R"cpp());
          auto available = Availability::known(gfsim::Bits<1>{1});
)cpp";
  for (const auto &[ordinal, wire] : companions)
    out << "          if constexpr (result == " << ordinal << ") available = root."
        << wire << ";\n";
  out << R"cpp(          entry.first.records[entry.second++] = {
              dut_.system_.cycle(), pyc_behavior::slice<width>(port.packed(), low), available};
        };
        (capture(column), ...);
      }, columns);
    });
  }

private:
  pyc_dut dut_;
};
)cpp";
}

LogicalResult BehavioralEmitter::emitRoot(FinalCppSourceGroup &group, bool inlineWork) {
  const auto &definition = program.definitions[program.rootIndex];
  auto root = definition.module;
  auto entry = program.root;
  auto policy = entry.getExecutionPolicyAttr();
  const bool resetIfOne = policy && policy.getAs<StringAttr>("reset").getValue() == "if_one";
  const bool system = entry.getKind() == "system";
  const bool observes = hasObservations(definition);
  if (observedReplay && (system || observes))
    return entry.emitOpError("observed replay requires a module root without source observations");
  const bool hasBatches = configuresBatches.test(program.rootIndex);
  llvm::BitVector pairedOutputs(definition.outputs.size());
  if (hasFifoReplay(definition)) {
    llvm::BitVector previewedCalls(definition.wires.size());
    for (const auto &partition : fifoWindowPartitions)
      for (unsigned wire : partition.results)
        previewedCalls.set(wire);
    pairedOutputs = pairedWindowOutputs(definition, previewedCalls);
  }
  const bool reuseOutputs = pairedOutputs.any();
  auto name = qualifiedName(root.getSymName(), root);
  if (failed(name))
    return failure();
  parts.rootCppName = *name;
  parts.rootHeaderPath = group.headerPath;
  parts.sourceCheckCount = definition.sourceCheckCount;
  SmallVector<StringRef> components;
  StringRef(*name).drop_front(2).split(components, "::");
  llvm::raw_string_ostream header(group.header);
  if (system)
    header << "#ifdef PYC_GFSIM_TWO_STATE\n"
              "#error Generated System verification requires four-state GFSIM\n"
              "#endif\n";
  const bool singleEdgeRoot =
      isClocked(definition) && !system && !observedReplay &&
      llvm::none_of(program.definitions, [](const auto &module) {
        return module.explicitDomains ||
               llvm::any_of(module.clockedCalls, [](const auto &call) {
                 return call.domainInputs.has_value();
               });
      });
  if (!singleEdgeRoot)
    header << "#ifdef PYC_GFSIM_SINGLE_EDGE\n"
              "#error Single-edge replay requires a closed GFIR Module with a generated positive-edge clock\n"
              "#endif\n";
  for (auto component : ArrayRef<StringRef>(components).drop_back())
    header << "namespace " << component << " {\n";
  auto className = components.back();
  header << "class " << className << " final : public gfsim::SimModule {\n"
         << "public:\n  explicit " << className
         << "(std::string name, gfsim::WorkExecutor*"
         << (hasBatches ? " executor" : "") << " = nullptr";
  if (observes)
    header << ", pyc_observation_sink *sink = nullptr, std::size_t base = 0";
  header << ")\n      : gfsim::SimModule(std::move(name))";
  if (observes)
    header << ", pyc_sink_(sink), pyc_observation_base_(base)";
  header << " {\n";
  if (definition.hasChecks())
    header << "    pyc_body.configure_checks(std::string(this->name()));\n";
  if (hasBatches)
    header << "    pyc_body.configure_batches(executor);\n";
  header << "  }\n"
         << "  bool HasWork() const noexcept override { return true; }\n"
         << "  " << (inlineWork ? "inline " : "") << "void Work() override;\n";
  if (fifoWindowQueries)
    header << "  std::uint64_t pyc_fifo_window_limit(std::uint64_t limit) const noexcept {\n"
           << "    return pyc_body.fifoWindowLimit(limit);\n  }\n";
  if (hasFifoReplay(definition) || observedReplay)
    header << "private:\n  friend class ::pyc_dut;\n";
  if (observedReplay)
    header << "  const std::bitset<" << root.getFunctionType().getNumResults()
           << "> *pyc_replay_demand = nullptr;\n";
  if (hasFifoReplay(definition)) {
    header << "  std::uint64_t pyc_preview_window_limit(std::uint64_t limit) const noexcept {\n"
              "    return pyc_body.fifoWindowLimit<true>(limit);\n  }\n"
           << "  using pyc_window_inputs_type = " << moduleName(program.rootIndex)
           << "::WindowInputs;\n"
           << "  std::size_t pyc_plan_window(std::size_t count, const void *source, void (*load)"
              "(pyc_window_inputs_type &, const void *, std::size_t), gfsim::WorkExecutor &executor) {\n"
              "    return pyc_body.pyc_plan_window(count, source, load, executor);\n  }\n";
    if (reuseOutputs)
      header << "  bool pyc_reuse_low_outputs = false;\n";
    header << "  void pyc_use_window(std::size_t cycle, bool" << (reuseOutputs ? " high" : "")
           << ") noexcept {\n    pyc_body.pyc_use_window(cycle);\n";
    if (reuseOutputs)
      header << "    pyc_reuse_low_outputs = high;\n";
    header << "  }\n  void pyc_clear_window() noexcept {\n    pyc_body.pyc_clear_window();\n";
    if (reuseOutputs)
      header << "    pyc_reuse_low_outputs = false;\n";
    header << "  }\n";
  }
  if (hasFifoReplay(definition) || observedReplay)
    header << "public:\n";
  if (definition.hasChecks())
    header << "  bool pyc_validate_checks(gfsim::SimFailureInfo &failure) const noexcept;\n";
  else
    header << "  bool pyc_validate_checks(gfsim::SimFailureInfo &) const noexcept "
              "{ return true; }\n";
  if (isClocked(definition))
    header << "  void Reset() noexcept override;\n"
           << "  void DiscardNext() noexcept override;\n"
           << "  " << (inlineWork ? "inline " : "") << "void Xfer() noexcept override;\n";
  SmallVector<std::string> inputs, outputs;
  SmallVector<uint64_t> outputWidths;
  llvm::json::Array inputRows, outputRows, controls;
  SmallVector<std::pair<unsigned, std::string>> companions;
  auto ports = [&](TypeRange types, ArrayAttr names, SmallVectorImpl<std::string> &wires,
                   llvm::json::Array &rows, bool output) -> LogicalResult {
    for (auto [index, pair] : llvm::enumerate(llvm::zip(types, names))) {
      auto [type, raw] = pair;
      auto original = cast<StringAttr>(raw).getValue();
      auto wire = legalizeIdentifier(original, [&] { return root.emitOpError(); });
      auto carrierType = common.cppType(type, root);
      auto leaves = analysis.getLeaves(type, {}, root);
      if (failed(wire) || failed(carrierType) || failed(leaves))
        return failure();
      header << "  gfsim::wire<" << *carrierType << "> " << *wire << ";\n";
      wires.push_back(*wire);
      llvm::json::Array fields;
      uint64_t width = 0;
      for (const auto &leaf : *leaves) {
        llvm::json::Array path;
        for (auto field : leaf.path)
          path.emplace_back(field.getValue());
        fields.emplace_back(llvm::json::Object{
            {"path", std::move(path)}, {"low", leaf.low}, {"width", leaf.width}});
        width += leaf.width;
      }
      llvm::json::Object row{{"ordinal", index}, {"name", original},
                             {"wire", *wire}, {"width", width}, {"fields", std::move(fields)}};
      if (output) {
        row["availability"] = nullptr;
        outputWidths.push_back(width);
      }
      rows.emplace_back(std::move(row));
    }
    return success();
  };
  auto type = root.getFunctionType();
  if (failed(ports(type.getInputs(), root.getInputNames(), inputs, inputRows, false)) ||
      failed(ports(type.getResults(), root.getOutputNames(), outputs, outputRows, true)))
    return failure();
  for (const auto &output : definition.outputAvailability) {
    auto wire = legalizeIdentifier(output.name.getValue(), [&] { return root.emitOpError(); });
    if (failed(wire))
      return failure();
    header << "  pyc_behavior::Level " << *wire << ";\n";
    (*outputRows[output.port].getAsObject())["availability"] = *wire;
    controls.emplace_back(llvm::json::Object{{"direction", "output"},
                                             {"role", "availability"},
                                             {"wire", *wire}, {"width", 1}});
    outputs.push_back(*wire);
    companions.emplace_back(output.port, std::move(*wire));
  }
  llvm::json::Object domains{{"clock", nullptr}, {"reset", nullptr}};
  std::string clock, reset;
  if (isClocked(definition) && !definition.explicitDomains) {
    for (auto [role, port] : {std::pair{"clock", "pyc_clk"}, {"reset", "pyc_rst"}}) {
      auto pin = legalizeIdentifier(port, [&] { return root.emitOpError(); });
      if (failed(pin))
        return failure();
      domains[role] = inputs.size();
      inputRows.emplace_back(llvm::json::Object{
          {"ordinal", inputs.size()}, {"name", port}, {"wire", *pin}, {"width", 1},
          {"fields", llvm::json::Array{llvm::json::Object{
              {"path", llvm::json::Array{}}, {"low", 0}, {"width", 1}}}}});
      inputs.push_back(*pin);
      header << "  pyc_behavior::Level " << *pin << ";\n";
      (StringRef(role) == "clock" ? clock : reset) = *pin;
    }
  }

  std::string knownWork;
  llvm::raw_string_ostream knownStream(knownWork);
  if (knownPureEntry && failed(emitKnownPureRoot(header, knownStream, inputs, outputs)))
    return failure();

  header << "private:\n  " << moduleName(program.rootIndex) << " pyc_body;\n";
  if (heldLow) {
    header << "  friend class ::pyc_dut;\n"
              "  pyc_behavior::HeldLow pyc_low;\n"
              "  template <class Inputs> void pyc_before_drive(const Inputs &next) noexcept {\n"
              "    if (pyc_low.phase != pyc_behavior::HeldLow::Phase::Armed) return;\n"
              "    if (!pyc_low.eligible(next." << clock << ", next." << reset << "))\n"
              "      return pyc_low.clear();\n";
    if (!heldLow->stablePorts.empty()) {
      header << "    if (!(";
      llvm::interleave(heldLow->stablePorts, header, [&](unsigned port) {
        header << "pyc_behavior::sameHeldLowWire(this->" << inputs[port]
               << ", next." << inputs[port] << ")";
      }, " &&\n          ");
      header << ")) pyc_low.mismatch();\n";
    }
    header << "  }\n";
  }
  if (observes)
    header << "  pyc_observation_sink *pyc_sink_;\n"
           << "  std::size_t pyc_observation_base_;\n";
  if (system)
    header << "  pyc_system_sampled_clock pyc_system_clock;\n";
  header << "};\n";
  for (size_t i = 1; i < components.size(); ++i)
    header << "}\n";

  auto leafValue = [&](unsigned index) {
    const auto &output = definition.outputs[index];
    SmallVector<std::string> actuals;
    if (!preparesOutput(program.rootIndex, index))
      for (unsigned input : output.inputs)
        actuals.push_back(wireName(input));
    const bool shared = rootSampleOutputs.test(index);
    auto accessor = shared ? sampleOutputName(index) : functionName(index);
    if (!shared)
      usedOutputs[program.rootIndex].set(index);
    return "pyc_body." + accessor + '(' + join(actuals, ", ") + ')';
  };
  auto emitLeaf = [&](raw_ostream &target, StringRef indent, unsigned index) -> LogicalResult {
    const auto &output = definition.outputs[index];
    // The source leaf may be a scalar projected from a wider result port.
    // Use the layout of that port, not the layout of the producing value.
    auto portType = type.getResult(output.port.port);
    auto leaves = analysis.getLeaves(portType, {}, root);
    if (failed(leaves))
      return failure();
    auto leaf = llvm::find_if(*leaves, [&](const ac::PackedLeaf &item) {
      return item.path == output.port.path;
    });
    if (leaf == leaves->end())
      return root.emitOpError("unresolved behavioral output layout");
    auto value = leafValue(index);
    const auto &port = outputs[output.port.port];
    if (isa<ac::TableType>(portType)) {
      target << indent << port << " = " << value << ";\n";
    } else {
      if (isa<ac::TableType>(leaf->type))
        value = pack(value);
      // A single leaf at zero covers the complete packed port.
      if (leaves->size() == 1 && leaf->low == 0)
        target << indent << port << " = decltype(" << port << ")::fromPacked("
               << value << ");\n";
      else
        target << indent << port << ".assignSlice(" << leaf->low << ", " << value << ");\n";
    }
    return success();
  };
  auto emitInput = [&](raw_ostream &target, StringRef indent, unsigned index) {
    const auto &wire = definition.wires[index];
    auto arg = cast<BlockArgument>(wire.endpoint.value).getArgNumber();
    const bool directTable = isa<ac::TableType>(wire.endpoint.value.getType());
    target << indent << "const auto " << (directTable ? "&" : "") << wireName(index)
           << " = " << graphLeaf(wire, inputs[arg]) << ";\n";
  };

  llvm::raw_string_ostream source(group.source);
  StringRef scopedName = StringRef(*name).drop_front(2);
  auto &work = inlineWork ? header : source;
  if (inlineWork)
    work << "inline ";
  work << "void " << scopedName << "::Work() {\n" << knownWork;
  if (isClocked(definition)) {
    work << "  try {\n";
    if (heldLow) {
      work << "    if (pyc_low.begin(" << clock << ", " << reset << ")) {\n";
      llvm::BitVector readbackInputs(definition.wires.size());
      for (unsigned index : heldLow->outputLeaves.set_bits())
        for (unsigned input : definition.outputs[index].inputs)
          readbackInputs.set(input);
      for (unsigned input : readbackInputs.set_bits())
        emitInput(work, "      ", input);
      for (unsigned index : heldLow->outputLeaves.set_bits())
        if (failed(emitLeaf(work, "      ", index)))
          return failure();
      work << "      return;\n    }\n";
    }
    if (!definition.explicitDomains)
      work << "    const auto pyc_reset = gfsim::interpretReset(" << reset
           << ", gfsim::ResetSemantics::" << (resetIfOne ? "IfOne" : "Strict") << ");\n";
  }

  const auto &wide = wholeOutputs[program.rootIndex];
  llvm::SmallDenseSet<unsigned> declaredInputs;
  const auto *whole = wholeInput(definition);
  for (auto [index, output] : llvm::enumerate(definition.outputs))
    if (!preparesOutput(program.rootIndex, index) && !wide.contains(output.port.port))
      declaredInputs.insert(output.inputs.begin(), output.inputs.end());
  if (!whole)
    declaredInputs.insert(definition.preparationInputs.begin(), definition.preparationInputs.end());

  for (auto [index, wire] : llvm::enumerate(definition.wires)) {
    if (!isa<BlockArgument>(wire.endpoint.value) ||
        !declaredInputs.contains(index))
      continue;
    emitInput(work, "    ", index);
  }
  if (isClocked(definition)) {
    work << "    pyc_body.prepare(";
    bool comma = !definition.explicitDomains;
    if (comma)
      work << clock << ", pyc_reset";
    auto inputArgument = [&](StringRef value) {
      if (comma)
        work << ", ";
      work << value;
      comma = true;
    };
    if (whole)
      inputArgument(inputs[whole->argument.getArgNumber()]);
    else
      for (unsigned input : definition.preparationInputs)
        inputArgument(wireName(input));
    for (const auto &input : definition.inputAvailability)
      inputArgument(levelName.str() + "(true)");
    if (hasIncomingWrites(definition))
      inputArgument("{}");
    if (observes)
      work << ", pyc_sink_, pyc_observation_base_";
    work << ");\n";
  }
  if (system)
    work << "    pyc_system_clock.prepare(" << clock << ", " << reset
           << ", gfsim::ResetSemantics::" << (resetIfOne ? "IfOne" : "Strict") << ");\n";

  // A public record is one demand. Evaluate its pure leaves together so
  // nested calls can share work. Prepared fields still read their snapshots.
  auto emitPacked = [&](unsigned first) -> FailureOr<bool> {
    const unsigned port = definition.outputs[first].port.port;
    auto record = dyn_cast<ac::StructType>(type.getResult(port));
    if (!record || hasFifoReplay(definition) || observedReplay || !isClocked(definition))
      return false;
    auto leaves = analysis.getLeaves(record, {}, root);
    if (failed(leaves))
      return failure();
    // Bound the generated concatenate fold to Clang's default nesting limit.
    const auto end = first + leaves->size();
    if (leaves->size() > 256 || end > definition.outputs.size())
      return false;
    SmallVector<unsigned> pending;
    for (unsigned i = first; i < end; ++i) {
      const auto &leaf = (*leaves)[i - first];
      const auto &output = definition.outputs[i];
      if (output.port.port != port || output.port.path != leaf.path ||
          !isa<ac::BitsType>(leaf.type) || leaf.width > 64)
        return false;
      if (preparesOutput(program.rootIndex, i))
        continue;
      if (!pureWires[program.rootIndex].test(output.wire) ||
          snapshotFields[program.rootIndex].contains(i))
        return false;
      pending.push_back(i);
    }
    if (pending.size() < 2)
      return false;
    auto ordinal = internOutputGroup(program.rootIndex, pending, /*reuseKnownness=*/false);
    if (failed(ordinal))
      return failure();
    if (!*ordinal)
      return false;
    const auto &fields = outputGroups[program.rootIndex][**ordinal];
    const auto name = "pyc_fields_" + std::to_string(port);
    work << "    const auto " << name << " = pyc_body." << outputGroupName(**ordinal) << "(";
    llvm::interleaveComma(fields.inputs, work, [&](unsigned input) { work << wireName(input); });
    work << ");\n";
    SmallVector<std::string> values;
    for (unsigned i = first; i < end; ++i)
      values.push_back(preparesOutput(program.rootIndex, i) ? leafValue(i)
                                                           : name + "." + resultName(i));
    work << "    " << outputs[port] << " = decltype(" << outputs[port]
         << ")::fromPacked(pyc_behavior::concatenate(" << join(values, ", ") << "));\n";
    return true;
  };
  llvm::SmallDenseSet<unsigned> assigned;
  const bool reuseAll = reuseOutputs && pairedOutputs.all();
  if (reuseAll)
    work << "    if (pyc_reuse_low_outputs) return;\n";
  for (auto [index, output] : llvm::enumerate(definition.outputs)) {
    const auto wholePort = wide.find(output.port.port);
    if (wholePort != wide.end()) {
      if (assigned.insert(output.port.port).second) {
        // Whole-value getters are noexcept. Rule admission, checks, and other
        // potentially failing evaluation are completed on the original path.
        if (observedReplay && wholePort->second.state)
          work << "    if (!pyc_replay_demand || pyc_replay_demand->test("
               << output.port.port << "))\n  ";
        work << "    " << outputs[output.port.port] << " = pyc_body."
               << wholeOutputName(output.port.port) << "();\n";
      }
      continue;
    }
    if (assigned.contains(output.port.port))
      continue;
    if (!index || definition.outputs[index - 1].port.port != output.port.port) {
      auto packed = emitPacked(index);
      if (failed(packed))
        return failure();
      if (*packed) {
        assigned.insert(output.port.port);
        continue;
      }
    }
    if (!reuseAll && pairedOutputs.test(index))
      work << "    if (!pyc_reuse_low_outputs)\n  ";
    if (failed(emitLeaf(work, "    ", index)))
      return failure();
  }
  for (const auto &[port, wire] : companions) {
    work << "    " << wire << " = ";
    if (!isClocked(definition)) {
      auto output = llvm::find_if(definition.outputs, [&](const auto &value) { return value.port.port == port; });
      unsigned result = output - definition.outputs.begin();
      SmallVector<std::string> arguments;
      for (unsigned input : output->inputs)
        arguments.push_back(wireName(input));
      for (unsigned input : pureAvailabilityInputs(definition, result))
        arguments.push_back(levelName.str() + "(true)");
      work << "pyc_body." << pureAvailabilityName(result) << '(' << join(arguments, ", ") << ");\n";
      continue;
    }
    if (!definition.fourStateAvailability)
      work << levelName << '(';
    work << "pyc_body." << availabilityName(port);
    if (!definition.fourStateAvailability)
      work << ')';
    work << ";\n";
  }
  if (isClocked(definition))
    work << "  } catch (...) {\n    DiscardNext();\n    throw;\n  }\n";
  work << "}\n";
  if (isClocked(definition)) {
    for (auto [hook, action] : {std::pair{"Reset", "reset"},
                              {"DiscardNext", "discard"}, {"Xfer", "commit"}}) {
      const bool inlineXfer = inlineWork && StringRef(hook) == "Xfer";
      auto &target = inlineXfer ? header : source;
      if (inlineXfer)
        target << "inline ";
      const bool xfer = StringRef(hook) == "Xfer";
      target << "void " << scopedName << "::" << hook << "() noexcept {\n";
      if (hasFifoReplay(definition) && !xfer)
        target << "  pyc_clear_window();\n";
      if (heldLow && xfer) {
        target << "  if (pyc_low.phase != pyc_behavior::HeldLow::Phase::Reuse)\n"
                  "    pyc_body.commit();\n"
                  "  pyc_low.finish();\n";
      } else {
        if (heldLow)
          target << "  pyc_low.clear();\n";
        target << "  pyc_body." << action << "();\n";
      }
      if (system)
        target << "  pyc_system_clock." << action << "();\n";
      target << "}\n";
    }
  }

  if (definition.hasChecks()) {
    source << "bool " << scopedName
           << "::pyc_validate_checks(gfsim::SimFailureInfo &failure) const noexcept {\n"
              "  failure = {};\n"
              "  return pyc_body.validate_sampling(failure) && pyc_body.validate_checks(failure)";
    if (hasAssertions(definition))
      source << " && pyc_body.validate_assertions(failure)";
    source << ";\n}\n";
  }

  parts.systemHeader = "#pragma once\n#include \"" + parts.rootHeaderPath +
                       "\"\nusing pyc_root = " + *name + ";\n";
  std::string configure = "observations_.Configure({}, 0)";
  if (system) {
    parts.systemHeader += "#include <gfsim/SystemRunner.h>\n";
    auto observations = emitObservationMetadata(definition);
    if (failed(observations))
      return failure();
    configure = std::move(*observations);
    addCppSystemDriver(parts, clock, reset, program.samples, resetIfOne);
  }
  if (observedReplay)
    parts.dutDeclarations = "  class ObservedReplay;\n";
  appendCppDutHeader(parts, inputs, outputs, configure,
                     /*hasChecks=*/definition.hasChecks(), observes,
                     hasFifoReplay(definition) ? StringRef(clock) : StringRef{},
                     hasFifoReplay(definition) ? StringRef(reset) : StringRef{},
                     heldLow.has_value());
  if (observedReplay) {
    llvm::raw_string_ostream replay(parts.systemHeader);
    emitObservedReplay(replay, outputs, outputWidths, companions);
  }
  llvm::raw_string_ostream map(parts.portMap);
  map << llvm::json::Value(llvm::json::Object{
      {"schema_version", 1}, {"target", "cpp"}, {"inputs", std::move(inputRows)},
      {"outputs", std::move(outputRows)}, {"controls", std::move(controls)},
      {"domains", std::move(domains)}});
  return success();
}
