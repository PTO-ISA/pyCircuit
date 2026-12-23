#ifndef PYCIRCUIT_GFIRTOCPP_WORKPARTITION_H
#define PYCIRCUIT_GFIRTOCPP_WORKPARTITION_H

#include "llvm/ADT/ArrayRef.h"
#include <optional>
#include <vector>

namespace acir::gfir_to_cpp {
enum class MergePolicy { NoMerge, LinearChain };

// Neighbors count distinct transactions, not the number of resource reasons.
struct WorkNode {
  unsigned owner;
  unsigned predecessors = 0;
  std::vector<unsigned> successors;
};

// For each node, the next member of its proposed group, if any. The
// scheduling layer can add cuts without ever having to reschedule a Rule.
std::vector<std::optional<unsigned>>
partitionWork(llvm::ArrayRef<WorkNode> nodes, MergePolicy policy);
} // namespace acir::gfir_to_cpp
#endif
