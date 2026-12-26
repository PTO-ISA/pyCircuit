#include "pycircuit/Analysis/Common/Condition.h"
#include <algorithm>

namespace acir::analysis {

Conditions::Id Conditions::require(Id path, Literal literal) {
  auto [it, fresh] = ids.try_emplace({path, literal}, terms.size());
  if (fresh)
    terms.push_back({path, literal, terms[path].length + 1});
  return it->second;
}

std::optional<unsigned> Conditions::disjoint(Id left, Id right) {
  auto [it, fresh] = proofs.try_emplace(std::minmax(left, right));
  if (!fresh) {
    ++hits;
    return it->second;
  }
  std::map<unsigned, bool> required;
  for (auto path : {left, right}) {
    for (; path != always; path = terms[path].parent) {
      auto [atom, positive] = terms[path].literal;
      auto [seen, first] = required.try_emplace(atom, positive);
      if (!first && seen->second != positive)
        return it->second = atom;
    }
  }
  return std::nullopt;
}

} // namespace acir::analysis
