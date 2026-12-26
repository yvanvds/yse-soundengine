/*
  ==============================================================================

    lsfSoundfile.h
    Created: 28 Jul 2016 9:30:04pm
    Author:  yvan

  ==============================================================================
*/

#if LIBSOUNDFILE_BACKEND

#ifndef LSFSOUNDFILE_H_INCLUDED
#define LSFSOUNDFILE_H_INCLUDED

#ifdef _MSC_VER
#pragma comment(lib, "libsndfile-1.lib")
#endif

#include "abstractSoundFile.h"
#include "sndfile.hh"

namespace YSE {

  namespace INTERNAL {

    class soundFile : public abstractSoundFile {
    public:
      soundFile(const std::string& fileName);
      soundFile(const std::string& ID, char* fileBuffer, int length);
      soundFile(YSE::DSP::buffer* buffer);
      soundFile(MULTICHANNELBUFFER* buffer);
      ~soundFile() override;

      using abstractSoundFile::abstractSoundFile;

      void loadStreaming() override; // load from disk
      void loadNonStreaming() override;

    private:
      // For the loaders, once the length is known: a file without frames ends
      // INVALID, as an unreadable one does. Looping it, the read loop would wrap
      // the position by nothing forever (issue #1556).
      Bool refuseEmpty();
      // Fill `dest` with up to STREAM_BUFFERSIZE frames from the current handle
      // position, zero-padding the tail at non-loop EOF. Returns the number of
      // real (non-padded) frames written (== STREAM_BUFFERSIZE unless EOF was hit
      // without looping). Does blocking disk I/O — slow pool / load only, never
      // the audio thread (issue #185). Called by the base's fillBackBuffer(),
      // which owns the generation-tagged publication (issues #185/#283).
      UInt fillBuffer(Flt* dest, Bool loop, Bool backward) override;
      // The backward fill (issue #1288): `first` and `last` the resolved region.
      UInt fillBackward(Flt* dest, Bool loop, Long first, Long last);

      SndfileHandle* handle;
      // Custom-IO reader handle for a streaming source (issue #823). Held open
      // for the lifetime of `handle`, which uses it as the user data of every
      // virtual-IO callback, and closed by the destructor. Null for a disk
      // source and for the non-streaming custom-IO path, which closes its own
      // handle as soon as the source has been read into memory.
      void* _ioHandle = nullptr;
    };

  } // namespace INTERNAL

} // namespace YSE

#endif // LSFSOUNDFILE_H_INCLUDED
#endif // LIBSOUNDFILE_BACKEND