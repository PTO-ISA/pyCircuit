add_subdirectory(Common)

# GFIR analysis and the structured verifier share the checked definition types.
target_sources(GFIRStructured PRIVATE
  GFIR/ProgramAnalysis.cpp
  GFIR/ReadAnalysis.cpp
  GFIR/DependencyAnalysis.cpp
  GFIR/TransactionAnalysis.cpp
  GFIR/QueueAnalysis.cpp
  GFIR/TableAnalysis.cpp
  GFIR/TransactionPrinter.cpp
)
