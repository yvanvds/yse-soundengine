/*
  ==============================================================================

    sampleFile.h
    The sound files of an SFZ instrument, and the formats in which their frames
    are kept in memory (issues #1570, #1477).

    Shared by residentSample, which keeps frames for as long as the instrument
    lives, and sampleStream, which reads them while a note plays. Both store what
    they read in the format of the file, so a voice gets the same float from
    either.

    Design: docs/design/sampler_streaming.md ("Samples keep their file format").

  ==============================================================================
*/

#ifndef YSE_SYNTH_SAMPLEFILE_H
#define YSE_SYNTH_SAMPLEFILE_H

#include <cstddef>
#include <cstdint>
#include <vector>

#include <sndfile.hh>

#include "residentSample.hpp"
#include "../headers/types.hpp"

namespace YSE {
  namespace SYNTH {

    // An open sound file: through the host's virtual file system when that is
    // active, as fileBuffer::load does, unless it has to come from the disk.
    struct sampleFile {
      SndfileHandle handle;
      void* ioHandle = nullptr;

      explicit sampleFile(const char* path, bool fromDisk = false);
      ~sampleFile();
      sampleFile(const sampleFile&) = delete;
      sampleFile& operator=(const sampleFile&) = delete;
    };

    // How the frames of a file of this format (SndfileHandle::format()) are kept.
    sampleFormat formatOf(int fileFormat);

    // Whether a seek in such a file gives the same frames as reading up to there:
    // for all that libsndfile calls PCM or float, not for a lossy format.
    bool seeksExactly(int fileFormat);

    // Fills in what the header of an open file says of its audio: format, channels,
    // length, rate and loop. False if there is none.
    bool describe(SndfileHandle& handle, residentSample& sample);

    // The size of a frame of `channels` channels, in bytes.
    std::size_t frameBytes(sampleFormat format, int channels);

    // Reads frames from an open file into a format of ours.
    class frameDecoder {
    public:
      // The next `count` frames, of which it keeps the first `kept` channels, to
      // `to`. Returns how many there were.
      long decode(SndfileHandle& handle, sampleFormat format, int kept, long count,
                  std::uint8_t* to);

    private:
      template <typename Value>
      long decodeAs(SndfileHandle& handle, int kept, long count, std::uint8_t* to);

      std::vector<std::uint8_t> chunk; // what libsndfile gives, all channels
    };

    // The `count` frames at `from` as float, the second of two channels to `right`.
    void framesToFloat(const std::uint8_t* from, sampleFormat format, int channels, int count,
                       Flt* left, Flt* right);

  } // namespace SYNTH
} // namespace YSE

#endif // YSE_SYNTH_SAMPLEFILE_H
