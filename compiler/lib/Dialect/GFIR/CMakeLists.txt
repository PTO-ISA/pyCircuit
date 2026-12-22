# GFIR registers the structured operations using common ACIR payload types.
add_acir_library(GFIRDialect SOURCES
  GFIRDialect.cpp
  GFIROps.cpp
)
add_dependencies(GFIRDialect
  GFIRDialectIncGen
  GFIROpsIncGen
)
# Link direction (B2 step-2 design r9): registration depends on ACIRCore.
target_link_libraries(GFIRDialect PUBLIC
  ACIRCore
  MLIRIR
  MLIRSideEffectInterfaces
)
target_include_directories(GFIRDialect PRIVATE
  "${PYCIRCUIT_SOURCE_DIR}/lib"
)
target_include_directories(GFIRDialect PUBLIC
  "$<BUILD_INTERFACE:${PYCIRCUIT_SOURCE_DIR}/include>"
  "$<BUILD_INTERFACE:${PYCIRCUIT_BINARY_DIR}/include>"
  "$<INSTALL_INTERFACE:include>"
)

# The structured verifier consumes typed operations from both dialects.
add_acir_library(GFIRStructured SOURCES
  CompactStructuredHistoryState.cpp
  ProjectStructuredStateReads.cpp
  RecoverStructuredRowWrite.cpp
  StructuredClocked.cpp
  StructuredHierarchy.cpp
  StructuredProgram.cpp
  LINK_LIBRARIES GFIRDialect ACIRAnalysis PycircuitAnalysisCommon MLIRPass
)
target_include_directories(GFIRStructured PRIVATE "${PYCIRCUIT_SOURCE_DIR}/lib")
