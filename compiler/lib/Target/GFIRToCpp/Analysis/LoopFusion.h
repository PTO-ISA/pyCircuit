// SPDX-License-Identifier: BSD-3-Clause
#ifndef PYCIRCUIT_GFIRTOCPP_LOOPFUSION_H
#define PYCIRCUIT_GFIRTOCPP_LOOPFUSION_H

#include "pycircuit/Analysis/GFIR/IndexedSchedule.h"

namespace acir::gfir_to_cpp {
/// Optional C++ planning step. The input schedule must already be legal.
/// Keep recurrence groups intact and never move work across intervening groups.
void fuseAdjacentLoops(const gfir::IndexedGraph &graph,
                       gfir::IndexedSchedule &schedule,
                       std::span<const unsigned> representatives = {});
} // namespace acir::gfir_to_cpp
#endif
