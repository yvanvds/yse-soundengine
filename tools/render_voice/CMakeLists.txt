# render_voice writes WAV files of a built-in voice type, to listen to it (issue
# #1586). `python yse.py render-voice` builds and runs it. Links yse_objects, as
# the other tools do.

add_executable(render_voice main.cpp voiceRender.cpp)

target_link_libraries(render_voice PRIVATE yse_objects)
target_compile_features(render_voice PRIVATE cxx_std_17)

set_target_properties(render_voice PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
