/*
  ==============================================================================

    residentSample.cpp
    See residentSample.hpp.

  ==============================================================================
*/

#include "residentSample.hpp"

#include <algorithm>
#include <utility>

#include "../internal/customFileReader.h"
#include "../internalHeaders.h"
#include "sampleFile.h"

namespace YSE {
  namespace SYNTH {

    namespace {

      // The head that starts at `frame` or last before it; null if none does.
      const sampleHead* headAt(const std::vector<sampleHead>& heads, long frame) {
        auto after =
            std::upper_bound(heads.begin(), heads.end(), frame,
                             [](long value, const sampleHead& head) { return value < head.first; });
        return after == heads.begin() ? nullptr : &*(after - 1);
      }

    } // namespace

    bool residentSample::load(const std::string& path, std::vector<sampleHead> parts) {
      sampleFile file(path.c_str());
      if (!file.handle) return false;
      SndfileHandle& handle = file.handle;

      residentSample sample;
      if (!describe(handle, sample)) return false;

      const bool whole = parts.empty();
      if (whole) parts.push_back({0, sample.frames, 0});
      long total = 0;
      for (sampleHead& part : parts) {
        if (part.first < 0 || part.count <= 0 || part.count > sample.frames - part.first)
          return false; // the file is not what it was
        part.at = total;
        total += part.count;
      }

      const std::size_t frameSize = frameBytes(sample.format, sample.dataChannels);
      sample.data.resize(static_cast<std::size_t>(total) * frameSize);
      frameDecoder decoder;
      for (const sampleHead& part : parts) {
        const bool found = whole || handle.seek(part.first, SF_SEEK_SET) == part.first;
        const long done =
            found
                ? decoder.decode(handle, sample.format, sample.dataChannels, part.count,
                                 sample.data.data() + static_cast<std::size_t>(part.at) * frameSize)
                : 0;
        if (done < part.count && !INTERNAL::lengthIsEstimate(handle.format())) {
          // It opened, but holds less audio than its header says (issue #1562).
          INTERNAL::LogImpl().emit(E_FILEREADER,
                                   "Unable to read " + path + " to its end: " + handle.strError());
          return false;
        }
      }

      if (!whole) sample.heads = std::move(parts);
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

    std::size_t residentSample::size() const {
      if (heads.empty()) return bytes();
      return static_cast<std::size_t>(frames) * frameBytes(format, dataChannels);
    }

    long residentSample::resident(long frame) const {
      if (frame < 0 || frame >= frames) return 0;
      if (heads.empty()) return frames - frame;
      const sampleHead* head = headAt(heads, frame);
      return head == nullptr ? 0 : std::max(0L, head->first + head->count - frame);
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
      if (!heads.empty()) {
        const sampleHead* head = headAt(heads, first);
        if (head == nullptr) return;
        first += head->at - head->first;
      }
      framesToFloat(data.data() +
                        static_cast<std::size_t>(first) * frameBytes(format, dataChannels),
                    format, dataChannels, count, left, right);
    }

  } // namespace SYNTH
} // namespace YSE
