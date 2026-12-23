# Refine verified GFIR into the common final hardware graph.
add_acir_library(GFIRToHWIR SOURCES
  LowerHardwareCDC.cpp
  LowerConstruction.cpp
  LowerStructured.cpp
  LowerStructuredClocked.cpp
  SampledResetMasks.cpp
  PassRegistration.cpp
  LINK_LIBRARIES
    ACIRDialect
    ACIRAnalysis
    GFIRStructured
    GFIRDialect
    HWIRValidation
    PycircuitStateInterfaces
    MLIRPass
)
target_include_directories(GFIRToHWIR PRIVATE
  "${PYCIRCUIT_SOURCE_DIR}/lib"
)
target_include_directories(GFIRToHWIR PUBLIC
  "$<BUILD_INTERFACE:${PYCIRCUIT_SOURCE_DIR}/include>"
  "$<BUILD_INTERFACE:${PYCIRCUIT_BINARY_DIR}/include>"
  "$<INSTALL_INTERFACE:include>"
)
