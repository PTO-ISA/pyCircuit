// SPDX-License-Identifier: BSD-3-Clause
// Included by BehavioralEmitCpp.cpp.

constexpr llvm::StringLiteral heldLowSupport = R"cpp(
class pyc_dut;
namespace pyc_behavior {

template <class T>
bool sameHeldLowWire(const wire<T> &a, const wire<T> &b) noexcept {
#ifdef PYC_GFSIM_TWO_STATE
  return a.packed().value() == b.packed().value();
#else
  return sameMasks(a.packed(), b.packed());
#endif
}

template <class T, std::size_t... Extents>
bool sameHeldLowWire(const wire<table<T, Extents...>> &a,
                     const wire<table<T, Extents...>> &b) noexcept {
  for (std::size_t i = 0; i < a.size; ++i)
    if (!sameHeldLowWire(a.element(i), b.element(i)))
      return false;
  return true;
}

// The private DUT root already contains the last driven inputs. Compare them
// before overwrite. A second drive cannot undo a mismatch within one sample.
struct HeldLow {
  enum class Phase { Disabled, Idle, Armed, Capture, Reuse };
  Phase phase = Phase::Disabled;
  unsigned char misses = 0, cooldown = 0;
#ifdef PYC_GFSIM_HELD_LOW_STATS
  struct Stats { std::uint64_t hits = 0, backoffs = 0; } stats;
#endif

  static bool eligible(const Level &clock, const Level &reset) noexcept {
    return clock.isFullyKnown() && !clock.value().toBool() &&
           reset.isFullyKnown() && !reset.value().toBool();
  }

  void clear() noexcept {
    if (phase != Phase::Disabled)
      phase = Phase::Idle;
    misses = cooldown = 0;
  }

  void mismatch() noexcept {
    phase = Phase::Idle;
    if (++misses == 2) {
      misses = 0;
      cooldown = 8;
#ifdef PYC_GFSIM_HELD_LOW_STATS
      ++stats.backoffs;
#endif
    }
  }

  bool begin(const Level &clock, const Level &reset) noexcept {
    if (phase == Phase::Disabled)
      return false;
    if (!eligible(clock, reset)) {
      clear();
      return false;
    }
    if (phase != Phase::Armed) {
      phase = Phase::Capture;
      return false;
    }
    phase = Phase::Reuse;
    misses = 0;
#ifdef PYC_GFSIM_HELD_LOW_STATS
    ++stats.hits;
#endif
    return true;
  }

  // Only successful low samples can arm the next comparison. During backoff
  // the ordinary body still prepares and commits the latest sample.
  void finish() noexcept {
    if (phase == Phase::Capture || phase == Phase::Reuse) {
      phase = cooldown ? Phase::Idle : Phase::Armed;
      if (cooldown)
        --cooldown;
    }
  }
};

} // namespace pyc_behavior
)cpp";

void BehavioralEmitter::planHeldLowReuse() {
  const unsigned root = program.rootIndex;
  const auto &definition = program.definitions[root];
  auto module = definition.module;
  auto entry = program.root;
  const bool diagnose = std::getenv("PYC_GFSIM_HELD_LOW_DIAGNOSTICS") != nullptr;
  auto reject = [&](StringRef reason) {
    if (diagnose)
      llvm::errs() << "held-low " << module.getSymName()
                   << ": " << reason << '\n';
  };
  // In verified GFIR every nonempty domain list other than the single
  // generated positive-edge domain sets namedClockDomains.
  auto domains = entry->getAttrOfType<ArrayAttr>("domains");
  if (entry.getKind() != "module" || !domains || domains.size() != 1 ||
      program.namedClockDomains || !isClocked(definition) ||
      observedReplay || hasFifoReplay(definition))
    return reject("requires an ordinary generated-clock Module");
  if (wholeInput(definition) || memoizedRules.test(root) ||
      !definition.inputAvailability.empty())
    return reject("root has an alternate preparation schedule");

  if (definition.clockedCalls.empty())
    return reject("no child preparation to reuse");

  llvm::BitVector visited(program.definitions.size());
  SmallVector<unsigned> pending{root};
  while (!pending.empty()) {
    unsigned index = pending.pop_back_val();
    if (visited.test(index))
      continue;
    visited.set(index);
    const auto &reachable = program.definitions[index];
    if (reachable.explicitDomains || reachable.hasChecks() ||
        hasObservations(reachable) || hasIncomingWrites(reachable) ||
        llvm::any_of(reachable.childStates, [](const auto &state) {
          return state.writer.has_value();
        }))
      return reject("reachable Module has checks, effects, or routed writes");
    if (nativeTables.contains(reachable.module))
      return reject("reachable Module has a native Table schedule");
    if (reachable.clocked) {
      const auto &clocked = *reachable.clocked;
      if (!clocked.memories.empty() ||
          llvm::any_of(clocked.fifos, [](const auto &fifo) { return fifo.downstreamPop; }))
        return reject("reachable Module has a Memory or downstream-pop FIFO");
    }
    for (const auto &call : reachable.clockedCalls) {
      if (call.domainInputs)
        return reject("reachable call overrides its clock or reset");
      pending.push_back(call.definition);
    }
    for (const auto &wire : reachable.wires)
      if (wire.call)
        pending.push_back(wire.call->definition);
  }

  auto type = module.getFunctionType();
  llvm::BitVector stablePorts(type.getNumInputs());
  auto inputPort = [&](unsigned input) {
    return cast<BlockArgument>(definition.wires[input].endpoint.value).getArgNumber();
  };
  // A port is stable if any of its fields feeds preparation or a getter
  // that cannot be recomputed independently of the prepared sample.
  for (unsigned input : definition.preparationInputs)
    stablePorts.set(inputPort(input));

  llvm::BitVector localOutputs(definition.outputs.size());
  for (auto [index, output] : llvm::enumerate(definition.outputs)) {
    if (!preparesOutput(root, index) &&
        !wholeOutputs[root].contains(output.port.port) &&
        !snapshotFields[root].contains(index) && pureWires[root].test(output.wire)) {
      localOutputs.set(index);
      continue;
    }
    for (unsigned input : output.inputs)
      stablePorts.set(inputPort(input));
  }

  HeldLowPlan plan;
  plan.outputLeaves.resize(definition.outputs.size());
  llvm::BitVector varyingPorts(type.getNumInputs());
  for (unsigned index : localOutputs.set_bits()) {
    for (unsigned input : definition.outputs[index].inputs) {
      unsigned port = inputPort(input);
      if (!stablePorts.test(port)) {
        varyingPorts.set(port);
        plan.outputLeaves.set(index);
      }
    }
  }
  if (varyingPorts.none())
    return reject("no independent public readback input");

  // A multidimensional Table stores one wire per flattened leaf element.
  constexpr uint64_t maxWords = 32;
  uint64_t words = 0;
  auto site = module.getOperation();
  for (unsigned port : stablePorts.set_bits()) {
    Type payload = type.getInput(port);
    uint64_t rows = 1;
    while (auto table = dyn_cast<ac::TableType>(payload)) {
      auto size = analysis.getTableSize(table, {}, site);
      if (failed(size) || !*size || *size > maxWords / rows)
        return reject("stable key exceeds the logical-word budget");
      rows *= *size;
      payload = table.getElementType();
    }
    auto width = analysis.getPackedWidth(payload, {}, site);
    if (failed(width))
      return reject("stable key has no packed layout");
    uint64_t elementWords = llvm::divideCeil(*width, uint64_t{64});
    if (elementWords > (maxWords - words) / rows)
      return reject("stable key exceeds the logical-word budget");
    words += rows * elementWords;
    plan.stablePorts.push_back(port);
  }

  // The bookkeeping also runs on alternating clocks. In paired measurements
  // even 128 calls/arguments with a 32-word key lost throughput on misses.
  // Count calls and arguments in child-first order, once per instance, without
  // crediting preparations already elided after a low sample. Saturate so a
  // repeated hierarchy cannot overflow the estimate.
  constexpr uint64_t fixedCost = 128;
  const uint64_t threshold = fixedCost + words;
  SmallVector<uint64_t> work(program.definitions.size());
  for (unsigned index : visited.set_bits()) {
    const auto &parent = program.definitions[index];
    const auto cached = stablePreparations.find(parent.module);
    for (auto [ordinal, call] : llvm::enumerate(parent.clockedCalls)) {
      if (cached != stablePreparations.end() &&
          cached->second.test(parent.firstClockedCallNode() + ordinal))
        continue;
      const auto &child = program.definitions[call.definition];
      const auto args = wholeInput(child) ? 1 : child.preparationInputs.size();
      work[index] = std::min(threshold, work[index] + 1 + args + work[call.definition]);
    }
  }
  if (work[root] < threshold)
    return reject("too little child preparation for the stable key");

  if (diagnose) {
    llvm::errs() << "held-low " << module.getSymName() << ": "
                 << words << " key words, stable ports [";
    llvm::interleaveComma(plan.stablePorts, llvm::errs());
    llvm::errs() << "], varying ports [";
    llvm::interleaveComma(varyingPorts.set_bits(), llvm::errs());
    llvm::errs() << "]\n";
  }
  heldLow = std::move(plan);
}
