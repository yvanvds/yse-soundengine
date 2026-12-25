# YseContentPack.cmake — optional bundled content pack (issue #179)
#
# The content pack is an OPTIONAL asset pack (wavetables, SFZ instruments, FM
# banks). It is NEVER baked into the library binary — libyse links no asset —
# and it costs a default build nothing: with both options below OFF this module
# only sets cache variables and returns.
#
# Layout (content/, "TestResources-style"):
#   wavetables/        single-cycle tables (VA/wavetable voice, #175)
#   sfz/               SFZ v1-subset instruments (#172/#173) + samples/
#   fm/original/       CC0 FM bank authored by us
#   pins/              SHA-256 lists of the instruments that can be fetched alone
#
# The repo commits a small CC0 seed (authored via content/tools/generate_content.py).
# Large third-party CC0/CC-BY collections are pulled on demand by the opt-in
# fetch path from content/pack-manifest.cmake.
#
# Options:
#   YSE_FETCH_CONTENT_PACK   (OFF) download + verify the selected sources
#   YSE_CONTENT_PACK_SELECT  (starter) which sources to download
#   YSE_INSTALL_CONTENT_PACK (OFF) install the pack next to the library
#   YSE_CONTENT_PACK_DIR     (content/) where the pack lives / is assembled
#
# Tests/cmake/test_content_pack_fetch.cmake runs this file in script mode, with
# its own manifest in _yse_content_manifest.

option(YSE_FETCH_CONTENT_PACK
  "Download the selected third-party content pack sources, verified against pinned SHA-256 hashes (opt-in)"
  OFF)
set(YSE_CONTENT_PACK_SELECT "starter"
  CACHE STRING "Content pack sources to fetch: 'starter', 'all', or names from content/pack-manifest.cmake (semicolon list)")
option(YSE_INSTALL_CONTENT_PACK
  "Install the content pack under <prefix>/share/yse/content"
  OFF)
get_filename_component(_yse_content_seed "${CMAKE_CURRENT_LIST_DIR}/../content" ABSOLUTE)
set(YSE_CONTENT_PACK_DIR "${_yse_content_seed}"
  CACHE PATH "Root directory of the bundled content pack (seed + any fetched sources)")

# Sets ${out} to whether the manifest row `name` is selected, and records the
# name so that a selection matching no row can be reported. `groups` are the
# group names ('starter', 'all') the row belongs to.
function(_yse_content_wanted name groups out)
  set_property(GLOBAL APPEND PROPERTY YSE_CONTENT_NAMES "${name}")
  set(_wanted FALSE)
  foreach(_key IN LISTS name groups)
    if(_key IN_LIST YSE_CONTENT_PACK_SELECT)
      set(_wanted TRUE)
    endif()
  endforeach()
  set(${out} ${_wanted} PARENT_SCOPE)
endfunction()

# Downloads `url` to `file` unless it is already there with the right hash. The
# bytes only get their final name after they matched, so an interrupted or
# tampered download never leaves a wrong file behind.
function(_yse_content_download url file sha256)
  if(EXISTS "${file}")
    file(SHA256 "${file}" _have)
    if(_have STREQUAL sha256)
      return()
    endif()
  endif()
  file(DOWNLOAD "${url}" "${file}.part" INACTIVITY_TIMEOUT 60 STATUS _status)
  list(GET _status 0 _code)
  if(NOT _code EQUAL 0)
    list(GET _status 1 _message)
    file(REMOVE "${file}.part")
    message(FATAL_ERROR "Content pack: download of ${url} failed: ${_message}")
  endif()
  file(SHA256 "${file}.part" _have)
  if(NOT _have STREQUAL sha256)
    file(REMOVE "${file}.part")
    message(FATAL_ERROR
      "Content pack: ${url} does not match its pinned SHA-256\n"
      "  expected ${sha256}\n"
      "  got      ${_have}")
  endif()
  file(RENAME "${file}.part" "${file}")
endfunction()

# Moves everything in `from` into `to`, merging with what is there already.
function(_yse_content_merge from to)
  file(MAKE_DIRECTORY "${to}")
  file(GLOB _entries RELATIVE "${from}" "${from}/*")
  foreach(_entry IN LISTS _entries)
    if(IS_DIRECTORY "${from}/${_entry}" AND EXISTS "${to}/${_entry}")
      _yse_content_merge("${from}/${_entry}" "${to}/${_entry}")
    else()
      file(RENAME "${from}/${_entry}" "${to}/${_entry}")
    endif()
  endforeach()
endfunction()

# A complete library: one archive, extracted under ${YSE_CONTENT_PACK_DIR}/DEST
# without the archive's own top-level folder. Member of the group 'all'.
#
# A re-configure is idempotent: the .fetched marker holds the hash of what was
# extracted, so work already done is skipped and a changed pin is fetched.
function(yse_content_source)
  cmake_parse_arguments(PARSE_ARGV 0 A "" "NAME;URL;SHA256;DEST;LICENSE" "")
  if(NOT A_NAME OR NOT A_URL OR NOT A_SHA256 OR NOT A_DEST)
    message(FATAL_ERROR "yse_content_source: NAME, URL, SHA256 and DEST are required")
  endif()
  _yse_content_wanted("${A_NAME}" "all" _wanted)
  if(NOT _wanted)
    return()
  endif()

  set(_dest "${YSE_CONTENT_PACK_DIR}/${A_DEST}")
  set(_marker "${_dest}/.fetched")
  if(EXISTS "${_marker}")
    file(READ "${_marker}" _fetched)
    if(_fetched STREQUAL "${A_NAME} ${A_SHA256}\n")
      message(STATUS "Content pack: '${A_NAME}' already present — skipping")
      return()
    endif()
    message(WARNING
      "Content pack: ${_dest} holds another version of '${A_NAME}'. The pinned "
      "version is added to it; files only the old version had stay behind. "
      "Delete the folder and configure again for a clean copy.")
  endif()

  message(STATUS "Content pack: fetching '${A_NAME}' (${A_LICENSE}) → ${A_DEST}")
  get_filename_component(_ext "${A_URL}" LAST_EXT)
  set(_archive "${CMAKE_BINARY_DIR}/_content/${A_NAME}${_ext}")
  _yse_content_download("${A_URL}" "${_archive}" "${A_SHA256}")

  # Staged inside DEST, so that the merge is a rename on one file system.
  set(_staging "${_dest}/.extract")
  file(REMOVE_RECURSE "${_staging}")
  file(ARCHIVE_EXTRACT INPUT "${_archive}" DESTINATION "${_staging}")
  set(_root "${_staging}")
  file(GLOB _top "${_staging}/*")
  list(LENGTH _top _count)
  if(_count EQUAL 1 AND IS_DIRECTORY "${_top}")
    set(_root "${_top}")
  endif()
  _yse_content_merge("${_root}" "${_dest}")
  file(REMOVE_RECURSE "${_staging}")
  file(WRITE "${_marker}" "${A_NAME} ${A_SHA256}\n")
  file(REMOVE "${_archive}")
endfunction()

# One instrument out of a library: the files listed in content/pins/NAME.sha256
# (sha256sum format, paths relative to URL and to DEST), downloaded one by one.
# It lands where the complete library would put it. STARTER adds it to the group
# 'starter'.
function(yse_content_instrument)
  cmake_parse_arguments(PARSE_ARGV 0 A "STARTER" "NAME;URL;DEST;LICENSE" "")
  if(NOT A_NAME OR NOT A_URL OR NOT A_DEST)
    message(FATAL_ERROR "yse_content_instrument: NAME, URL and DEST are required")
  endif()
  set(_groups "")
  if(A_STARTER)
    set(_groups "starter")
  endif()
  _yse_content_wanted("${A_NAME}" "${_groups}" _wanted)
  if(NOT _wanted)
    return()
  endif()

  get_filename_component(_pins "${_yse_content_manifest}" DIRECTORY)
  string(APPEND _pins "/pins/${A_NAME}.sha256")
  file(SHA256 "${_pins}" _pins_sha)
  set(_dest "${YSE_CONTENT_PACK_DIR}/${A_DEST}")
  set(_marker "${_dest}/.fetched-${A_NAME}")
  if(EXISTS "${_marker}")
    file(READ "${_marker}" _fetched)
    if(_fetched STREQUAL "${_pins_sha}\n")
      message(STATUS "Content pack: '${A_NAME}' already present — skipping")
      return()
    endif()
  endif()

  message(STATUS "Content pack: fetching '${A_NAME}' (${A_LICENSE}) → ${A_DEST}")
  file(STRINGS "${_pins}" _lines REGEX "^[0-9a-f]+  .")
  if(NOT _lines)
    message(FATAL_ERROR "Content pack: ${_pins} lists no files")
  endif()
  foreach(_line IN LISTS _lines)
    string(SUBSTRING "${_line}" 0 64 _sha)
    string(SUBSTRING "${_line}" 66 -1 _path)
    # The characters in these libraries' file names that a URL cannot carry.
    string(REPLACE "%" "%25" _url_path "${_path}")
    string(REPLACE " " "%20" _url_path "${_url_path}")
    string(REPLACE "#" "%23" _url_path "${_url_path}")
    get_filename_component(_dir "${_dest}/${_path}" DIRECTORY)
    file(MAKE_DIRECTORY "${_dir}")
    _yse_content_download("${A_URL}/${_url_path}" "${_dest}/${_path}" "${_sha}")
  endforeach()
  file(WRITE "${_marker}" "${_pins_sha}\n")
endfunction()

if(YSE_FETCH_CONTENT_PACK)
  if(NOT _yse_content_manifest)
    set(_yse_content_manifest "${_yse_content_seed}/pack-manifest.cmake")
  endif()
  message(STATUS "Content pack: assembling '${YSE_CONTENT_PACK_SELECT}' in ${YSE_CONTENT_PACK_DIR}")

  # A pack assembled outside the source tree gets the committed seed as well.
  get_filename_component(_yse_content_target "${YSE_CONTENT_PACK_DIR}" ABSOLUTE)
  if(NOT _yse_content_target STREQUAL _yse_content_seed)
    file(COPY
      "${_yse_content_seed}/ATTRIBUTION-Salamander.txt"
      "${_yse_content_seed}/fm"
      DESTINATION "${YSE_CONTENT_PACK_DIR}")
    file(COPY
      "${_yse_content_seed}/sfz/yse_pulse.sfz"
      "${_yse_content_seed}/sfz/samples"
      DESTINATION "${YSE_CONTENT_PACK_DIR}/sfz")
    file(COPY "${_yse_content_seed}/wavetables"
      DESTINATION "${YSE_CONTENT_PACK_DIR}"
      FILES_MATCHING PATTERN "ysewt_*.wav" PATTERN "akwf" EXCLUDE)
  endif()

  set_property(GLOBAL PROPERTY YSE_CONTENT_NAMES "")
  include("${_yse_content_manifest}")

  get_property(_yse_content_names GLOBAL PROPERTY YSE_CONTENT_NAMES)
  foreach(_name IN LISTS YSE_CONTENT_PACK_SELECT)
    if(NOT _name IN_LIST _yse_content_names AND NOT _name MATCHES "^(starter|all)$")
      list(JOIN _yse_content_names "\n  " _known)
      message(FATAL_ERROR
        "Content pack: YSE_CONTENT_PACK_SELECT names '${_name}', which "
        "${_yse_content_manifest} does not have. Known:\n  starter\n  all\n  ${_known}")
    endif()
  endforeach()
endif()

if(YSE_INSTALL_CONTENT_PACK)
  # Ship the whole pack as data — never linked into the library. Drop the fetch
  # bookkeeping markers from the installed tree.
  install(DIRECTORY "${YSE_CONTENT_PACK_DIR}/"
    DESTINATION "share/yse/content"
    PATTERN ".fetched*" EXCLUDE)
endif()
