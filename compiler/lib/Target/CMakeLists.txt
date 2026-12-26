# Emitter backends. Common holds what several backends share; each backend
# decides its own model and output spelling and depends on Common only.
add_subdirectory(Common)
add_subdirectory(GFIRToCpp)
