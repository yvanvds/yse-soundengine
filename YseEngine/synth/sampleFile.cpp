/*
  ==============================================================================

    sampleFile.cpp
    See sampleFile.h.

  ==============================================================================
*/

#include "sampleFile.h"

#include <algorithm>
#include <cstring>

#include "../internal/customFileReader.h"
#include "../internalHeaders.h"
#include "../io.hpp"

namespace YSE {
  namespace SYNTH {

    namespace {

      // The three formats: the size of a value in bytes, the value at `from` as
      // the float that libsndfile makes of it, and how to store one that it read.

      struct floatValue {
        using fileType = float;
        static constexpr std::size_t SIZE = 4;
        static Flt get(const std::uint8_t* from) {
          Flt v;
          std::memcpy(&v, from, SIZE);
          return v;
        }
        static void put(std::uint8_t* to, float v) {
          std::memcpy(to, &v, SIZE);
        }
      };

      struct int16Value {
        using fileType = short;
        static constexpr std::size_t SIZE = 2;
        static Flt get(const std::uint8_t* from) {
          std::int16_t v;
          std::memcpy(&v, from, SIZE);
          return static_cast<Flt>(v) * (1.0f / 32768.0f);
        }
        static void put(std::uint8_t* to, short v) {
          std::memcpy(to, &v, SIZE);
        }
      };

      struct int24Value {
        using fileType = int; // with the value in the upper 24 bits
        static constexpr std::size_t SIZE = 3;
        static Flt get(const std::uint8_t* from) {
          const std::uint32_t v = (static_cast<std::uint32_t>(from[0]) << 8) |
                                  (static_cast<std::uint32_t>(from[1]) << 16) |
                                  (static_cast<std::uint32_t>(from[2]) << 24);
          return static_cast<Flt>(static_cast<std::int32_t>(v)) * (1.0f / 2147483648.0f);
        }
        static void put(std::uint8_t* to, int v) {
          const auto bits = static_cast<std::uint32_t>(v);
          to[0] = static_cast<std::uint8_t>(bits >> 8);
          to[1] = static_cast<std::uint8_t>(bits >> 16);
          to[2] = static_cast<std::uint8_t>(bits >> 24);
        }
      };

      std::size_t valueSize(sampleFormat format) {
        switch (format) {
        case SAMPLE_INT16:
          return int16Value::SIZE;
        case SAMPLE_INT24:
          return int24Value::SIZE;
        case SAMPLE_FLOAT:
        default:
          return floatValue::SIZE;
        }
      }

      template <typename Value>
      void convert(const std::uint8_t* from, int channels, int count, Flt* left, Flt* right) {
        if (channels == 1) {
          for (int i = 0; i < count; ++i)
            left[i] = Value::get(from + static_cast<std::size_t>(i) * Value::SIZE);
          return;
        }
        for (int i = 0; i < count; ++i) {
          const std::uint8_t* frame = from + static_cast<std::size_t>(i) * 2 * Value::SIZE;
          left[i] = Value::get(frame);
          right[i] = Value::get(frame + Value::SIZE);
        }
      }

    } // namespace

    sampleFile::sampleFile(const char* path, bool fromDisk) {
      if (!fromDisk && IO().getActive()) {
        long long size = 0;
        if (!INTERNAL::customFileReader::Open(path, &size, &ioHandle)) return;
        handle = SndfileHandle(INTERNAL::customFileReader::GetVIO(), ioHandle);
      } else {
        handle = SndfileHandle(path);
      }
    }

    sampleFile::~sampleFile() {
      // The handle reads through ioHandle, so it closes first.
      handle = SndfileHandle();
      if (ioHandle != nullptr) INTERNAL::customFileReader::Close(ioHandle);
    }

    sampleFormat formatOf(int fileFormat) {
      switch (fileFormat & SF_FORMAT_SUBMASK) {
      case SF_FORMAT_PCM_16:
        return SAMPLE_INT16;
      case SF_FORMAT_PCM_24:
        return SAMPLE_INT24;
      default:
        return SAMPLE_FLOAT;
      }
    }

    bool seeksExactly(int fileFormat) {
      switch (fileFormat & SF_FORMAT_SUBMASK) {
      case SF_FORMAT_PCM_S8:
      case SF_FORMAT_PCM_16:
      case SF_FORMAT_PCM_24:
      case SF_FORMAT_PCM_32:
      case SF_FORMAT_PCM_U8:
      case SF_FORMAT_FLOAT:
      case SF_FORMAT_DOUBLE:
        return true;
      default:
        return false;
      }
    }

    bool describe(SndfileHandle& handle, residentSample& sample) {
      sample.frames = static_cast<long>(handle.frames());
      sample.dataChannels = std::min(2, handle.channels());
      if (sample.frames <= 0 || sample.dataChannels <= 0) return false;
      sample.format = formatOf(handle.format());
      sample.fileRate = static_cast<Flt>(handle.samplerate());
      sample.sampleRateAdjustment = sample.fileRate / static_cast<Flt>(SAMPLERATE);
      INTERNAL::readMarkedLoop(handle, sample.frames, sample.loopStart, sample.loopEnd);
      return true;
    }

    std::size_t frameBytes(sampleFormat format, int channels) {
      return static_cast<std::size_t>(channels) * valueSize(format);
    }

    template <typename Value>
    long frameDecoder::decodeAs(SndfileHandle& handle, int kept, long count, std::uint8_t* to) {
      using fileType = typename Value::fileType;
      const long CHUNK_FRAMES = 8192;
      const auto fileChannels = static_cast<std::size_t>(handle.channels());
      const auto channels = static_cast<std::size_t>(kept);
      chunk.resize(static_cast<std::size_t>(CHUNK_FRAMES) * fileChannels * sizeof(fileType));
      // From operator new, so it is aligned for any of the three types.
      auto* const values = reinterpret_cast<fileType*>(chunk.data());
      long done = 0;
      while (done < count) {
        const sf_count_t got = handle.readf(values, std::min<long>(CHUNK_FRAMES, count - done));
        if (got <= 0) break;
        const fileType* from = values;
        for (sf_count_t i = 0; i < got; ++i, from += fileChannels) {
          for (std::size_t c = 0; c < channels; ++c, to += Value::SIZE)
            Value::put(to, from[c]);
        }
        done += static_cast<long>(got);
      }
      return done;
    }

    long frameDecoder::decode(SndfileHandle& handle, sampleFormat format, int kept, long count,
                              std::uint8_t* to) {
      switch (format) {
      case SAMPLE_INT16:
        return decodeAs<int16Value>(handle, kept, count, to);
      case SAMPLE_INT24:
        return decodeAs<int24Value>(handle, kept, count, to);
      case SAMPLE_FLOAT:
      default:
        return decodeAs<floatValue>(handle, kept, count, to);
      }
    }

    void framesToFloat(const std::uint8_t* from, sampleFormat format, int channels, int count,
                       Flt* left, Flt* right) {
      switch (format) {
      case SAMPLE_INT16:
        convert<int16Value>(from, channels, count, left, right);
        break;
      case SAMPLE_INT24:
        convert<int24Value>(from, channels, count, left, right);
        break;
      case SAMPLE_FLOAT:
        convert<floatValue>(from, channels, count, left, right);
        break;
      }
    }

  } // namespace SYNTH
} // namespace YSE
