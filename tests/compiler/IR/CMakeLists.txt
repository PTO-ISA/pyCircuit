find_package(GTest CONFIG REQUIRED)
find_package(Threads REQUIRED)
find_package(Python3 3.11 REQUIRED COMPONENTS Interpreter)

# Text IR and codegen behavior live in lit. C++ tests cover the value APIs,
# source identifier oracle and runtime state transitions that need direct access.
function(add_acir_api_test target)
  cmake_parse_arguments(API_TEST "" "GUARD;FILTER" "" ${ARGN})
  if(API_TEST_KEYWORDS_MISSING_VALUES)
    message(FATAL_ERROR "API test guard requires a script path")
  endif()
  add_executable(${target} ${API_TEST_UNPARSED_ARGUMENTS})
  target_include_directories(${target} PRIVATE "${PYCIRCUIT_SOURCE_DIR}/lib")
  # API tests exercise staged behavior; the dedicated layer-containment
  # probes (ACIROps/ACIRAnalysis/GFIR/HWIRValidationStandalone) own the
  # link-line checks.
  target_link_libraries(${target} PRIVATE ACIRDialect ACIRAnalysis HWIRValidation MLIRParser MLIRFuncDialect GTest::gtest_main)
  if(NOT API_TEST_FILTER)
    set(API_TEST_FILTER "*")
  endif()
  if(API_TEST_GUARD)
    add_test(NAME ${target}
      COMMAND "${Python3_EXECUTABLE}" "${API_TEST_GUARD}"
        --timeout 60 --rss-mib 1536 -- "$<TARGET_FILE:${target}>"
        "--gtest_filter=${API_TEST_FILTER}")
  else()
    add_test(NAME ${target} COMMAND ${target})
  endif()
  set_tests_properties(${target} PROPERTIES LABELS "api;gate;nightly")
endfunction()

add_executable(pycircuit-test-field-dependencies StructuredFieldDependencies.cpp)
target_link_libraries(pycircuit-test-field-dependencies PRIVATE
  GFIRStructured MLIRParser MLIRArithDialect MLIRFuncDialect MLIRSCFDialect)

add_acir_api_test(ACIRSourceValueSemanticsTests SourceValueSemanticsTest.cpp)
# Containment probes: each links exactly one layer target; no archives
# above that layer may appear on the resolved link line (verify-layering).
add_executable(ACIRGFIRStandaloneTests GFIRStandaloneTest.cpp)
target_link_libraries(ACIRGFIRStandaloneTests PRIVATE
  GFIRDialect GTest::gtest_main)
add_test(NAME ACIRGFIRStandaloneTests COMMAND ACIRGFIRStandaloneTests)
set_tests_properties(ACIRGFIRStandaloneTests PROPERTIES LABELS "api;gate;nightly")

add_executable(ACIROpsStandaloneTests LayerProbesTest.cpp)
target_link_libraries(ACIROpsStandaloneTests PRIVATE
  ACIRDialect GTest::gtest_main)
add_test(NAME ACIROpsStandaloneTests COMMAND ACIROpsStandaloneTests)
set_tests_properties(ACIROpsStandaloneTests PROPERTIES LABELS "api;gate;nightly")

# Analysis-layer containment probe: links exactly the ACIRAnalysis target
# (the ACIR dialect resolves through its own operations dependency, which is
# below the analysis layer); no target above the analysis layer may appear.
add_executable(ACIRAnalysisStandaloneTests LayerProbesTest.cpp)
target_compile_definitions(ACIRAnalysisStandaloneTests PRIVATE
  PYCIRCUIT_ANALYSIS_PROBE=1)
target_include_directories(ACIRAnalysisStandaloneTests PRIVATE
  "${PYCIRCUIT_SOURCE_DIR}/lib")
target_link_libraries(ACIRAnalysisStandaloneTests PRIVATE
  ACIRAnalysis GTest::gtest_main)
add_test(NAME ACIRAnalysisStandaloneTests COMMAND ACIRAnalysisStandaloneTests)
set_tests_properties(ACIRAnalysisStandaloneTests PROPERTIES LABELS "api;gate;nightly")

add_executable(ACIRCoreStandaloneTests LayerProbesTest.cpp)
target_compile_definitions(ACIRCoreStandaloneTests PRIVATE
  PYCIRCUIT_CORE_PROBE=1)
target_include_directories(ACIRCoreStandaloneTests PRIVATE
  "${PYCIRCUIT_SOURCE_DIR}/lib")
target_link_libraries(ACIRCoreStandaloneTests PRIVATE
  "$<LINK_LIBRARY:WHOLE_ARCHIVE,ACIRCore>" GTest::gtest_main)
add_test(NAME ACIRCoreStandaloneTests COMMAND ACIRCoreStandaloneTests)
set_tests_properties(ACIRCoreStandaloneTests PROPERTIES LABELS "api;gate;nightly")

# Common must link without operation verifiers, staged analysis or a backend.
add_executable(AnalysisCommonStandaloneTests ParameterBindingTest.cpp)
target_link_libraries(AnalysisCommonStandaloneTests PRIVATE
  "$<LINK_LIBRARY:WHOLE_ARCHIVE,PycircuitAnalysisCommon>" GTest::gtest_main)
add_test(NAME AnalysisCommonStandaloneTests COMMAND AnalysisCommonStandaloneTests)
set_tests_properties(AnalysisCommonStandaloneTests PROPERTIES LABELS "api;gate;nightly")

# Final package validation must remain independent of GFIR and codegen.
add_executable(HWIRValidationStandaloneTests LayerProbesTest.cpp)
target_compile_definitions(HWIRValidationStandaloneTests PRIVATE
  PYCIRCUIT_HWIR_VALIDATION_PROBE=1)
target_link_libraries(HWIRValidationStandaloneTests PRIVATE
  HWIRValidation GTest::gtest_main)
add_test(NAME HWIRValidationStandaloneTests COMMAND HWIRValidationStandaloneTests)
set_tests_properties(HWIRValidationStandaloneTests PROPERTIES LABELS "api;gate;nightly")
add_acir_api_test(ACIRExactIntegerLoweringTests ExactIntegerLoweringTest.cpp)
target_link_libraries(ACIRExactIntegerLoweringTests PRIVATE ACIRSourceCompiler)
add_acir_api_test(ACIRFixedUnsignedDivRemLoweringTests FixedUnsignedDivRemLoweringTest.cpp)
target_link_libraries(ACIRFixedUnsignedDivRemLoweringTests PRIVATE ACIRSourceCompiler)
add_acir_api_test(ACIRSourceContractsTests TableQuerySourceTest.cpp
  SourceHelperAuthorityTest.cpp SourceBindingPlanTest.cpp
  SourceContractsTest.cpp SourceStaticMatchingTest.cpp
  SourceTypeContractsTest.cpp SourceTypesTest.cpp)
target_link_libraries(ACIRSourceContractsTests PRIVATE ACIRSourceCompiler)
target_compile_definitions(ACIRSourceContractsTests PRIVATE
  PYCIRCUIT_TEST_PYTHON="${Python3_EXECUTABLE}"
  PYCIRCUIT_TEST_REPO_ROOT="${PYCIRCUIT_REPO_ROOT}")
add_acir_api_test(ACIRTransactionEffectsTests TransactionEffectsTest.cpp)
target_link_libraries(ACIRTransactionEffectsTests PRIVATE
  ACIRSourceCompiler MLIRPass)
add_acir_api_test(ACIRSourceSymbolicBoundaryTests SourceSymbolicBoundaryTest.cpp)
add_executable(ACIRCDCComponentProof HardwareCDCComponentProof.cpp)
target_link_libraries(ACIRCDCComponentProof PRIVATE GFIRToHWIR HWIRValidation MLIRParser)
add_test(NAME ACIRCDCComponentProof COMMAND ACIRCDCComponentProof
  "${PYCIRCUIT_REPO_ROOT}/tests/system/fixtures/state_reset/async_fifo_structured.mlir")
set_tests_properties(ACIRCDCComponentProof PROPERTIES LABELS "api;gate;nightly")
add_executable(ACIRQueueContractProof HardwareQueueContractProof.cpp)
target_include_directories(ACIRQueueContractProof PRIVATE "${PYCIRCUIT_SOURCE_DIR}/lib")
target_link_libraries(ACIRQueueContractProof PRIVATE ACIRCodegen HWIRValidation MLIRParser)
add_test(NAME ACIRQueueContractProof COMMAND ACIRQueueContractProof
  "${PYCIRCUIT_REPO_ROOT}/tests/system/fixtures/source_system/queue_geometry_final.mlir")
set_tests_properties(ACIRQueueContractProof PROPERTIES LABELS "api;gate;nightly")
# Structured-chain contracts. The retired-chain tests (QueueContractsTest,
# RoutedAnchorTest, HardwareWriteDomainsTest, ...) were their only pinning.
add_acir_api_test(ACIRAdmissionContractsTests StructuredAdmissionContractsTest.cpp)
add_acir_api_test(ACIRAvailabilityContractsTests StructuredAvailabilityContractsTest.cpp)
add_acir_api_test(ACIRQueueContractsTests StructuredQueueContractsTest.cpp)
target_compile_definitions(ACIRQueueContractsTests PRIVATE
  PYCIRCUIT_TEST_REPO_ROOT="${PYCIRCUIT_REPO_ROOT}")
add_acir_api_test(ACIRPrimitiveContractsTests StructuredPrimitiveContractsTest.cpp)
target_compile_definitions(ACIRPrimitiveContractsTests PRIVATE
  PYCIRCUIT_TEST_REPO_ROOT="${PYCIRCUIT_REPO_ROOT}")
add_acir_api_test(ACIRClockContractsTests StructuredClockContractsTest.cpp)
target_link_libraries(ACIRClockContractsTests PRIVATE GFIRToHWIR)
target_compile_definitions(ACIRClockContractsTests PRIVATE
  PYCIRCUIT_TEST_REPO_ROOT="${PYCIRCUIT_REPO_ROOT}")
add_acir_api_test(ACIRWidthContractsTests StructuredWidthContractsTest.cpp)
target_link_libraries(ACIRWidthContractsTests PRIVATE GFIRToHWIR)
add_acir_api_test(ACIRHardwareSourceChecksTests
  GUARD "${CMAKE_CURRENT_SOURCE_DIR}/run_source_checks_guarded.py"
  FILTER "-HardwareSourceChecksExecution.*"
  HardwareSourceChecksTest.cpp HardwareSourceCheckOccurrencesTest.cpp
  HardwareQueueResourcesTest.cpp HardwareGrantProofTest.cpp
  HardwareSampledAdmissionTest.cpp HardwareSampledAdmissionWiringTest.cpp
  ObservationIdentityTest.cpp
  HardwareSourceCheckCapacityTest.cpp HardwareSourceCheckValidationBudgetTest.cpp
  HardwareDependencyModeReuseTest.cpp HardwareValueAvailabilityTest.cpp
  HardwareSourceChecksExecutionTest.cpp)
set_tests_properties(ACIRHardwareSourceChecksTests PROPERTIES TIMEOUT 90)
target_link_libraries(ACIRHardwareSourceChecksTests PRIVATE ACIRCodegen ACIRSourceCompiler)
target_compile_definitions(ACIRHardwareSourceChecksTests PRIVATE
  PYCIRCUIT_TEST_PYTHON="${Python3_EXECUTABLE}"
  PYCIRCUIT_TEST_REPO_ROOT="${PYCIRCUIT_REPO_ROOT}"
  PYCIRCUIT_TEST_SOURCE_COMPILER="$<TARGET_FILE:pycircuit-source-unit>"
  PYCIRCUIT_TEST_LINKER="$<TARGET_FILE:pycircuit-link>"
  PYCIRCUIT_TEST_OPT="$<TARGET_FILE:pycircuit-opt>"
  PYCIRCUIT_TEST_CXX="${CMAKE_CXX_COMPILER}"
  PYCIRCUIT_TEST_BINARY_DIR="${CMAKE_CURRENT_BINARY_DIR}")
add_dependencies(ACIRHardwareSourceChecksTests pycircuit-source-unit pycircuit-link pycircuit-opt)
add_test(NAME ACIRHardwareSourceChecksExecution
  COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/run_source_checks_guarded.py"
    --timeout 900 --rss-mib 1536 -- "$<TARGET_FILE:ACIRHardwareSourceChecksTests>"
    --gtest_filter=HardwareSourceChecksExecution.*)
set_tests_properties(ACIRHardwareSourceChecksExecution PROPERTIES
  LABELS "api;nightly" TIMEOUT 930)

add_acir_api_test(ACIREnumHardwareAnalysisTests EnumHardwareAnalysisTest.cpp
  TableHardwareAnalysisTest.cpp)
target_link_libraries(ACIREnumHardwareAnalysisTests PRIVATE ACIRAnalysis)
add_acir_api_test(ACIRFinalSourceUnitsTests FinalSourceUnitsTest.cpp)
target_link_libraries(ACIRFinalSourceUnitsTests PRIVATE ACIRAnalysis)
add_acir_api_test(ACIRIndexedScheduleTests IndexedGraphTest.cpp IndexedScheduleTest.cpp LoopFusionTest.cpp)
target_link_libraries(ACIRIndexedScheduleTests PRIVATE GFIRStructured ACIRCodegen)
add_acir_api_test(ACIRSourceStaticEvaluationTests SourceStaticEvaluationTest.cpp
    StaticExpressionTest.cpp ConstructionTest.cpp)
add_acir_api_test(ACIRSourceIdentifierTests SourceIdentifierTest.cpp SourceIdentifierOracleTest.cpp
  SourceIdentityContractsTest.cpp)
target_link_libraries(ACIRSourceIdentifierTests PRIVATE Threads::Threads)
set(_module_loop_ir "${CMAKE_BINARY_DIR}/tests/compiler/module_loop.ac")
file(GLOB _source_driver_files CONFIGURE_DEPENDS "${PYCIRCUIT_REPO_ROOT}/python/pycircuit/*.py")
add_custom_command(OUTPUT "${_module_loop_ir}"
  COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/prepare_module_loop.py"
    --repo "${PYCIRCUIT_REPO_ROOT}"
    --source-compiler "$<TARGET_FILE:pycircuit-source-unit>"
    --linker "$<TARGET_FILE:pycircuit-link>"
    --opt "$<TARGET_FILE:pycircuit-opt>" --output "${_module_loop_ir}"
  DEPENDS pycircuit-source-unit pycircuit-link pycircuit-opt prepare_module_loop.py
    "${PYCIRCUIT_REPO_ROOT}/tests/fixtures/historical_examples/module_loop/child.py"
    "${PYCIRCUIT_REPO_ROOT}/tests/fixtures/historical_examples/module_loop/module_loop.py"
    ${_source_driver_files} VERBATIM)
add_custom_target(PycircuitModuleLoopIR DEPENDS "${_module_loop_ir}")
add_acir_api_test(ACIRWorkPartitionTests WorkPartitionTest.cpp)
add_dependencies(ACIRWorkPartitionTests PycircuitModuleLoopIR)
set_tests_properties(ACIRWorkPartitionTests PROPERTIES
  ENVIRONMENT "PYCIRCUIT_TEST_MODULE_LOOP_FINAL=${_module_loop_ir}")
target_compile_definitions(ACIRSourceIdentifierTests PRIVATE
  ACIR_UNICODE_RECIPE_PYTHON="${Python3_EXECUTABLE}")

function(add_gfsim_test target)
  add_executable(${target} ${ARGN})
  target_include_directories(${target} PRIVATE "${PYCIRCUIT_REPO_ROOT}/include")
  target_link_libraries(${target} PRIVATE GTest::gtest_main Threads::Threads)
  add_test(NAME ${target} COMMAND ${target})
  set_tests_properties(${target} PROPERTIES LABELS "api;gate;nightly")
endfunction()
set(_runtime_tests "${CMAKE_CURRENT_LIST_DIR}/../../runtime")
add_gfsim_test(ACIRRegRuntimeTests "${_runtime_tests}/RegRuntimeTest.cpp"
  "${_runtime_tests}/SampledClockTest.cpp"
  "${_runtime_tests}/FourStateCompareTest.cpp"
  "${_runtime_tests}/TypedMemoryTest.cpp")
add_gfsim_test(ACIRCollectionRuntimeTests "${_runtime_tests}/CollectionRuntimeTest.cpp")
add_gfsim_test(ACIRFifoRuntimeTests "${_runtime_tests}/FifoRuntimeTest.cpp")
add_gfsim_test(ACIRSimQueueRuntimeTests "${_runtime_tests}/SimQueueRuntimeTest.cpp")
add_gfsim_test(ACIRStateTableRuntimeTests "${_runtime_tests}/StateTableRuntimeTest.cpp")
add_gfsim_test(ACIRFifoSingleEdgeRuntimeTests
  "${_runtime_tests}/FifoSingleEdgeRuntimeTest.cpp")
target_compile_definitions(ACIRFifoSingleEdgeRuntimeTests PRIVATE
  PYC_GFSIM_TWO_STATE=1 PYC_GFSIM_SINGLE_EDGE=1)
add_gfsim_test(ACIRSystemLifecycleTests "${_runtime_tests}/SystemLifecycleTest.cpp")
add_gfsim_test(ACIRWorkExecutorTests "${_runtime_tests}/WorkExecutorTest.cpp")
add_gfsim_test(ACIRWorkWaveTests "${_runtime_tests}/WorkWaveTest.cpp")

add_library(PycircuitBorrowedExecutorTestPool SHARED "${_runtime_tests}/BorrowedExecutorTestPool.cpp")
set_target_properties(PycircuitBorrowedExecutorTestPool PROPERTIES
  CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
target_include_directories(PycircuitBorrowedExecutorTestPool PRIVATE "${PYCIRCUIT_REPO_ROOT}/include")
target_link_libraries(PycircuitBorrowedExecutorTestPool PRIVATE Threads::Threads)
target_link_libraries(ACIRWorkExecutorTests PRIVATE PycircuitBorrowedExecutorTestPool)
add_gfsim_test(ACIRObservationTests "${_runtime_tests}/ObservationTest.cpp")
add_gfsim_test(ACIRSimExecutorTests "${_runtime_tests}/SimExecutorTest.cpp"
  "${_runtime_tests}/RunnerCallbacksTest.cpp"
  "${_runtime_tests}/RunnerObservationGroupsTest.cpp"
  "${PYCIRCUIT_REPO_ROOT}/runtime/system_runner.cpp"
  "${PYCIRCUIT_REPO_ROOT}/runtime/model_input.cpp"
  "${PYCIRCUIT_REPO_ROOT}/runtime/sim_executor.cpp")

set(LLVM_EXTERNAL_LIT "" CACHE FILEPATH "Path to the executable LLVM lit test runner")
if(NOT LLVM_EXTERNAL_LIT)
  find_program(PYCIRCUIT_LIT_EXECUTABLE NAMES llvm-lit lit HINTS "${LLVM_TOOLS_BINARY_DIR}")
  if(NOT PYCIRCUIT_LIT_EXECUTABLE)
    message(FATAL_ERROR "PYC_BUILD_TESTING requires lit; set LLVM_EXTERNAL_LIT to its executable")
  endif()
  set(LLVM_EXTERNAL_LIT "${PYCIRCUIT_LIT_EXECUTABLE}")
endif()
find_program(PYCIRCUIT_FILECHECK NAMES FileCheck HINTS "${LLVM_TOOLS_BINARY_DIR}" REQUIRED)
set(_lit_binary "${CMAKE_BINARY_DIR}/tests/compiler/lit")
file(MAKE_DIRECTORY "${_lit_binary}")
configure_file("${CMAKE_CURRENT_LIST_DIR}/../lit/lit.site.cfg.py.in"
  "${_lit_binary}/lit.site.cfg.py" @ONLY)
# Complementary filters preserve the complete lit inventory without duplicates.
# Fast verifier/pass tests plus source diagnostics and publication protection.
string(CONCAT _lit_gate_filter
  "(IR/|Transforms/|Source/(source-checks|source-observation-behavioral)\\.test"
  "|CodeGen/structured-gfir-(window-replay|system-replay-profiles)\\.test"
  "|CodeGen/(output-preservation|two-leaves|constant-field-planes|work-function-outline|bits-case-equality|sampled-admission)\\.test"
  "|CodeGen/structured-gfir-(rob|table-map"
  "|availability|recover-row-write|sample-reuse|table-record-projection|shared-evaluation)\\.test"
  "|CodeGen/structured-gfir-(compact-history|history-cursor|record-publication)\\.mlir)")
add_test(NAME ACIRLitGateTests COMMAND "${LLVM_EXTERNAL_LIT}" -sv
  --filter "${_lit_gate_filter}" "${_lit_binary}")
add_test(NAME ACIRLitNightlyTests COMMAND "${LLVM_EXTERNAL_LIT}" -sv
  --filter-out "${_lit_gate_filter}" "${_lit_binary}")
set_tests_properties(ACIRLitGateTests PROPERTIES LABELS "api;gate;nightly" TIMEOUT 300)
set_tests_properties(ACIRLitNightlyTests PROPERTIES LABELS "api;nightly" TIMEOUT 3600)
set(PYC_TEST_TIER "gate" CACHE STRING "API test selection: gate or nightly")
set_property(CACHE PYC_TEST_TIER PROPERTY STRINGS gate nightly)
if(NOT PYC_TEST_TIER MATCHES "^(gate|nightly)$")
  message(FATAL_ERROR "PYC_TEST_TIER must be gate or nightly")
endif()
add_custom_target(check-pycircuit
  COMMAND "${CMAKE_CTEST_COMMAND}" --output-on-failure --no-tests=error
    -L "^api$" -L "^${PYC_TEST_TIER}$" --output-junit "api-${PYC_TEST_TIER}.xml"
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}"
  DEPENDS pycircuit-opt pycircuit-emit pycircuit-source-unit pycircuit-link
    pycircuit-test-field-dependencies
    ACIRIndexedScheduleTests ACIRSourceValueSemanticsTests ACIRSourceStaticEvaluationTests ACIRSourceIdentifierTests
    ACIRExactIntegerLoweringTests
    ACIRFixedUnsignedDivRemLoweringTests
    ACIRSourceContractsTests ACIRTransactionEffectsTests
    ACIRHardwareSourceChecksTests ACIRCDCComponentProof ACIRQueueContractProof
    ACIREnumHardwareAnalysisTests
    ACIRFinalSourceUnitsTests
    ACIRRegRuntimeTests ACIRCollectionRuntimeTests ACIRFifoRuntimeTests
    ACIRFifoSingleEdgeRuntimeTests ACIRSystemLifecycleTests ACIRObservationTests ACIRSimExecutorTests
    ACIRWorkExecutorTests ACIRWorkWaveTests
    ACIRWorkPartitionTests
    ACIRGFIRStandaloneTests ACIROpsStandaloneTests ACIRAnalysisStandaloneTests ACIRCoreStandaloneTests
    AnalysisCommonStandaloneTests HWIRValidationStandaloneTests
    ACIRAdmissionContractsTests ACIRAvailabilityContractsTests
    ACIRQueueContractsTests ACIRPrimitiveContractsTests
    ACIRClockContractsTests ACIRWidthContractsTests
    ACIRSourceSymbolicBoundaryTests
  USES_TERMINAL VERBATIM)
if(TARGET pyc6_runtime)
  # Source gates link generated DUTs against the Runtime archive from this build.
  add_dependencies(check-pycircuit pyc6_runtime)
endif()
