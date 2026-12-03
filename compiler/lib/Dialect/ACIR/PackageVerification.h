#ifndef PYCIRCUIT_PACKAGE_VERIFICATION_H
#define PYCIRCUIT_PACKAGE_VERIFICATION_H

#include "mlir/Support/LogicalResult.h"
#include "llvm/ADT/StringRef.h"
#include <cstdint>
#include <functional>

namespace mlir {
class Operation;
}
namespace acir::ac {
class HardwareAnalysis;
}

namespace acir::ac::detail {
/// Stage policy for the shared bounded package-check pipeline. The policy
/// changes admission, not the source-check builder's ordering or lifetime.
struct PackageStagePolicy {
  /// Routed ordinary module imports require ac.external_contract.
  bool requireExternalContract;
  /// Final hardware requires an implementation for ordinary imports.
  bool requireImplementedImports;
  /// Final hardware rejects unlowered transactions (envelope gate).
  bool rejectUnloweredTransactions;
  /// Routed source-check planning admits a declared ordinary external
  /// combinational module without an executable provider body.
  bool combinationalExternalAdmission;
  static const PackageStagePolicy &hardware();
};

mlir::LogicalResult
verifyHardwarePackageStage(const HardwareAnalysis &analysis);
mlir::LogicalResult
verifyHardwarePackageEnvelope(
    const HardwareAnalysis &analysis, const PackageStagePolicy &policy,
    const std::function<mlir::LogicalResult(uint64_t, mlir::Operation *)> &debit);
} // namespace acir::ac::detail
#endif
