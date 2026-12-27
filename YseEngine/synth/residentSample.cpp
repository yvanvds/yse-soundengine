/*
  ==============================================================================

    residentSample.cpp
    One sample of an SFZ instrument in memory — see residentSample.hpp.

  ==============================================================================
*/

#include "residentSample.hpp"

#include <algorithm>
#include <cstring>
#include <utility>

#include <sndfile.hh>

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

      // An open sound file, through the host's virtual file system when it is
      // active, as fileBuffer::load does.
      struct openFile {
        SndfileHandle handle;
        void* ioHandle = nullptr;

        explicit openFile(const char* path) {
          if (IO().getActive()) {
            long long size = 0;
            if (!INTERNAL::customFileReader::Open(path, &size, &ioHandle)) return;
            handle = SndfileHandle(INTERNAL::customFileReader::GetVIO(), ioHandle);
          } else {
            handle = SndfileHandle(path);
          }
        }
        ~openFile() {
          // The handle reads through ioHandle, so it closes first.
          handle = SndfileHandle();
          if (ioHandle != nullptr) INTERNAL::customFileReader::Close(ioHandle);
        }
        openFile(const openFile&) = delete;
        openFile& operator=(const openFile&) = delete;
      };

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

      // Reads `frames` frames, of which it keeps the first `kept` channels.
      // Returns how many there were; what lacks is silent.
      template <typename Value>
      long decode(SndfileHandle& handle, long frames, int kept, std::vector<std::uint8_t>& data) {
        const long CHUNK_FRAMES = 8192;
        const auto fileChannels = static_cast<std::size_t>(handle.channels());
        const auto channels = static_cast<std::size_t>(kept);
        data.resize(static_cast<std::size_t>(frames) * channels * Value::SIZE);
        std::vector<typename Value::fileType> chunk(static_cast<std::size_t>(CHUNK_FRAMES) *
                                                    fileChannels);
        std::uint8_t* to = data.data();
        long done = 0;
        while (done < frames) {
          const sf_count_t got =
              handle.readf(chunk.data(), std::min<long>(CHUNK_FRAMES, frames - done));
          if (got <= 0) break;
          const typename Value::fileType* from = chunk.data();
          for (sf_count_t i = 0; i < got; ++i, from += fileChannels) {
            for (std::size_t c = 0; c < channels; ++c, to += Value::SIZE)
              Value::put(to, from[c]);
          }
          done += static_cast<long>(got);
        }
        return done;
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

    } // namespace

    bool residentSample::load(const std::string& path) {
      openFile file(path.c_str());
      if (!file.handle) return false;
      SndfileHandle& handle = file.handle;
      const long length = static_cast<long>(handle.frames());
      const int kept = std::min(2, handle.channels());
      if (length <= 0 || kept <= 0) return false;

      residentSample sample;
      sample.format = formatOf(handle.format());
      long done = 0;
      switch (sample.format) {
      case SAMPLE_INT16:
        done = decode<int16Value>(handle, length, kept, sample.data);
        break;
      case SAMPLE_INT24:
        done = decode<int24Value>(handle, length, kept, sample.data);
        break;
      case SAMPLE_FLOAT:
        done = decode<floatValue>(handle, length, kept, sample.data);
        break;
      }
      if (done < length && !INTERNAL::lengthIsEstimate(handle.format())) {
        // It opened, but holds less audio than its header says (issue #1562).
        INTERNAL::LogImpl().emit(E_FILEREADER,
                                 "Unable to read " + path + " to its end: " + handle.strError());
        return false;
      }

      sample.dataChannels = kept;
      sample.frames = length;
      sample.fileRate = static_cast<Flt>(handle.samplerate());
      sample.sampleRateAdjustment = sample.fileRate / static_cast<Flt>(SAMPLERATE);
      INTERNAL::readMarkedLoop(handle, length, sample.loopStart, sample.loopEnd);
      sample.loaded = true;
      *this = std::move(sample);
      return true;
    }

    int residentSample::channelCount() const {
      return data.empty() ? static_cast<int>(std::min<std::size_t>(2, channels.size()))
                          : dataChannels;
    }

    std::size_t residentSample::bytes() const {
      std::size_t total = data.size();
      for (const DSP::fileBuffer& channel : channels)
        total += channel.getLength() * sizeof(Flt);
      return total;
    }

    void residentSample::read(long first, int count, Flt* left, Flt* right) const {
      if (data.empty()) {
        Flt* const to[2] = {left, right};
        for (int c = 0; c < channelCount(); ++c) {
          // getPtr() has no const form; this only reads.
          auto& channel = const_cast<DSP::fileBuffer&>(channels[static_cast<std::size_t>(c)]);
          std::copy_n(channel.getPtr() + first, count, to[c]);
        }
        return;
      }
      const std::uint8_t* from = data.data() + static_cast<std::size_t>(first) *
                                                   static_cast<std::size_t>(dataChannels) *
                                                   valueSize(format);
      switch (format) {
      case SAMPLE_INT16:
        convert<int16Value>(from, dataChannels, count, left, right);
        break;
      case SAMPLE_INT24:
        convert<int24Value>(from, dataChannels, count, left, right);
        break;
      case SAMPLE_FLOAT:
        convert<floatValue>(from, dataChannels, count, left, right);
        break;
      }
    }

  } // namespace SYNTH
} // namespace YSE
