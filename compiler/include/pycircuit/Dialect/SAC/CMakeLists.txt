set(LLVM_TARGET_DEFINITIONS SACDialect.td)
mlir_tablegen(SACDialect.h.inc -gen-dialect-decls -dialect=sac)
mlir_tablegen(SACDialect.cpp.inc -gen-dialect-defs -dialect=sac)
add_public_tablegen_target(SACDialectIncGen)

set(LLVM_TARGET_DEFINITIONS SACOps.td)
mlir_tablegen(SACOps.h.inc -gen-op-decls)
mlir_tablegen(SACOps.cpp.inc -gen-op-defs)
add_public_tablegen_target(SACOpsIncGen)
