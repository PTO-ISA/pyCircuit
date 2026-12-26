add_acir_library(ACIRSourceCompiler SOURCES
  ExecutionProjection.cpp
  FixedUnsignedDivRemLowering.cpp
  NumericLowering.cpp
  PythonImportAST.cpp
  PythonImportCaseSyntax.cpp
  PythonImportContext.cpp
  PythonImportEnumSyntax.cpp
  PythonImportRecords.cpp
  SourceHeaderRegistry.cpp
  SourceHeaderHelpers.cpp
  SourceDeclarationContext.cpp
  StructuredLink.cpp
  StructuredExecutionProjection.cpp
  StructuredHelperInlining.cpp
  StructuredNativeResources.cpp
  StructuredTransactionClosure.cpp
  StructuredValueUpdates.cpp
  SourceNamespace.cpp
  SourceMemoryBindings.cpp
  SourceRuleWrites.cpp
  SourceUnit.cpp
  TableQueryLowering.cpp
  TableQueryStages.cpp
  LINK_LIBRARIES
    ACIRDialect
    ACIRAnalysis
    PycircuitAnalysisCommon
    HWIRValidation
    GFIRStructured
    GFIRToHWIR
    MLIRArithDialect
    MLIRFuncDialect
    MLIRParser
    MLIRPass
)
target_include_directories(ACIRSourceCompiler PUBLIC
  "$<BUILD_INTERFACE:${PYCIRCUIT_SOURCE_DIR}/lib>"
  "$<INSTALL_INTERFACE:include>"
)

add_acir_library(ACIRCodegen SOURCES
  FinalCppNames.cpp
  FinalEmitCpp.cpp
  FinalEmitVerilog.cpp
  FinalSourceMap.cpp
  HardwareEmitCommon.cpp
  HardwareEmitCppChecks.cpp
  HardwareEmitCppDefinition.cpp
  HardwareEmitVerilogFaults.cpp
  HardwareEmitVerilogDefinition.cpp
  LINK_LIBRARIES ACIRDialect ACIRAnalysis GFIRStructured HWIRValidation MLIRParser
)
target_include_directories(ACIRCodegen PUBLIC
  "$<BUILD_INTERFACE:${PYCIRCUIT_SOURCE_DIR}/lib>"
  "$<INSTALL_INTERFACE:include>"
)
