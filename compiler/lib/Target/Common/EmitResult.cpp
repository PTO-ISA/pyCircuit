#include "Target/Common/EmitResult.h"

#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringExtras.h"

#include <utility>

using namespace mlir;

namespace acir::target {
namespace {

// A path below the output directory: no root or drive letter, no backslash,
// and no empty, "." or ".." component.
bool isPlainRelativePath(llvm::StringRef path) {
  if (path.empty() || path.front() == '/' || path.back() == '/' ||
      path.contains('\\') || path.contains('\0'))
    return false;
  if (path.size() >= 2 && llvm::isAlpha(path[0]) && path[1] == ':')
    return false;
  llvm::SmallVector<llvm::StringRef> parts;
  path.split(parts, '/', /*MaxSplit=*/-1, /*KeepEmpty=*/true);
  return llvm::none_of(parts, [](llvm::StringRef part) {
    return part.empty() || part == "." || part == "..";
  });
}

std::string groupKey(const SourceOwner &owner) {
  return owner.package + "\n" + owner.path;
}

} // namespace

FailureOr<unsigned> EmitResult::addFile(GeneratedFile file,
                                        std::optional<SourceOwner> owner,
                                        ac::detail::EmitError emitError) {
  if (!isPlainRelativePath(file.path))
    return emitError() << "generated file path is not a plain relative path: "
                       << file.path;
  if (file.role.empty())
    return emitError() << "generated file has no role: " << file.path;
  // Two paths that differ only in case are two files on one system and one
  // file on another, so neither is accepted.
  if (!paths_.insert(llvm::StringRef(file.path).lower()).second)
    return emitError() << "generated file path is registered twice: "
                       << file.path;
  const unsigned index = static_cast<unsigned>(files_.size());
  if (owner) {
    const std::string key = groupKey(*owner);
    auto group = groupIndex_.find(key);
    if (group == groupIndex_.end()) {
      groupIndex_[key] = static_cast<unsigned>(groups_.size());
      groups_.push_back({std::move(*owner), {}});
      group = groupIndex_.find(key);
    }
    groups_[group->getValue()].files.push_back(index);
  }
  byRole_[file.role].push_back(index);
  files_.push_back(std::move(file));
  return index;
}

LogicalResult EmitResult::addCompileFile(unsigned index,
                                         ac::detail::EmitError emitError) {
  if (index >= files_.size())
    return emitError() << "the compile order names file " << index
                       << " before it is registered";
  if (llvm::is_contained(compileOrder_, index))
    return emitError() << "the compile order names " << files_[index].path
                       << " twice";
  compileOrder_.push_back(index);
  return success();
}

LogicalResult EmitResult::validate(ac::detail::EmitError emitError) const {
  if (rootDefinition.empty())
    return emitError() << "emission names no root definition";
  for (const SourceGroup &group : groups_)
    if (group.files.empty())
      return emitError() << "source group has no file: " << group.owner.path;
  return success();
}

llvm::SmallVector<unsigned, 2>
EmitResult::filesWithRole(llvm::StringRef role) const {
  auto found = byRole_.find(role);
  if (found == byRole_.end())
    return {};
  return llvm::SmallVector<unsigned, 2>(found->getValue().begin(),
                                        found->getValue().end());
}

llvm::ArrayRef<unsigned>
EmitResult::filesOf(const SourceOwner &owner) const {
  auto found = groupIndex_.find(groupKey(owner));
  if (found == groupIndex_.end())
    return {};
  return groups_[found->getValue()].files;
}

} // namespace acir::target
