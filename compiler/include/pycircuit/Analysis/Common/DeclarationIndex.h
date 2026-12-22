// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include "mlir/IR/Operation.h"
#include "mlir/IR/SymbolTable.h"
#include "llvm/ADT/StringMap.h"

namespace acir::analysis {

/// Borrow the declarations of one scope. Populate during the owner's existing
/// walk or as declarations are cloned. The owner validates duplicate symbols
/// and must rebuild the index when declarations are renamed or replaced.
class DeclarationIndex {
public:
  void add(mlir::Operation &op) {
    if (auto name = op.getAttrOfType<mlir::StringAttr>(
            mlir::SymbolTable::getSymbolAttrName()))
      symbols.try_emplace(name.getValue(), &op);
  }

  mlir::Operation *lookup(llvm::StringRef name) const {
    return symbols.lookup(name);
  }

  template <class Op> Op lookup(llvm::StringRef name) const {
    return mlir::dyn_cast_or_null<Op>(lookup(name));
  }

private:
  llvm::StringMap<mlir::Operation *> symbols;
};

} // namespace acir::analysis
