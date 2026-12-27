/*
  ==============================================================================

    customFileReader.h
    Created: 23 Apr 2014 5:22:57pm
    Author:  yvan

  ==============================================================================
*/

#ifndef CUSTOMFILEREADER_H_INCLUDED
#define CUSTOMFILEREADER_H_INCLUDED
#include "../classes.hpp"
#include "../headers/types.hpp"

#include <algorithm>

#include <sndfile.hh>

namespace YSE {
  namespace INTERNAL {
    class customFileReader {
    public:
      customFileReader();
      ~customFileReader();

      // Race-free readers of the host's custom-IO callbacks: each call takes
      // one acquire-load of the published snapshot (no locks, no allocation),
      // so loader threads may call these while the control thread activates
      // or deactivates the custom IO layer (#837). All of them report
      // failure (false / -1 / an all-null VIO table) while inactive.
      static bool Open(const char* filename, long long* filesize, void** fileHandle);
      static void Close(void* fileHandle);
      static bool FileExists(const char* filename);
      static long long Read(void* destBuffer, long long maxBytesToRead, void* fileHandle);

      static void UpdateVIO();
      static void ResetVIO();
      static SF_VIRTUAL_IO& GetVIO();
    };

    // Whether libsndfile can only estimate the length of a file of this format
    // (SndfileHandle::format()). It takes the length of an MP3 that does not
    // state it from the file size, so a healthy one can end a little earlier
    // (issue #1562). SF_FORMAT_MPEG by value: libsndfile 1.0 does not have it.
    inline bool lengthIsEstimate(int format) {
      return (format & SF_FORMAT_TYPEMASK) == 0x230000;
    }

    // The first loop that a file of `frames` frames marks, both ends part of it,
    // or -1 and -1 (issue #1522). libsndfile gives the end as the frame after the
    // loop, also for a WAV file, which stores the last frame itself.
    inline void readMarkedLoop(SndfileHandle& handle, long frames, long& start, long& end) {
      start = end = -1;
      SF_INSTRUMENT info{};
      if (handle.command(SFC_GET_INSTRUMENT, &info, sizeof(info)) != SF_TRUE) return;
      if (info.loop_count < 1 || info.loops[0].mode == SF_LOOP_NONE) return;
      const long long first = info.loops[0].start;
      const long long last = std::min<long long>(info.loops[0].end, frames) - 1;
      if (first >= last) return; // empty, reversed or past the end of the file
      start = static_cast<long>(first);
      end = static_cast<long>(last);
    }

    // Staging slots, written by the control thread (YSE::io setters) and
    // snapshotted by customFileReader::UpdateVIO() when the layer activates.
    // Never read these from loader threads — that is the #837 data race; go
    // through the customFileReader accessors above instead.
    namespace CALLBACK {
      extern bool (*openPtr)(const char* filename, long long* filesize, void** fileHandle);
      extern void (*closePtr)(void* fileHandle);
      extern long long (*readPtr)(void* destBuffer, long long maxBytesToRead, void* fileHandle);
      extern long long (*getPosPtr)(void* fileHandle);
      extern bool (*fileExists)(const char* filename);
      extern long long (*lengthPtr)(void* fileHandle);
      extern long long (*seekPtr)(long long offset, int whence, void* fileHandle);
    } // namespace CALLBACK

  } // namespace INTERNAL
} // namespace YSE

#endif // CUSTOMFILEREADER_H_INCLUDED
