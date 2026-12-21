# Keep the installed GFIR library boundary independent of the chosen target.
target_sources(GFIRStructured PRIVATE
  GFIR/ReuseReads.cpp
)
