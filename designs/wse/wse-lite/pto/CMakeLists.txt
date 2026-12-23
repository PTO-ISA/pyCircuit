cmake_minimum_required(VERSION 3.25)
project(WseLinxImport LANGUAGES C CXX)

find_package(MLIR CONFIG REQUIRED)
list(APPEND CMAKE_MODULE_PATH "${LLVM_CMAKE_DIR}" "${MLIR_CMAKE_DIR}")
include(AddLLVM)
include(AddMLIR)

# Build the Linx dialect and verifier directly from the selected PTOAS checkout.
include_directories("${PTOAS_ROOT}/include" "${CMAKE_CURRENT_BINARY_DIR}/include"
                    ${LLVM_INCLUDE_DIRS} ${MLIR_INCLUDE_DIRS})
add_subdirectory("${PTOAS_ROOT}/include/PTO/IR/Linx" include/PTO/IR/Linx)
add_subdirectory("${PTOAS_ROOT}/lib/PTO/IR/Linx" lib/PTO/IR/Linx)
add_llvm_executable(linx-import import.cpp PARTIAL_SOURCES_INTENDED DEPENDS LinxPTOOpsIncGen)
target_link_libraries(linx-import PRIVATE LinxPTOIR MLIRParser)

# The SDK publishes the source list and Runtime dependency of the typed DUT.
add_subdirectory("${CMAKE_BINARY_DIR}/cpp" model)
add_executable(wse-pair host.cpp)
target_compile_features(wse-pair PRIVATE cxx_std_20)
target_link_libraries(wse-pair PRIVATE pycircuit_modules)
set_target_properties(wse-pair PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/node")
