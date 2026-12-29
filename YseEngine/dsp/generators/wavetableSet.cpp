/*
  ==============================================================================

    wavetableSet.cpp
    See wavetableSet.hpp.

    Studied, without taking over code: the documentation of Surge XT on wavetable
    files, for what a clm chunk holds, and V. Välimäki and A. Franck,
    "Higher-order integrated wavetable and sampling synthesis" (2013), for tables
    an octave apart. The formants of the vowels are the averages for men of
    G. Peterson and H. Barney, "Control methods used in a study of the vowels"
    (1952).

  ==============================================================================
*/

#include "wavetableSet.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "../../internal/customFileReader.h"
#include "../../synth/sampleFile.h"
#include "../buffer.hpp"
#include "../fourier/fft.hpp"

namespace YSE {
  namespace DSP {

    // The partials of a frame, as the coefficients of a Fourier transform over its length:
    // partial k is 2 (re[k] cos(k x) - im[k] sin(k x)).
    struct wavetableSet::spectrum {
      static constexpr UInt SIZE = partials(0) + 1;
      std::array<Flt, SIZE> re{};
      std::array<Flt, SIZE> im{};

      void sine(UInt partial, Dbl amplitude) {
        im[partial] = static_cast<Flt>(-0.5 * amplitude);
      }

      // Of `length` samples: any number from SHORTEST_LENGTH.
      static spectrum Of(const Flt* samples, UInt length);
    };

    namespace {

      constexpr Dbl TWO_PI = 6.283185307179586476925;

      wavetableSet::pointer Refuse(std::string* error, const std::string& reason) {
        if (error != nullptr) *error = reason;
        return nullptr;
      }

      // The length of a frame that a clm chunk gives, as in "<!>2048 10000000 ...", or 0.
      UInt ClmLength(SndfileHandle& handle) {
        SF_CHUNK_INFO chunk{};
        std::memcpy(chunk.id, "clm ", 4);
        chunk.id_size = 4;
        SF_CHUNK_ITERATOR* const found = sf_get_chunk_iterator(handle.rawHandle(), &chunk);
        if (found == nullptr || sf_get_chunk_size(found, &chunk) != SF_ERR_NO_ERROR) return 0;
        if (chunk.datalen < 4 || chunk.datalen > 65536) return 0;
        std::vector<char> text(chunk.datalen);
        chunk.data = text.data();
        if (sf_get_chunk_data(found, &chunk) != SF_ERR_NO_ERROR) return 0;
        if (std::memcmp(text.data(), "<!>", 3) != 0) return 0;
        UInt length = 0;
        for (std::size_t i = 3; i < text.size() && text[i] >= '0' && text[i] <= '9'; ++i) {
          length = length * 10 + static_cast<UInt>(text[i] - '0');
          if (length > wavetableSet::LONGEST_LENGTH) return 0;
        }
        return length >= wavetableSet::SHORTEST_LENGTH ? length : 0;
      }

      // Whether a WAV file ends before the samples that its header promises. libsndfile
      // reads such a file as a shorter one.
      bool CutOff(SndfileHandle& handle) {
        const int type = handle.format() & SF_FORMAT_TYPEMASK;
        if (type != SF_FORMAT_WAV && type != SF_FORMAT_WAVEX) return false;
        std::size_t bytes = 0;
        switch (handle.format() & SF_FORMAT_SUBMASK) {
        case SF_FORMAT_PCM_U8:
          bytes = 1;
          break;
        case SF_FORMAT_PCM_16:
          bytes = 2;
          break;
        case SF_FORMAT_PCM_24:
          bytes = 3;
          break;
        case SF_FORMAT_PCM_32:
        case SF_FORMAT_FLOAT:
          bytes = 4;
          break;
        case SF_FORMAT_DOUBLE:
          bytes = 8;
          break;
        default:
          return false;
        }
        SF_CHUNK_INFO chunk{};
        std::memcpy(chunk.id, "data", 4);
        chunk.id_size = 4;
        SF_CHUNK_ITERATOR* const found = sf_get_chunk_iterator(handle.rawHandle(), &chunk);
        if (found == nullptr || sf_get_chunk_size(found, &chunk) != SF_ERR_NO_ERROR) return false;
        // A program that writes to a pipe does not know the length, and gives about the
        // highest number.
        if (chunk.datalen >= 0x7FFF0000U) return false;
        const std::size_t frame = bytes * static_cast<std::size_t>(handle.channels());
        return chunk.datalen / frame > static_cast<std::size_t>(handle.frames());
      }

    } // namespace

    wavetableSet::spectrum wavetableSet::spectrum::Of(const Flt* samples, UInt length) {
      spectrum out;
      // Not the partial at half the sample rate, which has no phase.
      const UInt highest = std::min(partials(0), (length - 1) / 2);
      if ((length & (length - 1)) == 0) {
        buffer in(length);
        std::copy_n(samples, length, in.getPtr());
        realFft transform;
        transform(in);
        const Flt scale = 1.f / static_cast<Flt>(length);
        for (UInt k = 1; k <= highest; ++k) {
          out.re[k] = transform.getReal().getPtr()[k] * scale;
          out.im[k] = transform.getImaginary().getPtr()[k] * scale;
        }
        return out;
      }
      std::vector<Dbl> cosine(length);
      std::vector<Dbl> sine(length);
      for (UInt i = 0; i < length; ++i) {
        const Dbl angle = TWO_PI * static_cast<Dbl>(i) / static_cast<Dbl>(length);
        cosine[i] = std::cos(angle);
        sine[i] = std::sin(angle);
      }
      for (UInt k = 1; k <= highest; ++k) {
        Dbl re = 0.0;
        Dbl im = 0.0;
        UInt at = 0; // k i, modulo the length
        for (UInt i = 0; i < length; ++i) {
          re += static_cast<Dbl>(samples[i]) * cosine[at];
          im -= static_cast<Dbl>(samples[i]) * sine[at];
          at += k;
          if (at >= length) at -= length;
        }
        out.re[k] = static_cast<Flt>(re / static_cast<Dbl>(length));
        out.im[k] = static_cast<Flt>(im / static_cast<Dbl>(length));
      }
      return out;
    }

    // ─── making one ───────────────────────────────────────────────────────────────

    wavetableSet::wavetableSet(const std::vector<spectrum>& frames)
      : frameCount(static_cast<UInt>(frames.size())) {
      std::size_t size = 0;
      for (UInt version = 0; version < VERSIONS; ++version) {
        starts[version] = size;
        size += static_cast<std::size_t>(frameCount) * (TableLength(version) + BEFORE + AFTER);
      }
      tables.resize(size);

      Flt peak = 0.f;
      for (UInt version = 0; version < VERSIONS; ++version) {
        const UInt length = TableLength(version);
        buffer re(length);
        buffer im(length);
        re = 0.f;
        im = 0.f;
        inverseRealFft transform;
        for (UInt frame = 0; frame < frameCount; ++frame) {
          for (UInt k = 1; k <= partials(version); ++k) {
            re.getPtr()[k] = frames[frame].re[k];
            im.getPtr()[k] = frames[frame].im[k];
          }
          const Flt* cycle = transform(re, im).getPtr();
          Flt* table = tables.data() + TableAt(frame, version);
          std::copy_n(cycle, length, table);
          for (UInt i = 0; i < length; ++i)
            peak = std::max(peak, std::fabs(table[i]));
          std::copy_n(cycle + length - BEFORE, BEFORE, table - BEFORE);
          std::copy_n(cycle, AFTER, table + length);
        }
      }
      // What is below this is the rounding of a constant.
      if (peak > 1e-6f)
        for (Flt& sample : tables)
          sample /= peak;
      else
        std::fill(tables.begin(), tables.end(), 0.f);
    }

    wavetableSet::pointer wavetableSet::create(const Flt* samples, std::size_t count, UInt length,
                                               std::string* error) {
      if (samples == nullptr || count == 0) return Refuse(error, "there are no samples");
      if (length == 0) length = count <= LONGEST_CYCLE ? static_cast<UInt>(count) : DEFAULT_LENGTH;
      if (length < SHORTEST_LENGTH || length > LONGEST_LENGTH)
        return Refuse(error, "a frame has " + std::to_string(SHORTEST_LENGTH) + " to " +
                                 std::to_string(LONGEST_LENGTH) + " samples, not " +
                                 std::to_string(length));
      const std::size_t whole = count / length;
      if (whole == 0)
        return Refuse(error, "it has " + std::to_string(count) + " samples, less than a frame of " +
                                 std::to_string(length));
      if (whole > HIGHEST_FRAMES)
        return Refuse(error, "it has " + std::to_string(whole) + " frames of " +
                                 std::to_string(length) + " samples, more than " +
                                 std::to_string(HIGHEST_FRAMES));
      if (!std::all_of(samples, samples + whole * length, [](Flt x) { return std::isfinite(x); }))
        return Refuse(error, "it has samples that are not finite numbers");

      std::vector<spectrum> frames;
      frames.reserve(whole);
      for (std::size_t i = 0; i < whole; ++i)
        frames.push_back(spectrum::Of(samples + i * length, length));
      // Not make_shared: the constructor is private.
      return pointer(new wavetableSet(frames));
    }

    wavetableSet::pointer wavetableSet::load(const char* path, UInt length, std::string* error) {
      if (path == nullptr || path[0] == '\0') return Refuse(error, "there is no file name");
      SYNTH::sampleFile file(path);
      SndfileHandle& handle = file.handle;
      if (!handle || handle.channels() <= 0)
        return Refuse(error, "it is not a sound file that can be read");
      const sf_count_t count = handle.frames();
      if (count <= 0) return Refuse(error, "it has no audio");
      if (count >= static_cast<sf_count_t>(HIGHEST_FRAMES + 1) * LONGEST_LENGTH)
        return Refuse(error, "it is too long for a wavetable");
      if (CutOff(handle)) return Refuse(error, "it is cut off");
      const UInt own = ClmLength(handle);

      constexpr sf_count_t CHUNK = 4096;
      const auto channels = static_cast<std::size_t>(handle.channels());
      std::vector<Flt> chunk(static_cast<std::size_t>(CHUNK) * channels);
      std::vector<Flt> left;
      left.reserve(static_cast<std::size_t>(count));
      while (static_cast<sf_count_t>(left.size()) < count) {
        const sf_count_t got = handle.readf(
            chunk.data(), std::min(CHUNK, count - static_cast<sf_count_t>(left.size())));
        if (got <= 0) return Refuse(error, "it is cut off");
        for (std::size_t i = 0; i < static_cast<std::size_t>(got); ++i)
          left.push_back(chunk[i * channels]);
      }
      return create(left.data(), left.size(), own != 0 ? own : length, error);
    }

    // ─── the built-in sets ────────────────────────────────────────────────────────

    wavetableSet::pointer wavetableSet::builtIn(BUILT_IN which) {
      const auto make = [](UInt count, void (*fill)(spectrum& frame, Dbl position)) {
        std::vector<spectrum> frames(count);
        for (UInt i = 0; i < count; ++i)
          fill(frames[i], static_cast<Dbl>(i) / static_cast<Dbl>(count - 1));
        return pointer(new wavetableSet(frames));
      };

      switch (which) {
      case PULSE_WIDTH: {
        static const pointer set = make(64, [](spectrum& frame, Dbl position) {
          // Around a quarter of the cycle, so the square is up in the first half.
          const Dbl width = 0.5 - 0.45 * position;
          for (UInt k = 1; k <= partials(0); ++k) {
            const Dbl size = std::sin(0.5 * TWO_PI * k * width) / k;
            const Dbl angle = 0.25 * TWO_PI * (k % 4);
            frame.re[k] = static_cast<Flt>(size * std::cos(angle));
            frame.im[k] = static_cast<Flt>(-size * std::sin(angle));
          }
        });
        return set;
      }
      case VOWELS: {
        static const pointer set = make(33, [](spectrum& frame, Dbl position) {
          constexpr UInt FORMANTS = 3;
          constexpr Dbl hertz[5][FORMANTS] = {{730.0, 1090.0, 2440.0},
                                              {530.0, 1840.0, 2480.0},
                                              {270.0, 2290.0, 3010.0},
                                              {570.0, 840.0, 2410.0},
                                              {300.0, 870.0, 2240.0}};
          constexpr Dbl gain[FORMANTS] = {1.0, 0.5, 0.25};
          constexpr Dbl width[FORMANTS] = {90.0, 110.0, 170.0};
          // A frame has no pitch: these are the formants when it plays at this one.
          constexpr Dbl PITCH = 110.0;
          const Dbl at = position * 4.0;
          const UInt vowel = std::min(3U, static_cast<UInt>(at));
          const Dbl part = at - vowel;
          Dbl power = 0.0;
          for (UInt k = 1; k <= partials(0); ++k) {
            Dbl size = 0.0;
            for (UInt i = 0; i < FORMANTS; ++i) {
              const Dbl formant =
                  hertz[vowel][i] * std::pow(hertz[vowel + 1][i] / hertz[vowel][i], part);
              const Dbl ratio = k * PITCH / formant;
              size += gain[i] / std::hypot(1.0 - ratio * ratio, ratio * width[i] / formant);
            }
            size /= k;
            power += size * size;
            frame.sine(k, size);
          }
          for (Flt& x : frame.im) // the same power for each vowel
            x /= static_cast<Flt>(std::sqrt(power));
        });
        return set;
      }
      case SINE_TO_SAW:
      default: {
        static const pointer set = make(33, [](spectrum& frame, Dbl position) {
          // The brightness goes up by ten octaves.
          const Dbl fall = position < 1.0 ? 1.0 - std::exp2(-10.0 * position) : 1.0;
          Dbl size = 1.0;
          for (UInt k = 1; k <= partials(0); ++k) {
            frame.sine(k, size / k);
            size *= fall;
          }
        });
        return set;
      }
      }
    }

  } // namespace DSP
} // namespace YSE
