# Offline test of cmake/YseContentPack.cmake (#1468), run as a CTest entry:
#
#   cmake -DWORK_DIR=<scratch> -P Tests/cmake/test_content_pack_fetch.cmake
#
# Serves a made-up library through file:// URLs and runs the module on it in
# child cmake processes, so that a failing fetch can be checked too.
cmake_minimum_required(VERSION 3.20)

set(_module "${CMAKE_CURRENT_LIST_DIR}/../../cmake/YseContentPack.cmake")

# ── Child: one configure ──────────────────────────────────────────────────────
if(RUN_MODULE)
  set(CMAKE_BINARY_DIR "${WORK_DIR}/build")
  set(_yse_content_manifest "${WORK_DIR}/repo/pack-manifest.cmake")
  include("${_module}")
  return()
endif()

# ── Parent: the cases ─────────────────────────────────────────────────────────
set(_pack "${WORK_DIR}/pack")

# Runs the module; `expect` is OK, or a regex its error output must match.
function(configure select expect)
  execute_process(
    COMMAND "${CMAKE_COMMAND}" -DRUN_MODULE=ON "-DWORK_DIR=${WORK_DIR}"
            -DYSE_FETCH_CONTENT_PACK=ON "-DYSE_CONTENT_PACK_DIR=${_pack}"
            "-DYSE_CONTENT_PACK_SELECT=${select}" ${ARGN}
            -P "${CMAKE_CURRENT_LIST_FILE}"
    RESULT_VARIABLE _result OUTPUT_VARIABLE _out ERROR_VARIABLE _out)
  # CMake wraps its messages, at a place that depends on the path lengths.
  string(REGEX REPLACE "[ \r\n]+" " " _flat "${_out}")
  if(expect STREQUAL "OK")
    if(NOT _result EQUAL 0)
      message(FATAL_ERROR "select '${select}' failed:\n${_out}")
    endif()
  elseif(_result EQUAL 0 OR NOT _flat MATCHES "${expect}")
    message(FATAL_ERROR "select '${select}' should fail with '${expect}':\n${_out}")
  endif()
endfunction()

function(expect_content file content)
  if(NOT EXISTS "${_pack}/${file}")
    message(FATAL_ERROR "missing: ${file}")
  endif()
  file(READ "${_pack}/${file}" _have)
  if(NOT _have STREQUAL content)
    message(FATAL_ERROR "${file} holds '${_have}', not '${content}'")
  endif()
endfunction()

function(expect_absent)
  foreach(_file IN LISTS ARGN)
    if(EXISTS "${_pack}/${_file}")
      message(FATAL_ERROR "should not exist: ${_file}")
    endif()
  endforeach()
endfunction()

# Packs the library as GitHub does (one top-level folder) and writes a manifest
# and the pins for it.
function(publish)
  file(ARCHIVE_CREATE OUTPUT "${WORK_DIR}/lib.zip" PATHS "lib-0123abc" FORMAT zip
    WORKING_DIRECTORY "${WORK_DIR}")
  file(SHA256 "${WORK_DIR}/lib.zip" _zip)
  set(_url "file://${WORK_DIR}")
  if(NOT WORK_DIR MATCHES "^/")
    set(_url "file:///${WORK_DIR}")
  endif()
  file(WRITE "${WORK_DIR}/repo/pack-manifest.cmake" "
yse_content_source(NAME lib URL \"${_url}/lib.zip\" SHA256 \"${_zip}\" DEST sfz/lib LICENSE CC0-1.0)
yse_content_instrument(STARTER NAME lib-reed URL \"${_url}/lib-0123abc\" DEST sfz/lib LICENSE CC0-1.0)
yse_content_instrument(NAME lib-drum URL \"${_url}/lib-0123abc\" DEST sfz/lib LICENSE CC0-1.0)
")
  file(SHA256 "${WORK_DIR}/lib-0123abc/Wood Winds/A#3.wav" _wav)
  file(SHA256 "${WORK_DIR}/lib-0123abc/Reed.sfz" _sfz)
  file(WRITE "${WORK_DIR}/repo/pins/lib-reed.sha256"
    "# lib@0123abc\n${_wav}  Wood Winds/A#3.wav\n${_sfz}  Reed.sfz\n")
  file(SHA256 "${WORK_DIR}/lib-0123abc/Drum.sfz" _sfz)
  file(WRITE "${WORK_DIR}/repo/pins/lib-drum.sha256" "${_sfz}  Drum.sfz\n")
endfunction()

file(REMOVE_RECURSE "${WORK_DIR}")
file(WRITE "${WORK_DIR}/lib-0123abc/Reed.sfz" "reed")
file(WRITE "${WORK_DIR}/lib-0123abc/Wood Winds/A#3.wav" "a3")
file(WRITE "${WORK_DIR}/lib-0123abc/Drum.sfz" "drum")
publish()

# With the option off nothing is fetched, whatever is selected.
configure("all" OK -DYSE_FETCH_CONTENT_PACK=OFF)
if(EXISTS "${_pack}")
  message(FATAL_ERROR "the option is off, but ${_pack} was created")
endif()

# An empty target folder gets the committed seed and the selection, no more.
configure("starter" OK)
expect_content("sfz/lib/Reed.sfz" "reed")
expect_content("sfz/lib/Wood Winds/A#3.wav" "a3")
expect_absent("sfz/lib/Drum.sfz")
foreach(_seed "sfz/yse_pulse.sfz" "sfz/samples/yse_pulse_c4.wav"
              "wavetables/ysewt_sine.wav" "fm/original/yse_originals.syx")
  if(NOT EXISTS "${_pack}/${_seed}")
    message(FATAL_ERROR "seed not copied: ${_seed}")
  endif()
endforeach()

# A name nothing in the manifest has is an error, not an empty fetch.
configure("lib-tuba" "names 'lib-tuba'")

# The complete library lands on top of the selection, at the same paths.
configure("lib" OK)
expect_content("sfz/lib/Drum.sfz" "drum")
expect_content("sfz/lib/Wood Winds/A#3.wav" "a3")
expect_absent("sfz/lib/lib-0123abc" "sfz/lib/.extract")

# Moved pins are fetched, although an older version is there.
file(WRITE "${WORK_DIR}/lib-0123abc/Reed.sfz" "reed 2")
publish()
configure("starter" OK)
expect_content("sfz/lib/Reed.sfz" "reed 2")
file(WRITE "${WORK_DIR}/lib-0123abc/Drum.sfz" "drum 2")
publish()
configure("all" OK)
expect_content("sfz/lib/Drum.sfz" "drum 2")

# Bytes that do not match the pins stop the configure and are not kept.
file(REMOVE_RECURSE "${_pack}")
file(WRITE "${WORK_DIR}/lib-0123abc/Wood Winds/A#3.wav" "tampered")
configure("lib-reed" "does not match its pinned SHA-256")
expect_absent("sfz/lib/Wood Winds/A#3.wav" "sfz/lib/Wood Winds/A#3.wav.part" "sfz/lib/Reed.sfz")
file(APPEND "${WORK_DIR}/lib.zip" "tampered")
configure("lib" "does not match its pinned SHA-256")
expect_absent("sfz/lib/Drum.sfz")

file(REMOVE_RECURSE "${WORK_DIR}")
