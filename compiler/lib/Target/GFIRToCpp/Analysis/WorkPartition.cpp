#include "Target/GFIRToCpp/Analysis/WorkPartition.h"
#include "llvm/ADT/STLExtras.h"

namespace acir::gfir_to_cpp {
std::vector<std::optional<unsigned>>
partitionWork(llvm::ArrayRef<WorkNode> nodes, MergePolicy policy) {
  std::vector<std::optional<unsigned>> next(nodes.size());
  if (policy == MergePolicy::NoMerge)
    return next;
  for (auto [id, node] : llvm::enumerate(nodes)) {
    if (node.successors.size() != 1)
      continue;
    unsigned to = node.successors.front();
    if (nodes[to].predecessors == 1 && nodes[to].owner == node.owner)
      next[id] = to;
  }
  return next;
}
} // namespace acir::gfir_to_cpp
