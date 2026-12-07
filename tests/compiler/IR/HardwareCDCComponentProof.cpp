#include "pycircuit/Conversion/GFIRToHWIR.h"
#include "pycircuit/Dialect/ACIR/ACIRDialect.h"
#include "pycircuit/Dialect/ACIR/ACIROps.h"
#include "pycircuit/Dialect/ACIR/HardwareCDC.h"
#include "pycircuit/Dialect/GFIR/GFIRDialect.h"

#include "mlir/IR/Builders.h"
#include "mlir/IR/Verifier.h"
#include "mlir/Parser/Parser.h"
#include "llvm/Support/raw_ostream.h"

using namespace mlir;
namespace ac = acir::ac;

namespace {

ac::CDCRefinementOp fifoWitness(ModuleOp module) {
  ac::CDCRefinementOp result;
  module.walk([&](ac::CDCRefinementOp witness) {
    if (witness.getLogicalKind() == "async_fifo")
      result = witness;
  });
  return result;
}

LogicalResult checkLaneEnable(ModuleOp module, ac::CDCRefinementOp witness) {
  ac::TableMapOp map;
  module.walk([&](ac::TableMapOp candidate) { map = candidate; });
  if (!map)
    return witness.emitOpError("fixture must have a lane enable Table.map");
  auto &body = map.getBody().front();
  auto yield = cast<ac::YieldOp>(body.back());
  if (body.getNumArguments() != 3 || yield->getNumOperands() != 1)
    return map.emitOpError("fixture must capture lane, address and push");

  // Forwarding push alone enables all lanes and remains valid native SSA.
  Value original = yield->getOperand(0);
  yield->setOperand(0, body.getArgument(2));
  if (failed(verify(module)))
    return yield.emitOpError("lane enable mutation is not valid native SSA");
  bool rejected = failed(ac::verifyHardwareCDCComponent(witness));
  yield->setOperand(0, original);
  if (!rejected)
    return yield.emitOpError("CDC verifier accepted an unmasked lane enable");
  return success();
}

LogicalResult checkMalformedForwardNode(ac::CDCRefinementOp witness) {
  Operation *forward = nullptr;
  for (auto &operation : *witness->getBlock()) {
    if (&operation == witness.getOperation())
      break;
    if (!isa<ac::InstanceOp>(operation) ||
        !operation.hasAttr("ac.cdc_component"))
      continue;
    for (Value input : operation.getOperands())
      if (auto producer = input.getDefiningOp<ac::BitsBinaryOp>();
          producer && producer->getBlock() == operation.getBlock() &&
          operation.isBeforeInBlock(producer) &&
          producer->isBeforeInBlock(witness)) {
        forward = producer;
        break;
      }
    if (forward)
      break;
  }
  if (!forward)
    return witness.emitOpError("fixture must have a forward storage input");

  // Leave the original value alive outside the witness and replace its slot
  // with a malformed node. Call the component checker without MLIR verifying
  // the zero-result operation first.
  OpBuilder builder(forward);
  OperationState malformed(forward->getLoc(), forward->getName());
  malformed.addAttributes(forward->getAttrs());
  malformed.addOperands(forward->getOperands());
  builder.create(malformed);
  forward->moveAfter(witness);
  if (succeeded(ac::verifyHardwareCDCComponent(witness)))
    return witness.emitOpError("CDC verifier accepted a malformed forward node");
  return success();
}

} // namespace

int main(int argc, char **argv) {
  if (argc != 2) {
    llvm::errs() << "expected a Structured GFIR fixture\n";
    return 2;
  }
  MLIRContext context;
  context.loadDialect<ac::ACIRDialect, acir::gfir::GFIRDialect>();
  auto source = parseSourceFile<ModuleOp>(argv[1], &context);
  if (!source)
    return 1;
  auto final = acir::detail::materializeStructuredHardware(*source);
  if (failed(final))
    return 1;
  auto witness = fifoWitness(**final);
  if (!witness || failed(ac::verifyHardwareCDCComponent(witness)) ||
      failed(checkLaneEnable(**final, witness)) ||
      failed(ac::verifyHardwareCDCComponent(witness)) ||
      failed(checkMalformedForwardNode(witness)))
    return 1;
  llvm::outs() << "rejected unmasked FIFO lanes and a malformed forward node\n";
  return 0;
}
