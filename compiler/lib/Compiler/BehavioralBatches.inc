// SPDX-License-Identifier: BSD-3-Clause

constexpr StringLiteral preparationBatchSupport = R"cpp(
namespace pyc_behavior {
template <class Task>
gfsim::WorkItem workItem(Task &task) noexcept {
  return {&task, [](void *context) { (*static_cast<Task *>(context))(); }};
}
} // namespace pyc_behavior
)cpp";

bool hasAvailabilityBeforePreparation(const gfir::StructuredDefinition &definition) {
  return llvm::any_of(definition.outputs, [&](const gfir::StructuredOutput &output) {
    if (output.requiresPreparation)
      return false;
    if (output.fieldOutput)
      return !definition.fieldOutputs[*output.fieldOutput].sources.empty();
    return llvm::any_of(definition.outputAvailability, [&](const auto &available) {
      return available.port == output.port.port;
    });
  });
}

void BehavioralEmitter::planPrivatePreparation() {
  const auto count = program.definitions.size();
  privatePreparation.resize(count);
  configuresBatches.resize(count);
  preparationWork.resize(count);
  queriesEdgeWork.resize(count);
  queriesMemoWork.resize(count);
  preparationBatches.resize(count);
  adaptiveBatches.resize(count);
  totalGetterWires.reserve(count);
  // Instance layout owns all state, outputs, FIFOs, and memo storage unless a
  // Method routes into another instance or a Rule writes the System sink.
  for (auto [index, definition] : llvm::enumerate(program.definitions)) {
    // A clocked module's ordinary getter may itself compute wires from
    // arguments and committed storage. Certify its whole expression so
    // ready/valid wiring does not divide otherwise independent preparations.
    auto &total = totalGetterWires.emplace_back(definition.wires.size());
    if (isClocked(definition)) {
      llvm::BitVector selects(definition.wires.size());
      for (const auto &select : definition.availabilitySelects)
        selects.set(select.wire);
      for (unsigned wire : definition.order) {
        if (wire >= definition.wires.size() || selects.test(wire))
          continue;
        if (!isa<BlockArgument>(definition.wires[wire].endpoint.value) &&
            !isMovablePreparationWire(definition, wire))
          continue;
        if (llvm::all_of(definition.dependencies(wire), [&](unsigned input) {
              return input < total.size() && total.test(input);
            }))
          total.set(wire);
      }
    }
    // DiscardNext invalidates candidates, but preparation can also replace
    // cached availability. If a getter needs no preparation, its consumer
    // could observe that change on retry before this instance prepares again.
    if (definition.explicitDomains || !definition.childStates.empty() ||
        !definition.incomingStates.empty() || hasObservations(definition) ||
        hasAvailabilityBeforePreparation(definition) ||
        (definition.clocked && !definition.clocked->childMethodCalls.empty()))
      continue;
    privatePreparation[index] = llvm::all_of(
        definition.clockedCalls, [&](const gfir::StructuredClockedCall &call) {
          return !call.domainInputs && privatePreparation.test(call.definition);
        });
  }
}

bool isTotalBitOperation(Operation *op) {
  return isa_and_nonnull<ac::BitsConstantOp, ac::BitsConstant4Op, ac::BitsUnaryOp,
                         ac::BitsBinaryOp, ac::BitsCompareOp, ac::BitsSelectOp,
                         ac::BitsConcatOp, ac::BitsExtractOp, ac::BitsResizeOp>(op);
}

unsigned BehavioralEmitter::estimateMemoPreview(
    const gfir::StructuredDefinition &definition, ArrayRef<unsigned> outputs) const {
  using Demand = std::pair<unsigned, SmallVector<unsigned>>;
  std::map<Demand, unsigned> costs;
  auto estimate = [&](auto &self, unsigned module, ArrayRef<unsigned> roots) -> unsigned {
    Demand demand{module, {roots.begin(), roots.end()}};
    llvm::sort(demand.second);
    demand.second.erase(std::unique(demand.second.begin(), demand.second.end()),
                        demand.second.end());
    if (auto cached = costs.find(demand); cached != costs.end())
      return cached->second;
    const auto &current = program.definitions[module];
    const auto needed = wireClosure(current, demand.second, [&](unsigned index, unsigned input) {
      if (index >= current.wires.size())
        return false;
      auto forwarded = forwardedBits(current, index);
      return forwarded && *forwarded != input;
    });
    llvm::MapVector<Operation *, SmallVector<unsigned>> callees;
    llvm::SmallDenseSet<Operation *> counted;
    uint64_t words = 0;
    for (unsigned index : needed.set_bits()) {
      if (index >= current.wires.size())
        continue;
      const auto &wire = current.wires[index];
      if (const auto &call = wire.call) {
        if (!isClocked(program.definitions[call->definition]))
          callees[call->receiver].push_back(index);
        continue;
      }
      Operation *op = wire.endpoint.value.getDefiningOp();
      if (!isa_and_nonnull<ac::BitsBinaryOp, ac::BitsUnaryOp, ac::BitsCompareOp>(op) ||
          bitRegionMemos.contains(op) || !counted.insert(op).second)
        continue;
      // Wide arithmetic can return early when either operand has X/Z.
      if (auto binary = dyn_cast<ac::BitsBinaryOp>(op); binary &&
          binary.getOpcode() != "and" && binary.getOpcode() != "or" &&
          binary.getOpcode() != "xor")
        ++words;
      else
        words += wire.width / 64 + (wire.width % 64 != 0);
    }
    // Count the union of projections once per instance, and reuse the cost
    // for other instances with the same output demand.
    for (const auto &entry : callees) {
      const unsigned callee = current.wires[entry.second.front()].call->definition;
      const auto &child = program.definitions[callee];
      SmallVector<unsigned> childRoots;
      for (unsigned index : entry.second)
        childRoots.push_back(child.outputs[current.wires[index].call->output].wire);
      words += self(self, callee, childRoots);
    }
    const auto bounded = std::min<uint64_t>(words, std::numeric_limits<unsigned>::max());
    costs.emplace(std::move(demand), bounded);
    return bounded;
  };
  return estimate(estimate, &definition - program.definitions.data(), outputs);
}

PreparationWork BehavioralEmitter::estimatePreparationWork(
    unsigned module, const llvm::BitVector &needed) {
  const auto &definition = program.definitions[module];
  uint64_t always = 0, edge = 0, edgeDomains = 0;
  bool localEdge = false;
  for (const auto &call : definition.clockedCalls) {
    const auto &child = preparationWork[call.definition];
    always += child.always;
    edge += child.edge;
    edgeDomains += child.edgeDomains;
  }
  auto bounded = [](uint64_t words) {
    return unsigned(std::min<uint64_t>(words, std::numeric_limits<unsigned>::max()));
  };
  if (!definition.clocked)
    return {bounded(always), bounded(edge), bounded(edgeDomains), localEdge};

  const auto &clocked = *definition.clocked;
  for (const auto &rule : clocked.rules) {
    if (rule.sampled || !rule.requirements.empty() || !rule.guardCaptures.empty() ||
        !rule.assertions.empty() || !rule.observations.empty() || rule.readsByteMemory)
      continue;
    auto operation = rule.operation;
    auto &body = operation.getBody().front();
    auto yield = cast<gfir::YieldOp>(body.getTerminator());

    llvm::SmallDenseSet<Value> varying;
    for (auto [argument, capture] : llvm::zip(body.getArguments(), operation.getCaptures()))
      if (!isa_and_nonnull<ac::BitsConstantOp, ac::BitsConstant4Op>(capture.getDefiningOp()))
        varying.insert(argument);
    llvm::SmallDenseSet<unsigned> written;
    SmallVector<Value> writeValues;
    SmallVector<Operation *> operations;
    bool reachedSnapshot = false, complete = true;
    for (auto &op : body.without_terminator()) {
      reachedSnapshot |= &op == rule.afterSnapshot;
      if (clocked.dataCaptureUses.contains(&op)) {
        complete = false;
        break;
      }
      if (auto write = dyn_cast<gfir::WriteOp>(op)) {
        auto state = clocked.stateAccesses.find(&op);
        if (state == clocked.stateAccesses.end() || write.getIndex() ||
            clocked.writePaths.contains(&op) || !written.insert(state->second).second) {
          complete = false;
          break;
        }
        writeValues.push_back(write.getValue());
        continue;
      }
      if (isa<gfir::ReadOp>(op)) {
        auto state = clocked.stateAccesses.find(&op);
        if (state == clocked.stateAccesses.end() || written.contains(state->second)) {
          complete = false;
          break;
        }
        varying.insert(op.getResult(0));
      } else if (isTotalBitOperation(&op) || isa<ac::StructCreateOp, ac::StructGetOp>(op)) {
        if (llvm::any_of(op.getOperands(), [&](Value value) { return varying.contains(value); }))
          varying.insert(op.getResult(0));
      } else {
        complete = false;
        break;
      }
      operations.push_back(&op);
    }
    // A valid result preview is still useful when the suffix cannot be sized.
    if (!complete && !reachedSnapshot)
      continue;

    llvm::SmallDenseSet<Value> live;
    for (auto result : rule.resultUses) {
      auto wires = definition.valueWires.find(result.getValue());
      if (wires != definition.valueWires.end() &&
          llvm::any_of(wires->second, [&](unsigned wire) { return needed.test(wire); }))
        live.insert(yield.getValues()[result.getOrdinalAttr().getInt()]);
    }
    auto liveWork = [&](llvm::SmallDenseSet<Value> demand) -> uint64_t {
      if (demand.empty())
        return 0;
      uint64_t words = 0;
      for (auto *op : llvm::reverse(operations)) {
        Value value = op->getResult(0);
        if (!varying.contains(value) || !demand.contains(value))
          continue;
        if (auto select = dyn_cast<ac::BitsSelectOp>(op)) {
          if (select.getTrueValue() == select.getFalseValue()) {
            demand.insert(select.getTrueValue());
          } else {
            // Lowering can share the choice across several selects and
            // elide an arm. Count only the selector's own computation.
            demand.insert(select.getCondition());
          }
          continue;
        }
        // A record projection can drop much of its input computation.
        if (isa<ac::StructCreateOp, ac::StructGetOp>(op))
          continue;
        demand.insert(op->operand_begin(), op->operand_end());
        // A cached pure region can return without doing its arithmetic.
        // Producers outside it still run, including key dependencies.
        if (bitRegionMemos.contains(op))
          continue;
        if (auto binary = dyn_cast<ac::BitsBinaryOp>(op)) {
          auto opcode = binary.getOpcode();
          if (opcode == "add" || opcode == "sub" || opcode == "mul") {
            // One unit also covers the cheaper early unknown-value check
            // of a four-state arithmetic operation.
            ++words;
            continue;
          }
          if (opcode != "and" && opcode != "or" && opcode != "xor")
            continue;
        } else if (!isa<ac::BitsUnaryOp>(op)) {
          continue;
        }
        auto width = analysis.getPackedWidth(value.getType(), {}, op);
        if (succeeded(width))
          words += *width / 64 + (*width % 64 != 0);
      }
      return words;
    };
    const uint64_t resultWork = liveWork(live);
    always += resultWork;
    if (!complete || writeValues.empty())
      continue;
    live.insert(writeValues.begin(), writeValues.end());
    const uint64_t writeWork = liveWork(std::move(live)) - resultWork;
    if (rule.resultUses.empty() || rule.afterSnapshot) {
      localEdge |= writeWork != 0;
      edge += writeWork;
    } else {
      always += writeWork;
    }
  }
  return {bounded(always), bounded(edge), bounded(edgeDomains + localEdge), localEdge};
}

LogicalResult BehavioralEmitter::declareEdgeWork(raw_ostream &out, unsigned module) {
  const auto &definition = program.definitions[module];
  out << "  bool pyc_has_edge_work(const pyc_behavior::Level &pyc_clock, "
         "const pyc_behavior::Level &pyc_reset) const noexcept {\n";
  SmallVector<std::string> samples;
  if (preparationWork[module].localEdge) {
    out << "    const auto pyc_sample = pyc_domain.evaluate(pyc_clock, pyc_reset);\n";
    samples.push_back(activeSample.str());
  }
  for (const auto &call : definition.clockedCalls) {
    if (!preparationWork[call.definition].edge)
      continue;
    auto member = instanceName(call.receiver);
    if (failed(member))
      return failure();
    samples.push_back(*member + ".pyc_has_edge_work(pyc_clock, pyc_reset)");
  }
  assert(!samples.empty() && "an edge estimate has an owning domain");
  out << "    return " << join(samples, " && ") << ";\n  }\n";
  return success();
}

bool BehavioralEmitter::isMovablePreparationWire(
    const gfir::StructuredDefinition &definition, unsigned index) const {
  const auto &wire = definition.wires[index];
  if (isa<ac::TableType>(wire.type) || wire.memory)
    return false;
  if (wire.fifoQuery) {
    auto [fifo, query] = *wire.fifoQuery;
    return definition.clocked &&
           (query != gfir::StructuredFifoQuery::Ready ||
            !definition.clocked->fifos[fifo].downstreamPop);
  }
  if (wire.call) {
    const auto &call = *wire.call;
    const auto &child = program.definitions[call.definition];
    const auto &output = child.outputs[call.output];
    // A prepared getter copies its cached field and has a dependency on its
    // preparation. An ordinary getter can move if its entire closure is total.
    return isClocked(child) &&
           (output.requiresPreparation || totalGetterWires[call.definition].test(output.wire));
  }
  auto *op = wire.endpoint.value.getDefiningOp();
  return wire.state || wire.ruleResult || isTotalBitOperation(op) ||
         isa_and_nonnull<ac::StructCreateOp, ac::StructGetOp>(op);
}

PreparationSchedule BehavioralEmitter::planPreparationBatches(
    unsigned module, const llvm::BitVector &needed) {
  const auto &definition = program.definitions[module];
  const unsigned firstCall = definition.firstClockedCallNode();
  PreparationSchedule schedule;
  llvm::BitVector afterCall(definition.order.size());
  llvm::BitVector selectSources(definition.wires.size());
  for (const auto &select : definition.availabilitySelects)
    selectSources.set(select.wire);
  SmallVector<unsigned> window;
  SmallVector<unsigned> hoisted, sunk;
  PreparationBatch batch;
  auto flush = [&] {
    if (batch.calls.size() < 2) {
      schedule.order.append(window);
    } else {
      schedule.order.append(hoisted);
      schedule.order.append(batch.calls);
      schedule.order.append(sunk);
      schedule.batches.push_back(std::move(batch));
    }
    for (unsigned node : window)
      afterCall.reset(node);
    window.clear();
    hoisted.clear();
    sunk.clear();
    batch = {};
  };
  auto waitsForCall = [&](ArrayRef<unsigned> dependencies) {
    return llvm::any_of(dependencies, [&](unsigned wire) { return afterCall.test(wire); });
  };

  for (unsigned node : definition.order) {
    if (!needed.test(node))
      continue;
    if (node < definition.wires.size() &&
        isa<BlockArgument>(definition.wires[node].endpoint.value))
      continue;
    if (node < definition.wires.size() && !window.empty() &&
        !selectSources.test(node) && isMovablePreparationWire(definition, node)) {
      window.push_back(node);
      if (waitsForCall(definition.dependencies(node))) {
        afterCall.set(node);
        sunk.push_back(node);
      } else {
        hoisted.push_back(node);
      }
      continue;
    }
    if (node >= firstCall) {
      const auto &call = definition.clockedCalls[node - firstCall];
      const auto &child = program.definitions[call.definition];
      const auto &work = preparationWork[call.definition];
      bool independent = !call.domainInputs && privatePreparation.test(call.definition) &&
                         (work.always || work.edge || work.memoMiss) && !wholeInput(child);
      // Each task captures its receiver, two scalar Levels, and a borrowed
      // work descriptor. Charge a read and write for each of those words.
      unsigned coordinatorWords = 2 * (1 + 2 * 3 + 2);
      for (unsigned input : child.preparationInputs) {
        const auto &wire = child.wires[input];
        independent &= !isa<ac::TableType>(wire.type);
        coordinatorWords += wire.width <= 64 ? 2 * 3 : 2;
      }
      SmallVector<unsigned> dependencies(call.dependencies);
      auto operation = call.operation;
      for (const auto &input : child.inputAvailability) {
        coordinatorWords += 2 * 3;
        if (definition.wireAvailability.empty())
          continue;
        Value actual = operation.getInputs()[input.port];
        const auto &leaves = definition.valueWires.find(actual)->second;
        auto leaf = llvm::find_if(leaves, [&](unsigned wire) {
          return definition.wires[wire].endpoint.path == input.path;
        });
        assert(leaf != leaves.end() && "structured analysis resolves availability inputs");
        for (const auto &source : definition.wireAvailability[*leaf]) {
          using Kind = gfir::StructuredAvailabilitySource::Kind;
          switch (source.kind) {
          case Kind::Input:
          case Kind::FieldInput:
            break;
          case Kind::Rule:
            dependencies.push_back(definition.wires.size() + source.index);
            break;
          case Kind::ChildOutput:
          case Kind::ChildField:
            dependencies.push_back(firstCall + source.index);
            break;
          case Kind::PureOutput:
            dependencies.push_back(source.index);
            break;
          case Kind::Select:
            dependencies.push_back(definition.availabilitySelects[source.index].wire);
            break;
          }
        }
      }
      if (independent) {
        if (waitsForCall(dependencies))
          flush();
        window.push_back(node);
        batch.calls.push_back(node);
        batch.coordinatorWords += coordinatorWords;
        batch.edgeDomains += work.edgeDomains;
        batch.memoOwners += work.memoMiss != 0;
        afterCall.set(node);
        continue;
      }
    }
    // An operation that may throw or observe a proposal stays in serial
    // order. A non-isolated prepare is also a barrier on its whole subtree.
    flush();
    schedule.order.push_back(node);
  }
  flush();
  return schedule;
}

LogicalResult BehavioralEmitter::emitPreparationBatch(
    raw_ostream &out, const gfir::StructuredDefinition &definition,
    const PreparationBatch &batch, unsigned ordinal, StringRef captures, StringRef indexed) {
  const auto id = std::to_string(ordinal);
  SmallVector<std::string> flags{"pyc_dispatch_" + id};
  SmallVector<std::string> conditions{flags.front()};
  if (batch.edgeDomains) {
    flags.push_back("pyc_dispatch_edge_" + id);
    SmallVector<std::string> samples;
    for (unsigned node : batch.calls) {
      const auto &call = definition.clockedCalls[node - definition.firstClockedCallNode()];
      if (!preparationWork[call.definition].edge)
        continue;
      auto member = instanceName(call.receiver);
      if (failed(member))
        return failure();
      queriesEdgeWork.set(call.definition);
      samples.push_back(*member + ".pyc_has_edge_work(pyc_clock, pyc_reset)");
    }
    conditions.push_back("(" + flags.back() + " && " + join(samples, " && ") + ")");
  }
  if (batch.memoOwners) {
    flags.push_back("pyc_dispatch_memo_" + id);
    SmallVector<std::string> misses;
    for (unsigned node : batch.calls) {
      const auto &call = definition.clockedCalls[node - definition.firstClockedCallNode()];
      if (!preparationWork[call.definition].memoMiss)
        continue;
      auto member = instanceName(call.receiver);
      if (failed(member))
        return failure();
      queriesMemoWork.set(call.definition);
      misses.push_back(*member + ".pyc_has_memo_work()");
    }
    conditions.push_back("(" + flags.back() + " && " + join(misses, " && ") + ")");
  }
  if (indexed.empty())
    out << captures << "    if (";
  else
    out << "    const bool pyc_run_batch_" << id << " = ";
  if (flags.size() == 1)
    out << flags.front();
  else
    out << '(' << join(flags, " || ") << ')';
  out << " && !pyc_executor->isWorkerThread()";
  if (flags.size() != 1)
    out << " && (" << join(conditions, " || ") << ')';
  // Keep a single copy of the scalar input cone for both the worker path
  // and the fallback profile. Evaluate the dispatch predicate only once.
  if (!indexed.empty())
    out << ";\n#if defined(PYC_GFSIM_TWO_STATE) && defined(PYC_GFSIM_SINGLE_EDGE)\n"
        << "    if (!pyc_run_batch_" << id << ") {\n" << indexed << "    } else\n"
        << "#endif\n    {\n" << captures << "    if (pyc_run_batch_" << id;
  out << ") {\n";
  for (unsigned node : batch.calls) {
    unsigned index = node - definition.firstClockedCallNode();
    const auto &call = definition.clockedCalls[index];
    const auto &child = program.definitions[call.definition];
    auto member = instanceName(call.receiver);
    auto args = clockedArguments(definition, index, {});
    if (failed(member) || failed(args))
      return failure();
    auto task = "pyc_task_" + std::to_string(index);
    out << "      auto " << task << " = [this";
    SmallVector<std::string> frozen;
    for (auto [position, expression] : llvm::enumerate(*args)) {
      bool borrow = position >= 2 && position - 2 < child.preparationInputs.size() &&
                    child.wires[child.preparationInputs[position - 2]].width > 64;
      auto name = "pyc_arg_" + std::to_string(position);
      out << ", " << (borrow ? "&" : "") << name << " = " << expression;
      frozen.push_back(std::move(name));
    }
    out << "] { " << *member << ".prepare(" << join(frozen, ", ") << "); };\n";
  }
  out << "      const gfsim::WorkItem pyc_tasks[] = {";
  llvm::interleaveComma(batch.calls, out, [&](unsigned node) {
    out << "pyc_behavior::workItem(pyc_task_" << node - definition.firstClockedCallNode() << ')';
  });
  out << "};\n      pyc_executor->run(pyc_tasks);\n    } else {\n";
  for (unsigned node : batch.calls)
    if (failed(emitClockedCall(out, definition, node - definition.firstClockedCallNode(), {})))
      return failure();
  out << "    }\n";
  if (!indexed.empty())
    out << "    }\n";
  return success();
}

LogicalResult BehavioralEmitter::emitBatchConfiguration(raw_ostream &out, unsigned module) {
  const auto &definition = program.definitions[module];
  const auto &batches = preparationBatches[module];
  if (batches.empty() && llvm::none_of(definition.clockedCalls, [&](const auto &call) {
        return configuresBatches.test(call.definition);
      }))
    return success();

  configuresBatches.set(module);
  out << "void " << moduleName(module)
      << "::configure_batches(gfsim::WorkExecutor *executor) {\n";
  if (!batches.empty())
    out << "  pyc_executor = executor;\n";
  for (auto [ordinal, batch] : llvm::enumerate(batches)) {
    auto emitEstimate = [&](StringRef suffix, unsigned PreparationWork::*extra,
                            uint64_t queryWords) {
      out << "  static constexpr std::size_t work_" << suffix << ordinal << "[] = {";
      llvm::interleaveComma(batch.calls, out, [&](unsigned node) {
        const auto &call = definition.clockedCalls[node - definition.firstClockedCallNode()];
        const auto &work = preparationWork[call.definition];
        out << uint64_t(work.always) + (extra ? work.*extra : 0);
      });
      out << "};\n  pyc_dispatch_" << suffix << ordinal << " = executor && ";
      if (extra)
        out << "!pyc_dispatch_" << ordinal << " && ";
      out << "executor->shouldDispatch(work_" << suffix << ordinal << ", "
          << batch.coordinatorWords + queryWords << ");\n";
    };
    emitEstimate("", nullptr, 0);
    // An edge test reads clock, reset and committed domain history.
    if (batch.edgeDomains)
      emitEstimate("edge_", &PreparationWork::edge, 3 * batch.edgeDomains);
    if (batch.memoOwners)
      emitEstimate("memo_", &PreparationWork::memoMiss, batch.memoOwners);
  }
  for (const auto &call : definition.clockedCalls) {
    if (!configuresBatches.test(call.definition))
      continue;
    auto member = instanceName(call.receiver);
    if (failed(member))
      return failure();
    out << "  " << *member << ".configure_batches(executor);\n";
  }
  out << "}\n";
  return success();
}
