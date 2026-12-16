// SPDX-License-Identifier: BSD-3-Clause

LogicalResult BehavioralEmitter::emitClockedCall(
    raw_ostream &out, const gfir::StructuredDefinition &definition,
    unsigned index, StringRef instancePrefix, StringRef indent,
    bool breakAfter) {
  auto member = instanceName(definition.clockedCalls[index].receiver);
  auto args = clockedArguments(definition, index, instancePrefix);
  if (failed(member) || failed(args))
    return failure();
  out << indent << instancePrefix << *member << ".prepare(" << join(*args, ", ")
      << ");";
  if (breakAfter)
    out << " break;";
  out << "\n";
  return success();
}

FailureOr<SmallVector<std::string>> BehavioralEmitter::clockedArguments(
    const gfir::StructuredDefinition &definition, unsigned index, StringRef instancePrefix) {
  const auto &call = definition.clockedCalls[index];
  const auto &child = program.definitions[call.definition];
  auto operation = call.operation;
  SmallVector<std::string> args;
  if (call.domainInputs) {
    auto entry = program.root;
    auto policy = entry.getExecutionPolicyAttr();
    bool ifOne = policy && policy.getAs<StringAttr>("reset").getValue() == "if_one";
    args.push_back("pyc_behavior::Level::fromPacked(" +
                   wireName(call.domainInputs->first) + ")");
    args.push_back("gfsim::interpretReset(pyc_behavior::Level::fromPacked(" +
                   wireName(call.domainInputs->second) + "), gfsim::ResetSemantics::" +
                   (ifOne ? "IfOne" : "Strict") + ")");
  } else {
    args.append({"pyc_clock", "pyc_reset"});
  }
  if (const auto *whole = wholeInput(child)) {
    auto actual = operation.getInputs()[whole->argument.getArgNumber()];
    auto input = graphWire(actual, definition, operation);
    if (failed(input))
      return failure();
    args.push_back(std::move(*input));
  } else {
    for (unsigned input : child.preparationInputs) {
      const auto &endpoint = child.wires[input].endpoint;
      unsigned argument = cast<BlockArgument>(endpoint.value).getArgNumber();
      auto actual = operation.getInputs()[argument];
      const auto &leaves = definition.valueWires.find(actual)->second;
      auto leaf = llvm::find_if(leaves, [&](unsigned wire) {
        return definition.wires[wire].endpoint.path == endpoint.path;
      });
      if (leaf == leaves.end())
        return operation.emitOpError("clocked child preparation input is unresolved");
      args.push_back(wireName(*leaf));
    }
  }
  for (const auto &input : child.inputAvailability) {
    auto actual = operation.getInputs()[input.port];
    const auto &leaves = definition.valueWires.find(actual)->second;
    auto leaf = llvm::find_if(leaves, [&](unsigned wire) {
      return definition.wires[wire].endpoint.path == input.path;
    });
    if (leaf == leaves.end()) return failure();
    const auto &sources = definition.wireAvailability.empty()
        ? gfir::StructuredAvailability{} : definition.wireAvailability[*leaf];
    auto available = availabilityExpression(definition, sources, instancePrefix);
    if (failed(available))
      return failure();
    args.push_back(definition.fourStateAvailability
                       ? std::move(*available)
                       : levelName.str() + "(" + *available + ")");
  }
  if (hasIncomingWrites(child)) {
    SmallVector<std::string> candidates;
    for (const auto &incoming : child.incomingStates) {
      if (!incoming.writable)
        continue;
      auto route = incoming.route;
      route.path.insert(route.path.begin(), call.receiver);
      auto slot = llvm::find_if(definition.childStates, [&](const auto &state) {
        return state.route == route && state.writer;
      });
      if (slot != definition.childStates.end()) {
        auto frame = frameName(*slot->writer);
        candidates.push_back(frame + ".pyc_running ? &" + frame + "." +
                             childCandidateName(slot - definition.childStates.begin()) + " : nullptr");
        continue;
      }
      auto parent = llvm::find_if(definition.incomingStates, [&](const auto &state) {
        return state.route == route && state.writable;
      });
      candidates.push_back(parent == definition.incomingStates.end() ? "nullptr" :
          "pyc_incoming." + incomingCandidateName(parent - definition.incomingStates.begin()));
    }
    args.push_back("{" + join(candidates, ", ") + "}");
  }
  return args;
}

void BehavioralEmitter::planPureWires() {
  // Prove that pulling publication work into the preparation graph never
  // pulls an effect or a fault earlier. Nodes without this proof still use
  // the ordinary getters at their original publication point.
  pureWires.reserve(program.definitions.size());
  for (const auto &module : program.definitions) {
    auto &wires = pureWires.emplace_back(module.wires.size());
    for (unsigned index : module.order) {
      if (index >= module.wires.size() ||
          (!module.wireAvailability.empty() && !module.wireAvailability[index].empty()))
        continue;
      const auto &wire = module.wires[index];
      if (!llvm::all_of(module.dependencies(index), [&](unsigned input) {
            return input < wires.size() && wires.test(input);
          }))
        continue;
      auto *op = wire.endpoint.value.getDefiningOp();
      bool total = isa<BlockArgument>(wire.endpoint.value) || wire.state ||
                   isTotalBitOperation(op) ||
                   isa_and_nonnull<ac::StructCreateOp, ac::StructGetOp, ac::TableGetOp>(op);
      if (wire.fifoQuery) {
        auto [fifo, query] = *wire.fifoQuery;
        total = query != gfir::StructuredFifoQuery::Ready ||
                !module.clocked->fifos[fifo].downstreamPop;
      }
      if (wire.call) {
        const auto &call = *wire.call;
        const auto &child = program.definitions[call.definition];
        const auto &result = child.outputs[call.output];
        // An ordinary getter may read committed state or FIFO views. A
        // prepared result has its own scheduling and publication contract.
        total = call.definition < pureWires.size() - 1 && !result.requiresPreparation &&
                !snapshotFields[call.definition].contains(call.output) &&
                pureWires[call.definition].test(result.wire);
      }
      if (total)
        wires.set(index);
    }
  }
}

// An unsampled Rule may have a prepare entry solely to publish its results.
// If its entire input cone reads only constants and committed storage, a
// successful low sample leaves both the inputs and published results intact.
void BehavioralEmitter::planStablePreparations() {
  auto root = program.root;
  if (program.namedClockDomains || root.getKind() != "module" || observedReplay)
    return;
  llvm::BitVector combinational(program.definitions.size());
  for (auto [index, module] : llvm::enumerate(program.definitions)) {
    if (module.explicitDomains || !privatePreparation.test(index) ||
        module.hasChecks() || !module.inputAvailability.empty())
      continue;
    if (module.clockedCalls.empty()) {
      if (!module.clocked || needsDomain(*module.clocked) ||
          !module.clocked->fifos.empty() || !module.clocked->memories.empty())
        continue;
      auto op = module.module;
      if (!op->walk([](Operation *nested) {
            return isTotalBitOperation(nested) ||
                   isa<gfir::ModuleOp, gfir::RuleOp, gfir::YieldOp, gfir::ResultOp,
                       ac::StructCreateOp, ac::StructGetOp>(nested)
                       ? WalkResult::advance() : WalkResult::interrupt();
          }).wasInterrupted())
        combinational.set(index);
      continue;
    }
    llvm::BitVector stable(module.wires.size());
    llvm::BitVector calls(module.order.size());
    for (unsigned node : module.order) {
      if (!llvm::all_of(module.dependencies(node), [&](unsigned input) {
            return input < stable.size() && stable.test(input);
          }))
        continue;
      if (node < module.wires.size()) {
        if (pureWires[index].test(node) &&
            !isa<BlockArgument>(module.wires[node].endpoint.value))
          stable.set(node);
      } else if (node >= module.firstClockedCallNode()) {
        const auto &call = module.clockedCalls[node - module.firstClockedCallNode()];
        if (combinational.test(call.definition))
          calls.set(node);
      }
    }
    if (calls.any())
      stablePreparations.try_emplace(module.module, std::move(calls));
  }
}

void BehavioralEmitter::planRootSampleOutputs(ArrayRef<unsigned> preparation) {
  const unsigned root = program.rootIndex;
  const auto &definition = program.definitions[root];
  // These paths have their own evaluation and publication schedules. In
  // particular, a native Table preparation can return before the graph.
  if (preparation.empty() || memoizedRules.test(root) ||
      nativeTables.contains(definition.module) || hasFifoReplay(definition))
    return;

  const auto prepared = wireClosure(definition, preparation);
  llvm::BitVector shared(definition.wires.size());
  for (unsigned index : definition.order) {
    if (index >= definition.wires.size() || !pureWires[root].test(index))
      continue;
    const auto &wire = definition.wires[index];
    auto *op = wire.endpoint.value.getDefiningOp();
    const bool work = wire.call || wire.fifoQuery ||
                      isa_and_nonnull<ac::BitsBinaryOp, ac::BitsUnaryOp, ac::BitsCompareOp,
                                      ac::BitsSelectOp, ac::BitsConcatOp, ac::TableGetOp>(op);
    if ((work && prepared.test(index)) ||
        llvm::any_of(wire.dependencies, [&](unsigned input) { return shared.test(input); }))
      shared.set(index);
  }

  const auto &wide = wholeOutputs[root];
  for (auto [index, output] : llvm::enumerate(definition.outputs)) {
    const auto &wire = definition.wires[output.wire];
    if (output.requiresPreparation || wide.contains(output.port.port) ||
        snapshotFields[root].contains(index) || isa<ac::TableType>(wire.type) ||
        !shared.test(output.wire))
      continue;
    // Keep the preparation signature and the ordinary whole-output paths.
    if (llvm::all_of(output.inputs, [&](unsigned input) { return prepared.test(input); }))
      rootSampleOutputs.set(index);
  }
}

LogicalResult BehavioralEmitter::emitTemporalWork(
    raw_ostream &out, unsigned module) {
  const auto &definition = program.definitions[module];
  const auto &wide = wholeOutputs[module];
  SmallVector<unsigned> needed;
  SmallVector<std::string> fifoPayloads;
  if (definition.hasChecks())
    out << "    pyc_checks_valid = false;\n"
        << "    pyc_failed_rule = " << noCheck << ";\n"
        << "    pyc_failed_check = " << noCheck << ";\n"
        << "    pyc_sampling_fault = gfsim::SampledClockFault::None;\n";
  for (auto [index, output] : llvm::enumerate(definition.outputs))
    if (output.requiresPreparation && !wide.contains(output.port.port) &&
        !snapshotFields[module].contains(index))
      needed.push_back(output.wire);
  if (definition.clocked) {
    const auto &plan = *definition.clocked;
    if (needsDomain(plan)) {
      out << "    const auto pyc_sample = pyc_domain.evaluate(pyc_clock, pyc_reset);\n";
      if (definition.hasChecks())
        out << "    pyc_sampling_fault = pyc_sample.fault;\n";
      if (llvm::any_of(plan.rules, [](const gfir::StructuredRule &rule) {
            return rule.sampled || rule.resultUses.empty() || rule.afterSnapshot;
          }))
        out << "    const bool pyc_active = " << activeSample << ";\n";
    }
    if (auto found = nativeTables.find(definition.module); found != nativeTables.end())
      out << found->second.preparation;
    for (unsigned index = 0; index < plan.rules.size(); ++index)
      needed.push_back(definition.wires.size() + index);
    auto needInputs = [&](gfir::CallOp call) {
      if (call)
        for (Value input : call.getInputs())
          needed.append(definition.valueWires.find(input)->second);
    };
    auto unconditional = [&](gfir::CallOp call) {
      if (!call || definition.wireAvailability.empty())
        return true;
      for (Value input : call.getInputs())
        for (unsigned leaf : definition.valueWires.find(input)->second)
          if (!definition.wireAvailability[leaf].empty())
            return false;
      return true;
    };
    // Remove only this payload use from the roots of the wire closure.
    // Other field uses, control pins and the actual preparation stay live.
    fifoPayloads.resize(plan.fifos.size());
    for (auto [index, fifo] : llvm::enumerate(plan.fifos)) {
      needInputs(fifo.rawOutput);
      auto raw = fifo.rawInput;
      if (!raw)
        continue;
      Value payload = raw.getInputs()[1];
      if (!observedReplay && !hasFifoReplay(definition) &&
          payload.getType() == fifo.element && payload.getDefiningOp<gfir::CallOp>() &&
          unconditional(raw) && unconditional(fifo.rawOutput)) {
        auto source = preparedStructSource(definition, payload, /*requireSnapshot=*/true);
        if (failed(source))
          return failure();
        fifoPayloads[index] = std::move(*source);
      }
      if (fifoPayloads[index].empty())
        needInputs(raw);
      else
        needed.append(definition.valueWires.find(raw.getInputs()[0])->second);
    }
    for (const auto &memory : plan.memories)
      needInputs(memory.raw);
  }
  for (unsigned index = 0; index < definition.clockedCalls.size(); ++index)
    needed.push_back(definition.firstClockedCallNode() + index);
  if (module == program.rootIndex) {
    planRootSampleOutputs(needed);
    for (unsigned index : rootSampleOutputs.set_bits())
      needed.push_back(definition.outputs[index].wire);
  }
  // When every demand is an edge-only Rule, even constructing its frame
  // and evaluating captures can wait. Keep clock history in the transaction.
  if (definition.clocked && !definition.hasChecks() && !definition.explicitDomains &&
      definition.clockedCalls.empty() && definition.childStates.empty() &&
      definition.incomingStates.empty() && definition.outputAvailability.empty() &&
      definition.fieldOutputs.empty() && !nativeTables.contains(definition.module) &&
      !memoizedRules.test(module) && !knownRecord(definition)) {
    const auto &plan = *definition.clocked;
    if (!plan.rules.empty() && needed.size() == plan.rules.size() &&
        plan.fifos.empty() && plan.memories.empty() &&
        llvm::all_of(plan.rules, [&](const auto &rule) {
          return hasInactiveRuleGate(plan, rule) && !rule.afterSnapshot &&
                 llvm::all_of(rule.dependencies, [&](unsigned input) {
                   return input < definition.wires.size() && pureWires[module].test(input);
                 });
        }))
      out << "    if (!pyc_sample.rising) {\n"
          << "      pyc_domain.prepare(pyc_sample);\n"
          << "      return;\n"
          << "    }\n";
  }
  // Split Rules may reuse their entire preparation graph on a cache hit.
  // Charge its evaluation only while the owned memo has no key.
  if (memoizedRules.test(module) && definition.clocked->rules.front().afterSnapshot)
    preparationWork[module].memoMiss =
        estimateMemoPreview(definition, definition.clocked->rules.front().dependencies);
  auto emitted = memoizedRules.test(module)
                     ? emitMemoizedRule(out, definition)
                     : emitWires(out, definition, needed, {}, false, nullptr, true, module);
  if (failed(emitted))
    return failure();
  if (definition.clocked && failed(emitPreparation(out, definition, "pyc_clock", fifoPayloads)))
    return failure();
  for (auto [index, output] : llvm::enumerate(definition.outputs))
    if (preparesOutput(module, index) && !wide.contains(output.port.port) &&
        !snapshotFields[module].contains(index))
      out << "    " << preparedName(index) << " = " << wireName(output.wire) << ";\n";
  auto operation = definition.module;
  for (unsigned port = 0, count = operation.getFunctionType().getNumResults();
       port < count; ++port) {
    auto whole = wide.find(port);
    if (whole != wide.end() && whole->second.snapshot)
      out << "    " << wholeSnapshotName(port) << " = " << whole->second.source << ";\n";
  }
  if (knownRecord(definition))
    out << "    }\n";
  auto assignAvailability = [&](StringRef member,
      ArrayRef<gfir::StructuredAvailabilitySource> sources) -> LogicalResult {
    auto available = availabilityExpression(definition, sources);
    if (failed(available))
      return failure();
    out << "    " << member << " = " << *available << ";\n";
    return success();
  };
  for (const auto &output : definition.outputAvailability)
    if (failed(assignAvailability(availabilityName(output.port), output.sources)))
      return failure();
  for (auto [index, field] : llvm::enumerate(definition.fieldOutputs))
    if (!field.sources.empty() &&
        failed(assignAvailability(fieldAvailabilityName(index), field.sources)))
      return failure();
  if (stablePreparations.contains(definition.module))
    out << "    pyc_pending_low = pyc_clock.isFullyKnown() && !pyc_clock.value().toBool();\n";
  if (definition.hasChecks())
    out << "    pyc_checks_valid = true;\n";
  return success();
}

LogicalResult BehavioralEmitter::emitPreparation(
    raw_ostream &out, const gfir::StructuredDefinition &definition,
    StringRef clock, ArrayRef<std::string> fifoPayloads) {
  const auto &plan = *definition.clocked;
  const bool hasState = !plan.variables.empty();
  // All Rules have finished issuing requests. Only prepare borrowed inputs
  // here; no owner is committed until SimSystem has accepted the sample.
  for (auto [index, fifo] : llvm::enumerate(plan.fifos)) {
    auto name = instanceName(fifo.instance);
    auto type = typedWire(fifo.element, fifo.instance);
    auto outReady = recipient(definition, fifo);
    if (failed(name) || failed(type) || failed(outReady))
      return failure();
    std::string enabled = levelName.str() + "(false)";
    std::string data = *type + "{}";
    if (auto raw = fifo.rawInput) {
      auto valid = graphWire(raw.getInputs()[0], definition, raw);
      if (failed(valid))
        return failure();
      enabled = *valid;
      data = fifoPayloads[index];
      if (data.empty()) {
        auto payload = graphWire(raw.getInputs()[1], definition, raw);
        if (failed(payload))
          return failure();
        data = std::move(*payload);
      }
    } else if (!fifo.producers.empty()) {
      enabled = wireName(definition.wires.size() + fifo.producers.front());
      data = frameName(fifo.producers.front()) + "." + payloadName(index);
      if (hasOrderedFifoBranches(plan.rules[fifo.producers.front()])) {
        auto frame = frameName(fifo.producers.front());
        enabled = levelName.str() + "(" + frame + ".pyc_running && " + frame +
                  ".pyc_push_reached[" + std::to_string(index) + "])";
      }
    }
    out << "    " << *name << ".prepare(" << clock << ", pyc_reset, "
        << enabled << ", " << data << ", " << *outReady << ");\n";
  }
  for (const auto &memory : plan.memories)
    if (failed(prepareMemory(out, definition, memory, clock)))
      return failure();
  if (!hasState) {
    if (needsDomain(plan))
      out << "    if (pyc_sample.fault == gfsim::SampledClockFault::None) "
             "pyc_domain.prepare(pyc_sample);\n";
    return success();
  }

  // FIFO preparation precedes state validation, including when a resource
  // and the sampled domain would both reject the same inputs.
  out << "    pyc_domain.prepare(pyc_sample);\n"
      << "    if (pyc_sample.rising) {\n"
      << "      if (pyc_sample.resetActive) {\n"
      << "        pyc_reset_state<true>();\n"
      << "      } else {\n";
  llvm::DenseMap<unsigned, unsigned> writers;
  for (auto [index, rule] : llvm::enumerate(plan.rules))
    for (unsigned state : rule.writes)
      writers.try_emplace(state, index);
  for (unsigned index = 0; index < plan.variables.size(); ++index) {
    auto state = stateName(index);
    if (auto writer = writers.find(index); writer != writers.end()) {
      std::string enabled = wireName(definition.wires.size() + writer->second);
      if (plan.rules[writer->second].sampled)
        enabled = "pyc_behavior::Level::fromPacked(gfsim::bit_and(" + enabled +
                  ".packed(), " + levelName.str() + "(" + frameName(writer->second) + ".pyc_running).packed()))";
      if (plan.conditionalWrites.contains(index))
        enabled = "pyc_behavior::Level::fromPacked(gfsim::bit_and(" + enabled +
                  ".packed(), " + frameName(writer->second) + '.' + intentName(index) + ".packed()))";
      out << "        " << state << ".prepare(" << enabled
          << ", " << frameName(writer->second) << '.' << stateName(index) << ");\n";
    } else {
      auto incoming = llvm::find_if(definition.incomingStates, [&](const auto &state) {
        return state.writable && state.route.path.empty() && state.route.state == index;
      });
      if (incoming != definition.incomingStates.end()) {
        out << "        if (const auto *candidate = pyc_incoming."
            << incomingCandidateName(incoming - definition.incomingStates.begin()) << ")\n"
            << "          " << state << ".prepare(" << levelName << "(true), *candidate);\n"
               "        else\n  ";
      }
      out << "        " << state << ".hold();\n";
    }
  }
  out << "      }\n    }\n";
  return success();
}

LogicalResult BehavioralEmitter::prepareMemory(
    raw_ostream &out, const gfir::StructuredDefinition &definition,
    const gfir::StructuredMemory &memory, StringRef clock) {
  auto name = instanceName(memory.instance);
  if (failed(name))
    return failure();
  if (memory.transactional) {
    const auto &plan = *definition.clocked;
    unsigned memoryIndex = &memory - plan.memories.data();
    auto calls = memoryPortCalls(plan, memoryIndex);
    if (failed(calls))
      return failure();
    auto zero = [&](unsigned width) {
      return "gfsim::wire<gfsim::Bits<" + std::to_string(width) + ">>::known(gfsim::Bits<" + std::to_string(width) + ">{0})";
    };
    auto enabled = [&](gfir::CallOp call, unsigned port) {
      if (!call)
        return std::string("false");
      auto frame = frameName(plan.transactionMemoryCalls.lookup(call).rule);
      return "(" + frame + ".pyc_running && " + frame + "." + memoryPinName(memoryIndex, port, 3) + ")";
    };
    auto pin = [&](gfir::CallOp call, unsigned port, unsigned argument, unsigned width) {
      if (!call)
        return zero(width);
      auto frame = frameName(plan.transactionMemoryCalls.lookup(call).rule);
      return "(" + enabled(call, port) + " ? " + frame + "." +
             memoryPinName(memoryIndex, port, argument) + " : " + zero(width) + ")";
    };
    SmallVector<std::string> reads, addresses;
    for (unsigned port = 0; port < memory.readPorts(); ++port) {
      reads.push_back(levelName.str() + "(" + enabled(calls->requests[port], port) + ")");
      addresses.push_back(pin(calls->requests[port], port, 0, memory.addressWidth));
    }
    auto width = analysis.getPackedWidth(memory.element, {}, memory.instance);
    if (failed(width))
      return failure();
    if (memory.asynchronous()) {
      std::string address = zero(memory.addressWidth);
      if (calls->reader) {
        auto frame = frameName(plan.transactionMemoryCalls.lookup(calls->reader).rule);
        address = "(" + frame + "." + memoryPinName(memoryIndex, 0, 3) + " ? " +
                  frame + "." + memoryPinName(memoryIndex, 0, 0) + " : " + address + ")";
      }
      out << "    " << *name << ".prepare(" << clock << ", pyc_reset, " << address
          << ", " << levelName << '(' << enabled(calls->writer, 2) << "), "
          << pin(calls->writer, 2, 0, memory.addressWidth) << ", "
          << pin(calls->writer, 2, 1, *width) << ", " << pin(calls->writer, 2, 2, memory.maskWidth)
          << ");\n";
      return success();
    }
    out << "    " << *name << ".prepare(" << clock << ", pyc_reset, {" << join(reads, ", ")
        << "}, {" << join(addresses, ", ") << "}, " << levelName << '(' << enabled(calls->writer, 2)
        << "), " << pin(calls->writer, 2, 0, memory.addressWidth) << ", "
        << pin(calls->writer, 2, 1, *width) << ", " << pin(calls->writer, 2, 2, memory.maskWidth)
        << ");\n";
    return success();
  }
  auto raw = memory.raw;
  SmallVector<std::string> inputs;
  for (Value value : raw.getInputs()) {
    auto input = graphWire(value, definition, raw);
    if (failed(input))
      return failure();
    inputs.push_back(std::move(*input));
  }
  out << "    " << *name << ".prepare(" << clock << ", pyc_reset, ";
  if (memory.asynchronous()) {
    out << inputs.front() << ", ";
  } else {
    SmallVector<std::string> enabled, addresses;
    for (unsigned port = 0; port < memory.readPorts(); ++port) {
      enabled.push_back(inputs[2 * port]);
      addresses.push_back(inputs[2 * port + 1]);
    }
    out << '{' << join(enabled, ", ") << "}, {" << join(addresses, ", ") << "}, ";
  }
  out << join(ArrayRef<std::string>(inputs).drop_front(memory.writeOffset()), ", ")
      << ");\n";
  return success();
}

LogicalResult BehavioralEmitter::emitLifecycle(
    raw_ostream &source, const gfir::StructuredDefinition &definition,
    StringRef name, bool memoized, raw_ostream *header) {
  for (StringRef action : {"reset", "discard", "commit"}) {
    const bool inlineCommit = header && action == "commit";
    auto &out = inlineCommit ? *header : source;
    if (inlineCommit)
      out << "inline ";
    out << "void " << name << "::" << action << "() noexcept {\n";
    if (stablePreparations.contains(definition.module))
      out << "  pyc_reuse_prepared = " << (action == "commit" ? "pyc_pending_low" : "false")
          << ";\n  pyc_pending_low = false;\n";
    if (memoized && action != "commit")
      out << "  pyc_memo_key.reset();\n";
    if (definition.hasChecks())
      out << "  pyc_checks_valid = false;\n";
    for (const auto &call : definition.clockedCalls) {
      auto member = instanceName(call.receiver);
      if (failed(member))
        return failure();
      out << "  " << *member << '.' << action << "();\n";
    }
    if (definition.clocked) {
      const auto &plan = *definition.clocked;
      for (const auto &fifo : plan.fifos) {
        auto member = instanceName(fifo.instance);
        if (failed(member))
          return failure();
        out << "  " << *member << '.' << action << "();\n";
      }
      for (const auto &memory : plan.memories) {
        auto member = instanceName(memory.instance);
        if (failed(member))
          return failure();
        out << "  " << *member << '.' << action << "();\n";
      }
      if (needsDomain(plan)) {
        if (action == "commit") {
          out << "  if (pyc_domain.commit()) {\n";
          if (memoized)
            out << "    pyc_memo_key.reset();\n";
          for (unsigned index = 0; index < plan.variables.size(); ++index) {
            out << "    " << stateName(index) << ".commit(";
            if (index == 0 && knownRecord(definition))
              out << "pyc_memo_known ? &pyc_memo_known->edit : nullptr";
            out << ");\n";
          }
          out << "  }\n";
        } else {
          out << "  pyc_domain." << action << "();\n";
          if (action == "reset" && !plan.variables.empty())
            out << "  pyc_reset_state();\n";
          if (action == "discard" && knownRecord(definition))
            out << "  " << stateName(0) << ".discard();\n";
        }
      }
    }
    out << "}\n";
  }
  return success();
}
