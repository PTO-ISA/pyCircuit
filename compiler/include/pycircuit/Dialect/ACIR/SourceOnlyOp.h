#ifndef PYCIRCUIT_DIALECT_ACIR_SOURCEONLYOP_H
#define PYCIRCUIT_DIALECT_ACIR_SOURCEONLYOP_H

#include "mlir/IR/OpDefinition.h"

namespace acir::ac {

// An operation that may only belong to the Source ACIR vocabulary.
template <typename ConcreteType>
class SourceOnlyOpTrait
    : public mlir::OpTrait::TraitBase<ConcreteType, SourceOnlyOpTrait> {};

} // namespace acir::ac

namespace mlir::OpTrait::acir::ac {
// NativeOpTrait resolves trait names beneath mlir::OpTrait.
using ::acir::ac::SourceOnlyOpTrait;
} // namespace mlir::OpTrait::acir::ac

#endif // PYCIRCUIT_DIALECT_ACIR_SOURCEONLYOP_H
