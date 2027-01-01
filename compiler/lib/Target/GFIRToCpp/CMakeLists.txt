# The GFIR to C++ backend joins the emitter library like the other backends.
# Model/ holds private headers only.
target_sources(ACIRCodegen PRIVATE
  Emit/EmitProject.cpp
  GFIRToCpp.cpp
  Analysis/BuildModel.cpp
  Analysis/ObservationPlan.cpp
  Analysis/WorkPartition.cpp
  Analysis/SchedulePlan.cpp
  Analysis/ChildBatching.cpp
  Analysis/LoopFusion.cpp
  Analysis/StaticLoopPlan.cpp
  Analysis/TypedPlan.cpp
  Analysis/AggregateTransferPlan.cpp
  Emit/EmitScheduled.cpp
  Emit/EmitStaticLoops.cpp
  Emit/EmitComputation.cpp
  Emit/EmitIndexed.cpp
  Emit/EmitRegion.cpp
  Emit/EmitHistory.cpp
  Emit/EmitValues.cpp
  Emit/EmitTables.cpp
  Emit/EmitPorts.cpp
  Emit/EmitSystem.cpp
  Emit/EmitBundle.cpp
  Support/CppSupport.cpp
  Support/RuntimeSupport.cpp
)
