#ifndef PYCIRCUIT_TARGET_COMMON_EMITJSON_H
#define PYCIRCUIT_TARGET_COMMON_EMITJSON_H

#include "Target/Common/EmitResult.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/raw_ostream.h"

namespace acir::target {

// {"package": …, "path": …}
llvm::json::Object ownerJson(const SourceOwner &owner);

// The fields every output format reports: entry, entry_source,
// reset_semantics, needs_four_state, system_samples, source_check_count and
// source_maps.
void addReportedFields(llvm::json::Object &payload, const EmitResult &result);

// One file of a source group: {"path", "kind", "definitions", "text"}. The
// kind is the file's role.
llvm::json::Object fileJson(const GeneratedFile &file);

// The module files of every Python source: [{"source": …, "files": […]}].
// A group lists its files in registration order.
llvm::json::Array sourceGroupsJson(const EmitResult &result);

// Writes one complete payload to the tool's output stream.
void writeEmitJson(const llvm::json::Value &payload, llvm::raw_ostream &out);

} // namespace acir::target

#endif
