# Keep the installed library boundary while the structured verifier and
# analysis share the checked definition types. No dependency on a Target.
target_sources(GFIRStructured PRIVATE
  Common/Condition.cpp
  GFIR/ProgramAnalysis.cpp
  GFIR/ReadAnalysis.cpp
  GFIR/DependencyAnalysis.cpp
  GFIR/TransactionAnalysis.cpp
  GFIR/QueueAnalysis.cpp
  GFIR/TableAnalysis.cpp
  GFIR/TransactionPrinter.cpp
)
