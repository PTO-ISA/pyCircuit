#include "Target/GFIRToCpp/Analysis/BuildModel.h"

#include "Target/GFIRToCpp/Support/CppSupport.h"

#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/StringMap.h"

namespace acir::gfir_to_cpp {
namespace {

// The observation table of the Runtime, filled in instance order: the root,
// then each owned instance depth first. This order is independent of the
// scheduled Work segments that reach the sites.
//
// The Runtime checks its table for keys that strictly increase in
// (ownerKey, registrationKey, siteKey, stableOrdinal, kind). ownerKey is the
// position of the instance in the order above. registrationKey and siteKey
// count distinct registrations and sites as the tree first reaches them, so
// every instance of a definition shares that definition's keys, and they rise
// together inside one instance. One observation is one group with a slot per
// value; a log without a payload has one slot and publishes no value.
struct Planner {
  CppModel &model;
  // The definitions whose observations have their keys.
  llvm::DenseSet<unsigned> keyed;
  llvm::StringMap<std::uint64_t> registrationKeys;
  std::uint64_t nextOwnerKey = 0, nextSiteKey = 0;

  // Allocates the slots of one instance and of those below it. `base` is the
  // slot of the instance's own first site; the result is the number of slots
  // the whole subtree holds.
  unsigned walk(unsigned index, const std::string &instance, unsigned base) {
    Module &module = model.modules[index];
    for (Rule &rule : module.rules)
      for (Observation &observation : rule.observations) {
        if (!keyed.contains(index)) {
          auto registration = registrationKeys
                                  .try_emplace(observation.registration,
                                               registrationKeys.size())
                                  .first;
          observation.registrationKey = registration->second;
          observation.siteKey = nextSiteKey++;
        }
        const unsigned group = observation.groupSize();
        for (unsigned lane = 0; lane < group; ++lane) {
          const bool carries = lane < observation.widths.size();
          model.slots.push_back(
              {instance, observation.registration, observation.site,
               observation.spec, nextOwnerKey, observation.registrationKey,
               observation.siteKey, lane, group, carries,
               carries ? observation.widths[lane] : 1});
        }
      }
    keyed.insert(index);
    ++nextOwnerKey;
    unsigned slot = base + module.ownSites;
    for (const Instance &child : module.instances)
      // Each component is encoded on its own, so two instance paths differ
      // whenever the instances do, whatever their names hold.
      slot += walk(child.definition,
                   instance + "/" + pathComponent(child.symbol), slot);
    return slot - base;
  }
};

} // namespace

mlir::LogicalResult planObservations(CppModel &model) {
  Planner planner{model};
  (void)planner.walk(model.rootModule, "root", 0);
  return mlir::success();
}

} // namespace acir::gfir_to_cpp
