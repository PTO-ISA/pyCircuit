// SPDX-License-Identifier: BSD-3-Clause
#include "Target/GFIRToCpp/Emit/EmitTables.h"
#include "Target/GFIRToCpp/Emit/EmitValues.h"
#include "Target/GFIRToCpp/Support/CppSupport.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/Support/raw_ostream.h"

using namespace mlir;
namespace acir::gfir_to_cpp {

static bool usesIndices(Operation *op) {
  return isa<ac::TableViewOp, ac::TableMapOp, ac::TableReadOp, ac::TableGetOp>(op);
}

bool indexedView(Operation *op) {
  return isa<ac::TableViewOp>(op) && llvm::all_of(op->getUsers(), usesIndices);
}

Value tableSource(Operation *consumer, Value value) {
  if (!usesIndices(consumer))
    return value;
  while (auto view = value.getDefiningOp<ac::TableViewOp>())
    value = view.getInput();
  return value;
}

namespace {

// Walk a chain from the consumer towards the original producer. The GFIR
// proof has already normalized signed rotations and static slice parameters.
FailureOr<std::string> sourceIndex(const TypedPlan &plan, Value table,
                                   std::string index) {
  while (auto view = table.getDefiningOp<ac::TableViewOp>()) {
    auto found = plan.program.tables.views.find(view);
    if (found == plan.program.tables.views.end())
      return view.emitOpError("missing a verified rank-one view transform");
    auto [offset, stride, wrap] = found->second;
    if (stride != 1)
      index = "(" + index + " * " + std::to_string(stride) + "ULL)";
    if (offset)
      index = "(" + index + " + " + std::to_string(offset) + "ULL)";
    if (wrap)
      index = "(" + index + " % " + std::to_string(wrap) + "ULL)";
    table = view.getInput();
  }
  return index;
}

// Only scalar SSA values reaching this result belong to its loop. In
// particular a second result cannot force an unrelated unavailable capture.
FailureOr<std::string> mapExpression(const TypedPlan &plan, ac::TableMapOp map,
                                      OpResult result, ArrayRef<std::string> args) {
  Block &body = map.getBody().front();
  Value row = body.getTerminator()->getOperand(result.getResultNumber());
  llvm::DenseSet<Value> live;
  SmallVector<Value> stack{row};
  while (!stack.empty()) {
    auto value = stack.pop_back_val();
    if (!live.insert(value).second)
      continue;
    if (auto *op = value.getDefiningOp())
      llvm::append_range(stack, op->getOperands());
  }

  llvm::DenseMap<Value, std::string> names;
  std::vector<std::string> parameters, arguments;
  std::string code;
  llvm::raw_string_ostream loop(code);
  auto ordinal = body.getArgument(0);
  if (live.contains(ordinal)) {
    loop << "            const auto pyc_ordinal = " << plan.type(ordinal.getType())
         << "(pyc_i);\n";
    names[ordinal] = "pyc_ordinal";
  }
  for (auto [i, input] : llvm::enumerate(map->getOperands())) {
    auto arg = body.getArgument(i + 1);
    if (!live.contains(arg))
      continue;
    auto name = "pyc_arg" + std::to_string(i);
    parameters.push_back("const auto& " + name);
    arguments.push_back(args[i]);
    if (i < map.getTables().size()) {
      auto index = sourceIndex(plan, input, "pyc_i");
      if (failed(index))
        return failure();
      auto local = "pyc_row" + std::to_string(i);
      loop << "            const auto " << local << " = " << name << ".read("
           << *index << ");\n";
      name = local;
    }
    names[arg] = name;
  }
  unsigned next = 0;
  for (Operation &op : body.without_terminator()) {
    for (auto output : op.getResults()) {
      if (!live.contains(output))
        continue;
      std::vector<std::string> operands;
      for (Value value : op.getOperands())
        operands.push_back(names.at(value));
      auto expr = typedExpression(plan, output, operands);
      if (failed(expr))
        return failure();
      if (isa<ac::TableGetOp>(op) && !output.getResultNumber()) {
        names[output] = *expr; // A later select may guard an out-of-range row.
        continue;
      }
      auto local = "pyc_v" + std::to_string(next++);
      loop << "            const auto " << local << " = " << *expr << ";\n";
      names[output] = local;
    }
  }
  loop << "            pyc_rows[pyc_i] = " << names.at(row) << ";\n";
  return "[](" + target::join(parameters, ", ") + ") {\n        " +
         plan.type(result.getType()) + " pyc_rows{};\n"
         "        for (::std::size_t pyc_i = 0; pyc_i < pyc_rows.size; ++pyc_i) {\n" +
         code + "        }\n        return pyc_rows;\n    }(" +
         target::join(arguments, ", ") + ")";
}

} // namespace

FailureOr<std::string> tableExpression(const TypedPlan &plan, OpResult result,
                                        ArrayRef<std::string> args) {
  auto *op = result.getOwner();
  const auto &cpp = plan.type(result.getType());
  if (isa<ac::TableCreateOp>(op))
    return cpp + "{{" + target::join(args, ", ") + "}}";
  if (isa<ac::TableSplatOp>(op))
    return cpp + "::splat(" + args[0] + ")";
  if (auto index = dyn_cast<ac::TableIndexOp>(op)) {
    std::string parameters = cpp + "::kWidth";
    for (Attribute dim : index.getShape()) {
      auto extent = literalInteger(dim);
      if (!extent || !*extent)
        return index.emitOpError("expected positive concrete Table index extents");
      parameters += ", " + std::to_string(*extent);
    }
    return "gfsim::tableIndex<" + parameters + ">(" + target::join(args, ", ") + ")";
  }
  if (auto map = dyn_cast<ac::TableMapOp>(op))
    return mapExpression(plan, map, result, args);
  if (isa<ac::TableViewOp>(op)) {
    auto index = sourceIndex(plan, result, "pyc_i");
    if (failed(index))
      return failure();
    return "[](const auto& pyc_input) {\n        " + cpp + " pyc_rows{};\n"
           "        for (::std::size_t pyc_i = 0; pyc_i < pyc_rows.size; ++pyc_i)\n"
           "            pyc_rows[pyc_i] = pyc_input.read(" + *index + ");\n"
           "        return pyc_rows;\n    }(" + args[0] + ")";
  }

  // Test the logical view's bounds before transforming the source index.
  auto input = op->getOperand(0);
  const auto &rows = plan.type(input.getType());
  if (result.getResultNumber() == 1)
    return "gfsim::Bits<1>(" + rows + "::inRange(" + args[1] + "))";
  if (!input.getDefiningOp<ac::TableViewOp>())
    return "pyc_model::row<" + rows + ">(" + args[0] + ", " + args[1] + ")";
  auto index = sourceIndex(plan, input, "pyc_index.value()");
  if (failed(index))
    return failure();
  return "[&](const auto& pyc_index) {\n"
         "        if (!" + rows + "::inRange(pyc_index))\n"
         "            throw ::std::out_of_range(\"two-state Table view read\");\n"
         "        return (" + args[0] + ").read(" + *index + ");\n"
         "    }(" + args[1] + ")";
}

} // namespace acir::gfir_to_cpp
