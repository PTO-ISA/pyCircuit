#ifndef PYCIRCUIT_TARGET_GFIRTOCPP_EMIT_PROJECT_H
#define PYCIRCUIT_TARGET_GFIRTOCPP_EMIT_PROJECT_H

#include "llvm/ADT/StringRef.h"

namespace acir::gfir_to_cpp {

// What the backend uses each file for. Common records the role and never
// reads it; the JSON mapping and the Python reader know "header" and
// "source" for the files of a source group.
inline constexpr llvm::StringRef kHeader = "header";
inline constexpr llvm::StringRef kSource = "source";
inline constexpr llvm::StringRef kSupport = "support";
inline constexpr llvm::StringRef kSystemHeader = "system-header";
inline constexpr llvm::StringRef kSystemSource = "system-source";
inline constexpr llvm::StringRef kSimulationMain = "simulation-main";
inline constexpr llvm::StringRef kConfig = "config";

// Shared by the root adapter and the single translation unit projection.
llvm::StringRef systemIncludes();

} // namespace acir::gfir_to_cpp

#endif
