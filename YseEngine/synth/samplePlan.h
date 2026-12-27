/*
  ==============================================================================

    samplePlan.h
    Which frames of a sample its regions play, and which of those are in memory
    when the instrument is larger than its budget (issue #1477).

    Design: docs/design/sampler_streaming.md ("What stays in RAM"),
    docs/design/sfz_opcode_subset.md §7.

  ==============================================================================
*/

#ifndef YSE_SYNTH_SAMPLEPLAN_H
#define YSE_SYNTH_SAMPLEPLAN_H

#include <vector>

#include "residentSample.hpp"
#include "../dsp/sfzModel.hpp"

namespace YSE {
  namespace SYNTH {

    // What a region plays of its sample: in frames, both ends part of it.
    struct playBounds {
      long offset = 0; // where it starts
      long endFrame = 0;
      int loopMode = DSP::SFZ_NO_LOOP; // never SFZ_LOOP_FROM_FILE
      bool looping = false; // it has a loop, and plays it while the key is down
      long loopStart = 0, loopEnd = 0;

      // The last frame that is read when it plays to its end: the interpolation
      // takes two past the position, which can start beyond that end.
      long lastRead(long frames) const;
    };

    // The opcodes of the region, with what they leave open from the file.
    playBounds boundsOf(const DSP::sfzRegion& region, const residentSample& sample);

    // The parts of a sample to load when each start is to last `seconds`, given the
    // regions that play it. In file order, apart; all that they play when that
    // leaves too little on the disk to be worth a stream.
    std::vector<sampleHead> headsOf(const residentSample& sample,
                                    const std::vector<const DSP::sfzRegion*>& regions,
                                    double seconds);

    // Whether these parts are all that the regions play.
    bool holdsAll(const residentSample& sample, const std::vector<const DSP::sfzRegion*>& regions,
                  const std::vector<sampleHead>& parts);

  } // namespace SYNTH
} // namespace YSE

#endif // YSE_SYNTH_SAMPLEPLAN_H
