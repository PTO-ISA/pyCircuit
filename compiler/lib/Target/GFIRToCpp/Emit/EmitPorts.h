#ifndef PYCIRCUIT_TARGET_GFIRTOCPP_EMIT_EMITPORTS_H
#define PYCIRCUIT_TARGET_GFIRTOCPP_EMIT_EMITPORTS_H

#include "Target/GFIRToCpp/Model/PortModel.h"

namespace acir::gfir_to_cpp {

// Only the public wire boundary and driver API. EmitSystem owns the session,
// root registration, observations and all cycle transitions for both entries.
std::string emitPortsHeader(const PortModel &model);
std::string emitPortBindings(const PortModel &model);
std::string emitPortDriver(bool parallel = false);

} // namespace acir::gfir_to_cpp

#endif
