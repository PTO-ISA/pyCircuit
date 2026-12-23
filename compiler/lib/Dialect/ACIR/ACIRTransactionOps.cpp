#include "ACIRSourceContracts.h"
#include "pycircuit/Dialect/ACIR/SourceIdentifier.h"
#include "pycircuit/Dialect/ACIR/SourceMethodAnalysis.h"
#include "llvm/ADT/STLExtras.h"

using namespace mlir;

namespace acir::ac {
Operation *detail::findUnloweredTransaction(Operation *root) {
  SmallVector<Operation *> pending;
  if (root)
    pending.push_back(root);
  while (!pending.empty()) {
    Operation *operation = pending.pop_back_val();
    if ((isa<InstanceOp>(operation) &&
         (operation->hasAttr("ac.source_unbound_push") ||
          operation->hasAttr("ac.source_unbound_pop") ||
          operation->hasAttr("ac.payload_constraint") ||
          operation->hasAttr("ac.reference_bindings"))) ||
        (isa<ModuleOp, ModuleImportOp>(operation) &&
         operation->hasAttr("ac.reference_parameters")))
      return operation;
    for (Region &region : llvm::reverse(operation->getRegions()))
      for (Block &block : llvm::reverse(region))
        for (Operation &child : llvm::reverse(block))
          pending.push_back(&child);
  }
  return nullptr;
}

LogicalResult detail::verifyNoUnloweredTransactions(Operation *root) {
  if (Operation *operation = findUnloweredTransaction(root))
    return operation->emitOpError() << "unlowered source transaction operation "
                                       "cannot cross the verified "
                                       "hardware boundary";
  return success();
}

// Validate the declaration-relative selector in historical import metadata.
LogicalResult verifySourceRelativeReceiver(DictionaryAttr receiver,
                                          Operation *site) {
  auto kind = receiver ? receiver.getAs<StringAttr>("receiver_kind") : StringAttr();
  auto depth = receiver ? receiver.getAs<IntegerAttr>("ancestor_depth") : IntegerAttr();
  auto path = receiver ? receiver.getAs<ArrayAttr>("instance_path") : ArrayAttr();
  if (!receiver || receiver.size() != 3 || !kind ||
      kind.getValue() != "reference" || !depth ||
      !depth.getType().isSignlessInteger(64) || depth.getInt() < 0 ||
      depth.getInt() > 128 || !path || path.size() > 128 ||
      path.size() + static_cast<uint64_t>(depth.getInt()) > 128)
    return site->emitOpError() << "relative receiver requires exactly receiver_kind = reference, nonnegative i64 ancestor_depth and a bounded child-name instance_path";
  if (depth.getInt() != 0 || path.size() > 1)
    return site->emitOpError() << "static instance reference cannot bypass lexical scope through ancestors, siblings or descendants";
  for (Attribute raw : path) {
    auto name = dyn_cast<StringAttr>(raw);
    if (!name)
      return site->emitOpError() << "relative receiver child path requires Python identifiers";
    if (failed(detail::verifyPythonAstIdentifier(
            name.getValue(), true, [&] { return site->emitOpError(); })))
      return failure();
  }
  return success();
}

} // namespace acir::ac
