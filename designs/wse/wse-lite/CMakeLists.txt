cmake_minimum_required(VERSION 3.25)
project(WseLite LANGUAGES CXX)
find_package(pycircuit CONFIG REQUIRED COMPONENTS Runtime)
include("${PYCIRCUIT_CMAKE_DIR}/PycircuitExamples.cmake")

pycircuit_add_example(wse_lite
  PACKAGE wse
  TOP wse.scripts.bench.Exercise
  ENTRY_SOURCE bench
  CYCLES 192
  SOURCES model/isa.py model/router.py model/node.py model/mesh.py
          workloads/persistent.py scripts/bench.py)
