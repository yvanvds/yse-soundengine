# check_sfz reports which .sfz instruments the sampler plays as written (issue
# #1475). `python yse.py check-sfz` builds and runs it. Links yse_objects for the
# internal SFZ model, as dump_patcher_meta does for the patcher registry.

add_executable(check_sfz main.cpp sfzCheck.cpp)

target_link_libraries(check_sfz PRIVATE yse_objects)
target_compile_features(check_sfz PRIVATE cxx_std_17)

# utils/json.hpp, as in tools/dump_patcher_metadata.
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  target_compile_options(check_sfz PRIVATE
    -Wno-deprecated-literal-operator
    -Wno-tautological-overlap-compare
  )
endif()

set_target_properties(check_sfz PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
