/*
  ==============================================================================

    mpeZones.hpp
    Which MIDI channels make up the MPE zones of a synth (issue #1591).

  ==============================================================================
*/

#ifndef YSE_SYNTH_MPEZONES_HPP
#define YSE_SYNTH_MPEZONES_HPP

#include <algorithm>

#include "../headers/types.hpp"

namespace YSE {
  namespace SYNTH {

    /**
     *  @brief The two zones of MPE (MIDI Polyphonic Expression 1.0, RP-053), as the
     *         number of member channels of each. A zone of 0 members is off.
     *
     *  The lower zone has master channel 1 and members from 2 up, the upper one
     *  master channel 16 and members from 15 down (§2.1.1). A channel is in one zone
     *  at most.
     *
     *  Audio thread only, no allocation.
     */
    class mpeZones {
    public:
      static constexpr int kLowerMaster = 1;
      static constexpr int kUpperMaster = 16;
      static constexpr int kChannels = 16;
      // The bend ranges in semitones that a zone starts with (§2.4).
      static constexpr Flt kMemberRange = 48.f;
      static constexpr Flt kMasterRange = 2.f;

      /** @brief Give the zone of @p master (1 or 16) @p members member channels. It
       *         takes them from the other zone, also when that ends it (§2.1.1). */
      void configure(int master, int members) {
        members = std::clamp(members, 0, kChannels - 1);
        int& own = master == kLowerMaster ? lower : upper;
        int& other = master == kLowerMaster ? upper : lower;
        own = members;
        // Two zones have two master channels.
        if (members > 0) other = std::clamp(kChannels - 2 - members, 0, other);
      }

      /** @brief The master channel of the zone that @p channel is in, which can be
       *         @p channel itself. 0 when it is in none. */
      int masterOf(int channel) const {
        if (lower > 0 && channel >= kLowerMaster && channel <= kLowerMaster + lower)
          return kLowerMaster;
        if (upper > 0 && channel <= kUpperMaster && channel >= kUpperMaster - upper)
          return kUpperMaster;
        return 0;
      }
      bool isMaster(int channel) const {
        return channel != 0 && masterOf(channel) == channel;
      }
      bool isMember(int channel) const {
        const int master = masterOf(channel);
        return master != 0 && master != channel;
      }
      /** @brief Whether what holds for @p from holds for @p channel: it is the same
       *         one, or the master of its zone. */
      bool reaches(int from, int channel) const {
        return from == channel || (from != 0 && masterOf(channel) == from);
      }

    private:
      int lower = 0;
      int upper = 0;
    };

  } // namespace SYNTH
} // namespace YSE

#endif // YSE_SYNTH_MPEZONES_HPP
