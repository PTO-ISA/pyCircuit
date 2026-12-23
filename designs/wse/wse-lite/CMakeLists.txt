cmake_minimum_required(VERSION 3.25)
project(WseLite LANGUAGES CXX)
find_package(pycircuit CONFIG REQUIRED COMPONENTS Runtime)
include("${PYCIRCUIT_CMAKE_DIR}/PycircuitExamples.cmake")

pycircuit_add_example(wse_lite
  PACKAGE wse
  TOP wse.verification.bench.Exercise
  ENTRY_SOURCE bench
  CYCLES 112
  SOURCES kernel.py node.py verification/bench.py)
