# SAC registers in the same acir library namespace as the common dialect.
# It links the common ac IR (payload and reference types, source effect
# resources) and MLIR only - never GFIR: the link stage maps the two
# vocabularies together from above, the dialects stay independent.
add_acir_library(SACDialect SOURCES
  SACDialect.cpp
  SACOps.cpp
)
add_dependencies(SACDialect
  SACDialectIncGen
  SACOpsIncGen
)
target_link_libraries(SACDialect PUBLIC
  ACIRCore
  MLIRIR
  MLIRFuncDialect
  MLIRSideEffectInterfaces
)
target_include_directories(SACDialect PRIVATE
  "${PYCIRCUIT_SOURCE_DIR}/lib"
)
target_include_directories(SACDialect PUBLIC
  "$<BUILD_INTERFACE:${PYCIRCUIT_SOURCE_DIR}/include>"
  "$<BUILD_INTERFACE:${PYCIRCUIT_BINARY_DIR}/include>"
  "$<INSTALL_INTERFACE:include>"
)
