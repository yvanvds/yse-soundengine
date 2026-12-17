Install
=======

libYSE builds with CMake 3.20+ on Windows (MSYS2 Clang64, MSVC), Linux, and
Android. The audio backends are PortAudio (desktop) and Oboe (Android);
libsndfile decodes sample files. MIDI device I/O uses RtMidi on desktop and
is gated by the ``YSE_ENABLE_MIDI_DEVICE`` CMake option — on by default on
Windows/Linux, off on Android. Configure with ``-DYSE_ENABLE_MIDI_DEVICE=OFF``
to build without RtMidi.

On Linux and Windows, CMake fetches RtMidi 6.0.0 at configure time and links
it statically into ``libyse.so`` / ``libyse.dll``, which then does not depend
on the system's ``librtmidi`` (``YSE_STATIC_RTMIDI``, on by default). On Linux
it needs the ALSA development files; the JACK ones are optional. Configure with
``-DYSE_STATIC_RTMIDI=OFF`` to link the system ``librtmidi`` instead.

Linux (Debian / Ubuntu)
-----------------------

.. code-block:: sh

   sudo apt install \
     cmake ninja-build clang \
     libportaudio-dev libsndfile1-dev libasound2-dev libjack-jackd2-dev

   cmake -B build -G Ninja
   cmake --build build

Linux (Fedora / RHEL)
---------------------

.. code-block:: sh

   sudo dnf install \
     cmake ninja-build clang \
     portaudio-devel libsndfile-devel alsa-lib-devel \
     pipewire-jack-audio-connection-kit-devel

   cmake -B build -G Ninja
   cmake --build build

Windows (MSYS2 Clang64)
-----------------------

Open an **MSYS2 CLANG64** shell:

.. code-block:: sh

   pacman -S --needed \
     mingw-w64-clang-x86_64-cmake \
     mingw-w64-clang-x86_64-ninja \
     mingw-w64-clang-x86_64-clang \
     mingw-w64-clang-x86_64-portaudio \
     mingw-w64-clang-x86_64-libsndfile \
     git

   cmake -B build -G Ninja
   cmake --build build

The shared library and demo executables land in ``build/bin/``.

Android
-------

The Android build is wired through Gradle in ``Tests/Android/`` and produces
a NativeActivity APK that ships the test suite for two ABIs
(``arm64-v8a`` and ``x86_64``). libsndfile 1.2.2 and Oboe 1.9.3 are fetched
from source on first configure — no system packages required.

Prerequisites:

- NDK r27+ (installed via Android Studio's SDK Manager → NDK (Side by side))
- Gradle 8+ (the wrapper at ``Tests/Android/gradlew`` will use it
  automatically)
- An attached device or emulator at API 26+

.. code-block:: sh

   cd Tests/Android
   ./gradlew installDebug
   adb shell am start -n net.attrx.yse.tests/.MainActivity
   adb logcat -s yse_tests

The release workflow at ``.github/workflows/release.yml`` builds production
multi-ABI archives the same way and publishes them as release assets:
``libyse-vX.Y.Z-android.tar.gz`` holds the stripped ``lib/<abi>/libyse.so``
files and headers, ``libyse-vX.Y.Z-android-symbols.tar.gz`` the same
libraries unstripped (for symbolicating crashes), and
``libsndfile-1.2.2-src.tar.gz`` the LGPL source of the statically linked
libsndfile.

Adding libYSE to your CMake project
-----------------------------------

The simplest setup pulls libYSE in as a subdirectory:

.. code-block:: cmake

   add_subdirectory(third_party/yse-soundengine)

   add_executable(my_app src/main.cpp)
   target_link_libraries(my_app PRIVATE yse)

Then in your code:

.. code-block:: cpp

   #include "yse.hpp"

   int main() {
       YSE::System().init();
       // ... use the engine, calling YSE::System().update() regularly ...
       YSE::System().close();
   }

Verifying the install
---------------------

**Windows.** The build includes the bundled demos. Run one to confirm the
audio device is reachable:

.. code-block:: sh

   cd build/bin
   ./Demo00          # plays drone.ogg
   ./Demo12          # built-in test tone (press 1 to turn it on)

The demos find their audio files through an absolute path compiled in at
build time, so they can be started from any directory.

**Linux and Android.** The demos are Windows-only and are not built there.
Build and run the :doc:`hello_sound` program instead. The C++ call
``YSE::System().AudioTest(true)`` plays the same test tone as ``Demo12`` on
every platform.

Next
----

- :doc:`hello_sound` — a 15-line program that plays a sound.
- :doc:`/tutorials/index` — the full tutorial series.
