#include "Target/Common/EmitJson.h"

#include "llvm/Support/FormatVariadic.h"

#include <cstdint>
#include <utility>

namespace acir::target {

llvm::json::Object ownerJson(const SourceOwner &owner) {
  return llvm::json::Object{{"package", owner.package},
                            {"path", owner.path}};
}

void addReportedFields(llvm::json::Object &payload,
                       const EmitResult &result) {
  llvm::json::Array arguments;
  for (const auto &[kind, value] : result.entryArguments)
    arguments.emplace_back(
        llvm::json::Object{{"kind", kind}, {"value", value}});
  payload["entry"] = llvm::json::Object{
      {"definition", "@\"" + result.rootDefinition + "\""},
      {"arguments", std::move(arguments)}};
  if (result.rootSource)
    payload["entry_source"] = ownerJson(*result.rootSource);
  payload["reset_semantics"] = result.resetSemantics;
  payload["needs_four_state"] = result.needsFourState;
  llvm::json::Array samples;
  for (const std::string &row : result.systemSamples)
    samples.emplace_back(row);
  payload["system_samples"] = std::move(samples);
  payload["source_check_count"] =
      static_cast<std::int64_t>(result.sourceCheckCount);
  llvm::json::Array maps;
  for (const SourceMap &map : result.sourceMaps)
    maps.emplace_back(llvm::json::Object{{"source", ownerJson(map.owner)},
                                         {"path", map.path},
                                         {"text", map.text}});
  payload["source_maps"] = std::move(maps);
}

llvm::json::Object fileJson(const GeneratedFile &file) {
  llvm::json::Array definitions;
  for (const std::string &name : file.definitions)
    definitions.emplace_back(name);
  return llvm::json::Object{{"path", file.path},
                            {"kind", file.role},
                            {"definitions", std::move(definitions)},
                            {"text", file.text}};
}

llvm::json::Array sourceGroupsJson(const EmitResult &result) {
  llvm::json::Array groups;
  for (const SourceGroup &group : result.groups()) {
    llvm::json::Array files;
    for (unsigned index : group.files)
      files.emplace_back(fileJson(result.files()[index]));
    groups.emplace_back(llvm::json::Object{{"source", ownerJson(group.owner)},
                                           {"files", std::move(files)}});
  }
  return groups;
}

void writeEmitJson(const llvm::json::Value &payload, llvm::raw_ostream &out) {
  out << llvm::formatv("{0:2}\n", payload);
}

} // namespace acir::target
