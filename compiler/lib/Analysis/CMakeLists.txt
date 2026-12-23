# Keep the installed library boundary while the structured verifier and
# analysis share the checked definition types. No dependency on a Target.
target_sources(GFIRStructured PRIVATE
  Common/Condition.cpp
  GFIR/ProgramAnalysis.cpp
  GFIR/TransactionAnalysis.cpp
  GFIR/TransactionPrinter.cpp
)
