#include "pycircuit/Dialect/SAC/SACDialect.h"
#include "pycircuit/Dialect/SAC/SACOps.h"

#define GET_OP_CLASSES
#include "pycircuit/Dialect/SAC/SACOps.cpp.inc"

#include "pycircuit/Dialect/SAC/SACDialect.cpp.inc"

using namespace mlir;

namespace acir::sac {

void SACDialect::initialize() {
  addOperations<
#define GET_OP_LIST
#include "pycircuit/Dialect/SAC/SACOps.cpp.inc"
      >();
}

} // namespace acir::sac
