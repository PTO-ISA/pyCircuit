# Common is part of the code generation library. The backends below it add
# their own sources the same way.
target_sources(ACIRCodegen PRIVATE
  EmitResult.cpp
  Names.cpp
  Metadata.cpp
  EmitJson.cpp
)
