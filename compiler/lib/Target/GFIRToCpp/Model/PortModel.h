#ifndef PYCIRCUIT_GFIRTOCPP_PORTMODEL_H
#define PYCIRCUIT_GFIRTOCPP_PORTMODEL_H

#include <string>
#include <vector>

namespace acir::gfir_to_cpp {
// The wire boundary belongs to the driver. Ordinary module calls keep
// their native two-state types.
struct Port {
  std::string name, type, member;
};
struct PortModel {
  std::vector<Port> inputs, outputs;
};
} // namespace acir::gfir_to_cpp
#endif
