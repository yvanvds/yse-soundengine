/*
  ==============================================================================

    samplePlan.cpp
    See samplePlan.h. Also loads the samples of an instrument by such a plan.

  ==============================================================================
*/

#include "samplePlan.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

#include "../internalHeaders.h"
#include "../io.hpp"
#include "sampleFile.h"
#include "sampleStream.h"
#include "samplerVoice.hpp"

namespace YSE {
  namespace SYNTH {

    namespace {

      // The shortest start that is certain to last until the first read is done.
      constexpr long SHORTEST_MS = 500;
      // The highest speed that a start is made longer for.
      constexpr double HIGHEST_RATIO = 4.0;
      // With fewer frames than this left on the disk, a sample is kept whole.
      constexpr long WORTH_A_STREAM = 16384;

      long clampFrame(long frame, long last) {
        return std::max(0L, std::min(frame, last));
      }

      // How much faster than recorded a region can play its sample.
      double highestRatio(const DSP::sfzRegion& r) {
        const auto semitones = [&r](int key) {
          return (key - r.pitchKeycenter) * (static_cast<double>(r.pitchKeytrack) / 100.0);
        };
        double highest = std::max(semitones(r.lokey), semitones(r.hikey));
        if (!r.ccTriggers.empty()) highest = std::max(highest, 0.0); // no key: as recorded
        const double cents = static_cast<double>(r.tuneCents) +
                             static_cast<double>(std::max({0.0f, r.bendUp, r.bendDown}));
        const double ratio = std::exp2((highest + r.transposeSemis + cents / 100.0) / 12.0);
        return std::max(1.0, std::min(HIGHEST_RATIO, ratio));
      }

      // Collects runs of frames and joins those that touch.
      class frameSet {
      public:
        // `first` up to and without `end`, as far as that is within the sample.
        void add(long first, long end) {
          if (first < end) runs.push_back({first, end - first, 0});
        }
        std::vector<sampleHead> joined() {
          std::sort(runs.begin(), runs.end(),
                    [](const sampleHead& a, const sampleHead& b) { return a.first < b.first; });
          std::vector<sampleHead> out;
          for (const sampleHead& run : runs) {
            if (out.empty() || run.first > out.back().first + out.back().count)
              out.push_back(run);
            else
              out.back().count =
                  std::max(out.back().count, run.first + run.count - out.back().first);
          }
          return out;
        }

      private:
        std::vector<sampleHead> runs;
      };

      long framesIn(const std::vector<sampleHead>& parts) {
        long total = 0;
        for (const sampleHead& part : parts)
          total += part.count;
        return total;
      }

      // `count` frames from everywhere that a note can jump to in `region`. It is
      // no more than the length of the sample.
      void addStarts(frameSet& set, const DSP::sfzRegion& region, const residentSample& sample,
                     long count) {
        const playBounds b = boundsOf(region, sample);
        const long end = b.lastRead(sample.frames) + 1;
        // The interpolation reads one frame before the position too.
        const long start = std::max(0L, b.offset - 1);
        // Without a key, or in a set of release samples, it never loops.
        const bool straight =
            !b.looping || region.trigger != DSP::SFZ_TRIGGER_ATTACK || !region.ccTriggers.empty();
        const bool leaves = b.loopMode == DSP::SFZ_LOOP_SUSTAIN;
        if (straight || (leaves && b.offset > b.loopEnd))
          set.add(start, std::min(start + count, end));
        if (!b.looping || region.trigger != DSP::SFZ_TRIGGER_ATTACK) return;

        // In the order of play: up to the end of the loop, then from its start. An
        // offset past the loop is in the loop too.
        const long turn = b.loopEnd - b.loopStart + 1;
        const auto inLoop = [&](long frame) {
          return frame > b.loopEnd ? b.loopStart + (frame - b.loopStart) % turn : frame;
        };
        const long before = inLoop(start);
        const long first = inLoop(b.offset);
        set.add(before, before + 1);
        const long toEnd = std::min(count, b.loopEnd + 1 - first);
        set.add(first, first + toEnd);
        set.add(b.loopStart, std::min(b.loopStart + (count - toEnd), b.loopEnd + 1));
        // The voice reads this one itself when it goes round.
        set.add(std::max(0L, b.loopStart - 1), std::max(0L, b.loopStart - 1) + 1);
        // A release can come at any moment.
        if (leaves) set.add(b.loopEnd + 1, std::min(b.loopEnd + 1 + count, end));
      }

      std::vector<sampleHead> startsOf(const residentSample& sample,
                                       const std::vector<const DSP::sfzRegion*>& regions,
                                       long count) {
        frameSet set;
        for (const DSP::sfzRegion* region : regions)
          addStarts(set, *region, sample, count);
        return set.joined();
      }

      std::vector<sampleHead> allOf(const residentSample& sample,
                                    const std::vector<const DSP::sfzRegion*>& regions) {
        return startsOf(sample, regions, sample.frames);
      }

      std::string megabytes(std::size_t bytes) {
        return std::to_string((bytes + (std::size_t{1} << 19)) >> 20) + " MB";
      }

      // A sample of an instrument that is larger than its budget.
      struct planned {
        residentSample header; // no audio
        std::vector<const DSP::sfzRegion*> regions; // that play it
        bool found = false;
        bool streams = false; // else it is loaded whole
      };

    } // namespace

    long playBounds::lastRead(long frames) const {
      return clampFrame(std::max(offset, endFrame) + 2, frames - 1);
    }

    playBounds boundsOf(const DSP::sfzRegion& r, const residentSample& sample) {
      playBounds b;
      const long last = sample.frames > 0 ? sample.frames - 1 : 0;
      b.offset = clampFrame(r.offset, last);
      b.endFrame = r.endFrame == DSP::SFZ_UNSET ? last : clampFrame(r.endFrame, last);
      // What the loop opcodes leave open comes from the loop the file marks, as far
      // as the region plays it.
      const bool marked = sample.loopEnd != DSP::SFZ_UNSET;
      b.loopMode = r.loopMode;
      if (b.loopMode == DSP::SFZ_LOOP_FROM_FILE)
        b.loopMode = marked ? DSP::SFZ_LOOP_CONTINUOUS : DSP::SFZ_NO_LOOP;
      long ls = r.loopStart;
      if (ls == DSP::SFZ_UNSET) ls = marked ? sample.loopStart : 0;
      long le = r.loopEnd;
      if (le == DSP::SFZ_UNSET) le = marked ? std::min(sample.loopEnd, b.endFrame) : b.endFrame;
      b.loopStart = clampFrame(ls, last);
      b.loopEnd = clampFrame(le, last);
      b.looping = (b.loopMode == DSP::SFZ_LOOP_CONTINUOUS || b.loopMode == DSP::SFZ_LOOP_SUSTAIN) &&
                  b.loopStart < b.loopEnd && sample.frames > 0;
      return b;
    }

    std::vector<sampleHead> headsOf(const residentSample& sample,
                                    const std::vector<const DSP::sfzRegion*>& regions,
                                    double seconds) {
      double ratio = 1.0;
      for (const DSP::sfzRegion* region : regions)
        ratio = std::max(ratio, highestRatio(*region));
      const double wanted = std::ceil(seconds * static_cast<double>(sample.fileRate) * ratio);
      const long count =
          wanted < static_cast<double>(sample.frames) ? static_cast<long>(wanted) : sample.frames;
      std::vector<sampleHead> heads = startsOf(sample, regions, count);
      std::vector<sampleHead> all = allOf(sample, regions);
      return framesIn(all) - framesIn(heads) < WORTH_A_STREAM ? all : heads;
    }

    bool holdsAll(const residentSample& sample, const std::vector<const DSP::sfzRegion*>& regions,
                  const std::vector<sampleHead>& parts) {
      return framesIn(allOf(sample, regions)) <= framesIn(parts);
    }

    // ---- samplerInstrument ------------------------------------------------

    namespace {

      // Load the starts of the samples that are streamed, as long as the budget
      // allows. The other ones are loaded already.
      void loadHeads(samplerInstrument& inst, std::vector<planned>& plan, std::size_t budget) {
        static const DSP::sfzRegion unused; // for a sample that no region names
        for (const DSP::sfzRegion& region : inst.model.regions) {
          const auto index = static_cast<std::size_t>(region.sampleIndex);
          if (region.sampleIndex >= 0 && index < plan.size())
            plan[index].regions.push_back(&region);
        }
        double longest = 0.0; // seconds
        for (planned& p : plan) {
          if (p.regions.empty()) p.regions.push_back(&unused);
          if (p.streams)
            longest = std::max(longest, static_cast<double>(p.header.frames) /
                                            std::max(1.0, static_cast<double>(p.header.fileRate)));
        }

        const std::size_t kept = inst.memory();
        const auto bytesWith = [&](long milliseconds) {
          std::size_t total = kept;
          for (const planned& p : plan) {
            if (!p.streams) continue;
            total += static_cast<std::size_t>(framesIn(headsOf(
                         p.header, p.regions, static_cast<double>(milliseconds) / 1000.0))) *
                     frameBytes(p.header.format, p.header.dataChannels);
          }
          return total;
        };
        long fits = SHORTEST_MS;
        long tooLong = std::max(SHORTEST_MS, static_cast<long>(longest * 1000.0)) + 1;
        while (tooLong - fits > 1) {
          const long middle = fits + (tooLong - fits) / 2;
          (bytesWith(middle) <= budget ? fits : tooLong) = middle;
        }

        for (std::size_t i = 0; i < plan.size(); ++i) {
          planned& p = plan[i];
          if (!p.streams) continue;
          const std::string& path = inst.model.samples[i].path;
          std::vector<sampleHead> parts =
              headsOf(p.header, p.regions, static_cast<double>(fits) / 1000.0);
          if (framesIn(parts) == p.header.frames) parts.clear(); // that is the whole file
          residentSample& sample = inst.samples[i];
          const bool all = parts.empty() || holdsAll(p.header, p.regions, parts);
          if (sample.load(path, std::move(parts)) && !all)
            sample.file = std::make_shared<streamedFile>(path, sample);
        }

        const std::size_t memory = inst.memory();
        INTERNAL::LogImpl().emit(
            E_DEBUG, inst.model.sourceFile + " streams from the disk: " + megabytes(memory) +
                         " of " + megabytes(inst.size()) + " in memory, the first " +
                         std::to_string(fits) + " ms of each sample");
      }

    } // namespace

    bool samplerInstrument::load(std::size_t budget) {
      if (!model.valid) return false;

      samples.clear();
      samples.resize(model.samples.size());
      std::vector<planned> plan(samples.size());

      // What it takes whole, from the headers alone. Through custom IO nothing is
      // streamed.
      bool whole = budget == SIZE_MAX || IO().getActive();
      if (!whole) {
        std::size_t total = 0;
        for (std::size_t i = 0; i < plan.size(); ++i) {
          if (model.samples[i].silence) continue;
          sampleFile file(model.samples[i].path.c_str());
          planned& p = plan[i];
          if (!file.handle || !describe(file.handle, p.header)) continue;
          p.found = true;
          p.streams = seeksExactly(file.handle.format());
          total += static_cast<std::size_t>(p.header.frames) *
                   frameBytes(p.header.format, p.header.dataChannels);
        }
        whole = total <= budget;
      }

      for (std::size_t i = 0; i < samples.size(); ++i) {
        residentSample& sample = samples[i];
        if (model.samples[i].silence) {
          sample.silence = true;
          sample.loaded = true;
        } else if (whole || (plan[i].found && !plan[i].streams)) {
          sample.load(model.samples[i].path); // if not, the regions naming it are silent
        }
      }
      if (!whole) loadHeads(*this, plan, budget);

      const std::size_t taken = memory();
      if (budget > 0 && taken > budget)
        INTERNAL::LogImpl().emit(
            E_WARNING, model.sourceFile + " takes " + megabytes(taken) +
                           " of memory, more than its budget of " + megabytes(budget) +
                           (whole ? ": files read through custom IO are not streamed"
                                  : ": it holds the first half second of each sample, and all of "
                                    "those in a compressed format other than FLAC"));
      return valid();
    }

    std::size_t samplerInstrument::memory() const {
      std::size_t total = 0;
      for (const residentSample& sample : samples)
        total += sample.bytes();
      return total;
    }

    std::size_t samplerInstrument::size() const {
      std::size_t total = 0;
      for (const residentSample& sample : samples)
        total += sample.size();
      return total;
    }

  } // namespace SYNTH
} // namespace YSE
