// Tests for YSE::synth named-bus addressing (issue #388, following the
// sound/channel pattern of #123).
//
// A named synth subscribes to "synth.<name>.note", ".off", ".cc", ".bend",
// ".aftertouch" and ".alloff" on the global named bus; the subscribers reuse
// the RT-safe message inbox the C++ setters already use. Delivery is observed
// through per-note position handlers: a staticHandler pins every sounding
// voice to a known position (so getVoicePosition() != origin <=> the note
// arrived), and a probe handler echoes the live cc / bend / aftertouch values
// into a position for exact-value assertions.
//
// ISOLATION: like `synthhandlers` these drive System::initOffline()/close()
// and so run in their own ctest process (`synthbus`), excluded from the
// combined `yse_unit_tests` run. initOffline() needs no audio hardware, so
// they run in CI; a host where it returns false bails the case out as a pass.

#include <doctest/doctest.h>
#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "support/timer_pacing.hpp"
#include "yse.hpp"
#include "internal/namedBus.h"
#include "sound/soundInterface.hpp"
#include "synth/drumVoice.hpp"
#include "synth/positionHandler.hpp"
#include "synth/positionHandlers.hpp"
#include "synth/sineVoice.hpp"
#include "synth/synthInterface.hpp"
#include "synth/vaVoice.hpp"
#include "synth/voiceParameters.hpp"

// The C-API mirror case (yse_synth_set_name) lives here rather than in the
// flat-C `synthcapi` suite because verifying it needs the engine-internal
// Bus() publisher, which that suite deliberately never includes.
#include "yse_c/yse_sound.h"
#include "yse_c/yse_synth.h"

namespace {

  // Bring a synth (behind a sound) to READY by pumping the offline engine until
  // its voices are cloned on the slow pool, or the budget runs out. The budget is
  // counted in reference-timer ticks rather than milliseconds (issue #753), so it
  // stretches with machine load instead of asserting the machine kept up.
  bool bringToReady(YSE::synth& syn, int expectVoices) {
    return TestHelpers::pacedPump(
        2000, [&syn, expectVoices] { return syn.getNumVoices() == expectVoices; },
        [] {
          YSE::System().update();
          YSE::System().renderOffline(1);
        },
        2);
  }

  // Advance the offline engine by n blocks.
  void pump(int n) {
    for (int b = 0; b < n; ++b) {
      YSE::System().update();
      YSE::System().renderOffline(1);
    }
  }

  // Publish a list[float] to `address` on T_GUI (the test thread ran
  // initOffline(), so it is the control thread and dispatch is synchronous).
  void publishList(const std::string& address, std::vector<float> values) {
    YSE::INTERNAL::Bus().publish(address, YSE::INTERNAL::BusValue{std::move(values)}, YSE::T_GUI);
  }

  // Give a sine prototype a short envelope (fast attack, short release so
  // note-off tests reach silence quickly). The voice's copy constructor is
  // protected (cloning is the engine's job), so configure in place.
  void configureQuick(YSE::SYNTH::sineVoice& v) {
    v.attack(0.001f).decay(0.001f).sustain(1.f).release(0.01f);
  }

  // Where the staticHandler pins every sounding voice. Off-origin, so
  // getVoicePosition() == kSoundingPos <=> a voice sounds for that
  // (channel, note) and == origin <=> none does.
  const YSE::Pos kSoundingPos(2.f, 0.f, 0.f);

  // True once no voice sounds (channel, note) any more — pumps the engine until
  // the release tail ends or the budget runs out. The pumping is the test
  // thread's own work, but the wall-clock cap still bounded it by how fast the
  // machine could do that work; the budget is now counted in reference-timer
  // ticks instead (issue #753). The poll interval stays zero so the loop renders
  // blocks as fast as it did before — how much audio the budget buys is the
  // whole point here, and a 1 ms gap between blocks would change it.
  bool becomesSilent(YSE::synth& syn, int channel, int note) {
    return TestHelpers::pacedPump(
        2000,
        [&syn, channel, note] { return syn.getVoicePosition(channel, note) == YSE::Pos(0.f); },
        [] { pump(1); }, 0);
  }

  // Echoes the live keyboard state a voice sees into its position, so a test
  // can assert exactly which bus-published value reached the synth:
  // x <- CC1 * 10, y <- pitch wheel * 4, z <- aftertouch * 4.
  class KeyboardProbeHandler : public YSE::SYNTH::positionHandler {
  public:
    YSE::SYNTH::positionHandler* clone() override {
      return new KeyboardProbeHandler(*this);
    }
    YSE::Pos noteOn(const YSE::SYNTH::voiceContext& ctx) override {
      return probe(ctx);
    }
    YSE::Pos update(const YSE::SYNTH::voiceContext& ctx, Flt) override {
      return probe(ctx);
    }

  private:
    static YSE::Pos probe(const YSE::SYNTH::voiceContext& ctx) {
      return YSE::Pos(ctx.controller(1) * 10.f, ctx.pitchWheel * 4.f, ctx.aftertouch * 4.f);
    }
  };

  void publishNumber(const std::string& address, float value) {
    YSE::INTERNAL::Bus().publish(address, YSE::INTERNAL::BusValue{value}, YSE::T_GUI);
  }

  // Insert on a sound: the peak of its last block.
  class PeakMeter final : public YSE::DSP::dspObject {
  public:
    float peak = 0.f;
    void create() override {}
    void process(MULTICHANNELBUFFER& buffer) override {
      peak = 0.f;
      for (YSE::DSP::buffer& channel : buffer)
        for (UInt i = 0; i < channel.getLength(); ++i)
          peak = std::max(peak, std::fabs(channel.getPtr()[i]));
    }
  };

  // A sine far above the cutoff, so that it is only heard once the filter opens.
  void configureClosed(YSE::SYNTH::vaVoice& v) {
    YSE::SYNTH::vaParams& p = v.parameters();
    p.oscWave[0].store(YSE::SYNTH::VA_SINE);
    p.keyTracking.store(0.f);
    p.filterEnvAmount.store(0.f);
    p.cutoff.store(20.f);
    p.ampAttack.store(0.f);
    p.ampSustain.store(1.f);
  }

} // namespace

TEST_SUITE("synthbus") {

  TEST_CASE("synth bus: note publish reaches the synth, channel and note parsed") {
    YSE::System().close();
    if (!YSE::System().initOffline()) return;

    YSE::SYNTH::sineVoice proto;
    configureQuick(proto);
    YSE::SYNTH::staticHandler pin;
    pin.position(kSoundingPos);
    {
      YSE::synth syn;
      syn.create().addVoices(proto, 8).positionHandler(pin);
      syn.name("bells");
      YSE::sound snd;
      snd.create(syn);
      REQUIRE(bringToReady(syn, 8));
      snd.play();

      publishList("synth.bells.note", {1.f, 60.f, 0.9f});
      pump(2);
      CHECK(syn.getVoicePosition(1, 60) == kSoundingPos);

      // The channel element is parsed, not assumed: a note published on
      // channel 3 sounds under (3, 64), not (1, 64).
      publishList("synth.bells.note", {3.f, 64.f, 0.9f});
      pump(2);
      CHECK(syn.getVoicePosition(3, 64) == kSoundingPos);
      CHECK(syn.getVoicePosition(1, 64) == YSE::Pos(0.f));

      syn.allNotesOff();
      pump(8);
    }
    pump(4); // let the release/delete jobs run before the next case
  }

  TEST_CASE("synth bus: off releases a note; alloff releases all (int and bang)") {
    YSE::System().close();
    if (!YSE::System().initOffline()) return;

    YSE::SYNTH::sineVoice proto;
    configureQuick(proto);
    YSE::SYNTH::staticHandler pin;
    pin.position(kSoundingPos);
    {
      YSE::synth syn;
      syn.create().addVoices(proto, 8).positionHandler(pin);
      syn.name("cutshort");
      YSE::sound snd;
      snd.create(syn);
      REQUIRE(bringToReady(syn, 8));
      snd.play();

      // note on, then bus note-off (2-element shape, velocity defaults to 0).
      publishList("synth.cutshort.note", {1.f, 60.f, 0.9f});
      pump(2);
      REQUIRE(syn.getVoicePosition(1, 60) == kSoundingPos);
      publishList("synth.cutshort.off", {1.f, 60.f});
      CHECK(becomesSilent(syn, 1, 60));

      // alloff as an int channel (0 = all channels).
      publishList("synth.cutshort.note", {1.f, 62.f, 0.9f});
      publishList("synth.cutshort.note", {2.f, 64.f, 0.9f});
      pump(2);
      REQUIRE(syn.getVoicePosition(1, 62) == kSoundingPos);
      REQUIRE(syn.getVoicePosition(2, 64) == kSoundingPos);
      YSE::INTERNAL::Bus().publish("synth.cutshort.alloff", YSE::INTERNAL::BusValue{0}, YSE::T_GUI);
      CHECK(becomesSilent(syn, 1, 62));
      CHECK(becomesSilent(syn, 2, 64));

      // alloff as a bang (monostate — what a patcher gSend publishes).
      publishList("synth.cutshort.note", {1.f, 65.f, 0.9f});
      pump(2);
      REQUIRE(syn.getVoicePosition(1, 65) == kSoundingPos);
      YSE::INTERNAL::Bus().publish("synth.cutshort.alloff", YSE::INTERNAL::BusValue{}, YSE::T_GUI);
      CHECK(becomesSilent(syn, 1, 65));
    }
    pump(4);
  }

  TEST_CASE("synth bus: cc, bend and aftertouch reach the keyboard state") {
    YSE::System().close();
    if (!YSE::System().initOffline()) return;

    YSE::SYNTH::sineVoice proto;
    configureQuick(proto);
    KeyboardProbeHandler probe;
    {
      YSE::synth syn;
      syn.create().addVoices(proto, 4).positionHandler(probe);
      syn.name("expressive");
      YSE::sound snd;
      snd.create(syn);
      REQUIRE(bringToReady(syn, 4));
      snd.play();

      publishList("synth.expressive.note", {1.f, 60.f, 0.9f});
      pump(2);

      publishList("synth.expressive.cc", {1.f, 1.f, 0.5f});
      publishList("synth.expressive.bend", {1.f, 0.5f});
      publishList("synth.expressive.aftertouch", {1.f, 60.f, 0.5f});
      pump(2);

      YSE::Pos p = syn.getVoicePosition(1, 60);
      CHECK(p.x == doctest::Approx(5.0f)); // CC1 = 0.5 -> x = 5
      CHECK(p.y == doctest::Approx(2.0f)); // bend = 0.5 -> y = 2
      CHECK(p.z == doctest::Approx(2.0f)); // aftertouch = 0.5 -> z = 2

      syn.allNotesOff();
      pump(8);
    }
    pump(4);
  }

  TEST_CASE("synth bus: wrong payload shapes are ignored, anonymous synths unreachable") {
    YSE::System().close();
    if (!YSE::System().initOffline()) return;

    YSE::SYNTH::sineVoice proto;
    configureQuick(proto);
    YSE::SYNTH::staticHandler pin;
    pin.position(kSoundingPos);
    {
      YSE::synth named, anon;
      named.create().addVoices(proto, 4).positionHandler(pin);
      named.name("strict");
      anon.create().addVoices(proto, 4).positionHandler(pin);
      YSE::sound sndNamed, sndAnon;
      sndNamed.create(named);
      sndAnon.create(anon);
      REQUIRE(bringToReady(named, 4));
      REQUIRE(bringToReady(anon, 4));
      sndNamed.play();
      sndAnon.play();

      // Wrong arity / wrong type on every address: all ignored, no crash.
      publishList("synth.strict.note", {60.f, 0.9f}); // missing channel
      YSE::INTERNAL::Bus().publish("synth.strict.note", YSE::INTERNAL::BusValue{60.f}, YSE::T_GUI);
      publishList("synth.strict.off", {60.f});
      publishList("synth.strict.cc", {1.f, 1.f});
      publishList("synth.strict.bend", {0.5f});
      publishList("synth.strict.aftertouch", {1.f, 60.f});
      pump(2);
      CHECK(named.getVoicePosition(1, 60) == YSE::Pos(0.f));

      // The anonymous synth never subscribed; a publish reaches no one.
      publishList("synth..note", {1.f, 60.f, 0.9f});
      pump(2);
      CHECK(anon.getVoicePosition(1, 60) == YSE::Pos(0.f));
    }
    pump(4);
  }

  TEST_CASE("synth bus: duplicate name rejected, rename re-subscribes, \"\" clears") {
    YSE::System().close();
    if (!YSE::System().initOffline()) return;

    YSE::SYNTH::sineVoice proto;
    configureQuick(proto);
    YSE::SYNTH::staticHandler pin;
    pin.position(kSoundingPos);
    {
      YSE::synth a, b;
      a.create().addVoices(proto, 4).positionHandler(pin);
      b.create().addVoices(proto, 4).positionHandler(pin);
      YSE::sound sndA, sndB;
      sndA.create(a);
      sndB.create(b);
      REQUIRE(bringToReady(a, 4));
      REQUIRE(bringToReady(b, 4));
      sndA.play();
      sndB.play();

      // Duplicate: b's registration is rejected and logged; a keeps ownership.
      a.name("dup");
      b.name("dup");
      publishList("synth.dup.note", {1.f, 60.f, 0.9f});
      pump(2);
      CHECK(a.getVoicePosition(1, 60) == kSoundingPos);
      CHECK(b.getVoicePosition(1, 60) == YSE::Pos(0.f));
      a.allNotesOff();
      REQUIRE(becomesSilent(a, 1, 60));

      // Renaming drops the old address and claims the new one.
      a.name("renamed");
      publishList("synth.dup.note", {1.f, 62.f, 0.9f}); // old address is dead
      pump(2);
      CHECK(a.getVoicePosition(1, 62) == YSE::Pos(0.f));
      publishList("synth.renamed.note", {1.f, 64.f, 0.9f});
      pump(2);
      CHECK(a.getVoicePosition(1, 64) == kSoundingPos);
      a.allNotesOff();
      REQUIRE(becomesSilent(a, 1, 64));

      // "" makes the synth anonymous again and frees the name for others.
      a.name("");
      publishList("synth.renamed.note", {1.f, 65.f, 0.9f});
      pump(2);
      CHECK(a.getVoicePosition(1, 65) == YSE::Pos(0.f));
      b.name("renamed"); // now claimable: b was never registered under "dup"
      publishList("synth.renamed.note", {1.f, 67.f, 0.9f});
      pump(2);
      CHECK(b.getVoicePosition(1, 67) == kSoundingPos);
      b.allNotesOff();
      pump(8);
    }
    pump(4);
  }

  TEST_CASE("synth bus: destroying a named synth unsubscribes and frees the name") {
    YSE::System().close();
    if (!YSE::System().initOffline()) return;

    YSE::SYNTH::sineVoice proto;
    configureQuick(proto);
    YSE::SYNTH::staticHandler pin;
    pin.position(kSoundingPos);
    {
      YSE::synth syn;
      syn.create().addVoices(proto, 4).positionHandler(pin);
      syn.name("gone");
      YSE::sound snd;
      snd.create(syn);
      REQUIRE(bringToReady(syn, 4));
      snd.play();
      publishList("synth.gone.note", {1.f, 60.f, 0.9f});
      pump(2);
      CHECK(syn.getVoicePosition(1, 60) == kSoundingPos);
      syn.allNotesOff();
      pump(8);
    } // ~sound then ~synth: unsubscribes and releases the name here
    pump(4);

    // Publishing to the dead address must not crash and must reach no one.
    publishList("synth.gone.note", {1.f, 60.f, 0.9f});
    pump(2);

    // The name is free again: a fresh synth can claim it and receive events.
    {
      YSE::synth again;
      again.create().addVoices(proto, 4).positionHandler(pin);
      again.name("gone");
      YSE::sound snd;
      snd.create(again);
      REQUIRE(bringToReady(again, 4));
      snd.play();
      publishList("synth.gone.note", {1.f, 62.f, 0.9f});
      pump(2);
      CHECK(again.getVoicePosition(1, 62) == kSoundingPos);
      again.allNotesOff();
      pump(8);
    }
    pump(4);
  }

  TEST_CASE("synth bus: the C API naming setter registers the same addresses") {
    YSE::System().close();
    if (!YSE::System().initOffline()) return;

    YseSynth* syn = yse_synth_create();
    REQUIRE(syn != nullptr);
    REQUIRE(yse_synth_add_voices_sine(syn, 4, 0, 0, 127, 0.001f, 0.001f, 1.0f, 0.01f) == YSE_OK);
    YseSynthPositionParams params{};
    params.static_x = kSoundingPos.x;
    params.static_y = kSoundingPos.y;
    params.static_z = kSoundingPos.z;
    REQUIRE(yse_synth_set_position_handler(syn, YSE_POSITION_HANDLER_STATIC, &params) == YSE_OK);

    YseSound* snd = yse_sound_create();
    REQUIRE(snd != nullptr);
    REQUIRE(yse_synth_attach_to_sound(syn, snd, nullptr, 1.0f) == YSE_OK);
    yse_sound_play(snd);

    // Pump until the setup pool has cloned the pool (drainUntilVoices in the
    // synthcapi suite, but driven through the C++ System() like this suite).
    // Budgeted in reference-timer ticks rather than milliseconds (issue #753).
    TestHelpers::pacedPump(
        2000, [syn] { return yse_synth_get_num_voices(syn) >= 4; }, [] { pump(1); }, 2);
    REQUIRE(yse_synth_get_num_voices(syn) == 4);

    // Naming over the C ABI registers the same synth.<name>.* addresses.
    yse_synth_set_name(syn, "ffi");
    publishList("synth.ffi.note", {1.f, 60.f, 0.9f});
    pump(2);
    float x = 0.f, y = 0.f, z = 0.f;
    yse_synth_get_voice_position(syn, 1, 60, &x, &y, &z);
    CHECK(x == doctest::Approx(kSoundingPos.x));
    yse_synth_all_notes_off(syn, 0);
    pump(8);

    // NULL clears the name like "" does: the address goes dead.
    yse_synth_set_name(syn, nullptr);
    publishList("synth.ffi.note", {1.f, 62.f, 0.9f});
    pump(2);
    yse_synth_get_voice_position(syn, 1, 62, &x, &y, &z);
    CHECK(x == doctest::Approx(0.f));

    // Null-handle no-op (void C-API convention).
    yse_synth_set_name(nullptr, "ffi");

    yse_sound_destroy(snd); // sound must go before the synth it renders
    yse_synth_destroy(syn);
    // Let the delete jobs free the impls before the next case's close(). The
    // window is counted in reference-timer ticks rather than milliseconds
    // (issue #753).
    TestHelpers::pacedPump(300, [] { return false; }, [] { pump(1); }, 2);
  }

  TEST_CASE("synth bus: a parameter address reaches every group that has it (#1586)") {
    YSE::System().close();
    if (!YSE::System().initOffline()) return;

    YSE::SYNTH::vaVoice before, after, late;
    YSE::SYNTH::sineVoice plain;
    {
      YSE::synth syn;
      CHECK(syn.getNumGroups() == 0);
      CHECK(syn.parameterList(0) == nullptr);
      syn.create().addVoices(before, 2);
      syn.name("rack");
      syn.addVoices(plain, 2).addVoices(after, 2);
      syn.addVoices(late, 0); // rejected
      REQUIRE(syn.getNumGroups() == 3);
      const auto first = syn.parameterList(0);
      const auto third = syn.parameterList(2);
      REQUIRE(first != nullptr);
      CHECK(syn.parameterList(1) == nullptr);
      REQUIRE(third != nullptr);
      CHECK(syn.parameterList(3) == nullptr);
      CHECK(syn.parameterList(-1) == nullptr);

      // Before a sound has the synth, and with its voices not made yet.
      publishNumber("synth.rack.param.filter_cutoff", 500.f);
      CHECK(before.parameters().cutoff.load() == 500.f);
      CHECK(after.parameters().cutoff.load() == 500.f);
      // Through the list, one group alone.
      CHECK(third->set("filter_cutoff", 900.f));
      CHECK(before.parameters().cutoff.load() == 500.f);
      CHECK(after.parameters().cutoff.load() == 900.f);

      // An int is a number too. The range holds, and what is no number is ignored.
      YSE::INTERNAL::Bus().publish("synth.rack.param.osc1_wave", YSE::INTERNAL::BusValue{1},
                                   YSE::T_GUI);
      CHECK(before.parameters().oscWave[0].load() == YSE::SYNTH::VA_PULSE);
      publishNumber("synth.rack.param.filter_cutoff", 1.e9f);
      CHECK(before.parameters().cutoff.load() == 20000.f);
      publishNumber("synth.rack.param.filter_cutoff", std::numeric_limits<float>::quiet_NaN());
      publishList("synth.rack.param.filter_cutoff", {300.f});
      YSE::INTERNAL::Bus().publish("synth.rack.param.filter_cutoff",
                                   YSE::INTERNAL::BusValue{std::string("300")}, YSE::T_GUI);
      YSE::INTERNAL::Bus().publish("synth.rack.param.filter_cutoff", YSE::INTERNAL::BusValue{},
                                   YSE::T_GUI);
      publishNumber("synth.rack.param.nothing", 300.f);
      CHECK(before.parameters().cutoff.load() == 20000.f);

      // A new name moves the addresses.
      syn.name("moved");
      publishNumber("synth.rack.param.gain", 0.1f);
      CHECK(before.parameters().gain.load() == 0.8f);
      publishNumber("synth.moved.param.gain", 0.2f);
      CHECK(before.parameters().gain.load() == 0.2f);
      CHECK(after.parameters().gain.load() == 0.2f);
      syn.name("");
      publishNumber("synth.moved.param.gain", 0.3f);
      CHECK(before.parameters().gain.load() == 0.2f);

      // A group that comes after the sound is rejected, so it gets no number.
      YSE::sound snd;
      snd.create(syn);
      syn.addVoices(late, 2);
      CHECK(syn.getNumGroups() == 3);
      REQUIRE(bringToReady(syn, 6));
      CHECK(syn.parameterList(2) == third);
    }
    pump(4);
  }

  TEST_CASE("synth bus: a parameter changes a note that sounds by its next block (#1586)") {
    const unsigned int requested = YSE::System().requestSampleRate();
    for (const unsigned int rate : {48000u, 44100u}) {
      CAPTURE(rate);
      YSE::System().close();
      YSE::System().requestSampleRate(rate);
      if (!YSE::System().initOffline()) break;

      YSE::SYNTH::vaVoice low, high;
      configureClosed(low);
      configureClosed(high);
      PeakMeter meter;
      {
        YSE::synth syn;
        syn.create().addVoices(low, 2, 1).addVoices(high, 2, 2);
        syn.name("sweep");
        YSE::sound snd;
        snd.create(syn);
        snd.setDSP(&meter);
        REQUIRE(bringToReady(syn, 4));
        snd.play();
        pump(20);
        syn.noteOn(1, 96, 1.f);
        pump(40);
        CHECK(meter.peak < 0.001f);

        publishNumber("synth.sweep.param.filter_cutoff", 20000.f);
        pump(1);
        CHECK(meter.peak > 0.1f);
        pump(1);
        const float one = meter.peak;

        // Through its list the first group alone goes silent. The other one was
        // opened by the same address.
        CHECK(syn.parameterList(0)->set("gain", 0.f));
        pump(1);
        CHECK(meter.peak == 0.f);
        syn.noteOn(2, 96, 1.f);
        pump(4);
        CHECK(meter.peak == doctest::Approx(one).epsilon(0.1));

        syn.allNotesOff();
        snd.setDSP(nullptr);
        pump(8);
      }
      pump(4);
    }
    YSE::System().close();
    YSE::System().requestSampleRate(requested);
  }

  TEST_CASE("synth bus: a parameter of a drum changes a hit that sounds (#1600)") {
    YSE::System().close();
    if (!YSE::System().initOffline()) return;
    YSE::SYNTH::drumVoice kit;
    PeakMeter meter;
    {
      YSE::synth syn;
      syn.create().addVoices(kit, 4, 10);
      syn.name("kit");
      YSE::sound snd;
      snd.create(syn);
      snd.setDSP(&meter);
      REQUIRE(bringToReady(syn, 4));
      snd.play();
      pump(20);
      publishNumber("synth.kit.param.kick_decay", 3.f);
      publishList("synth.kit.note", {10.f, 36.f, 1.f});
      pump(60);
      CHECK(meter.peak > 0.1f);
      publishNumber("synth.kit.param.kick_level", 0.f);
      pump(2);
      CHECK(meter.peak == 0.f);
      publishNumber("synth.kit.param.kick_level", 0.8f);
      pump(2);
      CHECK(meter.peak > 0.1f);
      publishNumber("synth.kit.param.kick_decay", 0.05f);
      pump(40);
      CHECK(meter.peak == 0.f);
      snd.setDSP(nullptr);
      pump(8);
    }
    pump(4);
    YSE::System().close();
  }

  // close() destroys the bus, but the synth kept its name, and name() did nothing
  // when it got that name again.
  TEST_CASE("synth bus: the same name() is on the bus in each session (issue #1641)") {
    YSE::System().close();
    if (!YSE::System().initOffline()) return;

    YSE::SYNTH::vaVoice first, second;
    {
      YSE::synth syn;
      syn.create().addVoices(first, 2).name("again");
      publishNumber("synth.again.param.gain", 0.2f);
      CHECK(first.parameters().gain.load() == 0.2f);
      YSE::System().close();

      REQUIRE(YSE::System().initOffline());
      // Not on this bus yet, so its new voices are not either.
      syn.addVoices(second, 2);
      CHECK(YSE::INTERNAL::Bus().subscriberCount("synth.again.param.gain") == 0);
      syn.name("again");
      CHECK(YSE::INTERNAL::Bus().subscriberCount("synth.again.note") == 1);
      CHECK(YSE::INTERNAL::Bus().subscriberCount("synth.again.param.gain") == 1);
      publishNumber("synth.again.param.gain", 0.3f);
      CHECK(first.parameters().gain.load() == 0.3f);
      CHECK(second.parameters().gain.load() == 0.3f);
    }
    YSE::System().close();
  }

  TEST_CASE("synth bus: naming while the engine is down is a safe no-op") {
    YSE::System().close();
    {
      YSE::synth syn;
      syn.name("earlybird"); // bus is down: silent no-op, no crash
    } // destructor with no live registration: also a no-op
    CHECK(true);
  }

} // TEST_SUITE("synthbus")
