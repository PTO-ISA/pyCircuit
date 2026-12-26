// SPDX-License-Identifier: BSD-3-Clause
#ifndef PYCIRCUIT_GFIRTOCPP_STATICLOOPPLAN_H
#define PYCIRCUIT_GFIRTOCPP_STATICLOOPPLAN_H

#include "llvm/ADT/DenseMap.h"
#include <string>

namespace mlir { class Operation; }
namespace acir::gfir { struct StructuredDefinition; }
namespace acir::gfir_to_cpp {
struct CppModel;

// The module and queue declarations each describe a single storage bank.
struct StaticLayout {
  struct Storage {
    std::string name;
    unsigned count;
  };
  llvm::DenseMap<mlir::Operation *, Storage> indexedQueues;
  llvm::DenseMap<mlir::Operation *, unsigned> queueIndex;
};

void planStaticStorage(CppModel &model, unsigned index,
                       const gfir::StructuredDefinition &def);

} // namespace acir::gfir_to_cpp
#endif
