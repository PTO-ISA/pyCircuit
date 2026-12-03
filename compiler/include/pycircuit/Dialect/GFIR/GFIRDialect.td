#ifndef ACIR_DIALECT_GFIR_GFIRDIALECT_TD
#define ACIR_DIALECT_GFIR_GFIRDIALECT_TD

include "mlir/IR/DialectBase.td"

def GFIR_Dialect : Dialect {
  let name = "gfir";
  let cppNamespace = "::acir::gfir";
  let summary = "pycircuit General Flow IR stage dialect";
  let description = [{
    GFIR carries two coexisting vocabularies selected by package attributes.
    Routed packages (ac.stage = "routed") own gfir.state and
    gfir.state.update: the authenticated replacement of one source ac.state
    declaration and its single candidate and write-intent binding. Strucured
    packages (gfir.contract + gfir.profile) own the structured vocabulary:
    module graphs with explicit state, queue and memory handles, child
    instances with parameter operands, ordered rule and method bodies, and a
    single package root. Both keep their payloads in the common !ac.* types;
    the dialect declares no types or attributes of its own. Local verifiers
    prove structure and placement only; package-wide admission stays with the
    stage verifier or the structured analysis.
  }];
}

#endif // ACIR_DIALECT_GFIR_GFIRDIALECT_TD
