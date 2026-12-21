// SPDX-License-Identifier: BSD-3-Clause

FailureOr<std::string>
BehavioralEmitter::expression(const gfir::StructuredWire &wire,
                             const gfir::StructuredDefinition &definition,
                             StringRef instancePrefix,
                             const gfir::StructuredWire *packedTable, StringRef receiver) {
  auto *op = wire.endpoint.value.getDefiningOp();
  SmallVector<std::string> args;
  for (unsigned dep : wire.dependencies)
    args.push_back(wireName(dep));
  if (wire.call) {
    auto member = instanceName(wire.call->receiver);
    if (failed(member))
      return failure();
    if (program.definitions[wire.call->definition].outputs[wire.call->output].requiresPreparation)
      args.clear();
    usedOutputs[wire.call->definition].set(wire.call->output);
    auto read = receiver.empty() ? instancePrefix.str() + *member : receiver.str();
    return read + "." + functionName(wire.call->output) +
           "(" + join(args, ", ") + ")";
  }
  if (wire.fifoQuery) {
    auto [index, query] = *wire.fifoQuery;
    const auto &fifo = definition.clocked->fifos[index];
    auto name = instanceName(fifo.instance);
    if (failed(name))
      return failure();
    auto read = receiver.empty() ? instancePrefix.str() + *name : receiver.str();
    if (query == gfir::StructuredFifoQuery::Data)
      return graphLeaf(wire, read + ".data()");
    if (query == gfir::StructuredFifoQuery::Valid)
      return read + ".valid().packed()";
    auto ready = fifo.downstreamPop
        ? recipient(definition, fifo)
        : FailureOr<std::string>(levelName.str() + "(false)");
    if (failed(ready))
      return failure();
    return read + ".ready(" + *ready + ").packed()";
  }
  if (wire.memory) {
    const auto &memory = definition.clocked->memories[*wire.memory];
    auto name = instanceName(memory.instance);
    if (failed(name))
      return failure();
    std::string read = instancePrefix.str() + *name;
    if (memory.asynchronous()) {
      auto raw = memory.raw;
      auto address = graphWire(raw.getInputs().front(), definition, raw);
      if (failed(address))
        return failure();
      read += ".read(" + *address + ")";
    } else {
      unsigned port = cast<OpResult>(wire.endpoint.value).getResultNumber();
      read += ".result(" + std::to_string(port) + ")";
    }
    return graphLeaf(wire, read);
  }
  if (wire.state) {
    if (auto plan = nativeTables.find(definition.module); plan != nativeTables.end()) {
      auto field = plan->second.stateFields.find(wire.low);
      if (field != plan->second.stateFields.end() && isa<ac::BitsType>(wire.type))
        return instancePrefix.str() + stateName(*wire.state) + ".template scalar<" +
               std::to_string(field->second) + ", " + std::to_string(wire.width) + ", " +
               std::to_string(wire.low) + ">()";
    }
    if (auto field = recordField(definition, wire, instancePrefix))
      return *field;
    return graphLeaf(wire, instancePrefix.str() + stateName(*wire.state) + ".value()");
  }
  if (wire.ruleResult) {
    auto [rule, result] = *wire.ruleResult;
    return graphLeaf(wire, frameName(rule) + "." + resultName(result));
  }
  if (packedTable) {
    auto get = cast<ac::TableGetOp>(op);
    auto key = graphWire(get.getIndex(), definition, get, wire.dependencies);
    if (failed(key))
      return failure();
    if (auto plan = nativeTables.find(definition.module); plan != nativeTables.end()) {
      auto field = plan->second.stateFields.find(packedTable->low);
      if (field != plan->second.stateFields.end())
        return instancePrefix.str() + stateName(*packedTable->state) + ".template row<" +
               std::to_string(field->second) + ", " + std::to_string(wire.width) + ", " +
               std::to_string(packedTable->width / wire.width) + ", " +
               std::to_string(packedTable->low) + ">(" + *key + ")";
    }
    if (auto field = recordField(definition, *packedTable, instancePrefix))
      return graphLeaf(wire, "std::get<0>(pyc_behavior::lookup(" + *field + ", " + *key + "))");
    auto type = graphType(*packedTable, tableWireTypes);
    auto state = instancePrefix.str() + stateName(*packedTable->state) + ".value()";
    auto value = "std::get<0>(pyc_behavior::lookupPacked<" + type + ">(" +
                 pack(state) + ", " + std::to_string(packedTable->low) + ", " +
                 *key + "))";
    return graphLeaf(wire, value);
  }
  if (isa<ac::TableSplatOp, ac::TableGetOp, ac::TableMapOp, ac::TableViewOp>(op)) {
    SmallVector<std::string> operands;
    for (Value value : op->getOperands()) {
      auto operand = graphWire(value, definition, op, wire.dependencies);
      if (failed(operand))
        return failure();
      operands.push_back(std::move(*operand));
    }
    auto value = valueExpression(wire.endpoint.value, operands);
    if (failed(value))
      return failure();
    return graphLeaf(wire, *value);
  }
  if (isa<ac::StructCreateOp, ac::StructGetOp>(op))
    return args.front();
  return bitExpression(op, wire.width, args);
}

FailureOr<std::string>
BehavioralEmitter::bitExpression(Operation *op, unsigned bitWidth,
                                 ArrayRef<std::string> args) {
  if (auto constant = dyn_cast<ac::BitsConstant4Op>(op))
    return constant4(constant.getPattern());
  if (auto constant = dyn_cast<ac::BitsConstantOp>(op)) {
    auto number = integer(constant.getValue(), analysis, op);
    if (failed(number))
      return failure();
    return carrier(bitWidth) + "::known(" +
           bitWords(number->zextOrTrunc(bitWidth)) + ")";
  }
  auto call = [&](StringRef name) {
    return "gfsim::" + name.str() + "(" + join(args, ", ") + ")";
  };
  if (isa<ac::BitsUnaryOp>(op))
    return call("bit_not");
  if (auto binary = dyn_cast<ac::BitsBinaryOp>(op))
    return call(llvm::StringSwitch<StringRef>(binary.getOpcode())
                    .Case("and", "bit_and")
                    .Case("or", "bit_or")
                    .Case("xor", "bit_xor")
                    .Default(binary.getOpcode()));
  if (auto compare = dyn_cast<ac::BitsCompareOp>(op))
    return call("compare<gfsim::ComparePredicate::" +
                compare.getPredicate().upper() + ">");
  if (auto select = dyn_cast<ac::BitsSelectOp>(op)) {
    if (select.getTrueValue() == select.getFalseValue())
      return args[1];
    return call("select");
  }
  if (isa<ac::BitsConcatOp>(op))
    return concatenate(args);
  std::string width = std::to_string(bitWidth);
  if (auto extract = dyn_cast<ac::BitsExtractOp>(op)) {
    auto low = integer(extract.getLow(), analysis, op);
    if (failed(low))
      return failure();
    return "pyc_behavior::slice<" + width + ">(" + args.front() + ", " +
           std::to_string(low->getZExtValue()) + ")";
  }
  if (auto resize = dyn_cast<ac::BitsResizeOp>(op)) {
    auto mode = llvm::StringSwitch<StringRef>(resize.getMode())
                    .Case("trunc", "truncate")
                    .Case("zext", "zero_extend")
                    .Case("sext", "sign_extend")
                    .Default("");
    return call(mode.str() + "<" + width + ">");
  }
  return op->emitOpError("operation lacks behavioral C++ emission");
}

bool isNativeBitOperation(Operation &op, bool allowShifts) {
  if (auto constant = dyn_cast<ac::BitsConstant4Op>(op)) {
    if (constant.getPattern().find_first_not_of("01") != StringRef::npos)
      return false;
  } else if (auto binary = dyn_cast<ac::BitsBinaryOp>(op)) {
    auto opcode = binary.getOpcode();
    bool shift = opcode == "shl" || opcode == "lshr";
    if (!(allowShifts && shift) && !llvm::is_contained(
            ArrayRef<StringRef>{"add", "sub", "mul", "and", "or", "xor"},
            opcode))
      return false;
  } else if (!isa<ac::BitsConstantOp, ac::BitsUnaryOp, ac::BitsCompareOp,
                  ac::BitsSelectOp, ac::BitsConcatOp, ac::BitsExtractOp,
                  ac::BitsResizeOp>(op)) {
    return false;
  }
  return true;
}

bool BehavioralEmitter::isNativeScalar(Operation &op, bool allowShifts) {
  if (!isNativeBitOperation(op, allowShifts))
    return false;
  auto fits = [&](Type type) {
    auto width = analysis.getPackedWidth(type, {}, &op);
    return succeeded(width) && *width > 0 && *width <= 64;
  };
  return llvm::all_of(op.getResultTypes(), fits) &&
         llvm::all_of(op.getOperandTypes(), fits);
}

FailureOr<std::string> BehavioralEmitter::nativeScalarExpression(
    Operation &op, unsigned width, ArrayRef<std::string> args) {
  auto operandWidth = [&](Value operand) {
    return analysis.getPackedWidth(operand.getType(), {}, &op);
  };
  if (auto constant = dyn_cast<ac::BitsConstantOp>(op)) {
    auto value = integer(constant.getValue(), analysis, &op);
    if (failed(value))
      return failure();
    return std::to_string(value->zextOrTrunc(width).getZExtValue()) + "ULL";
  }
  if (auto constant = dyn_cast<ac::BitsConstant4Op>(op)) {
    uint64_t value;
    if (constant.getPattern().getAsInteger(2, value))
      return constant.emitOpError("invalid known scalar literal");
    return std::to_string(value) + "ULL";
  }
  if (isa<ac::BitsUnaryOp>(op))
    return "~" + args.front();
  if (auto binary = dyn_cast<ac::BitsBinaryOp>(op)) {
    if (binary.getOpcode() == "shl" || binary.getOpcode() == "lshr") {
      StringRef helper = binary.getOpcode() == "shl" ? "shiftLeft" : "shiftRight";
      return "pyc_behavior::" + helper.str() + "<" + std::to_string(width) + ">(" +
             join(args, ", ") + ")";
    }
    auto token = llvm::StringSwitch<StringRef>(binary.getOpcode())
                     .Case("add", "+").Case("sub", "-").Case("mul", "*")
                     .Case("and", "&").Case("or", "|").Case("xor", "^").Default("");
    return args[0] + " " + token.str() + " " + args[1];
  }
  if (auto compare = dyn_cast<ac::BitsCompareOp>(op)) {
    auto predicate = compare.getPredicate();
    std::string lhs = args[0], rhs = args[1];
    if (predicate.starts_with("s")) {
      auto bits = operandWidth(compare.getLhs());
      if (failed(bits))
        return failure();
      auto sign = "(std::uint64_t{1} << " + std::to_string(*bits - 1) + ")";
      lhs = "(" + lhs + " ^ " + sign + ")";
      rhs = "(" + rhs + " ^ " + sign + ")";
    }
    if (predicate.starts_with("u") || predicate.starts_with("s"))
      predicate = predicate.drop_front();
    auto token = llvm::StringSwitch<StringRef>(predicate)
                     .Cases({"eq", "case_eq"}, "==").Case("ne", "!=")
                     .Case("lt", "<").Case("le", "<=").Case("gt", ">").Case("ge", ">=")
                     .Default("");
    return lhs + " " + token.str() + " " + rhs;
  }
  if (auto select = dyn_cast<ac::BitsSelectOp>(op)) {
    if (select.getTrueValue() == select.getFalseValue())
      return args[1];
    return args[0] + " ? " + args[1] + " : " + args[2];
  }
  if (auto concat = dyn_cast<ac::BitsConcatOp>(op)) {
    std::string result = "std::uint64_t(" + args.front() + ")";
    for (unsigned i = 1; i < args.size(); ++i) {
      auto bits = operandWidth(concat.getOperand(i));
      if (failed(bits))
        return failure();
      result = "((" + result + " << " + std::to_string(*bits) + ") | " + args[i] + ")";
    }
    return result;
  }
  if (auto extract = dyn_cast<ac::BitsExtractOp>(op)) {
    auto low = integer(extract.getLow(), analysis, &op);
    if (failed(low))
      return failure();
    return args.front() + " >> " + std::to_string(low->getZExtValue());
  }
  auto resize = cast<ac::BitsResizeOp>(op);
  if (resize.getMode() == "sext") {
    auto bits = operandWidth(resize.getInput());
    if (failed(bits))
      return failure();
    return "pyc_behavior::extendSign<" + std::to_string(*bits) + ">(" + args.front() + ")";
  }
  return args.front();
}

FailureOr<std::string> BehavioralEmitter::nativeBitsExpression(
    Operation &op, unsigned width, ArrayRef<std::string> args) {
  if (auto constant = dyn_cast<ac::BitsConstantOp>(op)) {
    auto value = integer(constant.getValue(), analysis, &op);
    if (failed(value))
      return failure();
    return bitWords(value->zextOrTrunc(width));
  }
  if (auto constant = dyn_cast<ac::BitsConstant4Op>(op))
    return bitWords(llvm::APInt(width, constant.getPattern(), 2));
  if (isa<ac::BitsUnaryOp, ac::BitsBinaryOp>(op))
    return nativeScalarExpression(op, width, args);
  if (auto compare = dyn_cast<ac::BitsCompareOp>(op)) {
    auto predicate = compare.getPredicate();
    std::string test;
    if (predicate.starts_with("s")) {
      bool reverse = predicate == "sgt" || predicate == "sle";
      bool negate = predicate == "sge" || predicate == "sle";
      test = std::string(negate ? "!" : "") + "gfsim::slt(" + args[reverse] +
             ", " + args[!reverse] + ")";
    } else {
      auto expression = nativeScalarExpression(op, width, args);
      if (failed(expression))
        return failure();
      test = std::move(*expression);
    }
    return "gfsim::Bits<1>{(" + test + ") ? 1u : 0u}";
  }
  if (auto select = dyn_cast<ac::BitsSelectOp>(op)) {
    if (select.getTrueValue() == select.getFalseValue())
      return args[1];
    return args[0] + ".toBool() ? " + args[1] + " : " + args[2];
  }
  if (isa<ac::BitsConcatOp>(op))
    return "gfsim::concat(" + join(args, ", ") + ")";
  auto outputWidth = std::to_string(width);
  if (auto extract = dyn_cast<ac::BitsExtractOp>(op)) {
    auto low = integer(extract.getLow(), analysis, &op);
    if (failed(low))
      return failure();
    return "gfsim::extract<" + outputWidth + ">(" + args.front() + ", " +
           std::to_string(low->getZExtValue()) + ")";
  }
  auto resize = cast<ac::BitsResizeOp>(op);
  return "gfsim::" + resize.getMode().str() + "<" + outputWidth + ">(" +
         args.front() + ")";
}

BitRegionRun BehavioralEmitter::collectBitRegion(
    Block::iterator start, Block::iterator end, const gfir::StructuredClocked &clocked,
    Operation *snapshotBoundary) {
  BitRegionRun run{start, {}, false};
  bool packedSupported = true;
  for (; run.next != end && run.operations.size() < maxScalarOperations; ++run.next) {
    auto &op = *run.next;
    if (run.next != start &&
        (&op == snapshotBoundary || clocked.dataCaptureUses.contains(&op)))
      break;
    bool scalar = isNativeScalar(op);
    auto resize = dyn_cast<ac::BitsResizeOp>(op);
    auto concat = dyn_cast<ac::BitsConcatOp>(op);
    // The runtime's multiword sign extension follows the ordinary path.
    // Large concatenations use its linear packing in the four-state path.
    bool packed = isNativeBitOperation(op, /*allowShifts=*/false) &&
                  (!resize || resize.getMode() != "sext") &&
                  (!concat || concat->getNumOperands() <= 2);
    if ((!scalar && !(packed && packedSupported)) || (run.wide && !packed))
      break;
    packedSupported &= packed;
    run.wide |= !scalar;
    run.operations.push_back(&op);
  }
  return run;
}

ValueRange wideBitOperands(Operation *op) {
  if (auto select = dyn_cast<ac::BitsSelectOp>(op);
      select && select.getTrueValue() == select.getFalseValue())
    return op->getOperands().slice(1, 1);
  return op->getOperands();
}

BitRegionData bitRegionData(ArrayRef<Operation *> operations, bool wide) {
  llvm::SmallDenseSet<Operation *> members(operations.begin(), operations.end());
  BitRegionData data;
  for (auto *op : operations) {
    Value result = op->getResult(0);
    if (llvm::any_of(result.getUsers(),
                     [&](Operation *user) { return !members.contains(user); }))
      data.outputs.push_back(result);
  }
  llvm::SmallDenseSet<Value> live(data.outputs.begin(), data.outputs.end());
  if (wide)
    for (auto *op : llvm::reverse(operations))
      if (live.contains(op->getResult(0))) {
        auto operands = wideBitOperands(op);
        live.insert(operands.begin(), operands.end());
      }
  llvm::SmallDenseSet<Value> seenInputs;
  for (auto *op : operations) {
    if (wide && !live.contains(op->getResult(0)))
      continue;
    data.operations.push_back(op);
    for (Value input : wide ? wideBitOperands(op) : ValueRange(op->getOperands()))
      if (!members.contains(input.getDefiningOp()) && seenInputs.insert(input).second)
        data.inputs.push_back(input);
  }
  return data;
}

llvm::SmallDenseSet<Value> liveBitRegionValues(
    Block &body, const gfir::StructuredClocked &clocked) {
  llvm::SmallDenseSet<Value> live;
  for (auto &op : body)
    for (Value result : op.getResults())
      if (llvm::any_of(result.getUsers(), [&](Operation *user) {
            return user->getBlock() != &body;
          }))
        live.insert(result);
  for (auto &op : llvm::reverse(body)) {
    if (isTotalBitOperation(&op) && !clocked.dataCaptureUses.contains(&op)) {
      if (live.contains(op.getResult(0))) {
        auto operands = wideBitOperands(&op);
        live.insert(operands.begin(), operands.end());
      }
    } else {
      live.insert(op.operand_begin(), op.operand_end());
    }
  }
  return live;
}

uint64_t packedWords(unsigned width) { return 1 + (width - 1) / 64; }

std::string bitRegionMemoName(unsigned ordinal) {
  return "pyc_bit_memo_" + std::to_string(ordinal);
}

LogicalResult BehavioralEmitter::planBitRegionMemos() {
  for (const auto &definition : program.definitions) {
    if (!definition.clocked)
      continue;
    const auto &clocked = *definition.clocked;
    // Each key and exported result contains three four-state planes.
    uint64_t remaining = 64 * 1024 / (3 * sizeof(uint64_t));
    for (const auto &rule : clocked.rules) {
      auto operation = rule.operation;
      auto &body = operation.getBody().front();
      Operation *snapshot = rule.assertions.empty() ? rule.afterSnapshot : nullptr;
      auto live = liveBitRegionValues(body, clocked);
      for (auto current = body.begin(); current != body.end();) {
        auto run = collectBitRegion(current, body.end(), clocked, snapshot);
        current = run.operations.empty() ? std::next(current) : run.next;
        if (!run.wide || run.operations.size() < minScalarOperations)
          continue;
        auto data = bitRegionData(run.operations, /*wide=*/true);
        if (data.operations.size() < minScalarOperations ||
            data.inputs.empty() || data.outputs.empty() ||
            llvm::any_of(data.outputs, [&](Value result) { return !live.contains(result); }) ||
            llvm::all_of(data.operations, [&](Operation *op) { return isNativeScalar(*op); }))
          continue;
        uint64_t stored = 0, work = 0;
        SmallVector<std::string> keyTypes, outputTypes;
        for (Value input : data.inputs) {
          auto width = analysis.getPackedWidth(input.getType(), {}, operation);
          if (failed(width))
            return failure();
          stored += packedWords(*width);
          keyTypes.push_back(carrier(*width));
        }
        for (Value output : data.outputs) {
          auto width = analysis.getPackedWidth(output.getType(), {}, operation);
          auto type = typedWire(output.getType(), output.getDefiningOp());
          if (failed(width) || failed(type))
            return failure();
          stored += packedWords(*width);
          outputTypes.push_back(std::move(*type));
        }
        if (stored > remaining)
          continue;
        llvm::SmallDenseSet<Value> varying(data.inputs.begin(), data.inputs.end());
        for (auto *op : data.operations) {
          if (!llvm::any_of(wideBitOperands(op), [&](Value value) { return varying.contains(value); }))
            continue;
          Value result = op->getResult(0);
          varying.insert(result);
          if (isa<ac::BitsBinaryOp, ac::BitsUnaryOp>(op)) {
            auto width = analysis.getPackedWidth(result.getType(), {}, op);
            if (failed(width))
              return failure();
            work += packedWords(*width);
          }
        }
        // Comparing a key and storing a miss scan multiple planes. Require
        // substantially more arithmetic than the combined key/result size.
        if (work < 8 * stored)
          continue;
        remaining -= stored;
        auto module = definition.module;
        auto &fields = bitRegionMemoFields[module.getOperation()];
        auto ordinal = fields.size();
        fields.push_back("  pyc_behavior::BitRegionMemo<std::tuple<" + join(keyTypes, ", ") +
                         ">, std::tuple<" + join(outputTypes, ", ") + ">> " +
                         bitRegionMemoName(ordinal) + ";\n");
        // Record the entire run for lookup at its entry. The preparation
        // estimate uses the same entries to exclude work skipped on a hit.
        for (auto *op : run.operations)
          bitRegionMemos.try_emplace(op, ordinal);
      }
    }
  }
  return success();
}

FailureOr<bool> BehavioralEmitter::emitBitRegion(
    raw_ostream &out, ArrayRef<Operation *> operations,
    llvm::DenseMap<Value, std::string> &values, bool wide) {
  auto data = bitRegionData(operations, wide);
  const auto &inputs = data.inputs;
  const auto &outputs = data.outputs;
  if (inputs.empty() || outputs.empty() || data.operations.size() < minScalarOperations)
    return false;
  if (wide && llvm::all_of(data.operations, [&](Operation *op) { return isNativeScalar(*op); }))
    wide = false;

  llvm::SmallDenseSet<Operation *> members(operations.begin(), operations.end());
  llvm::SmallDenseSet<Value> seenInputs(inputs.begin(), inputs.end());
  llvm::DenseMap<Value, std::string> local;
  SmallVector<std::string> parameters, arguments, known, exported;
  for (auto [index, input] : llvm::enumerate(inputs)) {
    auto name = "pyc_scalar_input_" + std::to_string(index);
    parameters.push_back("const auto &" + name);
    arguments.push_back(pack(values.lookup(input)));
    known.push_back(name + ".isFullyKnown()");
    local.try_emplace(input, std::move(name));
  }
  for (Value output : outputs) {
    exported.push_back(wireName(values.size()));
    values.try_emplace(output, exported.back());
  }
  llvm::DenseMap<Value, unsigned> widths;
  for (Operation *op : data.operations) {
    Value result = op->getResult(0);
    auto width = analysis.getPackedWidth(result.getType(), {}, op);
    if (failed(width))
      return failure();
    widths.try_emplace(result, *width);
    local.try_emplace(result, "pyc_scalar_" + std::to_string(local.size()));
  }
  SmallVector<std::string> outputTypes;
  for (Value result : outputs) {
    auto type = typedWire(result.getType(), result.getDefiningOp());
    if (failed(type))
      return failure();
    outputTypes.push_back(std::move(*type));
  }

  std::string memo;
  if (auto it = bitRegionMemos.find(operations.front()); it != bitRegionMemos.end())
    memo = bitRegionMemoName(it->second);

  auto emit = [&](bool native) -> LogicalResult {
    llvm::DenseMap<Value, std::string> singleUse;
    for (Operation *op : data.operations) {
      Value result = op->getResult(0);
      unsigned width = widths.lookup(result);
      SmallVector<std::string> operands;
      for (Value input : op->getOperands()) {
        if (auto expression = singleUse.find(input); expression != singleUse.end()) {
          operands.push_back(expression->second);
          continue;
        }
        auto argument = local.lookup(input);
        if (native && seenInputs.contains(input))
          argument += wide ? ".value()" : ".value().value()";
        operands.push_back(std::move(argument));
      }
      auto expression = native ? (wide ? nativeBitsExpression(*op, width, operands)
                                       : nativeScalarExpression(*op, width, operands))
                               : bitExpression(op, width, operands);
      if (failed(expression))
        return failure();
      if (native && !wide) {
        *expression = "pyc_behavior::limitBits<" + std::to_string(width) + ">(" +
                      *expression + ")";
        // Expressions used only in one arm stay inside that arm's conditional.
        if (result.hasOneUse() && members.contains(*result.getUsers().begin()) &&
            !llvm::is_contained(outputs, result)) {
          singleUse.try_emplace(result, std::move(*expression));
          continue;
        }
      }
      out << "        const auto " << local.lookup(result) << " = " << *expression << ";\n";
    }
    SmallVector<std::string> returned;
    for (auto [result, type] : llvm::zip_equal(outputs, outputTypes)) {
      unsigned width = widths.lookup(result);
      auto value = local.lookup(result);
      if (native) {
        if (!wide)
          value = "gfsim::Bits<" + std::to_string(width) + ">{" + value + "}";
        value = carrier(width) + "::known(" + value + ")";
      }
      returned.push_back(unpack(type, value));
    }
    out << "        return std::tuple{" << join(returned, ", ") << "};\n";
    return success();
  };

  out << "    const auto " << (memo.empty() ? "" : "&") << '['
      << join(exported, ", ") << "] = ";
  if (!memo.empty())
    out << memo << ".evaluate(";
  out << "[](" << join(parameters, ", ") << ") {\n"
      << "      if (" << join(known, " && ") << ") {\n";
  if (failed(emit(true)))
    return failure();
  out << "      }\n      return pyc_behavior::evaluateFourState([]("
      << join(parameters, ", ") << ") {\n";
  if (failed(emit(false)))
    return failure();
  SmallVector<std::string> names;
  for (Value input : inputs)
    names.push_back(local.lookup(input));
  out << "      }, " << join(names, ", ") << ");\n"
      << (memo.empty() ? "    }(" : "    }, ") << join(arguments, ", ") << ");\n";
  return true;
}

namespace {

constexpr unsigned sharedCapture = std::numeric_limits<unsigned>::max() - 1;
constexpr unsigned unusedCapture = sharedCapture + 1;

struct RuleCaptureSchedule {
  SmallVector<unsigned> owners;
  SmallVector<std::optional<unsigned>> guards;
};

RuleCaptureSchedule scheduleRuleCaptures(const gfir::StructuredDefinition &definition,
                                         ArrayRef<unsigned> outputs,
                                         const llvm::BitVector &needed,
                                         ArrayRef<unsigned> callOwners) {
  if (!definition.clocked || !definition.availabilitySelects.empty())
    return {};
  const auto &clocked = *definition.clocked;
  llvm::BitVector eligible(clocked.rules.size());
  RuleCaptureSchedule plan;
  plan.guards.resize(clocked.rules.size() + callOwners.size());
  for (auto [index, rule] : llvm::enumerate(clocked.rules)) {
    if (!hasInactiveRuleGate(clocked, rule) || !rule.requirements.empty() ||
        !rule.guardCaptures.empty())
      continue;
    eligible.set(index);
    auto operation = rule.operation;
    auto &body = operation.getBody().front();
    if (!rule.sampled || body.empty())
      continue;
    auto guard = dyn_cast<gfir::GuardOp>(body.front());
    if (!guard)
      continue;
    auto argument = dyn_cast<BlockArgument>(guard.getPredicate());
    if (!argument || argument.getOwner() != &body)
      continue;
    auto actual = operation.getCaptures()[argument.getArgNumber()];
    auto found = definition.valueWires.find(actual);
    if (found != definition.valueWires.end() && found->second.size() == 1)
      plan.guards[index] = found->second.front();
  }
  if (eligible.none() && callOwners.empty())
    return {};

  const unsigned wireCount = definition.wires.size();
  plan.owners.assign(needed.size(), unusedCapture);
  for (unsigned output : outputs)
    plan.owners[output] = sharedCapture;
  for (unsigned index : llvm::reverse(definition.order)) {
    if (!needed.test(index))
      continue;
    unsigned owner = plan.owners[index];
    if (index >= definition.firstClockedCallNode() && !callOwners.empty()) {
      unsigned leader = callOwners[index - definition.firstClockedCallNode()];
      if (leader != sharedCapture)
        owner = leader - wireCount;
    }
    // The entire input cone of a reusable child is already proven total.
    // Only expressions exclusive to that call (or dispatch batch) can move.
    if (index < wireCount && (owner < clocked.rules.size() || owner >= sharedCapture)) {
      const auto &wire = definition.wires[index];
      // Only sink total bit computations. Potential failures and resource,
      // call and availability reads retain their original schedule.
      if (!isTotalBitOperation(wire.endpoint.value.getDefiningOp()) ||
          wire.call || wire.ruleResult || wire.fifoQuery || wire.memory || wire.state)
        owner = plan.owners[index] = sharedCapture;
    }
    std::optional<unsigned> guard;
    if (index >= wireCount && index < definition.firstClockedCallNode() &&
        eligible.test(index - wireCount)) {
      owner = index - wireCount;
      guard = plan.guards[owner];
    }
    for (unsigned input : definition.dependencies(index)) {
      if (!needed.test(input))
        continue;
      unsigned consumer = guard == input ? sharedCapture : owner;
      auto &previous = plan.owners[input];
      if (previous == unusedCapture)
        previous = consumer;
      else if (previous != consumer)
        previous = sharedCapture;
    }
  }
  return plan;
}

} // namespace

// The scheduled batch already has isolated callees and a stable, total input
// cone. Keep the parallel capture path intact. In the serial loop each column
// reads either a shared value, constants, or an exclusive producer by index.
std::string BehavioralEmitter::indexedPreparation(
    const gfir::StructuredDefinition &definition, ArrayRef<unsigned> calls,
    ArrayRef<unsigned> owners) {
  auto group = gfir::bindStructuredInstances(program, definition, calls);
  if (!group)
    return {};
  const auto owner = calls.front() - definition.wires.size();
  const auto parent = moduleName(&definition - program.definitions.data());
  std::string declarations, body;
  llvm::raw_string_ostream setup(declarations), loop(body);

  // Store member pointers, never addresses into a particular model. Reuse
  // the same permutation for all fields of an interface.
  std::map<SmallVector<std::string>, std::string> permutations;
  auto member = [&](ArrayRef<gfir::InstanceOp> instances) -> std::string {
    SmallVector<std::string> names;
    std::string first;
    for (auto instance : instances) {
      if (!instance) {
        names.emplace_back("nullptr");
        continue;
      }
      auto name = instanceName(instance);
      if (failed(name))
        return {};
      names.push_back("&" + parent + "::" + *name);
      if (first.empty())
        first = names.back();
    }
    if (auto it = permutations.find(names); it != permutations.end())
      return it->second;
    auto id = std::to_string(permutations.size());
    auto ref = "pyc_member_" + id;
    setup << "      static constexpr decltype(" << first << ") pyc_map_" << id
          << "[] = {" << join(names, ", ") << "};\n";
    loop << "        const auto " << ref << " = pyc_map_" << id << "[pyc_i];\n";
    permutations.emplace(std::move(names), ref);
    return ref;
  };
  auto receiver = member(group->receivers);
  if (receiver.empty())
    return {};
  SmallVector<std::string> args{"pyc_clock", "pyc_reset"};
  for (const auto &[i, input] : llvm::enumerate(group->inputs)) {
    unsigned first = input.wires.front();
    if (input.wires.size() == 1 && owners[first] == sharedCapture) {
      args.push_back(wireName(first));
      continue;
    }

    SmallVector<gfir::InstanceOp> sources;
    SmallVector<std::string> constants;
    for (unsigned index : input.wires) {
      const auto &wire = definition.wires[index];
      if (wire.call || wire.fifoQuery) {
        // The scalar capture block is absent here. No getter argument may
        // refer to a temporary declared inside that block.
        if (!input.projection || owners[index] != owner ||
            llvm::any_of(wire.dependencies, [&](unsigned dep) {
              return owners[dep] != sharedCapture;
            }))
          return {};
        sources.push_back(wire.call ? wire.call->receiver
            : definition.clocked->fifos[wire.fifoQuery->first].instance);
      } else {
        auto *op = wire.endpoint.value.getDefiningOp();
        if (!isa_and_nonnull<ac::BitsConstantOp, ac::BitsConstant4Op>(op))
          return {};
        auto value = bitExpression(op, wire.width, {});
        if (failed(value))
          return {};
        constants.push_back(std::move(*value));
        sources.emplace_back();
      }
    }

    auto col = "pyc_input_" + std::to_string(i);
    if (!input.projection) {
      if (llvm::all_equal(constants)) {
        args.push_back(constants.front());
      } else {
        setup << "      static const " << carrier(definition.wires[first].width)
              << " " << col << "[] = {" << join(constants, ", ") << "};\n";
        args.push_back(col + "[pyc_i]");
      }
      continue;
    }
    auto ref = member(sources);
    if (ref.empty() || (!constants.empty() && !llvm::all_equal(constants)))
      return {};
    auto read = expression(definition.wires[*input.projection], definition, {}, nullptr,
                           "(this->*" + ref + ")");
    if (failed(read))
      return {};
    loop << "        const auto " << col << " = ";
    if (constants.empty())
      loop << *read;
    else
      loop << "(" << ref << " != nullptr ? " << *read << " : " << constants.front() << ")";
    loop << ";\n";
    args.push_back(col);
  }
  return declarations + "      for (unsigned pyc_i = 0; pyc_i < " +
         std::to_string(calls.size()) + "; ++pyc_i) {\n" + body +
         "        (this->*" + receiver + ").prepare(" + join(args, ", ") + ");\n      }\n";
}

LogicalResult BehavioralEmitter::emitWires(
    raw_ostream &out, const gfir::StructuredDefinition &definition,
    ArrayRef<unsigned> outputs, StringRef instancePrefix, bool groupSelects,
    SmallVectorImpl<CaptureGraphStep> *schedule, bool emitAvailability,
    std::optional<unsigned> preparingModule,
    const llvm::DenseMap<unsigned, std::string> *windowReads) {
  const bool useWindow = !windowReads && hasFifoReplay(definition);
  llvm::DenseMap<unsigned, unsigned> packedLookups;
  auto needed = wireClosure(definition, outputs, [&](unsigned index, unsigned input) {
    if (index >= definition.wires.size() || input >= definition.wires.size() ||
        !isa<ac::TableType>(definition.wires[input].type))
      return false;
    auto result = dyn_cast<OpResult>(definition.wires[index].endpoint.value);
    if (!result || result.getResultNumber() != 0)
      return false;
    auto get = dyn_cast<ac::TableGetOp>(result.getOwner());
    if (!get || definition.wires[input].endpoint.value != get.getInput())
      return false;
    if (auto origin = packedStateTable(definition, input)) {
      packedLookups.try_emplace(index, *origin);
      return true;
    }
    return false;
  });
  ArrayRef<unsigned> order = definition.order;
  PreparationSchedule parallel;
  const SmallVector<AdaptiveBatch> *adaptivePlan = nullptr;
  if (preparingModule) {
    preparationWork[*preparingModule] = estimatePreparationWork(*preparingModule, needed);
    const auto level = parallelLevels.find(*preparingModule);
    if (parallelDepth != 0 && level != parallelLevels.end() &&
        level->second < parallelDepth) {
      planAdaptiveBatches(*preparingModule, needed, order);
      if (!adaptiveBatches[*preparingModule].empty())
        adaptivePlan = &adaptiveBatches[*preparingModule];
    } else if (!definition.explicitDomains && definition.clockedCalls.size() >= 2) {
      parallel = planPreparationBatches(*preparingModule, needed);
      if (!parallel.batches.empty())
        order = parallel.order;
    }
  }
  const auto stable = stablePreparations.find(definition.module);
  auto reusable = [&](unsigned node) {
    return preparingModule && stable != stablePreparations.end() && stable->second.test(node);
  };
  SmallVector<unsigned> callOwners;
  if (preparingModule && stable != stablePreparations.end()) {
    const unsigned first = definition.firstClockedCallNode();
    callOwners.assign(definition.clockedCalls.size(), sharedCapture);
    for (unsigned node : stable->second.set_bits())
      callOwners[node - first] = node;
    auto own = [&](ArrayRef<unsigned> calls) {
      unsigned leader =
          llvm::all_of(calls, reusable) ? calls.front() : sharedCapture;
      for (unsigned node : calls)
        callOwners[node - first] = leader;
    };
    for (const auto &batch : parallel.batches)
      own(batch.calls);
    if (adaptivePlan)
      for (const auto &batch : *adaptivePlan)
        own(batch.calls);
  }
  auto ruleCaptures = preparingModule && !groupSelects
                          ? scheduleRuleCaptures(definition, outputs, needed, callOwners)
                          : RuleCaptureSchedule{};
  SmallVector<std::string> deferredBodies(ruleCaptures.guards.size());
  SelectSchedule selectSchedule;
  if (groupSelects)
    selectSchedule = planSelects(definition, needed);
  llvm::BitVector emitted(definition.order.size());
  for (auto [index, wire] : llvm::enumerate(definition.wires))
    if (isa<BlockArgument>(wire.endpoint.value))
      emitted.set(index);
  llvm::DenseMap<Operation *, SmallVector<unsigned>> callMembers;
  SmallVector<unsigned> actorInputs;
  for (unsigned index : definition.order)
    if (index < definition.wires.size() && needed.test(index) &&
        (ruleCaptures.owners.empty() || ruleCaptures.owners[index] >= sharedCapture))
      if (const auto &call = definition.wires[index].call) {
        callMembers[call->receiver].push_back(index);
        if (windowReads)
          actorInputs.append(definition.wires[index].dependencies);
      }
  SmallVector<unsigned> previewOrder;
  if (windowReads) {
    // The partition proof excludes dependencies on another actor result.
    // Bring all closed argument expressions before the grouped actor call.
    const auto inputs = wireClosure(definition, actorInputs);
    for (unsigned index : order)
      if (inputs.test(index))
        previewOrder.push_back(index);
    for (unsigned index : order)
      if (!inputs.test(index))
        previewOrder.push_back(index);
    order = previewOrder;
  }
  unsigned batchOrdinal = 0;
  unsigned adaptiveOrdinal = 0;
  GroupKnownness knownness;
  for (unsigned index : order) {
    if (!needed.test(index) || emitted.test(index))
      continue;
    if (groupSelects && selectSchedule.delayed.test(index))
      continue;
    if (auto group = selectSchedule.groups.find(index); group != selectSchedule.groups.end()) {
      emitSelectGroup(out, definition, group->second);
      for (unsigned member : group->second.selects)
        emitted.set(member);
      for (const auto &alias : group->second.forwarded)
        emitted.set(alias.first);
      continue;
    }
    if (index >= definition.firstClockedCallNode()) {
      const bool guarded = !callOwners.empty() &&
                           callOwners[index - definition.firstClockedCallNode()] == index;
      StringRef captures;
      if (guarded) {
        out << "    if (!pyc_reuse_prepared) {\n";
        if (!deferredBodies.empty())
          captures = deferredBodies[index - definition.wires.size()];
      }
      if (adaptivePlan && adaptiveOrdinal < adaptivePlan->size() &&
          index == (*adaptivePlan)[adaptiveOrdinal].calls.front()) {
        const auto &batch = (*adaptivePlan)[adaptiveOrdinal];
        if (failed(emitAdaptiveBatch(out, definition, batch, instancePrefix)))
          return failure();
        for (unsigned call : batch.calls)
          emitted.set(call);
        ++adaptiveOrdinal;
        if (guarded)
          out << "    }\n";
        continue;
      }
      if (batchOrdinal < parallel.batches.size() &&
          index == parallel.batches[batchOrdinal].calls.front()) {
        const auto &batch = parallel.batches[batchOrdinal];
        std::string indexed;
        if (!captures.empty() && instancePrefix.empty())
          indexed = indexedPreparation(definition, batch.calls, ruleCaptures.owners);
        if (failed(emitPreparationBatch(out, definition, batch, batchOrdinal, captures, indexed)))
          return failure();
        for (unsigned call : batch.calls)
          emitted.set(call);
        ++batchOrdinal;
      } else {
        out << captures;
        if (schedule)
          schedule->push_back({index, std::nullopt});
        if (failed(emitClockedCall(out, definition,
                                   index - definition.firstClockedCallNode(), instancePrefix)))
          return failure();
        emitted.set(index);
      }
      if (guarded)
        out << "    }\n";
      continue;
    }
    if (index >= definition.wires.size()) {
      if (schedule)
        schedule->push_back({index, std::nullopt});
      const unsigned rule = index - definition.wires.size();
      StringRef body = ruleCaptures.owners.empty() ? StringRef{} : deferredBodies[rule];
      auto guard = body.empty() ? std::nullopt : ruleCaptures.guards[rule];
      if (failed(emitGrant(out, definition, index, instancePrefix, body, guard)))
        return failure();
      emitted.set(index);
      continue;
    }
    const auto &wire = definition.wires[index];
    if (isa<BlockArgument>(wire.endpoint.value))
      continue;
    const unsigned owner = ruleCaptures.owners.empty() ? sharedCapture
                                                       : ruleCaptures.owners[index];
    if (owner >= sharedCapture) {
      if (windowReads) {
        auto read = windowReads->find(index);
        if (read != windowReads->end()) {
          out << "    const auto " << (isa<ac::TableType>(wire.type) ? "&" : "")
              << wireName(index) << " = " << read->second << ";\n";
          emitted.set(index);
          continue;
        }
      }
      ArrayRef<unsigned> candidates;
      if (wire.call &&
          (!windowReads || !isClocked(program.definitions[wire.call->definition])))
        candidates = callMembers[wire.call->receiver];
      auto grouped = emitOutputGroup(out, definition, index, candidates, emitted,
                                     instancePrefix,
                                     callMembers.size() > 1 || windowReads ? &knownness : nullptr,
                                     schedule, useWindow);
      if (failed(grouped))
        return failure();
      if (*grouped)
        continue;
      if (schedule)
        schedule->push_back({index, std::nullopt});
    }
    auto lookup = packedLookups.find(index);
    auto value = expression(wire, definition, instancePrefix,
                            lookup == packedLookups.end() ? nullptr
                                                         : &definition.wires[lookup->second]);
    if (failed(value))
      return failure();
    // A direct Table read refers to committed storage for this evaluation.
    // Prepared results and public ports still take their own snapshots.
    const bool committedTable =
        wire.state && isa<ac::TableType>(wire.type) &&
        isa<ac::TableType>(wire.endpoint.value.getType());
    const bool borrow =
        committedTable || recordField(definition, wire, instancePrefix).has_value() ||
        (groupSelects && forwardedBits(definition, index).has_value()) ||
        (isa<ac::TableType>(wire.type) &&
         isa_and_nonnull<ac::StructCreateOp, ac::StructGetOp, ac::TableMapOp>(
             wire.endpoint.value.getDefiningOp()));
    if (owner < sharedCapture) {
      llvm::raw_string_ostream body(deferredBodies[owner]);
      body << "      const auto " << (borrow ? "&" : "") << wireName(index)
           << " = " << *value << ";\n";
      emitted.set(index);
      continue;
    }
    out << "    const auto " << (borrow ? "&" : "") << wireName(index)
        << " = ";
    if (useWindow && wire.call)
      out << "pyc_active_window ? pyc_active_window->" << wireName(index) << " : ";
    out << *value << ";\n";
    if (emitAvailability && wire.call) {
      const auto &child = program.definitions[wire.call->definition];
      const auto &output = child.outputs[wire.call->output];
      if (!child.clocked && !child.wireAvailability.empty() &&
          !child.wireAvailability[output.wire].empty() &&
          !definition.wireAvailability.empty() && !definition.wireAvailability[index].empty()) {
        auto member = instanceName(wire.call->receiver);
        if (failed(member)) return failure();
        SmallVector<std::string> arguments;
        for (unsigned input : wire.dependencies)
          arguments.push_back(wireName(input));
        auto call = cast<gfir::CallOp>(wire.endpoint.value.getDefiningOp());
        for (unsigned ordinal : pureAvailabilityInputs(child, wire.call->output)) {
          const auto &input = child.inputAvailability[ordinal];
          auto actual = call.getInputs()[input.port];
          const auto &leaves = definition.valueWires.find(actual)->second;
          auto leaf = llvm::find_if(leaves, [&](unsigned wire) {
            return definition.wires[wire].endpoint.path == input.path;
          });
          if (leaf == leaves.end()) return failure();
          const auto &sources = definition.wireAvailability.empty()
              ? gfir::StructuredAvailability{} : definition.wireAvailability[*leaf];
          auto available = availabilityExpression(definition, sources, instancePrefix);
          if (failed(available)) return failure();
          arguments.push_back(definition.fourStateAvailability ? *available : levelName.str() + "(" + *available + ")");
        }
        out << "    const auto pyc_availability_call_" << index << " = " << instancePrefix
            << *member << '.' << pureAvailabilityName(wire.call->output) << '('
            << join(arguments, ", ") << ");\n";
      }
    }
    if (emitAvailability) for (auto [ordinal, select] : llvm::enumerate(definition.availabilitySelects)) {
      if (select.wire != index)
        continue;
      auto yes = availabilityExpression(definition, select.yes, instancePrefix);
      auto no = availabilityExpression(definition, select.no, instancePrefix);
      if (failed(yes) || failed(no))
        return failure();
      out << "    const auto pyc_availability_select_" << ordinal << " = pyc_behavior::Level"
          << "::fromPacked(gfsim::select(" << wireName(select.selector) << ", ("
          << *yes << ").packed(), (" << *no << ").packed()));\n";
    }
    emitted.set(index);
  }
  if (preparingModule)
    preparationBatches[*preparingModule] = std::move(parallel.batches);
  return success();
}

FailureOr<std::optional<unsigned>> BehavioralEmitter::internOutputGroup(
    unsigned index, ArrayRef<unsigned> outputs, bool reuseKnownness) {
  const auto &definition = program.definitions[index];
  reuseKnownness = reuseKnownness && llvm::none_of(definition.wires, [](const auto &wire) {
    return wire.call.has_value();
  });
  auto &groups = outputGroups[index];
  for (auto [ordinal, group] : llvm::enumerate(groups))
    if (group.reuseKnownness == reuseKnownness && llvm::equal(group.outputs, outputs))
      return std::optional<unsigned>(ordinal);
  // Bound specialization count and total added closure size by the existing
  // singleton surface; a refused specialization keeps ordinary emission.
  if (groups.size() >= definition.outputs.size())
    return std::optional<unsigned>();
  OutputGroup group;
  group.reuseKnownness = reuseKnownness;
  group.outputs.append(outputs.begin(), outputs.end());
  SmallVector<unsigned> roots;
  for (unsigned output : outputs) {
    const auto &field = definition.outputs[output];
    roots.push_back(field.wire);
    group.inputs.append(field.inputs.begin(), field.inputs.end());
  }
  auto work = wireClosure(definition, roots).count();
  if (work > groupWorkRemaining[index])
    return std::optional<unsigned>();
  groupWorkRemaining[index] -= work;
  llvm::sort(group.inputs);
  group.inputs.erase(std::unique(group.inputs.begin(), group.inputs.end()), group.inputs.end());
  if (reuseKnownness) {
    // Build the native body and its exact scalar frontier together.
    llvm::raw_string_ostream body(group.nativeBody);
    if (failed(emitKnownOutputGroup(body, definition, group, roots, &group.checkedInputs)))
      return failure();
  }
  groups.push_back(std::move(group));
  return std::optional<unsigned>(groups.size() - 1);
}

FailureOr<bool> BehavioralEmitter::emitOutputGroup(
    raw_ostream &out, const gfir::StructuredDefinition &definition,
    unsigned first, ArrayRef<unsigned> candidates, llvm::BitVector &emitted,
    StringRef instancePrefix, GroupKnownness *knownness,
    SmallVectorImpl<CaptureGraphStep> *schedule, bool useWindow) {
  const auto &initial = definition.wires[first];
  if (!initial.call)
    return false;
  const auto &call = *initial.call;
  const auto &child = program.definitions[call.definition];
  const bool clocked = isClocked(child);
  if (child.hasChecks() || !child.inputAvailability.empty())
    return false;
  const auto &initialOutput = child.outputs[call.output];
  llvm::BitVector sharedWork;
  if (clocked) {
    // Keep alternate evaluation schedules and routed state on their existing
    // getters. The pure-wire proof reads only committed storage, total
    // computations and the recursively approved child/FIFO views.
    auto routedState = [](const gfir::StructuredDefinition &module) {
      return !module.childStates.empty() || !module.incomingStates.empty() ||
             (module.clocked && !module.clocked->childMethodCalls.empty());
    };
    if (observedReplay || useWindow || routedState(definition) || routedState(child) ||
        !pureWires[call.definition].test(initialOutput.wire))
      return false;
    sharedWork = wireClosure(child, {initialOutput.wire});
    for (unsigned index : sharedWork.set_bits()) {
      const auto &wire = child.wires[index];
      auto *op = wire.endpoint.value.getDefiningOp();
      // Sharing a leaf or a projection alone does not save a computation.
      if (isa<BlockArgument>(wire.endpoint.value) || wire.state ||
          isa_and_nonnull<ac::BitsConstantOp, ac::BitsConstant4Op,
                          ac::StructCreateOp, ac::StructGetOp, ac::BitsExtractOp>(op))
        sharedWork.reset(index);
    }
    if (sharedWork.none())
      return false;
  }
  SmallVector<unsigned> members;
  SmallVector<unsigned> outputs;
  std::map<unsigned, unsigned> frontier;
  for (unsigned index : candidates) {
    if (emitted.test(index))
      continue;
    const auto &wire = definition.wires[index];
    if (!wire.call || wire.call->receiver != call.receiver || wire.call->definition != call.definition)
      continue;
    const auto &output = child.outputs[wire.call->output];
    if (output.requiresPreparation || output.inputs.size() != wire.dependencies.size() ||
        !llvm::all_of(wire.dependencies, [&](unsigned input) { return emitted.test(input); }))
      continue;
    if (clocked) {
      // Preserve this invocation's original ordered signature and actual SSA
      // leaves, including any producer value already prepared at this point.
      // Availability companions and snapshot aliases keep ordinary emission.
      if (wire.endpoint.value.getDefiningOp() != initial.endpoint.value.getDefiningOp() ||
          !llvm::equal(output.inputs, initialOutput.inputs) ||
          !llvm::equal(wire.dependencies, initial.dependencies) ||
          snapshotFields[call.definition].contains(wire.call->output) ||
          !pureWires[call.definition].test(output.wire) ||
          (!definition.wireAvailability.empty() &&
           !definition.wireAvailability[index].empty()))
        continue;
      auto closure = wireClosure(child, {output.wire});
      closure &= sharedWork;
      if (closure.none())
        continue;
    }
    // Actual SSA bindings, rather than port names or declaration order, own
    // the union frontier. Different invocation bindings must remain separate.
    for (auto [input, actual] : llvm::zip(output.inputs, wire.dependencies)) {
      auto [found, inserted] = frontier.emplace(input, actual);
      if (!inserted && found->second != actual)
        return false;
    }
    members.push_back(index);
    outputs.push_back(wire.call->output);
  }
  llvm::sort(outputs);
  outputs.erase(std::unique(outputs.begin(), outputs.end()), outputs.end());
  if (outputs.size() < 2 || !llvm::is_contained(members, first))
    return false;
  auto ordinal = internOutputGroup(call.definition, outputs, !clocked && knownness != nullptr);
  if (failed(ordinal))
    return failure();
  if (!*ordinal)
    return false;
  const auto &strategy = outputGroups[call.definition][**ordinal];
  auto member = instanceName(call.receiver);
  if (failed(member))
    return failure();
  std::map<unsigned, unsigned> bindings;
  for (unsigned index : members)
    bindings.try_emplace(definition.wires[index].call->output, index);
  SmallVector<std::string> results, arguments;
  for (unsigned output : outputs)
    results.push_back(wireName(bindings.at(output)));
  for (unsigned input : strategy.inputs)
    arguments.push_back(wireName(frontier.at(input)));
  if (!strategy.checkedInputs.empty()) {
    // Each proof belongs to an actual SSA leaf in this evaluation. A native
    // predecessor established known masks for all its results. A predecessor
    // that took the four-state path only supplies its value, so check the mask.
    SmallVector<std::string> known;
    for (unsigned input : strategy.checkedInputs) {
      unsigned actual = frontier.at(input);
      while (auto source = forwardedBits(definition, actual)) {
        if (!emitted.test(*source))
          break;
        actual = *source;
      }
      auto name = inputKnownName(actual);
      if (knownness->checked.insert(actual).second) {
        out << "    const bool " << name << " = ";
        if (auto prior = knownness->nativeResults.find(actual);
            prior != knownness->nativeResults.end())
          out << resultKnownName(prior->second) << " || ";
        out << wireName(actual) << ".isFullyKnown();\n";
      }
      if (!llvm::is_contained(known, name))
        known.push_back(std::move(name));
    }
    arguments.push_back(join(known, " && "));
    results.push_back(resultKnownName(first));
  }
  out << "    const auto [" << join(results, ", ") << "] = ";
  if (useWindow) {
    out << "pyc_active_window ? " << moduleName(call.definition) << "::"
        << outputGroupType(**ordinal) << '{';
    llvm::interleaveComma(outputs, out, [&](unsigned result) {
      out << "pyc_active_window->" << wireName(bindings.at(result));
    });
    if (!strategy.checkedInputs.empty())
      out << ", false";
    out << "} : ";
  }
  out << instancePrefix << *member << '.' << outputGroupName(**ordinal)
      << '(' << join(arguments, ", ") << ");\n";
  for (unsigned index : members) {
    unsigned original = bindings.at(definition.wires[index].call->output);
    if (index != original)
      out << "    const auto &" << wireName(index) << " = " << wireName(original) << ";\n";
    if (!strategy.checkedInputs.empty())
      knownness->nativeResults.try_emplace(index, first);
    emitted.set(index);
  }
  if (schedule) {
    BoundOutputGroup binding{call.definition, **ordinal, call.receiver, {}, std::move(members)};
    for (unsigned input : strategy.inputs)
      binding.inputs.push_back(frontier.at(input));
    schedule->push_back({first, std::move(binding)});
  }
  return true;
}

FailureOr<bool> BehavioralEmitter::emitKnownOutputGroup(
    raw_ostream &out, const gfir::StructuredDefinition &definition,
    const OutputGroup &group, ArrayRef<unsigned> roots,
    SmallVectorImpl<unsigned> *checkedInputs,
    SmallVectorImpl<unsigned> *nativeTables, bool scalarResult,
    std::optional<ArrayRef<std::string>> portNames) {
  auto inputField = [&](unsigned index) {
    if (!portNames) return wireName(index);
    auto arg = cast<BlockArgument>(definition.wires[index].endpoint.value);
    return (*portNames)[arg.getArgNumber()];
  };
  auto forwarded = [&](unsigned index) {
    auto bits = forwardedBits(definition, index);
    return bits ? bits : forwardedTable(definition, index);
  };
  auto needed = wireClosure(definition, roots, [&](unsigned index, unsigned input) {
    auto source = forwarded(index);
    return source && *source != input;
  });
  for (unsigned root : roots)
    if (!isa<ac::BitsType>(definition.wires[root].type) ||
        definition.wires[root].width > 64)
      return false;
  auto leaf = [&](Value value) -> std::optional<unsigned> {
    auto found = definition.valueWires.find(value);
    if (found == definition.valueWires.end() || found->second.size() != 1)
      return std::nullopt;
    return found->second.front();
  };
  auto tablePort = [&](unsigned index) -> std::optional<unsigned> {
    for (unsigned depth = 0; depth < definition.wires.size(); ++depth) {
      if (isa<BlockArgument>(definition.wires[index].endpoint.value))
        return index;
      auto source = forwardedTable(definition, index);
      if (!source)
        return std::nullopt;
      index = *source;
    }
    return std::nullopt;
  };
  struct TableRead {
    unsigned table, key;
    uint64_t checkedSize;
    bool range;
  };
  llvm::DenseMap<unsigned, TableRead> tableReads;
  SmallVector<unsigned> origins(definition.wires.size()), uses(definition.wires.size());
  SmallVector<unsigned> inputs, operations, tables;
  bool readsRows = false;
  for (unsigned index : definition.order) {
    if (!needed.test(index))
      continue;
    const auto &wire = definition.wires[index];
    origins[index] = index;
    if (auto source = forwarded(index)) {
      origins[index] = origins[*source];
      continue;
    }
    if (isa<ac::TableType>(wire.type)) {
      if (scalarResult || !isa<BlockArgument>(wire.endpoint.value) ||
          !llvm::is_contained(group.inputs, index))
        return false;
      tables.push_back(index);
      continue;
    }
    if (!isa<ac::BitsType>(wire.type) || wire.width > 64)
      return false;
    if (isa<BlockArgument>(wire.endpoint.value)) {
      if (!llvm::is_contained(group.inputs, index))
        return false;
      inputs.push_back(index);
    } else {
      auto *op = wire.endpoint.value.getDefiningOp();
      if (auto get = dyn_cast_or_null<ac::TableGetOp>(op)) {
        auto table = cast<ac::TableType>(get.getInput().getType());
        auto source = leaf(get.getInput()), key = leaf(get.getIndex());
        auto size = analysis.getTableSize(table, {}, get);
        auto keyWidth = analysis.getPackedWidth(get.getIndex().getType(), {}, get);
        auto elementWidth = analysis.getPackedWidth(table.getElementType(), {}, get);
        if (table.getShape().size() != 1 || !isa<ac::BitsType>(table.getElementType()) ||
            !source || !key || !tablePort(*source) || failed(size) ||
            failed(keyWidth) || *keyWidth == 0 || *keyWidth > 64 ||
            failed(elementWidth) || *elementWidth == 0 || *elementWidth > 64)
          return false;
        bool range = cast<OpResult>(wire.endpoint.value).getResultNumber() == 1;
        bool needsBound = *keyWidth == 64 || (uint64_t{1} << *keyWidth) > *size;
        if (needsBound && !portNames)
          return false;
        tableReads.try_emplace(index, TableRead{*source, *key, needsBound ? *size : 0, range});
        readsRows |= !range;
      } else if (!op || !isNativeScalar(*op, /*allowShifts=*/true)) {
        return false;
      }
      operations.push_back(index);
      for (unsigned input : wire.dependencies)
        ++uses[origins[input]];
    }
  }
  // Small singleton bridges already have a caller-side knownness check.
  // Keep their inlined closure smaller than an ordinary output group.
  if (!portNames && (scalarResult ? operations.size() > minScalarOperations
                                 : inputs.empty() || operations.size() < minScalarOperations))
    return false;
  for (unsigned root : roots)
    ++uses[origins[root]];

  if (scalarResult) {
    checkedInputs->append(inputs.begin(), inputs.end());
  } else if (nativeTables) {
    checkedInputs->append(inputs.begin(), inputs.end());
    nativeTables->append(tables.begin(), tables.end());
  } else if (checkedInputs) {
    checkedInputs->append(inputs.begin(), inputs.end());
    out << "    if (pyc_inputs_known) {\n";
  } else {
    SmallVector<std::string> known;
    for (unsigned input : inputs)
      known.push_back(wireName(input) + ".isFullyKnown()");
    out << "    if (" << join(known, " &&\n        ") << ") {\n";
  }
  if (readsRows && !nativeTables)
    out << "      do {\n";
  SmallVector<std::string> expressions(definition.wires.size());
  for (unsigned input : inputs) {
    if (scalarResult) {
      expressions[input] = wireName(input);
      continue;
    }
    expressions[input] = "pyc_native_" + std::to_string(input);
    out << "      const auto " << expressions[input] << " = ";
    if (portNames)
      out << "pyc_behavior::limitBits<" << definition.wires[input].width
          << ">(pyc_inputs." << inputField(input) << ')';
    else if (nativeTables)
      out << "static_cast<std::uint64_t>(pyc_inputs." << wireName(input) << ')';
    else
      out << wireName(input) << ".value().value()";
    out << ";\n";
  }
  for (unsigned index : operations) {
    const auto &wire = definition.wires[index];
    if (auto read = tableReads.find(index); read != tableReads.end()) {
      const auto &key = expressions[origins[read->second.key]];
      std::string inRange = read->second.checkedSize
          ? "(" + key + " < " + std::to_string(read->second.checkedSize) + "ULL)" : "1ULL";
      if (read->second.range) {
        expressions[index] = "std::uint64_t(" + inRange + ")";
      } else {
        auto row = "pyc_row_" + std::to_string(index);
        if (read->second.checkedSize)
          out << "      if (!" << inRange << ") return false;\n";
        out << "      const auto &" << row << " = ";
        if (nativeTables)
          out << "pyc_inputs.";
        out << inputField(origins[read->second.table]) << ".element("
            << expressions[origins[read->second.key]] << ");\n"
            << "      if (!" << row << ".isFullyKnown()) "
            << (nativeTables ? "return false" : "break") << ";\n";
        expressions[index] = "pyc_native_" + std::to_string(index);
        out << "      const auto " << expressions[index] << " = "
            << row << ".value().value();\n";
      }
      continue;
    }
    SmallVector<std::string> operands;
    for (unsigned input : wire.dependencies)
      operands.push_back(expressions[origins[input]]);
    auto expression = nativeScalarExpression(*wire.endpoint.value.getDefiningOp(),
                                             wire.width, operands);
    if (failed(expression))
      return failure();
    *expression = "pyc_behavior::limitBits<" + std::to_string(wire.width) + ">(" +
                  *expression + ")";
    // Exclusive scalar work can stay in a select arm. Bound each substitution
    // so long dependency chains do not become deeply nested C++ expressions.
    if (uses[index] == 1 && expression->size() <= 512) {
      expressions[index] = std::move(*expression);
      continue;
    }
    expressions[index] = "pyc_native_" + std::to_string(index);
    out << "      const auto " << expressions[index] << " = " << *expression << ";\n";
  }
  if (scalarResult) {
    auto root = roots.front();
    out << "        return static_cast<" << nativeInteger(definition.wires[root].width)
        << ">(" << expressions[origins[root]] << ");\n";
    return true;
  }
  SmallVector<std::string> results;
  for (unsigned root : roots) {
    unsigned width = definition.wires[root].width;
    if (nativeTables)
      results.push_back("static_cast<" + nativeInteger(width).str() + ">(" +
                        expressions[origins[root]] + ")");
    else
      results.push_back(carrier(width) + "::known(gfsim::Bits<" + std::to_string(width) +
                        ">{" + expressions[origins[root]] + "})");
  }
  if (nativeTables) {
    out << "      pyc_results = {" << join(results, ", ") << "};\n"
        << "      return true;\n";
    return true;
  }
  if (checkedInputs)
    results.push_back("true");
  out << "      return {" << join(results, ", ") << "};\n";
  if (readsRows)
    out << "      } while (false);\n";
  out << "    }\n";
  return true;
}

#include "BehavioralNativeGroups.inc"

LogicalResult BehavioralEmitter::planNativeOutputInlining() {
  // The memoized parent has multiple native calls, so its prepare is
  // out-of-line. Include a definition only where that source can use it.
  if (inlineRootWork(program))
    return success();
  constexpr std::size_t maxBytesPerCaller = 256 * 1024;
  llvm::StringMap<std::size_t> bytesUsed;
  for (auto [index, entries] : llvm::enumerate(outputGroups)) {
    for (auto &output : entries) {
      auto *native = output.nativeEntry.get();
      if (!native || native->callSites != 1)
        continue;
      auto caller = getGroup(native->soleCaller);
      auto owner = getGroup(program.definitions[index].module);
      if (failed(caller) || failed(owner))
        return failure();
      auto &used = bytesUsed[(*caller)->sourcePath];
      if (native->body.size() > maxBytesPerCaller - used)
        continue;
      used += native->body.size();
      native->inlineBody = true;
      if (*caller == *owner)
        continue;
      auto include = "#include \"" + (*owner)->headerPath + "\"\n";
      if (!StringRef((*caller)->source).contains(include))
        (*caller)->source.insert(0, include);
    }
  }
  return success();
}

LogicalResult BehavioralEmitter::emitOutputGroupBody(unsigned index,
                                                    unsigned ordinal) {
  const auto &definition = program.definitions[index];
  auto group = getGroup(definition.module);
  if (failed(group))
    return failure();
  llvm::raw_string_ostream out((*group)->source);
  bool groupSelects = !isClocked(definition) &&
      llvm::none_of(definition.wires, [](const gfir::StructuredWire &wire) {
        return wire.call.has_value();
      });
  const auto &outputs = outputGroups[index][ordinal];
  groupSignature(out, definition, tableWireTypes, outputs, ordinal,
                 moduleName(index) + "::");
  out << " {\n";
  SmallVector<unsigned> roots;
  SmallVector<std::string> values;
  for (unsigned output : outputs.outputs) {
    unsigned wire = definition.outputs[output].wire;
    roots.push_back(wire);
    values.push_back(wireName(wire));
  }
  bool specialized = !outputs.checkedInputs.empty();
  if (specialized) {
    out << outputs.nativeBody;
  } else if (groupSelects) {
    auto strategy = emitKnownOutputGroup(out, definition, outputs, roots);
    if (failed(strategy))
      return failure();
    specialized = *strategy;
  }
  if (specialized)
    out << "    return pyc_behavior::evaluateFourState([&]() -> "
        << outputGroupType(ordinal) << " {\n";
  if (failed(emitWires(out, definition, roots, {}, groupSelects)))
    return failure();
  out << "    return {" << join(values, ", ") << "};\n";
  if (specialized)
    out << "    });\n";
  out << "}\n";
  if (const auto *native = outputs.nativeEntry.get()) {
    llvm::raw_string_ostream body(native->inlineBody ? (*group)->header : (*group)->source);
    if (native->inlineBody)
      body << nativeInlineAttribute << "inline ";
    body << "bool " << moduleName(index) << "::" << outputGroupName(ordinal)
         << "_known(const " << nativeGroupInput(ordinal) << " &pyc_inputs, "
         << nativeGroupResult(ordinal) << " &pyc_results) const {\n"
         << native->body << "}\n";
  }
  return success();
}

LogicalResult BehavioralEmitter::emitOutputCallables() {
  SmallVector<llvm::BitVector> emittedOutputs;
  SmallVector<unsigned> nextGroup(program.definitions.size());
  for (const auto &definition : program.definitions)
    emittedOutputs.emplace_back(definition.outputs.size());
  bool pending = true;
  while (pending) {
    pending = false;
    // Preserve the old singleton traversal order among reached callables. A
    // body's actual grouped/fallback choices may discover more singletons.
    bool foundOutput;
    do {
      foundOutput = false;
      for (unsigned index = 0; index < program.definitions.size(); ++index) {
        for (unsigned result = 0; result < usedOutputs[index].size(); ++result) {
          if (!usedOutputs[index].test(result) || emittedOutputs[index].test(result))
            continue;
          auto group = getGroup(program.definitions[index].module);
          if (failed(group))
            return failure();
          llvm::raw_string_ostream out((*group)->source);
          if (failed(emitOutput(out, index, result)))
            return failure();
          emittedOutputs[index].set(result);
          foundOutput = pending = true;
        }
      }
    } while (foundOutput);
    // Definitions are callee-before-caller. Descending discovery allows each
    // scheduled group to register nested groups before its child is emitted.
    for (unsigned index = program.definitions.size(); index-- != 0;) {
      for (unsigned &ordinal = nextGroup[index];
           ordinal < outputGroups[index].size(); ++ordinal) {
        if (failed(emitOutputGroupBody(index, ordinal)))
          return failure();
        pending = true;
      }
    }
  }
  return success();
}
