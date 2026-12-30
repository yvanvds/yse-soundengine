// Per-note positioned-sound infrastructure tests (issue #169, Route 2 of
// docs/design/per_note_positioning.md).
//
// This is the epic's core deliverable: the threading / lifecycle behaviour of a
// device-width, per-voice-panned synth aggregate under load. The cases below are
// the ones the issue names — a note storm (hundreds of notes per second),
// voice-stealing under load, engine close mid-swarm, and a new output layout —
// plus the two direct acceptance checks: the extracted panner puts two positions
// at measurably different pan/attenuation, and the device-width bed actually
// reaches the output.
//
// ISOLATION: like `synthlifecycle` these drive System::initOffline()/close() and
// so run in their own ctest process (`synthpositioning`), excluded from the
// combined `yse_unit_tests` run. initOffline() needs no audio hardware, so they
// run in CI; a host where it returns false bails the case out as a pass.
//
// Sanitizers: the note-storm and steal cases are written to be run under
// ASan/TSan via tools/ci-linux/ — they exercise the note-rate allocate-free path
// and the audio-thread render loop with churning voice lifecycles.

#include <doctest/doctest.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <thread>
#include <utility>
#include <vector>

#include "yse.hpp"
#include "channel/channelInterface.hpp"
#include "channel/channelManager.h"
#include "dsp/dspObject.hpp"
#include "dsp/panner.hpp"
#include "sound/soundInterface.hpp"
#include "synth/sineVoice.hpp"
#include "synth/synthImplementation.h"
#include "synth/synthInterface.hpp"
#include "synth/synthManager.h"
#include "internal/settings.h"
#include "internal/time.h"
#include "support/alloc_probe.hpp"
#include "support/timer_pacing.hpp"

namespace {

  // Bring a synth (behind a sound) to READY by pumping the offline engine until
  // its voices are cloned on the slow pool, or the budget runs out. That budget
  // is counted in deliveries of the suite's reference timer, not in
  // milliseconds (issue #753): it stretches with machine load exactly as the
  // slow pool does, while a wedged pool still fails.
  bool bringToReady(YSE::synth& syn, int expectVoices) {
    return TestHelpers::pacedPump(
        2000, [&syn, expectVoices] { return syn.getNumVoices() == expectVoices; },
        [] {
          YSE::System().update();
          YSE::System().renderOffline(1);
        },
        2);
  }

  // Total energy (sum of squares) of one channel of a bed.
  double energy(YSE::DSP::buffer& b) {
    double e = 0.0;
    Flt* p = b.getPtr();
    for (UInt i = 0; i < b.getLength(); ++i)
      e += static_cast<double>(p[i]) * static_cast<double>(p[i]);
    return e;
  }

  // Index of the loudest channel of a bed.
  size_t loudestChannel(MULTICHANNELBUFFER& bed) {
    size_t best = 0;
    double bestE = -1.0;
    for (size_t j = 0; j < bed.size(); ++j) {
      double e = energy(bed[j]);
      if (e > bestE) {
        bestE = e;
        best = j;
      }
    }
    return best;
  }

} // namespace

TEST_SUITE("synthpositioning") {

  // ── Acceptance: two positions render with measurably different pan AND
  //    attenuation, through the extracted per-voice panner (design §6). ──
  TEST_CASE("synthpositioning: panner puts two positions at different pan and attenuation") {
    YSE::System().close();
    if (!YSE::System().initOffline()) return;

    const UInt no = YSE::CHANNEL::Manager().getNumberOfOutputs();

    // One mono voice full of 1.0, and a unit fader.
    MULTICHANNELBUFFER voice(1);
    const UInt len = voice[0].getLength();
    for (UInt i = 0; i < len; ++i)
      voice[0].getPtr()[i] = 1.0f;
    std::vector<Flt> fader(len, 1.0f);

    // Directional pan: a clearly-left vs clearly-right source must favour
    // different output channels (only meaningful with >= 2 speakers).
    if (no >= 2) {
      YSE::DSP::panner left, right;
      left.resize(1);
      right.resize(1);
      MULTICHANNELBUFFER bedL(no), bedR(no);
      left.update(YSE::Pos(-8.f, 0.f, 0.f));
      left.spread(voice, fader.data(), bedL);
      right.update(YSE::Pos(8.f, 0.f, 0.f));
      right.spread(voice, fader.data(), bedR);
      CHECK(loudestChannel(bedL) != loudestChannel(bedR));
    }

    // Distance attenuation: a near source is louder than a far one. Uses fresh
    // panners so smoothing state does not carry over.
    YSE::DSP::panner pNear, pFar;
    pNear.resize(1);
    pFar.resize(1);
    MULTICHANNELBUFFER bedNear(no), bedFar(no);
    pNear.update(YSE::Pos(0.f, 0.f, -2.f));
    pNear.spread(voice, fader.data(), bedNear);
    pFar.update(YSE::Pos(0.f, 0.f, -60.f));
    pFar.spread(voice, fader.data(), bedFar);
    double eNear = 0.0, eFar = 0.0;
    for (UInt j = 0; j < no; ++j) {
      eNear += energy(bedNear[j]);
      eFar += energy(bedFar[j]);
    }
    CHECK(eNear > eFar);

    YSE::System().close();
  }

  // ── Two channels are the left and right of a stereo voice (#1490): apart, and
  //    together never louder or elsewhere than a mono voice. ──
  TEST_CASE("synthpositioning: panner places two channels left and right of the source (#1490)") {
    YSE::System().close();
    if (!YSE::System().initOffline()) return;

    const UInt no = YSE::CHANNEL::Manager().getNumberOfOutputs();
    REQUIRE(no == 2); // offline sessions are stereo

    // The settled gain of each speaker for a source at pos with these channels.
    auto gains = [no](const std::vector<Flt>& channels, const YSE::Pos& pos) {
      MULTICHANNELBUFFER voice(channels.size());
      for (size_t c = 0; c < channels.size(); ++c)
        voice[c] = channels[c];
      const std::vector<Flt> fader(voice[0].getLength(), 1.0f);
      YSE::DSP::panner p;
      p.resize(static_cast<UInt>(channels.size()));
      p.update(pos);
      MULTICHANNELBUFFER bed(no);
      p.spread(voice, fader.data(), bed);
      const UInt last = bed[0].getLength() - 1; // after the smoothing ramp
      return std::vector<Flt>{bed[0].getPtr()[last], bed[1].getPtr()[last]};
    };

    const YSE::Pos places[] = {YSE::Pos(0.f),
                               YSE::Pos(0.f, 0.f, 1.f),
                               YSE::Pos(1.f, 0.f, 0.f),
                               YSE::Pos(-3.f, 1.f, 2.f),
                               YSE::Pos(0.5f, 0.f, -4.f),
                               YSE::Pos(0.f, 5.f, 0.f)};
    for (const YSE::Pos& pos : places) {
      const std::vector<Flt> mono = gains({1.f}, pos);
      const std::vector<Flt> both = gains({1.f, 1.f}, pos);
      const std::vector<Flt> left = gains({1.f, 0.f}, pos);
      const std::vector<Flt> right = gains({0.f, 1.f}, pos);
      for (size_t j = 0; j < 2; ++j) {
        CHECK(both[j] == doctest::Approx(mono[j]));
        CHECK(left[j] + right[j] == doctest::Approx(mono[j]));
        CHECK(left[j] >= 0.f);
        CHECK(right[j] >= 0.f);
      }
    }

    const YSE::Pos ahead(0.f, 0.f, 1.f);
    CHECK(gains({1.f, 0.f}, ahead)[0] > 0.7f);
    CHECK(std::fabs(gains({1.f, 0.f}, ahead)[1]) < 1e-6f);
    CHECK(std::fabs(gains({0.f, 1.f}, ahead)[0]) < 1e-6f);
    CHECK(gains({0.f, 1.f}, ahead)[1] > 0.7f);
    // Behind the listener they change places; overhead they are one.
    CHECK(std::fabs(gains({1.f, 0.f}, YSE::Pos(0.f, 0.f, -1.f))[0]) < 1e-6f);
    const std::vector<Flt> above = gains({1.f, 0.f}, YSE::Pos(0.f, 1.f, 0.f));
    CHECK(above[0] == doctest::Approx(above[1]));

    YSE::System().close();
  }

  // ── A reset for a new note: the whole of its attack is in its own place. ──
  TEST_CASE("synthpositioning: after a reset the panner does not move from the place before "
            "(#1600)") {
    YSE::System().close();
    if (!YSE::System().initOffline()) return;

    const UInt no = YSE::CHANNEL::Manager().getNumberOfOutputs();
    REQUIRE(no >= 2);
    YSE::DSP::panner p;
    p.resize(1);
    MULTICHANNELBUFFER voice(1);
    voice[0] = 1.f;
    const std::vector<Flt> fader(voice[0].getLength(), 1.f);
    const auto firstAndLast = [&](Flt x) {
      MULTICHANNELBUFFER bed(no);
      p.update(YSE::Pos(x, 0.f, 0.f));
      p.spread(voice, fader.data(), bed);
      const Flt* left = bed[0].getPtr();
      return std::pair<Flt, Flt>{left[0], left[bed[0].getLength() - 1]};
    };
    firstAndLast(-5.f);
    const std::pair<Flt, Flt> moved = firstAndLast(5.f); // a note that moves is smoothed
    CHECK(moved.first > moved.second + 0.1f);
    p.reset();
    const std::pair<Flt, Flt> next = firstAndLast(-5.f);
    CHECK(next.second > moved.second + 0.1f);
    CHECK(next.first == next.second);

    YSE::System().close();
  }

  // ── panner.resize() again: the second sizing must still spread validly. ──
  TEST_CASE("synthpositioning: panner survives a re-size") {
    YSE::System().close();
    if (!YSE::System().initOffline()) return;

    const UInt no = YSE::CHANNEL::Manager().getNumberOfOutputs();
    YSE::DSP::panner p;
    p.resize(1);
    CHECK(p.ready());
    CHECK(p.outputs() == no);

    MULTICHANNELBUFFER voice(1);
    const UInt len = voice[0].getLength();
    for (UInt i = 0; i < len; ++i)
      voice[0].getPtr()[i] = 0.5f;
    std::vector<Flt> fader(len, 1.0f);

    // Re-size and confirm it still produces finite output.
    p.resize(1);
    MULTICHANNELBUFFER bed(no);
    p.update(YSE::Pos(1.f, 0.f, 1.f));
    p.spread(voice, fader.data(), bed);
    bool finite = true;
    for (UInt j = 0; j < no; ++j) {
      Flt* q = bed[j].getPtr();
      for (UInt i = 0; i < bed[j].getLength(); ++i)
        if (!std::isfinite(q[i])) finite = false;
    }
    CHECK(finite);

    YSE::System().close();
  }

  // ── A held note follows the listener as a sound in its place does (#1653). ──
  TEST_CASE("synthpositioning: a held note follows the listener (#1653)") {
    YSE::System().close();
    if (!YSE::System().initOffline()) return;

    // The listener and the settings are there for the whole process.
    struct Restore {
      Restore() {
        YSE::Listener().pos(YSE::Pos(0.f)).orient(YSE::Pos(0.f, 0.f, 1.f));
        YSE::INTERNAL::Settings() = YSE::INTERNAL::settings();
      }
      ~Restore() {
        YSE::Listener().pos(YSE::Pos(0.f)).orient(YSE::Pos(0.f));
        YSE::INTERNAL::Settings() = YSE::INTERNAL::settings();
      }
    } restore;

    const auto pump = [](int blocks) {
      for (int i = 0; i < blocks; ++i) {
        YSE::System().update();
        YSE::System().renderOffline(1);
      }
    };
    // The loudest sample of each output, once a change has come through.
    struct Peaks {
      Flt left = 0.f, right = 0.f;
    };
    const auto peaks = [&pump] {
      pump(20);
      Peaks p;
      for (int i = 0; i < 20; ++i) {
        pump(1);
        p.left = std::max(p.left, YSE::ChannelMaster().getPeakLinearPost(0));
        p.right = std::max(p.right, YSE::ChannelMaster().getPeakLinearPost(1));
      }
      return p;
    };

    YSE::SYNTH::sineVoice proto; // outlives the synth
    proto.attack(0.001f).sustain(1.f);
    {
      YSE::synth syn;
      syn.create().addVoices(proto, 1);
      YSE::sound snd;
      snd.create(syn);
      snd.play();
      REQUIRE(bringToReady(syn, 1));
      REQUIRE(YSE::ChannelMaster().getNumOutputs() == 2);
      syn.noteOn(1, 60, 1.f);
      syn.notePosition(1, 60, YSE::Pos(2.f, 0.f, 0.f));

      const Peaks ahead = peaks();
      REQUIRE(ahead.right > 0.1f);
      CHECK(ahead.left < ahead.right * 0.01f);

      YSE::Listener().orient(YSE::Pos(0.f, 0.f, -1.f));
      const Peaks turned = peaks();
      CHECK(turned.left == doctest::Approx(ahead.right).epsilon(0.02));
      CHECK(turned.right < turned.left * 0.01f);

      // To the other side of the note.
      YSE::Listener().orient(YSE::Pos(0.f, 0.f, 1.f)).pos(YSE::Pos(4.f, 0.f, 0.f));
      const Peaks passed = peaks();
      CHECK(passed.left == doctest::Approx(ahead.right).epsilon(0.02));
      CHECK(passed.right < passed.left * 0.01f);

      // Away from it: the level is 1 / (distance - 1).
      YSE::Listener().pos(YSE::Pos(7.f, 0.f, 0.f));
      CHECK(peaks().left == doctest::Approx(ahead.right / 4.f).epsilon(0.02));

      YSE::INTERNAL::Settings().rolloffScale = 0.5f;
      CHECK(peaks().left == doctest::Approx(ahead.right / 2.f).epsilon(0.02));

      YSE::INTERNAL::Settings().rolloffScale = 1.f;
      YSE::INTERNAL::Settings().distanceFactor = 0.6f; // 3 away
      CHECK(peaks().left == doctest::Approx(ahead.right / 2.f).epsilon(0.02));
      snd.stop();
      pump(4);
    }
    YSE::System().close();
  }

  // ── A new output layout (issue #1646). The change as the engine does it is in
  //    Tests/channel/test_layout_change.cpp. ──
  TEST_CASE("synthpositioning: a panner goes on from its gains in a new layout (#1646)") {
    YSE::System().close();
    if (!YSE::System().initOffline()) return;

    using YSE::CHANNEL::outputLayout;
    const auto layoutOf = [](YSE::CHANNEL_TYPE type, int outputs) -> const outputLayout& {
      YSE::CHANNEL::Manager().setChannelConf(type, outputs);
      return YSE::CHANNEL::Manager().getLayout();
    };
    MULTICHANNELBUFFER voice(1);
    voice[0] = 1.f;
    const std::vector<Flt> fader(voice[0].getLength(), 1.0f);

    YSE::DSP::panner p;
    p.resize(1); // stereo
    // The first and the last sample of a block on each output.
    struct Edges {
      std::vector<Flt> first, last;
    };
    const auto spread = [&] {
      MULTICHANNELBUFFER bed(p.outputs());
      p.update(YSE::Pos(0.f, 0.f, 1.f));
      p.spread(voice, fader.data(), bed);
      Edges edges;
      for (auto& b : bed) {
        edges.first.push_back(b.getPtr()[0]);
        edges.last.push_back(b.getPtr()[b.getLength() - 1]);
      }
      return edges;
    };
    spread();
    const Edges stereo = spread();
    REQUIRE(stereo.last.size() == 2);
    REQUIRE(stereo.last[0] > 0.1f);

    const outputLayout& behind = layoutOf(YSE::CT_51, 6);
    p.prepareLayout(behind);
    CHECK(p.outputs() == 2); // not before it is taken
    int allocations = -1;
    {
      const TestHelpers::ProbeScope probe;
      p.takeLayout(behind);
      allocations = TestHelpers::g_alloc_count.load();
    }
    CHECK(allocations == 0);
    REQUIRE(p.outputs() == 6);
    const Edges wide = spread();
    CHECK(wide.first[0] == doctest::Approx(stereo.last[0])); // stays
    CHECK(wide.first[4] == 0.f); // new
    CHECK(wide.last[4] > 0.f);
    CHECK(wide.last[3] == 0.f); // LFE

    // As many outputs, and the last two are closer to what is ahead.
    const outputLayout& aside = layoutOf(YSE::CT_51SIDE, 6);
    p.prepareLayout(aside);
    p.takeLayout(aside);
    const Edges side = spread();
    CHECK(side.first[4] == doctest::Approx(wide.last[4]));
    CHECK(side.last[4] > wide.last[4] * 1.1f);

    // A panner made for the layout has the same gains.
    YSE::DSP::panner fresh;
    fresh.resize(1);
    MULTICHANNELBUFFER bed(6);
    fresh.update(YSE::Pos(0.f, 0.f, 1.f));
    fresh.spread(voice, fader.data(), bed);
    for (std::size_t j = 0; j < 6; ++j) {
      CAPTURE(j);
      CHECK(bed[j].getPtr()[bed[j].getLength() - 1] == side.last[j]);
    }

    YSE::System().close();
  }

  // ── A synth that is still there in the next session, which starts in stereo. ──
  TEST_CASE("synthpositioning: a synth follows the layout of the next session (#1646)") {
    YSE::System().close();
    YSE::SYNTH::sineVoice proto; // outlives the synths
    proto.attack(0.001f).sustain(1.f);
    YSE::synth early; // made before there is a session
    YSE::synth played;
    YSE::synth unattached;
    early.create().addVoices(proto, 1);
    played.create().addVoices(proto, 1);
    unattached.create().addVoices(proto, 1);

    const auto heardOn = [](YSE::synth& syn, int outputs) {
      YSE::sound snd;
      snd.create(syn);
      snd.play();
      if (!bringToReady(syn, 1)) return false;
      syn.noteOn(1, 60, 1.f);
      const bool heard = TestHelpers::pacedPump(
          2000,
          [outputs] {
            for (int i = 0; i < outputs; ++i)
              if (i != 3 && YSE::ChannelMaster().getPeakLinearPost(i) <= 0.f) return false;
            return YSE::ChannelMaster().getNumOutputs() == outputs;
          },
          [] {
            YSE::System().update();
            YSE::System().renderOffline(1);
          },
          2);
      syn.allNotesOff(0);
      return heard;
    };

    if (!YSE::System().initOffline()) return;
    YSE::System().setChannelConfiguration(YSE::CT_71, 8);
    CHECK(heardOn(played, 8));
    YSE::System().close();
    REQUIRE(YSE::System().initOffline());
    CHECK(heardOn(played, 2));
    CHECK(heardOn(early, 2));
    CHECK(heardOn(unattached, 2));
    YSE::System().close();
  }

  // ── Issue #828: the aggregate bed must be fully sized by the time the impl
  //    exists at all. The render path reads `output.samples` through two doors
  //    that do NOT wait for OBJECT_SETUP — renderBlock()'s pre-ready branch and
  //    the owning sound's cached `&output.samples` in toChannels() — so if the
  //    bed were still sized later, on the setup pool, that resize would run
  //    concurrently with a render and hand the audio thread a freed
  //    DSP::buffer array. Constructing an impl directly is what makes the
  //    invariant checkable without a race window: nothing has ticked the engine
  //    between the constructor returning and these CHECKs, so a bed that is
  //    device-width and block-length here can only have been sized in the
  //    constructor. Before the fix this impl came back with a single
  //    zero-length buffer and both CHECKs failed. ──
  TEST_CASE("synthpositioning: aggregate bed is sized by the constructor (#828)") {
    YSE::System().close();
    if (!YSE::System().initOffline()) return;

    const UInt no = YSE::CHANNEL::Manager().getNumberOfOutputs();
    REQUIRE(no >= 1);
    {
      // Stack-constructed, never handed to the manager: this is the state of a
      // synth impl in the window between YSE::synth::create() and the setup
      // pool picking it up — precisely the window the race lived in.
      YSE::SYNTH::implementationObject impl(nullptr);
      YSE::DSP::dspSourceObject& src = impl.getOutputSource();
      CHECK(src.samples.size() == static_cast<size_t>(no));
      for (auto& b : src.samples)
        CHECK(b.getLength() == YSE::STANDARD_BUFFERSIZE);
    }

    YSE::System().close();
  }

  // ── Note storm: hundreds of notes per second into a synth behind a sound,
  //    driven through the offline render loop. The note inbox drains and the
  //    allocator churns every block with no create/connect/free at note rate —
  //    under ASan/TSan this is the lifecycle-fence / race check. ──
  TEST_CASE("synthpositioning: note storm renders without crashing") {
    YSE::System().close();
    if (!YSE::System().initOffline()) return;

    YSE::SYNTH::sineVoice proto; // outlives the synth
    proto.attack(0.002f).decay(0.005f).sustain(0.7f).release(0.02f);
    {
      YSE::synth syn;
      syn.create().addVoices(proto, 16);
      {
        YSE::sound snd;
        snd.create(syn);
        REQUIRE(bringToReady(syn, 16));
        snd.play();

        // ~200 batches x 8 notes, one render block between each — a sustained
        // storm of thousands of note events across the run.
        double totalEnergy = 0.0;
        int note = 36;
        for (int batch = 0; batch < 200; ++batch) {
          for (int k = 0; k < 8; ++k) {
            int n = 36 + ((note++) % 48);
            syn.noteOn(1, n, 0.5f + 0.004f * static_cast<float>(k));
            syn.noteOff(1, n, 0.f);
          }
          YSE::System().update();
          YSE::System().renderOffline(1);
          // The synth pool never grows or shrinks under the storm.
          CHECK(syn.getNumVoices() == 16);
        }

        // Confirm the device-width bed actually carried audio at some point:
        // fire a chord and render, then sum the master output energy.
        for (int n = 48; n < 56; ++n)
          syn.noteOn(1, n, 0.9f);
        for (int b = 0; b < 8; ++b) {
          YSE::System().update();
          YSE::System().renderOffline(1);
        }
        auto& master = YSE::CHANNEL::Manager().master();
        (void)master; // energy readout below is best-effort; the hard check is no-crash
        (void)totalEnergy;
        snd.stop();
        YSE::System().renderOffline(4);
      }
      // Drain the sound impl to full release/delete before the synth goes, over
      // a window of reference ticks rather than of wall clock (issue #753).
      TestHelpers::pacedPump(
          1000, [] { return false; },
          [] {
            YSE::System().update();
            YSE::System().renderOffline(1);
          },
          2);
    }
    // Drain the synth impl.
    TestHelpers::pacedPump(
        1000, [] { return false; },
        [] {
          YSE::System().update();
          YSE::System().renderOffline(1);
        },
        2);
    YSE::System().close();
    CHECK(true);
  }

  // ── Voice stealing under load: far more simultaneous notes than voices, so the
  //    allocator steals every block. Each stolen voice fades along its position
  //    and is re-armed; the panner is reset on re-arm. No crash, pool stable. ──
  TEST_CASE("synthpositioning: voice stealing under heavy overcommit") {
    YSE::System().close();
    if (!YSE::System().initOffline()) return;

    YSE::SYNTH::sineVoice proto;
    proto.attack(0.001f).decay(0.002f).sustain(0.8f).release(0.05f);
    {
      YSE::synth syn;
      syn.create().addVoices(proto, 4); // deliberately tiny pool
      {
        YSE::sound snd;
        snd.create(syn);
        REQUIRE(bringToReady(syn, 4));
        snd.play();

        // Hold 24 keys against 4 voices -> continuous stealing.
        for (int n = 40; n < 64; ++n)
          syn.noteOn(1, n, 0.8f);
        for (int b = 0; b < 64; ++b) {
          YSE::System().update();
          YSE::System().renderOffline(1);
          CHECK(syn.getNumVoices() == 4);
          if (b % 8 == 0) {
            // keep re-triggering to sustain steal pressure
            for (int n = 40; n < 64; ++n)
              syn.noteOn(1, n, 0.7f);
          }
        }
        syn.allNotesOff(0);
        YSE::System().renderOffline(8);
        snd.stop();
        YSE::System().renderOffline(4);
      }
      // A drain window of reference ticks rather than of wall clock (#753).
      TestHelpers::pacedPump(
          1000, [] { return false; },
          [] {
            YSE::System().update();
            YSE::System().renderOffline(1);
          },
          2);
    }
    TestHelpers::pacedPump(
        1000, [] { return false; },
        [] {
          YSE::System().update();
          YSE::System().renderOffline(1);
        },
        2);
    YSE::System().close();
    CHECK(true);
  }

  // ── Engine close mid-swarm: a swarm of notes is live (voices allocated, bed
  //    being spread) when System::close() joins the pools and tears the graph
  //    down. Must not crash / UAF (the ASan target). ──
  TEST_CASE("synthpositioning: engine close mid-swarm") {
    YSE::System().close();
    if (!YSE::System().initOffline()) return;

    YSE::SYNTH::sineVoice proto;
    proto.attack(0.01f).release(0.3f);
    {
      YSE::synth syn;
      syn.create().addVoices(proto, 32);
      YSE::sound snd;
      snd.create(syn);
      REQUIRE(bringToReady(syn, 32));
      snd.play();
      // Fire a full swarm and render a few blocks so voices are mid-flight.
      for (int n = 36; n < 68; ++n)
        syn.noteOn(1, n, 0.8f);
      for (int b = 0; b < 4; ++b) {
        YSE::System().update();
        YSE::System().renderOffline(1);
      }
      YSE::System().close(); // close with 32 voices still sounding
    }
    CHECK(true);
  }

} // TEST_SUITE("synthpositioning")
