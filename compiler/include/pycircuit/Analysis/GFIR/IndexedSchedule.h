// SPDX-License-Identifier: BSD-3-Clause
#ifndef PYCIRCUIT_ANALYSIS_GFIR_INDEXEDSCHEDULE_H
#define PYCIRCUIT_ANALYSIS_GFIR_INDEXEDSCHEDULE_H

#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace acir::gfir {

/// Dependencies between construction sites. The caller interns a node for each
/// (instance group, Rule or Wire), after binding actuals and checking drivers.
/// A Method contributes edges to the caller's Rule. Only same-cycle inputs
/// belong here, e.g. downstream pop credit, never a push -> committed data edge.
struct IndexedGraph {
  struct Node {
    std::vector<unsigned> extents; // Outer to inner. A scalar has no axes.
    std::string name;              // Source location or path for diagnostics.
    // Row-major coordinates selected by a static branch, in increasing order.
    // Empty denotes a full domain. Use a zero extent for a zero-trip site.
    std::vector<unsigned> active;
    bool barrier = false; // Observable order that must span all iterations.
  };
  struct Edge {
    unsigned from, to;
    // Empty means same index, or broadcast/reduction for one scalar end.
    // Otherwise producer = consumer + offset, restricted to the intersection
    // of the two domains. Boundary drivers are checked by endpoint binding.
    std::vector<int64_t> offset;
    // Explicit index expressions can relate different shapes (e.g. grid to
    // flat). Retain their actual row-major pairs on one edge per site pair.
    std::vector<std::pair<unsigned, unsigned>> coordinates;

    bool isPointwise() const;
  };

  std::vector<Node> nodes;
  std::vector<Edge> edges;

  unsigned addNode(std::vector<unsigned> extents, std::string name = {},
                   std::vector<unsigned> active = {});
  void addEdge(unsigned from, unsigned to, std::vector<int64_t> offset = {});
  void addMapping(unsigned from, unsigned to, unsigned producerIndex,
                  unsigned consumerIndex);

  struct Dependencies {
    std::vector<unsigned> live;
    std::vector<std::vector<unsigned>> inputs, users; // edge IDs by node
  };
  /// Validate domains and retain only edges between active coordinates.
  bool index(Dependencies &result, std::string &error) const;
  std::string describe(unsigned id) const;
  std::string describe(const Edge &edge) const;

private:
  std::map<std::pair<unsigned, unsigned>, unsigned> mappings;
};

enum class LoopDirection { Independent, Forward, Reverse };

struct LoopAxis {
  unsigned extent;
  LoopDirection direction = LoopDirection::Independent;
};

/// Node IDs retain their own source axes and branch masks. Equal extents do
/// not imply equal origins. For each coordinate execute the body in order,
/// skipping nodes outside their selected coordinates. Empty axes execute once.
struct ScheduleGroup {
  std::vector<LoopAxis> axes;
  std::vector<unsigned> body;
};

struct IndexedSchedule {
  std::vector<ScheduleGroup> groups;
  bool usedSCC = false;
};

/// Reject invalid index relations and unprovable orders. The result remains
/// empty on failure. Optional backend loop fusion is separate.
bool scheduleIndexed(const IndexedGraph &graph, IndexedSchedule &schedule,
                     std::string &error);

} // namespace acir::gfir
#endif
