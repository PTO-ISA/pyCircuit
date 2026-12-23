#ifndef PYCIRCUIT_TARGET_COMMON_METADATA_H
#define PYCIRCUIT_TARGET_COMMON_METADATA_H

#include "Target/Common/EmitResult.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/Support/JSON.h"
#include "mlir/IR/BuiltinAttributes.h"
#include "mlir/IR/Operation.h"
#include "mlir/Support/LogicalResult.h"

#include <array>
#include <cstdint>
#include <string>
#include <variant>
#include <vector>

namespace acir::target {

// An IR attribute that reports an observation or a check, as JSON: a string,
// a symbol, a boolean, an integer, or an array or dictionary of those. The text
// form is the same value serialized.
mlir::FailureOr<llvm::json::Value>
emissionMetadataValue(mlir::Attribute value, mlir::Operation *site);
mlir::FailureOr<std::string> emissionMetadataJson(mlir::Attribute value,
                                                  mlir::Operation *site);

// One row of the package's source sites: where the author wrote an
// observation.
struct SourceSite {
  // The Python file.
  SourceOwner source;
  // The definition that owns the row's Rule.
  std::string definition;
  // The authored path from that definition to the site: field names and
  // non-negative indexes.
  std::vector<std::variant<std::string, std::uint64_t>> path;
  // Start line, start column, end line and end column.
  std::array<std::uint64_t, 4> span{};
};

// Resolves the row that an effect names in its source_site: the source, the
// definition group and the row, as indexes into ac.source_sites. A row that
// carries an anchor or an expansion is refused rather than shortened. On
// failure *refusal says what is wrong with the row, in a phrase the caller
// diagnoses in its own words.
mlir::FailureOr<SourceSite> resolveSourceSite(mlir::ArrayAttr sourceSites,
                                             llvm::ArrayRef<int32_t> index,
                                             llvm::StringRef *refusal,
                                             bool assertion = false);

llvm::json::Object sourceSiteJson(const SourceSite &site);

} // namespace acir::target

#endif
