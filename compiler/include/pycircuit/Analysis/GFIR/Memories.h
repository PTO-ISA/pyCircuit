// SPDX-License-Identifier: BSD-3-Clause
#ifndef PYCIRCUIT_ANALYSIS_GFIR_MEMORIES_H
#define PYCIRCUIT_ANALYSIS_GFIR_MEMORIES_H

#include "pycircuit/Analysis/GFIR/Transactions.h"

namespace acir::gfir {

enum class StructuredMemoryAccess { Request, Result, Write, Read };

/// One physical sync_mem. Lists contain indices into MemoryAnalysis::accesses.
/// Results observe the committed response without claiming a request port.
struct BoundMemory {
  ResourceKey resource;
  unsigned memory; // StructuredClocked::memories in the owner's definition.
  std::vector<unsigned> requests, writes, results;
  unsigned requestCapacity = 0, writeCapacity = 0;
};

struct MemoryAccess {
  unsigned memory; // MemoryAnalysis::memories.
  unsigned transaction, step; // BoundTransaction and its ordered effect.
  StructuredMemoryAccess kind;
  unsigned port;
  analysis::Conditions::Id condition;
  bool mayRepeat;
};

struct MemoryAnalysis {
  std::vector<BoundMemory> memories;
  std::vector<MemoryAccess> accesses;
  uint64_t comparisons = 0;
};

} // namespace acir::gfir
#endif
