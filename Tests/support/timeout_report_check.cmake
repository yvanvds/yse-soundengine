# yse_tests_timeout_report (issue #1327): a ctest entry that runs out of time
# names the case it was in.
#
# By default ctest SIGKILLs a timed-out test, and the test binary's stdout, a
# pipe and so block-buffered, loses whatever it still held. #1327's log ended on
# a case header and was read as a hang in that case, while the process was only
# slow and well past it. Tests/CMakeLists.txt therefore gives every entry
# TIMEOUT_SIGNAL_NAME SIGTERM, which doctest's signal handler turns into
# "test case CRASHED: SIGTERM" under the running case.
#
# This script checks both halves of that:
#   1. It times out a case on purpose, under the signal settings yse_unit_tests
#      really has, and requires the log to name that case. Without the settings
#      the process is killed silently and this fails.
#   2. Every entry in TESTS_DIR has those settings, so an entry registered after
#      the block that applies them fails here rather than at its first timeout.
#
# Inputs (-D): CTEST, TESTS_DIR (the binary dir holding the entries), YSE_TESTS
# (the test binary) and WORK_DIR (scratch directory for the inner ctest run).

foreach(_var CTEST TESTS_DIR YSE_TESTS WORK_DIR)
  if(NOT DEFINED ${_var})
    message(FATAL_ERROR "timeout_report_check: ${_var} is not set")
  endif()
endforeach()

execute_process(
  COMMAND "${CTEST}" --test-dir "${TESTS_DIR}" --show-only=json-v1
  OUTPUT_VARIABLE _json
  RESULT_VARIABLE _rc
  TIMEOUT 60)
if(NOT _rc EQUAL 0)
  message(FATAL_ERROR "ctest --show-only=json-v1 failed (${_rc})")
endif()

# name -> "<signal>|<grace>" for every entry, "" where the signal is unset.
string(JSON _count LENGTH "${_json}" tests)
math(EXPR _last "${_count} - 1")
set(_unset "")
set(_unit_signal "")
set(_unit_grace "")
foreach(_i RANGE ${_last})
  string(JSON _name GET "${_json}" tests ${_i} name)
  set(_signal "")
  set(_grace "")
  string(JSON _type ERROR_VARIABLE _err TYPE "${_json}" tests ${_i} properties)
  if(_type STREQUAL "ARRAY")
    string(JSON _nprops LENGTH "${_json}" tests ${_i} properties)
    math(EXPR _plast "${_nprops} - 1")
    foreach(_p RANGE ${_plast})
      string(JSON _pname GET "${_json}" tests ${_i} properties ${_p} name)
      if(_pname STREQUAL "TIMEOUT_SIGNAL_NAME")
        string(JSON _signal GET "${_json}" tests ${_i} properties ${_p} value)
      elseif(_pname STREQUAL "TIMEOUT_SIGNAL_GRACE_PERIOD")
        string(JSON _grace GET "${_json}" tests ${_i} properties ${_p} value)
      endif()
    endforeach()
  endif()
  if(_signal STREQUAL "")
    list(APPEND _unset "${_name}")
  endif()
  if(_name STREQUAL "yse_unit_tests")
    set(_unit_signal "${_signal}")
    set(_unit_grace "${_grace}")
  endif()
endforeach()

# 1. Time a case out under yse_unit_tests' settings and read what it leaves.
set(_props "TIMEOUT 3")
if(NOT _unit_signal STREQUAL "")
  string(APPEND _props " TIMEOUT_SIGNAL_NAME ${_unit_signal}")
endif()
if(NOT _unit_grace STREQUAL "")
  string(APPEND _props " TIMEOUT_SIGNAL_GRACE_PERIOD ${_unit_grace}")
endif()
file(REMOVE_RECURSE "${WORK_DIR}")
file(MAKE_DIRECTORY "${WORK_DIR}")
file(WRITE "${WORK_DIR}/CTestTestfile.cmake"
  "add_test(timeout_report \"${YSE_TESTS}\" \"--test-suite=timeoutreport\" \"--no-skip\")\n"
  "set_tests_properties(timeout_report PROPERTIES ${_props})\n")
execute_process(
  COMMAND "${CTEST}" --test-dir "${WORK_DIR}" --output-on-failure
  OUTPUT_VARIABLE _out
  ERROR_VARIABLE _out
  TIMEOUT 120)
string(FIND "${_out}" "timeoutreport: still running when ctest's timeout signal arrives" _named)
string(FIND "${_out}" "test case CRASHED: SIG" _crashed)
if(_named EQUAL -1 OR _crashed EQUAL -1)
  message(FATAL_ERROR
    "A timed-out yse_tests run did not name the case it was in (issue #1327).\n"
    "yse_unit_tests has TIMEOUT_SIGNAL_NAME '${_unit_signal}'; without a signal "
    "doctest can catch, ctest SIGKILLs the process and its buffered log is lost.\n"
    "Inner ctest output:\n${_out}")
endif()

# 2. Every entry gets the same chance to say where it was.
if(_unset)
  list(JOIN _unset ", " _unset_text)
  message(FATAL_ERROR
    "These ctest entries have no TIMEOUT_SIGNAL_NAME, so a timeout loses their "
    "log (issue #1327): ${_unset_text}. Register them before the block in "
    "Tests/CMakeLists.txt that sets it.")
endif()

message(STATUS "a timed-out entry names its case; all ${_count} entries send ${_unit_signal}")
