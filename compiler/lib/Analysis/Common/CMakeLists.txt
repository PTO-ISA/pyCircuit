add_acir_library(PycircuitAnalysisCommon SOURCES
  Condition.cpp
  Construction.cpp
  FieldAnalysis.cpp
  PackedLayout.cpp
  ParameterBinding.cpp
  StaticExpression.cpp
  TypeResolution.cpp
  LINK_LIBRARIES ACIRCore
)
target_include_directories(PycircuitAnalysisCommon PRIVATE
  "$<BUILD_INTERFACE:${PYCIRCUIT_SOURCE_DIR}/lib>")
