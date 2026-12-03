#ifndef PYCIRCUIT_DIALECT_SAC_SACDIALECT_TD
#define PYCIRCUIT_DIALECT_SAC_SACDIALECT_TD

include "mlir/IR/DialectBase.td"

def SAC_Dialect : Dialect {
  let name = "sac";
  let cppNamespace = "::acir::sac";
  let summary = "pycircuit Structured Source ACIR dialect";
  let description = [{
    SAC is the direct translation of one Python source file: one unit per
    file, holding the module definitions, their states, queues, memories and
    child instances, and the ordered rule and method bodies. Every construct
    that exists in the source keeps its own operation; nothing is inlined,
    flattened or expanded here. Value payloads reuse the common !ac.* types
    and operations; handles for state, queues, memories and child modules are
    plain SSA values of the existing !ac.* reference types. The dialect
    declares no types or attributes of its own. Linking rewrites each unit's
    vocabulary one-to-one into the structured gfir package.
  }];
}

#endif // PYCIRCUIT_DIALECT_SAC_SACDIALECT_TD
