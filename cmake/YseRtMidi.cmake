# YseRtMidi.cmake — RtMidi built from source and linked statically (#1412)
#
# Included by the root CMakeLists.txt when YSE_STATIC_RTMIDI is ON (Linux,
# where it is the default). Defines yse_rtmidi: a static, position-independent
# library of RtMidi.cpp at the pinned release below. Its RtMidi.h is the one
# every YSE TU includes, through yse::rtmidi.
#
# Why: the distro librtmidi's soname follows the distro release
# (librtmidi.so.6 on Ubuntu 24.04, librtmidi.so.7 on 26.04), so a libyse.so
# linked to one does not load on the other. Linked statically, the MIDI backend
# needs only libasound.so.2 and libjack.so.0. On Debian/Ubuntu libportaudio2
# depends on both already, and neither soname has changed in over a decade.
#
# Only RtMidi.cpp is compiled, with the backends Debian/Ubuntu enable in their
# librtmidi: ALSA (required) and JACK (when its development files are found).
# RtMidi's own CMakeLists.txt is not used. It builds a shared library by
# default, adds tests and install rules, and appends -Werror to GCC Debug
# builds.
#
# Offline: set FETCHCONTENT_SOURCE_DIR_RTMIDI to an RtMidi 6.0.0 source tree,
# or configure with -DYSE_STATIC_RTMIDI=OFF to link the system librtmidi.

include(FetchContent)
include(CheckSymbolExists)
include(CMakePushCheckState)

pkg_check_modules(YseAlsa REQUIRED IMPORTED_TARGET alsa)
pkg_check_modules(YseJack QUIET IMPORTED_TARGET jack)

FetchContent_Declare(
  rtmidi
  GIT_REPOSITORY https://github.com/thestk/rtmidi.git
  GIT_TAG        1e5b49925aa60065db52de44c366d446a902547b # 6.0.0
  # Holds no CMakeLists.txt, so FetchContent_MakeAvailable fetches the tree
  # without adding RtMidi's own build.
  SOURCE_SUBDIR  yse-no-cmake
)
FetchContent_MakeAvailable(rtmidi)

add_library(yse_rtmidi STATIC ${rtmidi_SOURCE_DIR}/RtMidi.cpp)
# Linked into libyse.so.
set_target_properties(yse_rtmidi PROPERTIES POSITION_INDEPENDENT_CODE ON)
# SYSTEM, because the YSE TUs that include RtMidi.h build with -Wall -Wextra
# -Wpedantic.
target_include_directories(yse_rtmidi SYSTEM PUBLIC ${rtmidi_SOURCE_DIR})
target_compile_definitions(yse_rtmidi PRIVATE __LINUX_ALSA__)
target_link_libraries(yse_rtmidi PRIVATE PkgConfig::YseAlsa Threads::Threads)
# Upstream code: its warnings are not ours to act on.
target_compile_options(yse_rtmidi PRIVATE -w)

set(_yse_rtmidi_apis "ALSA")
if(YseJack_FOUND)
  # As Debian's build of RtMidi: HAVE_SEMAPHORE lets closePort() wait for
  # queued JACK output (glibc has sem_timedwait), and JACK_HAS_PORT_RENAME
  # picks jack_port_rename over the deprecated jack_port_set_name.
  cmake_push_check_state(RESET)
  set(CMAKE_REQUIRED_INCLUDES ${YseJack_INCLUDE_DIRS})
  set(CMAKE_REQUIRED_LIBRARIES ${YseJack_LINK_LIBRARIES})
  check_symbol_exists(jack_port_rename jack/jack.h YSE_JACK_HAS_PORT_RENAME)
  cmake_pop_check_state()
  target_compile_definitions(yse_rtmidi PRIVATE __UNIX_JACK__ HAVE_SEMAPHORE)
  if(YSE_JACK_HAS_PORT_RENAME)
    target_compile_definitions(yse_rtmidi PRIVATE JACK_HAS_PORT_RENAME)
  endif()
  target_link_libraries(yse_rtmidi PRIVATE PkgConfig::YseJack)
  string(APPEND _yse_rtmidi_apis ", JACK")
endif()
message(STATUS "RtMidi 6.0.0 built from source and linked statically "
  "(${_yse_rtmidi_apis}) — MIDI device backend enabled")
unset(_yse_rtmidi_apis)
