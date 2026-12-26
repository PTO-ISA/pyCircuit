// SPDX-License-Identifier: BSD-3-Clause
#include "pycircuit/Analysis/GFIR/IndexedSchedule.h"
#include <algorithm>
#include <functional>
#include <limits>

namespace acir::gfir {

unsigned IndexedGraph::addNode(std::vector<unsigned> extents, std::string name,
                               std::vector<unsigned> active) {
  nodes.push_back({std::move(extents), std::move(name), std::move(active)});
  return nodes.size() - 1;
}

void IndexedGraph::addEdge(unsigned from, unsigned to,
                           std::vector<int64_t> offset) {
  edges.push_back({from, to, std::move(offset), {}});
}

void IndexedGraph::addMapping(unsigned from, unsigned to,
                              unsigned producerIndex, unsigned consumerIndex) {
  auto [it, fresh] = mappings.try_emplace({from, to}, edges.size());
  if (fresh)
    addEdge(from, to);
  edges[it->second].coordinates.emplace_back(producerIndex, consumerIndex);
}

bool IndexedGraph::Edge::isPointwise() const {
  return std::all_of(offset.begin(), offset.end(), [](int64_t d) { return !d; }) &&
         std::all_of(coordinates.begin(), coordinates.end(),
                     [](auto pair) { return pair.first == pair.second; });
}

namespace {
using Node = IndexedGraph::Node;
using Edge = IndexedGraph::Edge;
using Ids = std::vector<unsigned>;

bool active(const Node &node, unsigned index) {
  return node.active.empty() ||
         std::binary_search(node.active.begin(), node.active.end(), index);
}

// A dependency between two masked sites is live only if at least one pair
// survives their masks and the shift. Never walk a full dense domain.
bool overlaps(const Node &from, const Node &to, const Edge &edge) {
  const auto &offset = edge.offset;
  if (!offset.empty()) {
    for (unsigned i = 0; i < offset.size(); ++i)
      if (offset[i] >= from.extents[i] || offset[i] <= -int64_t(to.extents[i]))
        return false;
  }
  if (from.active.empty() && to.active.empty())
    return true;
  bool reverse = to.active.empty() ||
                 (!from.active.empty() && from.active.size() < to.active.size());
  auto &a = reverse ? from : to;
  auto &b = reverse ? to : from;
  for (unsigned index : a.active) {
    unsigned other = 0, scale = 1;
    bool inside = true;
    for (unsigned i = a.extents.size(); i-- > 0;) {
      int64_t d = offset.empty() ? 0 : offset[i];
      int64_t x = (index % a.extents[i]) + (reverse ? -d : d);
      if (x < 0 || x >= b.extents[i]) {
        inside = false;
        break;
      }
      index /= a.extents[i];
      other += x * scale;
      scale *= b.extents[i];
    }
    if (inside && active(b, other))
      return true;
  }
  return false;
}

} // namespace

std::string IndexedGraph::describe(unsigned id) const {
  auto &name = nodes[id].name;
  return name.empty() ? "#" + std::to_string(id) : name;
}

std::string IndexedGraph::describe(const Edge &edge) const {
  return describe(edge.from) + " -> " + describe(edge.to);
}

// Adjacency lists hold edge IDs to keep source index relationships available
// when checking cycles. Zero-trip nodes and empty intersections disappear here.
bool IndexedGraph::index(Dependencies &result, std::string &error) const {
  result = {};
  error.clear();
  Dependencies deps;
  deps.inputs.resize(nodes.size());
  deps.users.resize(nodes.size());
  Ids sizes;
  for (auto &node : nodes) {
    auto &shape = node.extents;
    unsigned size = std::find(shape.begin(), shape.end(), 0) == shape.end() ? 1 : 0;
    for (unsigned extent : shape) {
      if (size && extent > std::numeric_limits<unsigned>::max() / size) {
        error = "domain size overflow at " + describe(sizes.size());
        return false;
      }
      size *= extent;
    }
    if (!node.active.empty() &&
        (node.active.back() >= size ||
         std::adjacent_find(node.active.begin(), node.active.end(),
                            std::greater_equal<>()) != node.active.end())) {
      error = "invalid active coordinates at " + describe(sizes.size());
      return false;
    }
    if (size)
      deps.live.push_back(sizes.size());
    sizes.push_back(size);
  }

  for (unsigned id = 0; id < edges.size(); ++id) {
    auto &edge = edges[id];
    unsigned a = edge.from, b = edge.to;
    if (a >= sizes.size() || b >= sizes.size()) {
      error = "unknown indexed dependency endpoint";
      return false;
    }
    auto &from = nodes[a];
    auto &to = nodes[b];
    if (!edge.coordinates.empty()) {
      for (auto [p, c] : edge.coordinates) {
        if (p >= sizes[a] || c >= sizes[b] || !active(from, p) ||
            !active(to, c) || !edge.offset.empty()) {
          error = "invalid coordinate mapping " + describe(edge) +
                  " [" + std::to_string(p) + "] -> [" + std::to_string(c) + "]";
          return false;
        }
      }
    } else {
      if (!sizes[a] || !sizes[b])
        continue;
      // Scalar source/sink: every active coordinate participates.
      if (!edge.offset.empty() || (!from.extents.empty() && !to.extents.empty())) {
        if (edge.isPointwise() && from.extents != to.extents) {
          error = "same-index dependency requires equal ranges: " +
                  describe(edge);
          return false;
        }
        if (!edge.offset.empty() &&
            (edge.offset.size() != from.extents.size() ||
             edge.offset.size() != to.extents.size())) {
          error = "offset rank mismatch: " + describe(edge);
          return false;
        }
        if (!overlaps(from, to, edge))
          continue;
      }
    }
    deps.users[a].push_back(id);
    deps.inputs[b].push_back(id);
  }
  result = std::move(deps);
  return true;
}

} // namespace acir::gfir
