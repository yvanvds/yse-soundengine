# yse_tests_temp_root (issue #1505): test runs on one machine don't share
# scratch files, and leave none behind.
#
#   1. No test asks for the system temp directory itself. A fixed name in there
#      is shared by every test process on the machine; TestHelpers::tempRoot()
#      (support/temp_root.hpp) is the folder to use.
#   2. The runner removes that folder, with whatever a case left in it.
#
# Inputs (-D): TESTS_SOURCE_DIR, YSE_TESTS (the test binary) and WORK_DIR (used
# as the inner run's temp directory).

foreach(_var TESTS_SOURCE_DIR YSE_TESTS WORK_DIR)
  if(NOT DEFINED ${_var})
    message(FATAL_ERROR "temp_root_check: ${_var} is not set")
  endif()
endforeach()

# 1. The helper and its own test are the only users.
file(GLOB_RECURSE _sources
  "${TESTS_SOURCE_DIR}/*.cpp" "${TESTS_SOURCE_DIR}/*.hpp" "${TESTS_SOURCE_DIR}/*.h")
list(FILTER _sources EXCLUDE REGEX "/support/(test_)?temp_root\\.[ch]pp$")
set(_offenders "")
foreach(_source IN LISTS _sources)
  file(STRINGS "${_source}" _hits REGEX "temp_directory_path")
  if(_hits)
    list(APPEND _offenders "${_source}")
  endif()
endforeach()
if(_offenders)
  list(JOIN _offenders "\n  " _text)
  message(FATAL_ERROR
    "These use temp_directory_path(), which every test process on the machine "
    "shares (issue #1505). Use TestHelpers::tempRoot() from "
    "support/temp_root.hpp:\n  ${_text}")
endif()

# 2. TMPDIR is the POSIX variable, TMP and TEMP the Windows ones.
file(REMOVE_RECURSE "${WORK_DIR}")
file(MAKE_DIRECTORY "${WORK_DIR}")
set(ENV{TMPDIR} "${WORK_DIR}")
set(ENV{TMP} "${WORK_DIR}")
set(ENV{TEMP} "${WORK_DIR}")
execute_process(
  COMMAND "${YSE_TESTS}" --test-suite=temproot
  OUTPUT_VARIABLE _out
  ERROR_VARIABLE _out
  RESULT_VARIABLE _rc
  TIMEOUT 60)
if(NOT _rc EQUAL 0 OR NOT _out MATCHES "test cases: +[1-9]")
  message(FATAL_ERROR "the temproot suite failed (${_rc}):\n${_out}")
endif()
file(GLOB _left "${WORK_DIR}/*")
if(_left)
  message(FATAL_ERROR "yse_tests left files in its temp directory: ${_left}\n${_out}")
endif()
