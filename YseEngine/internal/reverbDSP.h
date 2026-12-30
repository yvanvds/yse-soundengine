/*
  ==============================================================================

    reverbDSP.h
    Created: 1 Feb 2014 6:58:46pm
    Author:  yvan

  ==============================================================================
*/

#ifndef REVERBDSP_H_INCLUDED
#define REVERBDSP_H_INCLUDED

#include <vector>
#include "../dsp/delay.hpp"
#include "../dsp/modules/hilbert.hpp"
#include "../dsp/oscillators.hpp"
#include "../dsp/ramp.hpp"
#include "../dsp/dspObject.hpp"
#include "../dsp/perChannel.hpp"
#include "../reverb/reverb.hpp"
#include "../reverb/reverbPresets.hpp"

#define COMBS 8
#define APASS 4

namespace YSE {
  namespace INTERNAL {

    class reverbChannel {
    public:
      /** Back to silence. */
      void clear();
      /** Empty the comb and allpass filters, but not the early reflections. */
      void clearTank();
      void update();
      /** Re-derive the comb/allpass tunings from the live SAMPLERATE and
          (re)size the delay buffers to match, then clear them (issue #637).
          Runs when reverbDSP makes the channel and, when the rate changed across
          a close()/init() cycle, from reverbDSP::prepare() or prepareSampleRate().
          For an instance that nobody prepares, from process() (cf.
          plateReverb::build()). */
      void retune();

      DSP::buffer out;
      DSP::delay delayline;
      DSP::buffer early[4];
      DSP::ramp earlyPtr[4];
      DSP::ramp earlyVolume[4];
      DSP::hilbert hil;
      DSP::buffer hil1;
      DSP::buffer hil2;

      Flt* cPtr;
      // What makes this output sound unlike the others. reverbDSP sets them once.
      Int earlyOffset = 0; // in ms
      Int tuningOffset = 0; // in samples at the reference rate
      Flt filterStore[COMBS];
      std::vector<std::vector<Flt>> bufComb;
      Int combIndex[COMBS];
      Int combTuning[COMBS];
      std::vector<std::vector<Flt>> bufAll;
      Int allIndex[APASS];
      Int allTuning[APASS];
      UInt builtRate = 0; // SAMPLERATE the tunings/buffers were derived for (#637)

      reverbChannel();
    };

    // Every piece of working state — including the comb/allpass feedback and
    // damping coefficients that used to be file-scope globals — is a member,
    // so independent instances can process concurrently (e.g. the manager's
    // global instance and DSP::MODULES::morphingReverb inserts on channels
    // handled by different fast-pool workers, issue #326).
    class reverbDSP : DSP::dspObject {
    public:
      Flt _gain;
      Flt _roomsize1;
      Flt _damp1;
      Flt _wet, _wet1, _wet2;
      Bool _freeze;
      Bool _bypass;
      Flt _combFeedback;
      Flt _allpassFeedback;
      Flt _combDamp1;
      Flt _combDamp2;

      // faders for smooth value adjustment
      DSP::lint _roomsizeFader;
      DSP::lint _dampFader;
      DSP::lint _wetFader;
      DSP::lint _dryFader;
      DSP::lint _widthFader;

      // modulation
      DSP::sine sinGen;
      DSP::saw sawGen;
      DSP::cosine cos1, cos2;
      DSP::buffer modPtr;
      DSP::buffer cosPtr1;
      DSP::buffer cosPtr2;
      DSP::lint _modFrequency;
      DSP::lint _modWidth;

      void modulate(Flt frequency, Flt width);

      DSP::perChannel<reverbChannel> channel;
      /** Use this many channels. Allocates for more than prepare() or reserve()
          made. */
      void channels(Int value);
      /** Make what channels() and the blocks after it need for this many channels.
          For the manager's instance: it can play meanwhile, as this leaves the
          channels in use alone, but channels() cannot be called. */
      void reserve(UInt count);
      /** Tune every channel there is to SAMPLERATE, those in use included. Allocates,
          and process() may not run meanwhile. */
      void prepareSampleRate();

      // set - get
      void combDamp(Flt value);

      reverbDSP& combFeedback(Flt value);
      Flt combFeedback();
      reverbDSP& allpassFeedback(Flt value);
      Flt allpassFeedback();

      reverbDSP& bypass(Bool value);
      Bool bypass();
      reverbDSP& roomSize(Flt value);
      Flt roomSize();
      reverbDSP& damp(Flt value);
      Flt damp();
      reverbDSP& wet(Flt value);
      Flt wet();
      reverbDSP& dry(Flt value);
      Flt dry();
      reverbDSP& width(Flt value);
      Flt width();
      reverbDSP& freeze(Bool value);
      Bool freeze();

      void set(reverb& impl);

      /** Apply a full parameter set (typically a blend produced by
          REVERB::morph) through the faders, so successive control-rate calls
          ramp click-free. Used by DSP::MODULES::morphingReverb (issue #326);
          the manager path keeps using set(reverb&). Values are clamped to the
          same ranges the interface setters enforce. */
      void set(const REVERB::presetValues& params);

      void create() override {}
      void prepare(UInt channels) override;
      void process(MULTICHANNELBUFFER& buffer) override;
      void update();
      reverbDSP();
      ~reverbDSP() override;

    private:
      /** Give a new channel offsets that no other channel has, and tune it. */
      void initChannel(reverbChannel& fresh);

      // The offsets of the first channel. Those after it follow from these.
      const Int firstTuningOffset;
      const Int firstEarlyOffset;
      // Channels made so far. Only for initChannel(), which runs under the lock
      // of perChannel::reserve().
      Int channelsMade = 0;

      // Re-entrant comb/allpass kernels: all state is passed in or read from
      // members, never from globals (issue #326).
      Flt combProcess(Flt input, std::vector<Flt>& buf, Flt& filterStore, Int& index, Int tuning);
      void allpassProcess(Flt& value, std::vector<Flt>& buf, Int& index, Int tuning);
    };

  } // namespace INTERNAL
} // namespace YSE

#endif // REVERBDSP_H_INCLUDED
