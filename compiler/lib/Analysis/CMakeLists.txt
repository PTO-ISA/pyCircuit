add_subdirectory(Common)

# GFIR analysis and the structured verifier share the checked definition types.
target_sources(GFIRStructured PRIVATE
  GFIR/ConstructionPlan.cpp
  GFIR/ConnectionPlan.cpp
  GFIR/ProgramAnalysis.cpp
  GFIR/ReadAnalysis.cpp
  GFIR/DependencyAnalysis.cpp
  GFIR/IndexedGraph.cpp
  GFIR/IndexedSchedule.cpp
  GFIR/TransactionAnalysis.cpp
  GFIR/DriverAnalysis.cpp
  GFIR/QueueAnalysis.cpp
  GFIR/MemoryAnalysis.cpp
  GFIR/TableAnalysis.cpp
  GFIR/TransactionPrinter.cpp
)
