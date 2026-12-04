#ifndef ACIR_LIB_COMPILER_ARTIFACTDIGEST_H
#define ACIR_LIB_COMPILER_ARTIFACTDIGEST_H

#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/SHA256.h"

namespace acir::compiler {

inline std::string artifactSha256(llvm::StringRef bytes) {
  llvm::SHA256 hash;
  hash.update(bytes);
  return llvm::toHex(hash.final(), /*LowerCase=*/true);
}

} // namespace acir::compiler

#endif
