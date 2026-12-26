#include "Target/GFIRToCpp/GFIRToCpp.h"

#include "Target/Common/EmitJson.h"
#include "Target/GFIRToCpp/Emit/Project.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Support/raw_ostream.h"

using namespace mlir;
using acir::target::EmitResult;
using acir::target::GeneratedFile;

namespace acir::gfir_to_cpp {
namespace {

// The one file of a role. A bundle of this backend always has each of them,
// so another count is an inconsistency of the backend, not of the input, and
// goes to standard error.
FailureOr<const GeneratedFile *> only(const EmitResult &result,
                                      llvm::StringRef role) {
  const auto found = result.filesWithRole(role);
  if (found.size() == 1)
    return &result.files()[found[0]];
  llvm::errs() << "pycircuit-emit: the emitted project holds " << found.size()
               << " " << role << " files, expected one\n";
  return failure();
}

} // namespace

// The headers of the system implementation, the Runtime's and the standard
// ones it uses. They come before the support header, here and in the
// single-file view: the support header states that no name of the design is
// a macro, which it knows of the macros included before it. The single-file
// view prints this text first and keeps no other angle include.
llvm::StringRef systemIncludes() {
  static const llvm::StringRef text =
      "#include <algorithm>\n"
      "#include <array>\n"
      "#include <iterator>\n"
      "#include <gfsim/ObservationSlot.h>\n"
      "#include <gfsim/SimModule.h>\n"
      "#include <gfsim/SimSystem.h>\n"
      "#include <gfsim/SystemRunner.h>\n"
      "\n"
      "#include <charconv>\n"
      "#include <cstdint>\n"
      "#include <iostream>\n"
      "#include <memory>\n"
      "#include <span>\n"
      "#include <stdexcept>\n"
      "#include <string>\n"
      "#include <string_view>\n"
      "#include <system_error>\n"
      "#include <vector>\n"
      "\n";
  return text;
}

FailureOr<llvm::json::Object>
buildGFIRCppJson(const EmitResult &result) {
  auto support = only(result, kSupport);
  auto systemHeader = only(result, kSystemHeader);
  auto systemSource = only(result, kSystemSource);
  auto driver = only(result, kSimulationMain);
  auto config = only(result, kConfig);
  if (failed(support) || failed(systemHeader) || failed(systemSource) ||
      failed(driver) || failed(config))
    return failure();
  llvm::json::Object payload;
  acir::target::addReportedFields(payload, result);
  // The backend's own facts: the layout, the root's C++ name and the files
  // the Python reader unpacks by role.
  payload["layout"] = result.extras.at("layout");
  payload["root_cpp_name"] = result.extras.at("root_cpp_name");
  payload["support_path"] = (*support)->path;
  payload["support_header"] = (*support)->text;
  payload["system_header_path"] = (*systemHeader)->path;
  payload["system_header"] = (*systemHeader)->text;
  payload["system_source_path"] = (*systemSource)->path;
  payload["system_source"] = (*systemSource)->text;
  payload["simulation_main"] = (*driver)->text;
  payload["simulation_config"] = (*config)->text;
  // Only module files have a Python source, so the system implementation is
  // in no group. The groups show where the files come from and are not an
  // order: a definition may share a source with one it instantiates and not
  // with another. The compile list is stated once, in the order the files
  // were registered, which is also the definition order of the single-file
  // view. A reader that builds the list follows it.
  payload["source_groups"] = acir::target::sourceGroupsJson(result);
  llvm::json::Array order;
  for (unsigned index : result.compileOrder())
    order.push_back(result.files()[index].path);
  payload["compile_order"] = std::move(order);
  return payload;
}

FailureOr<std::string> renderGFIRCppSource(const EmitResult &result) {
  auto support = only(result, kSupport);
  auto systemHeader = only(result, kSystemHeader);
  auto systemSource = only(result, kSystemSource);
  if (failed(support) || failed(systemHeader) || failed(systemSource))
    return failure();
  std::string text;
  llvm::raw_string_ostream out(text);
  // The files already follow the instance graph, so every class is complete
  // before the first use of its type. Quoted includes are unnecessary once
  // the files are concatenated. The library headers of the system
  // implementation come first, as they do in that file: the support header
  // states that no name of the design is a macro, and a macro that a later
  // include brings in would be missed. The support header keeps its two
  // includes, which follow them; every other file drops its angle includes,
  // which say nothing new.
  out << systemIncludes();
  auto append = [&out](llvm::StringRef source, bool keepIncludes) {
    llvm::SmallVector<llvm::StringRef> lines;
    source.split(lines, '\n', /*MaxSplit=*/-1, /*KeepEmpty=*/false);
    for (llvm::StringRef line : lines) {
      if (line == "#pragma once" || line.starts_with("#include \"") ||
          (!keepIncludes && line.starts_with("#include <")))
        continue;
      out << line << '\n';
    }
  };
  append((*support)->text, true);
  for (unsigned index : result.filesWithRole(kHeader))
    append(result.files()[index].text, false);
  append((*systemHeader)->text, false);
  for (unsigned index : result.filesWithRole(kSource))
    append(result.files()[index].text, false);
  append((*systemSource)->text, false);
  return text;
}

} // namespace acir::gfir_to_cpp
