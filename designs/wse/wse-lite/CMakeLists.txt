cmake_minimum_required(VERSION 3.25)
project(WseLite LANGUAGES CXX)
find_package(pycircuit CONFIG REQUIRED COMPONENTS Runtime)
include("${PYCIRCUIT_CMAKE_DIR}/PycircuitExamples.cmake")

pycircuit_add_example(wse_lite
  PACKAGE wse
  TOP wse.scripts.bench.Exercise
  ENTRY_SOURCE bench
  CYCLES 22
  SOURCES model/router.py model/bsp.py scripts/bench.py)
