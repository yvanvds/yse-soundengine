// Sound files with instrument data and loops, for the tests of
// DSP::sampleBuffer::info and ~info (issue #1138).
//
// WavWithLoops goes through libsndfile, which writes a WAV smpl chunk from
// SFC_SET_INSTRUMENT. libsndfile does not write an AIFF INST chunk, so
// AiffWithInstrument builds the file byte by byte: FORM / COMM / MARK / INST
// / SSND, 16-bit, big-endian, with the sustain and release loops pointing at
// markers, the way a sampler saves one.
//
// TruncatedFlac and Mp3WithoutLength make the two kinds of file that end before
// the length libsndfile gives (issues #1560, #1562): a damaged one, and a
// healthy one whose length is only estimated.
#pragma once

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>
#include <vector>
#include <sndfile.hh>

namespace TestHelpers {

  // A loop as a file states it, in frames. mode 0 is "no loop".
  struct FixtureLoop {
    int mode = 1; // AIFF: 0 none, 1 forward, 2 forward/backward
    std::uint32_t start = 0;
    std::uint32_t end = 0;
  };

  // A WAV file, 32-bit float, every sample 0.25, with a smpl chunk holding
  // `loops` (at most two are written by this helper's callers).
  inline bool WavWithLoops(const std::string& path, int channels, int frames, int rate,
                           int baseNote, int detune, const std::vector<FixtureLoop>& loops) {
    SndfileHandle file(path, SFM_WRITE, SF_FORMAT_WAV | SF_FORMAT_FLOAT, channels, rate);
    if (!file) return false;
    SF_INSTRUMENT inst{};
    inst.basenote = static_cast<char>(baseNote);
    inst.detune = static_cast<char>(detune);
    inst.velocity_lo = 0;
    inst.velocity_hi = 127;
    inst.key_lo = 0;
    inst.key_hi = 127;
    inst.gain = 1;
    inst.loop_count = static_cast<int>(loops.size());
    for (std::size_t i = 0; i < loops.size() && i < 16; ++i) {
      inst.loops[i].mode = loops[i].mode == 2 ? SF_LOOP_ALTERNATING : SF_LOOP_FORWARD;
      inst.loops[i].start = loops[i].start;
      inst.loops[i].end = loops[i].end;
      inst.loops[i].count = 0;
    }
    if (file.command(SFC_SET_INSTRUMENT, &inst, sizeof(inst)) != SF_TRUE) return false;
    const std::vector<float> samples(static_cast<std::size_t>(channels) * frames, 0.25f);
    return file.writef(samples.data(), frames) == frames;
  }

  // The instrument fields of an AIFF INST chunk.
  struct FixtureInstrument {
    int baseNote = 60;
    int detune = 0; // cents, -50..50
    int keyLow = 0;
    int keyHigh = 127;
    int velocityLow = 1;
    int velocityHigh = 127;
    int gain = 0; // dB
    FixtureLoop sustain;
    FixtureLoop release;
  };

  namespace detail {
    struct beWriter {
      std::vector<unsigned char> bytes;
      void u8(int v) {
        bytes.push_back(static_cast<unsigned char>(v & 0xff));
      }
      void u16(int v) {
        u8(v >> 8);
        u8(v);
      }
      void u32(std::uint32_t v) {
        u16(static_cast<int>(v >> 16));
        u16(static_cast<int>(v & 0xffff));
      }
      void id(const char* four) {
        for (int i = 0; i < 4; ++i)
          u8(four[i]);
      }
      void chunk(const char* four, const beWriter& body) {
        id(four);
        u32(static_cast<std::uint32_t>(body.bytes.size()));
        bytes.insert(bytes.end(), body.bytes.begin(), body.bytes.end());
        if ((body.bytes.size() & 1) != 0) u8(0);
      }
    };
  } // namespace detail

  // A 16-bit AIFF file of silence with an INST chunk and four markers for
  // its loops. `rate` is a whole number of Hz (not 0), written as an 80-bit
  // extended float.
  inline bool AiffWithInstrument(const std::string& path, int channels, int frames,
                                 std::uint32_t rate, const FixtureInstrument& inst) {
    detail::beWriter comm;
    comm.u16(channels);
    comm.u32(static_cast<std::uint32_t>(frames));
    comm.u16(16);
    int exponent = 31;
    while (exponent > 0 && (rate & (1u << exponent)) == 0)
      exponent--;
    comm.u16(16383 + exponent);
    const std::uint64_t mantissa = static_cast<std::uint64_t>(rate) << (63 - exponent);
    comm.u32(static_cast<std::uint32_t>(mantissa >> 32));
    comm.u32(static_cast<std::uint32_t>(mantissa & 0xffffffffu));

    detail::beWriter mark;
    mark.u16(4);
    const std::uint32_t positions[4] = {inst.sustain.start, inst.sustain.end, inst.release.start,
                                        inst.release.end};
    for (int i = 0; i < 4; ++i) {
      mark.u16(i + 1);
      mark.u32(positions[i]);
      mark.u8(1); // a one-letter name, so the pstring is even with its count
      mark.u8('a' + i);
    }

    detail::beWriter body;
    body.u8(inst.baseNote);
    body.u8(inst.detune);
    body.u8(inst.keyLow);
    body.u8(inst.keyHigh);
    body.u8(inst.velocityLow);
    body.u8(inst.velocityHigh);
    body.u16(inst.gain);
    body.u16(inst.sustain.mode);
    body.u16(1);
    body.u16(2);
    body.u16(inst.release.mode);
    body.u16(3);
    body.u16(4);

    detail::beWriter ssnd;
    ssnd.u32(0);
    ssnd.u32(0);
    for (int i = 0; i < frames * channels; ++i)
      ssnd.u16(0);

    detail::beWriter form;
    form.id("AIFF");
    form.chunk("COMM", comm);
    form.chunk("MARK", mark);
    form.chunk("INST", body);
    form.chunk("SSND", ssnd);
    detail::beWriter file;
    file.chunk("FORM", form);

    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(file.bytes.data()),
              static_cast<std::streamsize>(file.bytes.size()));
    return static_cast<bool>(out);
  }

  // What a fixture that ends early came to.
  enum class ShortFile { MADE, UNSUPPORTED, FAILED };

  namespace detail {
    // Frame n of a noise that does not compress away, within -0.5..0.5.
    inline float noiseAt(long n) {
      const std::uint32_t h = static_cast<std::uint32_t>(n) * 2654435761u;
      return static_cast<float>((h >> 8) & 0xFFFF) / 65536.f - 0.5f;
    }

    inline ShortFile writeNoise(const std::string& path, int format, int channels, long frames,
                                int rate) {
      SndfileHandle file(path, SFM_WRITE, format, channels, rate);
      if (!file) return ShortFile::UNSUPPORTED;
      int constantBitrate = 0; // SF_BITRATE_MODE_CONSTANT; only an MP3 takes it
      file.command(0x1305 /* SFC_SET_BITRATE_MODE */, &constantBitrate, sizeof(constantBitrate));
      std::vector<float> samples(static_cast<std::size_t>(frames) * channels);
      for (std::size_t n = 0; n < samples.size(); ++n)
        samples[n] = noiseAt(static_cast<long>(n));
      return file.writef(samples.data(), frames) == frames ? ShortFile::MADE : ShortFile::FAILED;
    }

    // Whether the file opens and reading it ends before the length it gives.
    inline bool endsEarly(const std::string& path) {
      SndfileHandle file(path);
      if (!file || file.frames() <= 0) return false;
      std::vector<float> samples(static_cast<std::size_t>(file.frames()) * file.channels());
      const sf_count_t got = file.readf(samples.data(), file.frames());
      return got > 0 && got < file.frames();
    }
  } // namespace detail

  // A 16-bit FLAC of `frames` frames of noise, cut to half its size: it opens
  // with the full length, and reading it ends early. A WAV cannot stand in:
  // libsndfile corrects its length to the size of the file.
  inline ShortFile TruncatedFlac(const std::string& path, int channels, long frames, int rate) {
    const ShortFile made =
        detail::writeNoise(path, SF_FORMAT_FLAC | SF_FORMAT_PCM_16, channels, frames, rate);
    if (made != ShortFile::MADE) return made;
    std::error_code ec;
    std::filesystem::resize_file(path, std::filesystem::file_size(path, ec) / 2, ec);
    return !ec && detail::endsEarly(path) ? ShortFile::MADE : ShortFile::FAILED;
  }

  // A complete mono MP3 that does not state its length, as many encoders and
  // stream recorders write: libsndfile estimates the length from the file size,
  // and the padding at the end makes that too long. libsndfile only writes MP3s that
  // do state it, in the "Xing" or "Info" field of the first frame, so that field
  // is blanked. UNSUPPORTED where libsndfile has no MP3 (before 1.1, Android).
  inline ShortFile Mp3WithoutLength(const std::string& path, long frames) {
    // SF_FORMAT_MPEG | SF_FORMAT_MPEG_LAYER_III, which libsndfile 1.0 lacks.
    const ShortFile made = detail::writeNoise(path, 0x230000 | 0x0082, 1, frames, 44100);
    if (made != ShortFile::MADE) return made;
    std::string bytes;
    {
      std::ifstream in(path, std::ios::binary);
      bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    std::size_t field = bytes.substr(0, 4096).find("Xing");
    if (field == std::string::npos) field = bytes.substr(0, 4096).find("Info");
    if (field == std::string::npos) return ShortFile::FAILED;
    bytes.replace(field, 4, 4, '\0');
    bytes.append(1000, '\0');
    {
      std::ofstream out(path, std::ios::binary | std::ios::trunc);
      out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    }
    return detail::endsEarly(path) ? ShortFile::MADE : ShortFile::FAILED;
  }

} // namespace TestHelpers
