cmake_minimum_required(VERSION 3.25)
project(WseLiteDriver LANGUAGES CXX)

# The emitted SDK target owns the source list and its Runtime dependency.
add_subdirectory("${CMAKE_BINARY_DIR}/cpp" model)
add_executable(wse-pair host.cpp)
target_compile_features(wse-pair PRIVATE cxx_std_20)
target_link_libraries(wse-pair PRIVATE pycircuit_modules)
