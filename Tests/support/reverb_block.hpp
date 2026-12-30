#pragma once
// The first block that the global reverb plays in a session, for the tests of its
// sample rate (issue #1648): one with an offline session, one with a device.

#include "support/alloc_probe.hpp"
#include "support/timer_pacing.hpp"

#include "channel/channelInterface.hpp"
#include "dsp/dspObject.hpp"
#include "reverb/reverbInterface.hpp"
#include "reverb/reverbManager.h"
#include "sound/soundInterface.hpp"
#include "sound/soundManager.h"
#include "yse.hpp"

namespace TestHelpers {

  // Attaches the global reverb to the master, under a sound that plays already, and
  // returns how often the block that starts it allocates. -1 when it did not play.
  //
  // The calling thread renders, so no stream may be live. Have the session start with
  // System().renderThreads(0): a ProbeScope sees no render worker.
  inline int allocationsOfFirstReverbBlock() {
    struct Steady : YSE::DSP::dspSourceObject {
      void process(YSE::SOUND_STATUS& intent) override {
        if (intent == YSE::SS_WANTSTOPLAY || intent == YSE::SS_WANTSTORESTART)
          intent = YSE::SS_PLAYING;
        if (intent == YSE::SS_WANTSTOSTOP) intent = YSE::SS_STOPPED;
        samples[0] = 0.25f;
      }
      void frequency(Flt) override {}
    };
    const auto render = [] {
      YSE::System().update();
      YSE::System().renderOffline(1);
    };

    Steady source; // outlives the sound in the mix
    int count = -1;
    {
      YSE::sound sound;
      sound.create(source);
      sound.play();
      YSE::System().getGlobalReverb().setActive(true).setPreset(YSE::REVERB_HALL);
      const bool playing = pacedPump(3000, [&] { return sound.isPlaying(); }, render, 2);
      for (int i = 0; i < 20; ++i)
        render();

      YSE::ChannelMaster().attachReverb();
      YSE::System().update();
      const bool before = YSE::REVERB::Manager().attachedChannel() != nullptr;
      int allocations = 0;
      {
        const ProbeScope probe;
        YSE::System().renderOffline(1);
        allocations = g_alloc_count.load();
      }
      const bool after = YSE::REVERB::Manager().attachedChannel() != nullptr &&
                         YSE::REVERB::Manager().effectiveReverb().getActive();
      if (playing && !before && after) count = allocations;
      YSE::System().getGlobalReverb().setPreset(YSE::REVERB_OFF).setActive(false);
    }
    pacedPump(3000, [] { return YSE::SOUND::Manager().empty(); }, render, 2);
    return count;
  }

} // namespace TestHelpers
