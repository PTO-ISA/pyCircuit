// Preserve typed Linx operands and program order for the WSE deployment driver.
#include "PTO/IR/Linx/LinxDialect.h"
#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/IR/BuiltinOps.h"
#include "mlir/Parser/Parser.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/Support/JSON.h"

using namespace mlir;
using namespace mlir::pto::linx;

static LogicalResult describe(func::FuncOp func,
                              llvm::json::Object &functions) {
  // IDs are local to one function. GM arguments precede allocated local Tiles.
  llvm::DenseMap<Value, unsigned> ids;
  llvm::json::Array args, tiles, ops;
  for (BlockArgument arg : func.getArguments()) {
    auto view = cast<GMViewType>(arg.getType());
    ids.try_emplace(arg, arg.getArgNumber());
    args.push_back(llvm::json::Array{view.getRows(), view.getCols()});
  }
  for (Operation &op : func.getBody().front()) {
    if (auto alloc = dyn_cast<AllocTileOp>(op)) {
      auto tile = cast<TileBufType>(alloc.getTile().getType());
      if (tile.getLocation() != TileLocation::Local)
        return op.emitError("WSE injection requires a local Tile");
      ids.try_emplace(alloc.getTile(), ids.size());
      tiles.push_back(llvm::json::Object{
          {"shape", llvm::json::Array{tile.getRows(), tile.getCols()}},
          {"layout", stringifyTileLayout(tile.getLayout())}});
      continue;
    }
    if (isa<func::ReturnOp>(op))
      continue;
    if (!isa<TLoadOp, TStoreOp, TAddOp, TMatmulOp, TExpOp, TRowMaxOp, TRowSumOp,
             TRowExpandSubOp, TRowExpandDivOp>(op))
      return op.emitError("unsupported WSE operation");

    // These verified destination-style ops have exactly one trailing outs.
    llvm::json::Array inputs;
    for (Value input : op.getOperands().drop_back())
      inputs.push_back(ids.at(input));
    ops.push_back(llvm::json::Object{{"op", op.getName().stripDialect()},
                                     {"inputs", std::move(inputs)},
                                     {"out", ids.at(op.getOperands().back())}});
  }
  functions[func.getName()] = llvm::json::Object{{"args", std::move(args)},
                                                 {"tiles", std::move(tiles)},
                                                 {"ops", std::move(ops)}};
  return success();
}

int main(int argc, char **argv) {
  if (argc != 2) {
    llvm::errs() << "usage: linx-import FILE.pto\n";
    return 2;
  }
  DialectRegistry dialects;
  dialects.insert<PTODialect, func::FuncDialect>();
  MLIRContext context(dialects);
  auto module = parseSourceFile<ModuleOp>(argv[1], &context);
  if (!module || failed(verifyModule(*module)))
    return 1;

  llvm::json::Object functions;
  for (auto func : module->getOps<func::FuncOp>())
    if (failed(describe(func, functions)))
      return 1;
  llvm::outs() << llvm::json::Value(std::move(functions)) << '\n';
}
