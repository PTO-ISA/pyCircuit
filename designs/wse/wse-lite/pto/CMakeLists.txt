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
add_llvm_executable(linx-import import.cpp DEPENDS LinxPTOOpsIncGen)
target_link_libraries(linx-import PRIVATE LinxPTOIR MLIRParser)
