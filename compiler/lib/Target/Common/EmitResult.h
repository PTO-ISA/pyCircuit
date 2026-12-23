#ifndef PYCIRCUIT_TARGET_COMMON_EMITRESULT_H
#define PYCIRCUIT_TARGET_COMMON_EMITRESULT_H

#include "Dialect/ACIR/ACIRSourceContracts.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/Support/JSON.h"
#include "mlir/Support/LogicalResult.h"

#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace acir::target {

// The Python source that a generated file or the root definition comes from.
// A file the compiler invents, such as the support header or the driver, has
// none.
struct SourceOwner {
  std::string package;
  std::string path;
  bool operator==(const SourceOwner &other) const {
    return package == other.package && path == other.path;
  }
};

// One file of the emitted project. Its text is stored here once; every other
// relation, such as a source group or the compile order, names the file by its
// index in EmitResult.
struct GeneratedFile {
  // Below the output directory, with '/' separators.
  std::string path;
  // What the backend uses the file for, for example "header" or "source".
  // Common records the role and never interprets it.
  std::string role;
  std::string text;
  // The design definitions the file declares or implements.
  std::vector<std::string> definitions;
};

// The files of one Python source, in the order they were registered.
struct SourceGroup {
  SourceOwner owner;
  std::vector<unsigned> files;
};

// A source map file, reported the same way by every output format.
struct SourceMap {
  SourceOwner owner;
  std::string path;
  std::string text;
};

// What an emitter hands back to the tool: the files, how they group by
// source, the order a build compiles them in, and the facts every output
// format reports. An EmitResult can be moved but not copied.
class EmitResult {
public:
  // The definition the emitted project enters, spelled as the IR spells its
  // symbol, and the Python source that owns it.
  std::string rootDefinition;
  std::optional<SourceOwner> rootSource;
  // (kind, value) pairs in the order the root selects the definition.
  std::vector<std::pair<std::string, std::string>> entryArguments;

  // Registers one file under a Python source, or under none for a file the
  // compiler generates. Returns the file's index. A path that is not a plain
  // relative path, or that names a file registered before, is diagnosed.
  mlir::FailureOr<unsigned> addFile(GeneratedFile file,
                                    std::optional<SourceOwner> owner,
                                    ac::detail::EmitError emitError);
  // Adds a registered file to the end of the compile order.
  mlir::LogicalResult addCompileFile(unsigned index,
                                     ac::detail::EmitError emitError);
  // Checks every index and the compile order once the backend is done.
  mlir::LogicalResult validate(ac::detail::EmitError emitError) const;

  // Files with one role, in registration order.
  llvm::SmallVector<unsigned, 2> filesWithRole(llvm::StringRef role) const;
  // The files of one Python source, in registration order.
  llvm::ArrayRef<unsigned> filesOf(const SourceOwner &owner) const;

  const std::vector<GeneratedFile> &files() const { return files_; }
  const std::vector<SourceGroup> &groups() const { return groups_; }
  // Indices into files(), in the order a build compiles them.
  llvm::ArrayRef<unsigned> compileOrder() const { return compileOrder_; }

  // Reported by every output format.
  std::string resetSemantics = "strict";
  bool needsFourState = false;
  std::vector<std::string> systemSamples;
  unsigned sourceCheckCount = 0;
  std::vector<SourceMap> sourceMaps;

  // Values only the backend understands, by name. Common carries them and
  // never reads one.
  std::map<std::string, llvm::json::Value> extras;

private:
  std::vector<GeneratedFile> files_;
  std::vector<SourceGroup> groups_;
  std::vector<unsigned> compileOrder_;
  llvm::StringMap<unsigned> groupIndex_;
  llvm::StringMap<llvm::SmallVector<unsigned, 1>> byRole_;
  llvm::StringSet<> paths_;
};

} // namespace acir::target

#endif
