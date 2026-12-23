#ifndef PYCIRCUIT_ANALYSIS_COMMON_CONDITION_H
#define PYCIRCUIT_ANALYSIS_COMMON_CONDITION_H

#include <cstdint>
#include <map>
#include <optional>
#include <utility>
#include <vector>

namespace acir::analysis {

/// A term means that a *bound* one-bit value must be known to have the
/// specified polarity. The client supplies identities, including versions.
/// No two-state rewrite of the value or its control checks is implied.
struct Literal {
  unsigned atom;
  bool positive;
  auto operator<=>(const Literal &) const = default;
};

/// Interned prefixes let many accesses share a path without copying terms.
class Conditions {
public:
  using Id = unsigned;
  static constexpr Id always = 0;
  struct Term { Id parent; Literal literal; unsigned length; };

  Id require(Id path, Literal literal);
  /// A witness proves that two paths cannot both be active. No witness
  /// means unknown, never evidence of a feasible overlap.
  std::optional<unsigned> disjoint(Id left, Id right);
  const Term &term(Id id) const { return terms[id]; }
  unsigned size() const { return terms.size(); }
  uint64_t cacheHits() const { return hits; }
  uint64_t queries() const { return hits + proofs.size(); }

private:
  std::vector<Term> terms{{always, {0, false}, 0}};
  std::map<std::pair<Id, Literal>, Id> ids;
  std::map<std::pair<Id, Id>, std::optional<unsigned>> proofs;
  uint64_t hits = 0;
};

} // namespace acir::analysis
#endif
