// Tests for the YSE::synth keyboard / pedal state machine, the controller and
// pitch-wheel / aftertouch op-set, and the onNoteEvent hook — issue #154,
// implementing §5 / §6 / §7 of docs/design/synth_core.md.
//
// These drive a SYNTH::implementationObject directly (no engine, no audio
// device): pushing control messages and calling the aggregate outputSource's
// process() renders real audio through the real voice + allocator, which is the
// end-to-end audio verification for these paths (same approach as the #153
// allocator tests in test_synth.cpp). A couple of cases also exercise the
// public YSE::synth interface through the live managers, gated on engineInit().

#include <doctest/doctest.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <memory>
#include <thread>
#include <vector>

#include "yse.hpp"
#include "synth/dspVoice.hpp"
#include "synth/positionHandler.hpp"
#include "synth/samplerVoice.hpp"
#include "synth/sineVoice.hpp"
#include "synth/synthImplementation.h"
#include "synth/synthInterface.hpp"
#include "synth/synthManager.h"
#include "synth/synthMessage.h"
#include "synth/vaVoice.hpp"
#include "synth/wavetableVoice.hpp"
#include "sound/soundInterface.hpp"
#include "sound/soundManager.h"
#include "dsp/fm/fmVoice.hpp"
#include "dsp/fourier/fft.hpp"
#include "internal/time.h"
#include "support/audio_helpers.hpp"
#include "support/alloc_probe.hpp"
#include "support/null_device.hpp"
#include "support/timer_pacing.hpp"

using namespace std::chrono_literals;

namespace {

  using YSE::SOUND_STATUS;
  using YSE::SYNTH::dspVoice;
  using YSE::SYNTH::implementationObject;
  using YSE::SYNTH::messageObject;
  using YSE::SYNTH::sineVoice;

  messageObject noteOnMsg(int channel, int note, float velocity) {
    messageObject m;
    m.ID = YSE::SYNTH::NOTE_ON;
    m.noteOn.channel = channel;
    m.noteOn.note = note;
    m.noteOn.velocity = velocity;
    return m;
  }

  messageObject noteOffMsg(int channel, int note) {
    messageObject m;
    m.ID = YSE::SYNTH::NOTE_OFF;
    m.noteOff.channel = channel;
    m.noteOff.note = note;
    m.noteOff.velocity = 0.f;
    return m;
  }

  messageObject wheelMsg(int channel, float value) {
    messageObject m;
    m.ID = YSE::SYNTH::PITCH_WHEEL;
    m.wheel.channel = channel;
    m.wheel.value = value;
    return m;
  }

  messageObject ccMsg(int channel, int number, float value) {
    messageObject m;
    m.ID = YSE::SYNTH::CONTROLLER;
    m.cc.channel = channel;
    m.cc.number = number;
    m.cc.value = value;
    return m;
  }

  messageObject aftertouchMsg(int channel, int note, float value) {
    messageObject m;
    m.ID = YSE::SYNTH::AFTERTOUCH;
    m.touch.channel = channel;
    m.touch.note = note;
    m.touch.value = value;
    return m;
  }

  messageObject positionMsg(int channel, int note, const YSE::Pos& pos) {
    messageObject m;
    m.ID = YSE::SYNTH::NOTE_POSITION;
    m.notePosition.channel = channel;
    m.notePosition.note = note;
    m.notePosition.x = pos.x;
    m.notePosition.y = pos.y;
    m.notePosition.z = pos.z;
    return m;
  }

  messageObject sustainMsg(int channel, bool down) {
    messageObject m;
    m.ID = YSE::SYNTH::SUSTAIN;
    m.pedal.channel = channel;
    m.pedal.down = down;
    return m;
  }

  messageObject sostenutoMsg(int channel, bool down) {
    messageObject m;
    m.ID = YSE::SYNTH::SOSTENUTO;
    m.pedal.channel = channel;
    m.pedal.down = down;
    return m;
  }

  messageObject softPedalMsg(int channel, bool down) {
    messageObject m;
    m.ID = YSE::SYNTH::SOFTPEDAL;
    m.pedal.channel = channel;
    m.pedal.down = down;
    return m;
  }

  messageObject legatoMsg(bool on, float offset = 0.1f, float crossfade = 0.05f,
                          float glide = 0.f) {
    messageObject m;
    m.ID = YSE::SYNTH::LEGATO;
    m.legato.on = on;
    m.legato.offset = offset;
    m.legato.crossfade = crossfade;
    m.legato.glide = glide;
    return m;
  }

  // Add a sample of `frames` frames, value gen(frame), with a region that plays
  // it on every key, velocity ignored, and return the region.
  template <typename Fn>
  YSE::DSP::sfzRegion& addRegion(YSE::SYNTH::samplerInstrument& inst, long frames, Fn gen) {
    YSE::SYNTH::residentSample rs;
    YSE::DSP::fileBuffer b;
    b.resize(static_cast<UInt>(frames));
    for (long i = 0; i < frames; ++i)
      b.getPtr()[i] = gen(i);
    rs.frames = frames;
    rs.loaded = true;
    rs.channels.push_back(b);
    inst.samples.push_back(std::move(rs));
    YSE::DSP::sfzRegion r;
    r.sampleIndex = static_cast<int>(inst.samples.size()) - 1;
    r.ampVeltrack = 0.f;
    r.egRelease = 0.005f;
    inst.model.regions.push_back(r);
    inst.model.valid = true;
    return inst.model.regions.back();
  }

  YSE::DSP::buffer& renderBlock(implementationObject& impl, SOUND_STATUS& intent) {
    impl.getOutputSource().process(intent);
    return impl.getOutputSource().samples[0];
  }

  // Render `blocks` blocks in the steady PLAYING state.
  void render(implementationObject& impl, int blocks) {
    SOUND_STATUS intent = YSE::SS_PLAYING;
    for (int i = 0; i < blocks; ++i)
      renderBlock(impl, intent);
  }

  float magAtHz(YSE::DSP::fft& f, unsigned N, float hz) {
    const float binHz = static_cast<float>(YSE::SAMPLERATE) / static_cast<float>(N);
    unsigned bin = static_cast<unsigned>(std::lround(hz / binHz));
    if (bin > N / 2) bin = N / 2;
    float re = f.getReal().getPtr()[bin];
    float im = f.getImaginary().getPtr()[bin];
    return re * re + im * im;
  }

  void captureSpectrum(implementationObject& impl, YSE::DSP::buffer& re, unsigned N) {
    re = 0.f;
    const unsigned block = YSE::STANDARD_BUFFERSIZE;
    unsigned filled = 0;
    SOUND_STATUS intent = YSE::SS_PLAYING;
    while (filled + block <= N) {
      YSE::DSP::buffer& out = renderBlock(impl, intent);
      re.copyFrom(out, 0, filled, block);
      filled += block;
    }
  }

  // A minimal voice that renders a DC level equal to whatever expressive input
  // is under test — lets a test read back per-voice atomic delivery as RMS.
  enum class ProbeInput { Aftertouch, ModWheel, SustainPedal };

  class probeVoice : public dspVoice {
  public:
    explicit probeVoice(ProbeInput in = ProbeInput::Aftertouch) : dspVoice(1), input(in) {}
    dspVoice* clone() override {
      return new probeVoice(*this);
    }
    void process(SOUND_STATUS& intent) override {
      if (intent == YSE::SS_WANTSTOPLAY || intent == YSE::SS_WANTSTORESTART)
        intent = YSE::SS_PLAYING;
      else if (intent == YSE::SS_WANTSTOSTOP)
        intent = YSE::SS_STOPPED;

      float value = 0.f;
      if (intent == YSE::SS_PLAYING || intent == YSE::SS_PLAYING_FULL_VOLUME) {
        value = input == ProbeInput::Aftertouch
                    ? getAftertouch()
                    : getController(input == ProbeInput::ModWheel ? 1 : 64);
      }
      for (UInt i = 0; i < samples.size(); i++)
        samples[i] = value;
    }

  protected:
    probeVoice(const probeVoice& o) : dspVoice(o), input(o.input) {}

  private:
    ProbeInput input;
  };

  // Renders a DC level of its note number, from its first block until it is
  // released, so a test can count the blocks a note is heard. With its key up it
  // renders the negative level.
  class levelVoice : public dspVoice {
  public:
    levelVoice() : dspVoice(1) {}
    dspVoice* clone() override {
      return new levelVoice(*this);
    }
    void process(SOUND_STATUS& intent) override {
      if (intent == YSE::SS_WANTSTOPLAY)
        intent = YSE::SS_PLAYING;
      else if (intent != YSE::SS_PLAYING)
        intent = YSE::SS_STOPPED;
      float value = 0.f;
      if (intent == YSE::SS_PLAYING) {
        value = 69.f + 12.f * std::log2(getFrequency() / 440.f);
        if (!isKeyDown()) value = -value;
      }
      samples[0] = value;
    }

  protected:
    levelVoice(const levelVoice& o) : dspVoice(o) {}
  };

  // Keeps a note at x = the pressure it started with.
  class onsetPressureHandler : public YSE::SYNTH::positionHandler {
  public:
    YSE::SYNTH::positionHandler* clone() override {
      return new onsetPressureHandler(*this);
    }
    YSE::Pos noteOn(const YSE::SYNTH::voiceContext& ctx) override {
      onset = ctx.aftertouch;
      return YSE::Pos(onset, 0.f, 0.f);
    }
    YSE::Pos update(const YSE::SYNTH::voiceContext&, Flt) override {
      return YSE::Pos(onset, 0.f, 0.f);
    }

  private:
    float onset = 0.f;
  };

} // namespace

TEST_SUITE("synth") {

  // ─── sustain pedal ────────────────────────────────────────────────────────

  TEST_CASE("synth keyboard: sustain defers note-off until the pedal lifts") {
    implementationObject impl(nullptr);
    sineVoice proto;
    proto.attack(0.001f).decay(0.001f).sustain(1.f).release(0.02f);
    impl.addVoiceGroup(&proto, 4, 0, 0, 127);
    impl.setup();

    impl.sendMessage(sustainMsg(1, true)); // pedal down
    impl.sendMessage(noteOnMsg(1, 60, 1.f));
    SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    renderBlock(impl, intent);
    render(impl, 6);
    CHECK(impl.getSustain(1));
    CHECK(TestHelpers::measureRms(impl.getOutputSource().samples[0]) > 0.05f);

    // Key up while the pedal is down: the note must keep sounding.
    impl.sendMessage(noteOffMsg(1, 60));
    render(impl, 100);
    CHECK(TestHelpers::measureRms(impl.getOutputSource().samples[0]) > 0.05f);

    // Pedal up: now it releases.
    impl.sendMessage(sustainMsg(1, false));
    render(impl, 400);
    CHECK_FALSE(impl.getSustain(1));
    CHECK(TestHelpers::decaysToSilence(impl.getOutputSource().samples[0], 1e-4f));
  }

  // ─── sostenuto pedal: captures only currently-held notes ──────────────────

  TEST_CASE("synth keyboard: sostenuto sustains only the notes held when it engaged") {
    implementationObject impl(nullptr);
    sineVoice proto;
    proto.attack(0.001f).decay(0.001f).sustain(1.f).release(0.02f);
    impl.addVoiceGroup(&proto, 4, 0, 0, 127);
    impl.setup();

    // Hold note 60, then press sostenuto (captures 60), then play note 67.
    impl.sendMessage(noteOnMsg(1, 60, 1.f));
    SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    renderBlock(impl, intent);
    render(impl, 6);
    impl.sendMessage(sostenutoMsg(1, true)); // captures the held 60
    impl.sendMessage(noteOnMsg(1, 67, 1.f)); // played AFTER — not captured
    render(impl, 8);
    CHECK(impl.getSostenuto(1));

    // Release both keys: 60 is captured (sustains), 67 is not (releases).
    impl.sendMessage(noteOffMsg(1, 60));
    impl.sendMessage(noteOffMsg(1, 67));
    render(impl, 120);

    const unsigned N = 4096;
    YSE::DSP::buffer re(N), im(N);
    im = 0.f;
    captureSpectrum(impl, re, N);
    YSE::DSP::fft f;
    f(re, im);
    const float m60 = magAtHz(f, N, YSE::DSP::MidiToFreq(60.f));
    const float m67 = magAtHz(f, N, YSE::DSP::MidiToFreq(67.f));
    CHECK(m60 > 25.f * m67); // 60 still sounding, 67 gone

    // Sostenuto up: the captured note now releases.
    impl.sendMessage(sostenutoMsg(1, false));
    render(impl, 400);
    CHECK_FALSE(impl.getSostenuto(1));
    CHECK(TestHelpers::decaysToSilence(impl.getOutputSource().samples[0], 1e-4f));
  }

  // ─── sustain + sostenuto interaction ──────────────────────────────────────

  TEST_CASE("synth keyboard: a note held by both pedals releases only when both lift") {
    implementationObject impl(nullptr);
    sineVoice proto;
    proto.attack(0.001f).decay(0.001f).sustain(1.f).release(0.02f);
    impl.addVoiceGroup(&proto, 2, 0, 0, 127);
    impl.setup();

    impl.sendMessage(noteOnMsg(1, 60, 1.f));
    SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    renderBlock(impl, intent);
    render(impl, 6);
    impl.sendMessage(sustainMsg(1, true));
    impl.sendMessage(sostenutoMsg(1, true)); // 60 now claimed by BOTH
    impl.sendMessage(noteOffMsg(1, 60));
    render(impl, 60);
    CHECK(TestHelpers::measureRms(impl.getOutputSource().samples[0]) > 0.05f);

    // Lift sustain only — sostenuto still claims 60, so it keeps sounding.
    impl.sendMessage(sustainMsg(1, false));
    render(impl, 60);
    CHECK(TestHelpers::measureRms(impl.getOutputSource().samples[0]) > 0.05f);

    // Lift sostenuto — now nothing holds it, it releases.
    impl.sendMessage(sostenutoMsg(1, false));
    render(impl, 400);
    CHECK(TestHelpers::decaysToSilence(impl.getOutputSource().samples[0], 1e-4f));
  }

  // ─── a note-off before the note has started (#1488) ───────────────────────

  TEST_CASE("synth keyboard: a note-off in the block of its note-on still sounds the note") {
    implementationObject impl(nullptr);
    levelVoice proto;
    impl.addVoiceGroup(&proto, 2, 0, 0, 127);
    impl.setup();
    // One block; its last sample as a note number (the panner scales it).
    float scale = 1.f;
    auto level = [&] {
      render(impl, 1);
      YSE::DSP::buffer& out = impl.getOutputSource().samples[0];
      return out.getPtr()[out.getLength() - 1] * scale;
    };
    impl.sendMessage(noteOnMsg(1, 60, 1.f));
    render(impl, 10); // past the panner's gain ramp
    scale = 60.f / level();
    impl.sendMessage(noteOffMsg(1, 60));
    REQUIRE(level() == 0.f);

    SUBCASE("it is heard for one block, then released") {
      impl.sendMessage(noteOnMsg(1, 60, 1.f));
      impl.sendMessage(noteOffMsg(1, 60));
      CHECK(level() != 0.f);
      for (int i = 0; i < 10; ++i)
        CHECK(level() == 0.f);
    }
    SUBCASE("allNotesOff does the same") {
      impl.sendMessage(noteOnMsg(1, 60, 1.f));
      messageObject off;
      off.ID = YSE::SYNTH::ALL_NOTES_OFF;
      off.allOff.channel = 0;
      impl.sendMessage(off);
      CHECK(level() != 0.f);
      CHECK(level() == 0.f);
    }
    SUBCASE("a pedal still holds it, and can let go in the same block") {
      impl.sendMessage(sustainMsg(1, true));
      impl.sendMessage(noteOnMsg(1, 60, 1.f));
      impl.sendMessage(noteOffMsg(1, 60));
      render(impl, 20);
      CHECK(level() == doctest::Approx(-60.f).epsilon(1e-3));
      impl.sendMessage(sustainMsg(1, false));
      CHECK(level() == 0.f);

      impl.sendMessage(sustainMsg(1, true));
      impl.sendMessage(noteOnMsg(1, 60, 1.f));
      impl.sendMessage(noteOffMsg(1, 60));
      impl.sendMessage(sustainMsg(1, false));
      CHECK(level() != 0.f);
      CHECK(level() == 0.f);
    }
    SUBCASE("a new note steals it before a note whose key is down") {
      impl.sendMessage(noteOnMsg(1, 40, 1.f));
      impl.sendMessage(noteOnMsg(1, 50, 1.f));
      impl.sendMessage(noteOffMsg(1, 50));
      impl.sendMessage(noteOnMsg(1, 72, 1.f));
      render(impl, 20);
      CHECK(level() == doctest::Approx(40.f + 72.f).epsilon(1e-3));
    }
  }

  TEST_CASE("synth keyboard: a note-off reaches a note that waits for a steal fade") {
    implementationObject impl(nullptr);
    levelVoice proto;
    impl.addVoiceGroup(&proto, 1, 0, 0, 127);
    impl.setup();
    float scale = 1.f;
    auto level = [&] {
      render(impl, 1);
      YSE::DSP::buffer& out = impl.getOutputSource().samples[0];
      return out.getPtr()[out.getLength() - 1] * scale;
    };
    impl.sendMessage(noteOnMsg(1, 60, 1.f));
    render(impl, 10);
    scale = 60.f / level();
    // The blocks of the old note's fade; the new one starts in the next.
    const int blockLen = static_cast<int>(YSE::STANDARD_BUFFERSIZE);
    const int fade = (static_cast<int>(YSE::SAMPLERATE * 0.005f) + blockLen - 1) / blockLen;

    SUBCASE("it starts, then releases") {
      impl.sendMessage(noteOnMsg(1, 72, 1.f));
      impl.sendMessage(noteOffMsg(1, 72));
      impl.sendMessage(noteOffMsg(1, 60)); // the old note's key is of no interest
      render(impl, fade);
      CHECK(level() != 0.f);
      for (int i = 0; i < 10; ++i)
        CHECK(level() == 0.f);
    }
    SUBCASE("the old note fades as it was") {
      impl.sendMessage(noteOnMsg(1, 72, 1.f));
      impl.sendMessage(noteOffMsg(1, 72));
      render(impl, 1);
      // Not negative: its voice does not hear the new note's key.
      CHECK(impl.getOutputSource().samples[0].getPtr()[0] * scale > 0.f);
    }
    SUBCASE("only its own note-off releases it") {
      impl.sendMessage(noteOnMsg(1, 72, 1.f));
      impl.sendMessage(noteOffMsg(1, 60));
      impl.sendMessage(noteOffMsg(2, 72));
      render(impl, fade + 20);
      CHECK(level() == doctest::Approx(72.f).epsilon(1e-3));
      impl.sendMessage(noteOffMsg(1, 72));
      CHECK(level() == 0.f);
    }
    SUBCASE("the same key again") {
      impl.sendMessage(noteOnMsg(1, 60, 1.f));
      impl.sendMessage(noteOffMsg(1, 60));
      render(impl, fade + 1);
      CHECK(level() == 0.f);
    }
    SUBCASE("allNotesOff on its channel") {
      impl.sendMessage(noteOnMsg(2, 72, 1.f));
      messageObject off;
      off.ID = YSE::SYNTH::ALL_NOTES_OFF;
      off.allOff.channel = 1; // the old note's
      impl.sendMessage(off);
      render(impl, fade + 20);
      CHECK(level() == doctest::Approx(72.f).epsilon(1e-3));
      impl.sendMessage(noteOnMsg(2, 74, 1.f));
      off.allOff.channel = 2;
      impl.sendMessage(off);
      render(impl, fade + 1);
      CHECK(level() == 0.f);
    }
    SUBCASE("sustain holds it, until the pedal lifts") {
      impl.sendMessage(sustainMsg(1, true));
      impl.sendMessage(noteOnMsg(1, 72, 1.f));
      impl.sendMessage(noteOffMsg(1, 72));
      SUBCASE("while it sounds") {
        render(impl, fade + 20);
        CHECK(level() == doctest::Approx(-72.f).epsilon(1e-3)); // the voice knows its key is up
        impl.sendMessage(sustainMsg(1, false));
        CHECK(level() == 0.f);
      }
      SUBCASE("while it still waits") {
        impl.sendMessage(sustainMsg(1, false));
        render(impl, fade);
        CHECK(level() != 0.f);
        CHECK(level() == 0.f);
      }
    }
    SUBCASE("sostenuto captures it while its key is down") {
      impl.sendMessage(noteOnMsg(1, 72, 1.f));
      impl.sendMessage(sostenutoMsg(1, true));
      impl.sendMessage(noteOffMsg(1, 72));
      render(impl, fade + 20);
      CHECK(level() == doctest::Approx(-72.f).epsilon(1e-3));
      impl.sendMessage(sostenutoMsg(1, false));
      CHECK(level() == 0.f);
    }
    SUBCASE("sostenuto does not capture it after its key came up") {
      impl.sendMessage(noteOnMsg(1, 72, 1.f));
      impl.sendMessage(noteOffMsg(1, 72));
      impl.sendMessage(sostenutoMsg(1, true));
      render(impl, fade + 1);
      CHECK(level() == 0.f);
    }
  }

  // ─── notes sent while the sound does not render (#1502) ───────────────────

  TEST_CASE("synth keyboard: a note that ends while the sound is silent is not heard") {
    implementationObject impl(nullptr);
    levelVoice proto;
    impl.addVoiceGroup(&proto, 4, 0, 0, 127);
    impl.setup();
    float scale = 1.f;
    auto level = [&] {
      YSE::DSP::buffer& out = impl.getOutputSource().samples[0];
      return out.getPtr()[out.getLength() - 1] * scale;
    };
    impl.sendMessage(noteOnMsg(1, 60, 1.f));
    render(impl, 20);
    scale = 60.f / level();
    impl.sendMessage(noteOffMsg(1, 60));
    render(impl, 1);
    REQUIRE(level() == 0.f);

    SOUND_STATUS intent = YSE::SS_PLAYING;
    auto silence = [&](SOUND_STATUS how) {
      intent = how;
      renderBlock(impl, intent);
    };
    auto play = [&] {
      intent = YSE::SS_WANTSTOPLAY;
      renderBlock(impl, intent);
    };
    // The level once the panner has settled.
    auto settled = [&] {
      render(impl, 20);
      return level();
    };
    messageObject allOff;
    allOff.ID = YSE::SYNTH::ALL_NOTES_OFF;
    allOff.allOff.channel = 1;

    auto cases = [&](SOUND_STATUS how) {
      SUBCASE("ten notes, more than there are voices") {
        silence(how);
        for (int note = 60; note < 70; ++note) {
          impl.sendMessage(noteOnMsg(1, note, 1.f));
          impl.sendMessage(noteOffMsg(1, note));
        }
        play();
        for (int i = 0; i < 20; ++i) {
          CHECK(level() == 0.f);
          render(impl, 1);
        }
      }
      SUBCASE("a note pair in the block of the pause") {
        impl.sendMessage(noteOnMsg(1, 60, 1.f));
        impl.sendMessage(noteOffMsg(1, 60));
        silence(how);
        play();
        CHECK(level() == 0.f);
      }
      SUBCASE("a note pair in one block is heard again afterwards") {
        silence(how);
        play();
        impl.sendMessage(noteOnMsg(1, 60, 1.f));
        impl.sendMessage(noteOffMsg(1, 60));
        render(impl, 1);
        CHECK(level() != 0.f);
        render(impl, 1);
        CHECK(level() == 0.f);
      }
      SUBCASE("a held key starts then") {
        silence(how);
        impl.sendMessage(noteOnMsg(1, 50, 1.f));
        impl.sendMessage(noteOnMsg(1, 60, 1.f));
        impl.sendMessage(noteOffMsg(1, 50));
        play();
        CHECK(settled() == doctest::Approx(60.f).epsilon(1e-3));
        impl.sendMessage(noteOffMsg(1, 60));
        render(impl, 1);
        CHECK(level() == 0.f);
      }
      SUBCASE("so does a note that sustain holds, until the pedal lifts") {
        silence(how);
        impl.sendMessage(sustainMsg(1, true));
        impl.sendMessage(noteOnMsg(1, 60, 1.f));
        impl.sendMessage(noteOffMsg(1, 60));
        play();
        CHECK(settled() == doctest::Approx(-60.f).epsilon(1e-3)); // its key is up
        impl.sendMessage(sustainMsg(1, false));
        render(impl, 1);
        CHECK(level() == 0.f);
      }
      SUBCASE("and one that sostenuto caught, whatever sustain does") {
        silence(how);
        impl.sendMessage(noteOnMsg(1, 60, 1.f));
        impl.sendMessage(sostenutoMsg(1, true));
        impl.sendMessage(noteOnMsg(1, 50, 1.f)); // too late for the pedal
        impl.sendMessage(noteOffMsg(1, 50));
        impl.sendMessage(noteOffMsg(1, 60));
        impl.sendMessage(sustainMsg(1, true));
        play();
        CHECK(settled() == doctest::Approx(-60.f).epsilon(1e-3));
        impl.sendMessage(sostenutoMsg(1, false));
        render(impl, 1);
        CHECK(level() == 0.f);
      }
      SUBCASE("a pedal that came up again holds nothing") {
        silence(how);
        impl.sendMessage(sustainMsg(1, true));
        impl.sendMessage(sostenutoMsg(1, true));
        impl.sendMessage(noteOnMsg(1, 60, 1.f));
        impl.sendMessage(noteOffMsg(1, 60));
        impl.sendMessage(sustainMsg(1, false));
        impl.sendMessage(sostenutoMsg(1, false));
        play();
        CHECK(level() == 0.f);
      }
      SUBCASE("all notes off ends those of its channel") {
        silence(how);
        impl.sendMessage(noteOnMsg(1, 60, 1.f));
        impl.sendMessage(noteOnMsg(2, 50, 1.f));
        impl.sendMessage(allOff);
        play();
        CHECK(settled() == doctest::Approx(50.f).epsilon(1e-3));
      }
      SUBCASE("a key struck twice sounds once") {
        silence(how);
        impl.sendMessage(sustainMsg(1, true));
        for (int i = 0; i < 3; ++i) {
          impl.sendMessage(noteOnMsg(1, 60, 1.f));
          impl.sendMessage(noteOffMsg(1, 60));
        }
        play();
        CHECK(settled() == doctest::Approx(-60.f).epsilon(1e-3));
      }
      SUBCASE("more held keys than voices: the last ones") {
        silence(how);
        for (int note = 60; note < 66; ++note)
          impl.sendMessage(noteOnMsg(1, note, 1.f));
        play();
        CHECK(settled() == doctest::Approx(62.f + 63.f + 64.f + 65.f).epsilon(1e-3));
      }
      SUBCASE("nothing is allocated") {
        TestHelpers::ProbeScope probe;
        silence(how);
        for (int note = 40; note < 90; ++note) {
          impl.sendMessage(noteOnMsg(1, note, 1.f));
          if (note % 7 != 0) impl.sendMessage(noteOffMsg(1, note));
        }
        play();
        render(impl, 20);
        CHECK(TestHelpers::g_alloc_count.load() == 0);
      }
    };
    SUBCASE("paused") {
      cases(YSE::SS_WANTSTOPAUSE);
    }
    SUBCASE("stopped") {
      cases(YSE::SS_WANTSTOSTOP);
    }
  }

  TEST_CASE(
      "synth keyboard: what sounded before a pause goes on after it, with the keys as they are "
      "then") {
    implementationObject impl(nullptr);
    levelVoice proto;
    impl.addVoiceGroup(&proto, 2, 0, 0, 127);
    impl.setup();
    float scale = 1.f;
    auto level = [&](int blocks) {
      render(impl, blocks);
      YSE::DSP::buffer& out = impl.getOutputSource().samples[0];
      return out.getPtr()[out.getLength() - 1] * scale;
    };
    impl.sendMessage(noteOnMsg(1, 60, 1.f));
    scale = 60.f / level(20);
    impl.sendMessage(noteOnMsg(1, 50, 1.f));
    REQUIRE(level(20) == doctest::Approx(110.f).epsilon(1e-3));
    SOUND_STATUS intent = YSE::SS_WANTSTOPAUSE;
    renderBlock(impl, intent);

    SUBCASE("notes that came and went stole none of its voices") {
      for (int note = 70; note < 75; ++note) {
        impl.sendMessage(noteOnMsg(1, note, 1.f));
        impl.sendMessage(noteOffMsg(1, note));
      }
      CHECK(level(20) == doctest::Approx(110.f).epsilon(1e-3));
    }
    SUBCASE("a key that came up is let go") {
      impl.sendMessage(noteOffMsg(1, 60));
      CHECK(level(1) == doctest::Approx(50.f).epsilon(1e-3));
    }
    SUBCASE("a key that is held now takes the voice of the oldest") {
      impl.sendMessage(noteOnMsg(1, 70, 1.f));
      CHECK(level(40) == doctest::Approx(120.f).epsilon(1e-3));
    }
  }

  TEST_CASE("synth keyboard: a stop or a pause has one last block of what was heard (#1550)") {
    implementationObject impl(nullptr);
    levelVoice proto;
    impl.addVoiceGroup(&proto, 2, 0, 0, 127);
    impl.setup();
    auto last = [&] {
      YSE::DSP::buffer& out = impl.getOutputSource().samples[0];
      return out.getPtr()[out.getLength() - 1];
    };
    impl.sendMessage(noteOnMsg(1, 60, 1.f));
    render(impl, 20);
    const float level = last();
    REQUIRE(level != 0.f);
    bool stops = false;
    SUBCASE("paused") {}
    SUBCASE("stopped") {
      stops = true;
    }
    const SOUND_STATUS settled = stops ? YSE::SS_STOPPED : YSE::SS_PAUSED;
    // Sent for that block, so not heard in it.
    impl.sendMessage(noteOnMsg(1, 50, 1.f));
    impl.sendMessage(noteOffMsg(1, 50));
    SOUND_STATUS intent = stops ? YSE::SS_WANTSTOSTOP : YSE::SS_WANTSTOPAUSE;
    renderBlock(impl, intent);
    CHECK(intent == settled);
    CHECK(last() == doctest::Approx(level).epsilon(1e-3));
    renderBlock(impl, intent);
    CHECK(intent == settled);
    CHECK(last() == 0.f);
    // Silent already: nothing to fade out.
    intent = YSE::SS_WANTSTOSTOP;
    renderBlock(impl, intent);
    CHECK(intent == YSE::SS_STOPPED);
    CHECK(last() == 0.f);
    render(impl, 20);
    CHECK(last() == 0.f);
  }

  TEST_CASE("synth keyboard: controllers sent while the sound is silent are as last sent") {
    implementationObject impl(nullptr);
    probeVoice proto(ProbeInput::ModWheel);
    probeVoice touch(ProbeInput::Aftertouch);
    impl.addVoiceGroup(&proto, 2, 1, 0, 127);
    impl.addVoiceGroup(&touch, 2, 2, 0, 127);
    impl.setup();
    float scale = 1.f;
    auto level = [&](int blocks) {
      render(impl, blocks);
      YSE::DSP::buffer& out = impl.getOutputSource().samples[0];
      return out.getPtr()[out.getLength() - 1] * scale;
    };
    impl.sendMessage(ccMsg(1, 1, 1.f));
    impl.sendMessage(noteOnMsg(1, 60, 1.f));
    scale = 1.f / level(20);
    impl.sendMessage(noteOffMsg(1, 60));
    REQUIRE(level(1) == 0.f);

    SOUND_STATUS intent = YSE::SS_WANTSTOPAUSE;
    renderBlock(impl, intent);
    impl.sendMessage(wheelMsg(1, -0.5f));
    impl.sendMessage(softPedalMsg(3, true));
    impl.sendMessage(sustainMsg(3, true));
    for (float value : {0.75f, 0.25f, 0.5f}) {
      impl.sendMessage(ccMsg(1, 1, value));
      impl.sendMessage(aftertouchMsg(2, -1, value));
    }
    SUBCASE("the channel's") {
      impl.sendMessage(noteOnMsg(1, 60, 1.f));
      CHECK(level(20) == doctest::Approx(0.5f).epsilon(1e-3));
      CHECK(impl.getChannelPitchWheel(1) == -0.5f);
      CHECK(impl.getChannelAftertouch(2) == 0.5f);
      CHECK(impl.getSoftPedal(3));
      CHECK(impl.getSustain(3));
    }
    SUBCASE("a note's own pressure and position") {
      impl.sendMessage(noteOnMsg(2, 60, 1.f));
      impl.sendMessage(aftertouchMsg(2, 60, 0.25f));
      impl.sendMessage(positionMsg(2, 60, YSE::Pos(3.f, 0.f, 0.f)));
      render(impl, 1);
      CHECK(impl.getVoicePosition(2, 60).x == 3.f);
      impl.sendMessage(positionMsg(2, 60, YSE::Pos(0.f)));
      CHECK(level(20) == doctest::Approx(0.25f).epsilon(1e-3));
    }
    SUBCASE("channel pressure after it wins") {
      impl.sendMessage(noteOnMsg(2, 60, 1.f));
      impl.sendMessage(aftertouchMsg(2, 60, 0.25f));
      impl.sendMessage(aftertouchMsg(2, -1, 0.75f));
      CHECK(level(20) == doctest::Approx(0.75f).epsilon(1e-3));
    }
  }

  TEST_CASE("synth keyboard: key switches and legato mode count when the sound was silent") {
    // Switch 24: level 0.5. Switch 25: 0.25. Channel 1 plays keys 48 and up.
    auto inst = std::make_shared<YSE::SYNTH::samplerInstrument>();
    for (int k = 0; k < 2; ++k) {
      YSE::DSP::sfzRegion& r = addRegion(*inst, 2000000, [k](long) { return k ? 0.25f : 0.5f; });
      r.lokey = 48;
      r.hikey = 127;
      r.pitchKeytrack = 0.f;
      r.swLast = 24 + k;
    }
    inst->model.initialKeys.last[0] = 24;
    YSE::SYNTH::samplerVoice proto;
    proto.setInstrument(inst);
    implementationObject impl(nullptr);
    impl.addVoiceGroup(&proto, 4, 0, 0, 127);
    impl.setup();
    float scale = 1.f;
    auto level = [&](int blocks) {
      render(impl, blocks);
      YSE::DSP::buffer& out = impl.getOutputSource().samples[0];
      return out.getPtr()[out.getLength() - 1] * scale;
    };
    impl.sendMessage(noteOnMsg(1, 60, 1.f));
    scale = 0.5f / level(20);
    impl.sendMessage(noteOffMsg(1, 60));
    REQUIRE(level(20) == 0.f);
    SOUND_STATUS intent = YSE::SS_WANTSTOPAUSE;
    renderBlock(impl, intent);

    SUBCASE("a switch that was only tapped") {
      impl.sendMessage(noteOnMsg(1, 25, 1.f));
      impl.sendMessage(noteOffMsg(1, 25));
      impl.sendMessage(noteOnMsg(1, 60, 1.f));
      CHECK(level(20) == doctest::Approx(0.25f).epsilon(1e-3));
    }
    SUBCASE("the last of two switches") {
      impl.sendMessage(noteOnMsg(1, 24, 1.f));
      impl.sendMessage(noteOffMsg(1, 24));
      impl.sendMessage(noteOnMsg(1, 25, 1.f));
      impl.sendMessage(noteOffMsg(1, 25));
      impl.sendMessage(noteOnMsg(1, 24, 1.f));
      impl.sendMessage(noteOffMsg(1, 24));
      impl.sendMessage(noteOnMsg(1, 60, 1.f));
      CHECK(level(20) == doctest::Approx(0.5f).epsilon(1e-3));
    }
    SUBCASE("legato mode: the last held note alone, with its attack") {
      impl.sendMessage(legatoMsg(true, 0.1f, 0.05f));
      impl.sendMessage(noteOnMsg(1, 60, 1.f));
      impl.sendMessage(noteOnMsg(1, 62, 1.f));
      impl.sendMessage(noteOnMsg(1, 64, 1.f));
      // No crossfade: nothing was heard that it could take over from.
      CHECK(level(3) == doctest::Approx(0.5f).epsilon(1e-3));
      CHECK(level(40) == doctest::Approx(0.5f).epsilon(1e-3));
      impl.sendMessage(noteOffMsg(1, 64));
      CHECK(level(20) == 0.f);
    }
    SUBCASE("legato mode: the last held note takes over from one that sounded before") {
      impl.sendMessage(noteOnMsg(1, 50, 1.f));
      render(impl, 20);
      intent = YSE::SS_WANTSTOPAUSE;
      renderBlock(impl, intent);
      impl.sendMessage(legatoMsg(true, 0.1f, 0.05f));
      impl.sendMessage(noteOnMsg(1, 60, 1.f));
      impl.sendMessage(noteOnMsg(1, 62, 1.f));
      // Early in the crossfade: the old note, and little of the new one.
      const float early = level(3);
      CHECK(early > 0.5f);
      CHECK(early < 0.7f);
      CHECK(level(60) == doctest::Approx(0.5f).epsilon(1e-3));
      impl.sendMessage(noteOffMsg(1, 62));
      CHECK(level(20) == 0.f);
    }
  }

  // A stop frees the voices in the middle of their notes (#1528).
  TEST_CASE("synth keyboard: after a stop a voice starts its next note from rest (#1528)") {
    // The first blocks of a note on the only voice, after another note that was
    // cut by a stop, or that ended by itself.
    auto second = [](dspVoice& proto, bool cut) {
      implementationObject impl(nullptr);
      impl.addVoiceGroup(&proto, 1, 0, 0, 127);
      impl.setup();
      impl.sendMessage(noteOnMsg(1, 40, 1.f));
      render(impl, 50);
      if (!cut) {
        impl.sendMessage(noteOffMsg(1, 40));
        render(impl, 2000);
      }
      SOUND_STATUS intent = YSE::SS_WANTSTOSTOP;
      renderBlock(impl, intent);
      impl.sendMessage(noteOnMsg(1, 60, 1.f));
      intent = YSE::SS_WANTSTOPLAY;
      std::vector<Flt> heard;
      for (int i = 0; i < 20; ++i) {
        renderBlock(impl, intent);
        YSE::DSP::buffer& out = impl.getOutputSource().samples[0];
        heard.insert(heard.end(), out.getPtr(), out.getPtr() + out.getLength());
      }
      return heard;
    };
    auto check = [&](dspVoice& proto) {
      const std::vector<Flt> expected = second(proto, false);
      const std::vector<Flt> got = second(proto, true);
      REQUIRE(got.size() == expected.size());
      Flt loudest = 0.f, off = 0.f;
      for (size_t i = 0; i < got.size(); ++i) {
        loudest = std::max(loudest, std::abs(expected[i]));
        off = std::max(off, std::abs(got[i] - expected[i]));
      }
      CHECK(loudest > 0.01f);
      CHECK(off < 1e-4f);
    };
    SUBCASE("sine") {
      sineVoice proto;
      proto.attack(0.02f).decay(0.01f).sustain(0.8f).release(0.02f);
      check(proto);
    }
    SUBCASE("virtual analog") {
      YSE::SYNTH::vaVoice proto;
      proto.parameters().ampAttack.store(0.02f);
      proto.parameters().filterAttack.store(0.02f);
      check(proto);
    }
    SUBCASE("wavetable") {
      YSE::SYNTH::wavetableVoice proto;
      proto.parameters().ampAttack.store(0.02f);
      proto.parameters().envAttack.store(0.02f);
      check(proto);
    }
    SUBCASE("FM") {
      YSE::SYNTH::fmVoice proto;
      check(proto);
    }
    SUBCASE("sampler") {
      auto inst = std::make_shared<YSE::SYNTH::samplerInstrument>();
      YSE::DSP::sfzRegion& r = addRegion(*inst, 200000, [](long i) {
        return 0.5f * std::sin(static_cast<float>(i % 100) * 0.0628318f);
      });
      r.egAttack = 0.02f;
      YSE::SYNTH::samplerVoice proto;
      proto.setInstrument(inst);
      check(proto);
    }
  }

  // The inbox holds a bit over 1000 messages; these push it over its limit.
  TEST_CASE("synth keyboard: a full inbox leaves no note that never ends (#1502)") {
    implementationObject impl(nullptr);
    levelVoice proto;
    impl.addVoiceGroup(&proto, 4, 0, 0, 127);
    impl.setup();
    float scale = 1.f;
    auto level = [&](int blocks) {
      render(impl, blocks);
      YSE::DSP::buffer& out = impl.getOutputSource().samples[0];
      return out.getPtr()[out.getLength() - 1] * scale;
    };
    impl.sendMessage(noteOnMsg(1, 60, 1.f));
    scale = 60.f / level(20);
    auto flood = [&] {
      for (int i = 0; i < 3000; ++i)
        impl.sendMessage(ccMsg(1, 7, static_cast<float>(i % 2)));
    };
    messageObject allOff;
    allOff.ID = YSE::SYNTH::ALL_NOTES_OFF;
    allOff.allOff.channel = 1;

    auto cases = [&] {
      SUBCASE("a note-off, and the other notes stay") {
        impl.sendMessage(noteOnMsg(1, 50, 1.f));
        impl.sendMessage(noteOnMsg(0, 40, 1.f));
        flood();
        impl.sendMessage(noteOffMsg(1, 60));
        impl.sendMessage(noteOffMsg(0, 40));
        CHECK(level(20) == doctest::Approx(50.f).epsilon(1e-3));
        // The keyboard works as before.
        impl.sendMessage(noteOnMsg(1, 60, 1.f));
        CHECK(level(20) == doctest::Approx(110.f).epsilon(1e-3));
        impl.sendMessage(noteOffMsg(1, 60));
        impl.sendMessage(noteOffMsg(1, 50));
        CHECK(level(1) == 0.f);
      }
      SUBCASE("all notes off") {
        impl.sendMessage(noteOnMsg(2, 50, 1.f));
        flood();
        impl.sendMessage(allOff);
        CHECK(level(20) == doctest::Approx(50.f).epsilon(1e-3));
      }
      SUBCASE("a pedal that comes up") {
        SUBCASE("sustain") {
          impl.sendMessage(sustainMsg(1, true));
          impl.sendMessage(noteOffMsg(1, 60));
          flood();
          impl.sendMessage(sustainMsg(1, false));
        }
        SUBCASE("sustain, as a controller, and down again") {
          impl.sendMessage(ccMsg(1, 64, 1.f));
          impl.sendMessage(noteOffMsg(1, 60));
          flood();
          impl.sendMessage(ccMsg(1, 64, 0.f));
          impl.sendMessage(ccMsg(1, 64, 0.75f));
        }
        SUBCASE("sostenuto, and then the key") {
          impl.sendMessage(sostenutoMsg(1, true));
          flood();
          impl.sendMessage(sostenutoMsg(1, false));
          impl.sendMessage(noteOffMsg(1, 60));
        }
        CHECK(level(2) == 0.f);
      }
      SUBCASE("a pedal that stays down holds on") {
        flood();
        impl.sendMessage(sustainMsg(1, true));
        CHECK(level(2) == doctest::Approx(60.f).epsilon(1e-3));
        CHECK(impl.getSustain(1));
        impl.sendMessage(noteOffMsg(1, 60));
        CHECK(level(2) == doctest::Approx(-60.f).epsilon(1e-3));
      }
    };
    SUBCASE("while it plays") {
      cases();
    }
    SUBCASE("while it is paused") {
      SOUND_STATUS intent = YSE::SS_WANTSTOPAUSE;
      renderBlock(impl, intent);
      cases();
    }
  }

  TEST_CASE("synth keyboard: a sender that overruns the inbox leaves no note behind (#1502)") {
    implementationObject impl(nullptr);
    levelVoice proto;
    impl.addVoiceGroup(&proto, 8, 0, 0, 127);
    impl.setup();
    std::atomic<bool> done{false};
    std::thread sender([&] {
      for (int i = 0; i < 60000; ++i) {
        const int channel = 1 + i % 16;
        const int note = (i * 7) % 128;
        if (i % 5 == 0) impl.sendMessage(sustainMsg(channel, true));
        impl.sendMessage(noteOnMsg(channel, note, 1.f));
        impl.sendMessage(ccMsg(channel, 7, 0.5f));
        impl.sendMessage(noteOffMsg(channel, note));
        if (i % 5 == 0) impl.sendMessage(sustainMsg(channel, false));
      }
      done.store(true);
    });
    // Play and pause by turns, until everything was sent.
    for (int i = 0; !done.load(); ++i) {
      SOUND_STATUS intent = i % 20 < 10 ? YSE::SS_PLAYING : YSE::SS_PAUSED;
      renderBlock(impl, intent);
    }
    sender.join();
    render(impl, 40);
    CHECK(TestHelpers::measureRms(impl.getOutputSource().samples[0]) == 0.f);
    for (int channel = 1; channel <= 16; ++channel)
      CHECK_FALSE(impl.getSustain(channel));
    impl.sendMessage(noteOnMsg(1, 60, 1.f));
    render(impl, 2);
    CHECK(TestHelpers::measureRms(impl.getOutputSource().samples[0]) > 0.f);
  }

  // ─── the sampler's release regions follow the keyboard state (#1469) ──────

  TEST_CASE("synth keyboard: release samples follow the key and the pedals; a steal fades them") {
    // A note (0.5) with a key-up sample (0.125) and a damper sample (0.25).
    auto inst = std::make_shared<YSE::SYNTH::samplerInstrument>();
    struct part {
      float level;
      long frames;
      int trigger;
    };
    for (const part& p : {part{0.5f, 2000000, YSE::DSP::SFZ_TRIGGER_ATTACK},
                          part{0.125f, 5000, YSE::DSP::SFZ_TRIGGER_RELEASE_KEY},
                          part{0.25f, 5000, YSE::DSP::SFZ_TRIGGER_RELEASE}}) {
      YSE::SYNTH::residentSample rs;
      YSE::DSP::fileBuffer b;
      b.resize(static_cast<UInt>(p.frames));
      static_cast<YSE::DSP::buffer&>(b) = p.level;
      rs.frames = p.frames;
      rs.loaded = true;
      rs.channels.push_back(b);
      inst->samples.push_back(std::move(rs));
      YSE::DSP::sfzRegion r;
      r.sampleIndex = static_cast<int>(inst->samples.size()) - 1;
      r.ampVeltrack = 0.f;
      r.pitchKeytrack = 0.f;
      r.trigger = p.trigger;
      inst->model.regions.push_back(r);
    }
    inst->model.valid = true;
    YSE::SYNTH::samplerVoice proto;
    proto.setInstrument(inst);
    implementationObject impl(nullptr);
    impl.addVoiceGroup(&proto, 1, 0, 0, 127);
    impl.setup();

    auto level = [&] {
      YSE::DSP::buffer& out = impl.getOutputSource().samples[0];
      return out.getPtr()[out.getLength() - 1];
    };
    impl.sendMessage(noteOnMsg(1, 60, 1.f));
    SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    renderBlock(impl, intent);
    render(impl, 20);
    const float note = level(); // 0.5 through the panner
    REQUIRE(note > 0.f);

    SUBCASE("sustain: the key-up sample at once, the damper when the pedal lifts") {
      impl.sendMessage(sustainMsg(1, true));
      impl.sendMessage(noteOffMsg(1, 60));
      render(impl, 2);
      CHECK(level() == doctest::Approx(1.25f * note).epsilon(1e-3));
      render(impl, 60);
      CHECK(level() == doctest::Approx(note).epsilon(1e-3));
      impl.sendMessage(sustainMsg(1, false));
      render(impl, 10); // past the note's own 5 ms release
      CHECK(level() == doctest::Approx(0.5f * note).epsilon(1e-3));
      render(impl, 60);
      CHECK(level() == 0.f);
    }
    SUBCASE("no pedal: both at the note-off") {
      impl.sendMessage(noteOffMsg(1, 60));
      render(impl, 10);
      CHECK(level() == doctest::Approx(0.75f * note).epsilon(1e-3));
    }
    SUBCASE("a new note steals the ringing release sample without a click") {
      impl.sendMessage(noteOffMsg(1, 60));
      render(impl, 10);
      float previous = level();
      float step = 0.f;
      impl.sendMessage(noteOnMsg(1, 72, 1.f));
      const int fade = static_cast<int>(YSE::SAMPLERATE / 200 / YSE::STANDARD_BUFFERSIZE) + 1;
      for (int i = 0; i < fade; ++i) {
        render(impl, 1);
        YSE::DSP::buffer& out = impl.getOutputSource().samples[0];
        for (UInt k = 0; k < out.getLength(); ++k) {
          step = std::max(step, std::fabs(out.getPtr()[k] - previous));
          previous = out.getPtr()[k];
        }
      }
      CHECK(previous == 0.f); // faded out, not cut
      CHECK(step < 0.02f * note);
      render(impl, 10);
      CHECK(level() == doctest::Approx(note).epsilon(1e-3)); // the new note alone
    }
  }

  // ─── the sampler's round robin and choke groups (#1489) ───────────────────

  TEST_CASE("synth keyboard: synths on one instrument have their own round robin and choke "
            "groups") {
    // Key 60 alternates 0.5 and 0.25, which key 72 (0.125) chokes.
    auto inst = std::make_shared<YSE::SYNTH::samplerInstrument>();
    for (float value : {0.5f, 0.25f, 0.125f}) {
      YSE::SYNTH::residentSample rs;
      YSE::DSP::fileBuffer b;
      b.resize(2000000);
      static_cast<YSE::DSP::buffer&>(b) = value;
      rs.frames = 2000000;
      rs.loaded = true;
      rs.channels.push_back(b);
      const int index = static_cast<int>(inst->samples.size());
      inst->samples.push_back(std::move(rs));
      YSE::DSP::sfzRegion r;
      r.sampleIndex = index;
      r.lokey = r.hikey = index < 2 ? 60 : 72;
      r.ampVeltrack = 0.f;
      r.pitchKeytrack = 0.f;
      if (index < 2) {
        r.seqLength = 2;
        r.seqPosition = index + 1;
        r.offBy = 1;
      } else {
        r.chokeGroup = 1;
      }
      inst->model.regions.push_back(r);
    }
    inst->model.valid = true;
    YSE::SYNTH::samplerVoice proto;
    proto.setInstrument(inst);

    auto start = [](implementationObject& impl) {
      SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
      renderBlock(impl, intent);
    };
    // The level once a choke or release, and the panner's glide, are over.
    auto level = [](implementationObject& impl) {
      render(impl, 20);
      YSE::DSP::buffer& out = impl.getOutputSource().samples[0];
      return out.getPtr()[out.getLength() - 1];
    };

    SUBCASE("two synths") {
      implementationObject one(nullptr), two(nullptr);
      for (implementationObject* impl : {&one, &two}) {
        impl->addVoiceGroup(&proto, 2, 0, 0, 127);
        impl->setup();
        start(*impl);
        impl->sendMessage(noteOnMsg(1, 60, 1.f));
      }
      const float full = level(one); // 0.5 through the panner
      REQUIRE(full > 0.f);
      CHECK(level(two) == doctest::Approx(full).epsilon(1e-3)); // seq_position=1 as well

      two.sendMessage(noteOnMsg(1, 72, 1.f));
      CHECK(level(two) == doctest::Approx(0.25f * full).epsilon(1e-3)); // choked
      CHECK(level(one) == doctest::Approx(full).epsilon(1e-3)); // not in the other synth
    }
    SUBCASE("groups that split the instrument on one channel share them") {
      implementationObject split(nullptr);
      split.addVoiceGroup(&proto, 2, 1, 0, 71);
      split.addVoiceGroup(&proto, 2, 1, 72, 127);
      split.setup();
      start(split);
      split.sendMessage(noteOnMsg(1, 60, 1.f));
      const float full = level(split);
      REQUIRE(full > 0.f);
      split.sendMessage(noteOnMsg(1, 72, 1.f));
      CHECK(level(split) == doctest::Approx(0.25f * full).epsilon(1e-3));
    }
  }

  TEST_CASE("synth keyboard: a choke group keeps the note that arrived last, also when the "
            "earlier one starts later (#1504)") {
    // Key 48 (0.5) only occupies a voice; 60 (0.25) and 72 (0.125) choke each
    // other.
    auto inst = std::make_shared<YSE::SYNTH::samplerInstrument>();
    for (float value : {0.5f, 0.25f, 0.125f}) {
      YSE::SYNTH::residentSample rs;
      YSE::DSP::fileBuffer b;
      b.resize(200000);
      static_cast<YSE::DSP::buffer&>(b) = value;
      rs.frames = 200000;
      rs.loaded = true;
      rs.channels.push_back(b);
      const int index = static_cast<int>(inst->samples.size());
      inst->samples.push_back(std::move(rs));
      YSE::DSP::sfzRegion r;
      r.sampleIndex = index;
      r.lokey = r.hikey = 48 + 12 * index;
      r.ampVeltrack = 0.f;
      r.pitchKeytrack = 0.f;
      r.egRelease = 0.005f;
      if (index > 0) r.chokeGroup = r.offBy = 1;
      inst->model.regions.push_back(r);
    }
    inst->model.valid = true;
    YSE::SYNTH::samplerVoice proto;
    proto.setInstrument(inst);

    // The level once every fade, and the panner's glide, are over.
    auto level = [](implementationObject& impl) {
      render(impl, 20);
      YSE::DSP::buffer& out = impl.getOutputSource().samples[0];
      return out.getPtr()[out.getLength() - 1];
    };
    implementationObject impl(nullptr);
    SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;

    SUBCASE("a note that waits for a steal fade") {
      impl.addVoiceGroup(&proto, 1, 0, 0, 71); // one voice for 48 and 60
      impl.addVoiceGroup(&proto, 1, 0, 72, 127);
      impl.setup();
      impl.sendMessage(noteOnMsg(1, 48, 1.f));
      renderBlock(impl, intent);
      const float full = level(impl); // 0.5 through the panner
      REQUIRE(full > 0.f);

      SUBCASE("arrived first: choked, though it starts last") {
        impl.sendMessage(noteOnMsg(1, 60, 1.f));
        render(impl, 1);
        impl.sendMessage(noteOnMsg(1, 72, 1.f));
        CHECK(level(impl) == doctest::Approx(0.25f * full).epsilon(1e-3));
      }
      SUBCASE("arrived last: it chokes the other") {
        impl.sendMessage(noteOnMsg(1, 72, 1.f));
        impl.sendMessage(noteOnMsg(1, 60, 1.f));
        CHECK(level(impl) == doctest::Approx(0.5f * full).epsilon(1e-3));
      }
    }
    SUBCASE("one note in two groups does not choke itself") {
      impl.addVoiceGroup(&proto, 2, 0, 0, 127);
      impl.addVoiceGroup(&proto, 2, 0, 60, 127);
      impl.setup();
      impl.sendMessage(noteOnMsg(1, 48, 1.f));
      renderBlock(impl, intent);
      const float full = level(impl);
      REQUIRE(full > 0.f);
      impl.sendMessage(noteOffMsg(1, 48));
      impl.sendMessage(noteOnMsg(1, 60, 1.f));
      CHECK(level(impl) == doctest::Approx(full).epsilon(1e-3)); // 0.25 twice
    }
  }

  // ─── the sampler's key switches (#1471) ───────────────────────────────────

  TEST_CASE("synth keyboard: key switches select the articulation, per synth") {
    // Keys 60 up: 0.5 selected by key 24 (the default), 0.25 by key 25, and
    // 0.125 on top while key 26 is down. The switch keys have no region.
    auto inst = std::make_shared<YSE::SYNTH::samplerInstrument>();
    for (float value : {0.5f, 0.25f, 0.125f}) {
      YSE::SYNTH::residentSample rs;
      YSE::DSP::fileBuffer b;
      b.resize(2000000);
      static_cast<YSE::DSP::buffer&>(b) = value;
      rs.frames = 2000000;
      rs.loaded = true;
      rs.channels.push_back(b);
      const int index = static_cast<int>(inst->samples.size());
      inst->samples.push_back(std::move(rs));
      YSE::DSP::sfzRegion r;
      r.sampleIndex = index;
      r.lokey = 60;
      r.ampVeltrack = 0.f;
      r.pitchKeytrack = 0.f;
      (index < 2 ? r.swLast : r.swDown) = 24 + index;
      inst->model.regions.push_back(r);
    }
    inst->model.initialKeys.last[0] = 24;
    inst->model.valid = true;
    YSE::SYNTH::samplerVoice proto;
    proto.setInstrument(inst);

    auto level = [](implementationObject& impl) {
      YSE::DSP::buffer& out = impl.getOutputSource().samples[0];
      return out.getPtr()[out.getLength() - 1];
    };
    auto start = [](implementationObject& impl) {
      SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
      renderBlock(impl, intent);
    };
    // Past a steal fade or the 5 ms release, and the panner's glide.
    const int settle = 20;

    implementationObject impl(nullptr);
    impl.addVoiceGroup(&proto, 1, 0, 0, 127);
    impl.setup();
    start(impl);
    impl.sendMessage(noteOnMsg(1, 60, 1.f));
    render(impl, settle);
    const float full = level(impl); // 0.5 through the panner
    REQUIRE(full > 0.f);

    SUBCASE("a switch takes no voice, changes no sounding note, and holds for the next ones") {
      impl.sendMessage(noteOnMsg(1, 25, 1.f));
      impl.sendMessage(noteOffMsg(1, 25));
      render(impl, settle);
      CHECK(level(impl) == doctest::Approx(full).epsilon(1e-3)); // the one voice plays on
      impl.sendMessage(noteOnMsg(1, 62, 1.f)); // steals it
      impl.sendMessage(noteOnMsg(1, 24, 1.f)); // too late for that note
      render(impl, settle);
      CHECK(level(impl) == doctest::Approx(0.5f * full).epsilon(1e-3));
      impl.sendMessage(noteOnMsg(1, 64, 1.f));
      render(impl, settle);
      CHECK(level(impl) == doctest::Approx(full).epsilon(1e-3));
    }
    SUBCASE("sw_down counts the key itself, not a pedal, and all notes off lifts it") {
      impl.sendMessage(sustainMsg(1, true));
      impl.sendMessage(noteOnMsg(1, 26, 1.f));
      impl.sendMessage(noteOnMsg(1, 62, 1.f));
      render(impl, settle);
      CHECK(level(impl) == doctest::Approx(1.25f * full).epsilon(1e-3));
      impl.sendMessage(noteOffMsg(1, 26));
      impl.sendMessage(noteOnMsg(1, 62, 1.f));
      render(impl, settle);
      CHECK(level(impl) == doctest::Approx(full).epsilon(1e-3));

      impl.sendMessage(noteOnMsg(1, 26, 1.f));
      messageObject off;
      off.ID = YSE::SYNTH::ALL_NOTES_OFF;
      off.allOff.channel = 1;
      impl.sendMessage(off);
      impl.sendMessage(noteOnMsg(1, 62, 1.f));
      render(impl, settle);
      CHECK(level(impl) == doctest::Approx(full).epsilon(1e-3));
    }
    SUBCASE("two synths on one instrument do not switch each other") {
      implementationObject other(nullptr);
      other.addVoiceGroup(&proto, 1, 0, 0, 127);
      other.setup();
      start(other);
      impl.sendMessage(noteOnMsg(1, 25, 1.f));
      impl.sendMessage(noteOnMsg(1, 62, 1.f));
      render(impl, settle);
      other.sendMessage(noteOnMsg(1, 62, 1.f));
      render(other, settle);
      CHECK(level(impl) == doctest::Approx(0.5f * full).epsilon(1e-3));
      CHECK(level(other) == doctest::Approx(full).epsilon(1e-3));
    }
    SUBCASE("groups that split one instrument on a channel share its switches") {
      implementationObject split(nullptr);
      split.addVoiceGroup(&proto, 1, 1, 0, 71);
      split.addVoiceGroup(&proto, 1, 1, 72, 127);
      split.addVoiceGroup(&proto, 1, 2, 0, 127); // another part
      split.setup();
      start(split);
      split.sendMessage(noteOnMsg(1, 25, 1.f));
      split.sendMessage(noteOnMsg(1, 80, 1.f));
      render(split, settle);
      CHECK(level(split) == doctest::Approx(0.5f * full).epsilon(1e-3));
      split.sendMessage(noteOffMsg(1, 80));
      split.sendMessage(noteOnMsg(2, 80, 1.f));
      render(split, settle);
      CHECK(level(split) == doctest::Approx(full).epsilon(1e-3));
    }
    SUBCASE("switching and stealing allocate nothing") {
      TestHelpers::ProbeScope probe;
      for (int i = 0; i < 4; ++i) {
        impl.sendMessage(noteOnMsg(1, 24 + i % 3, 1.f));
        impl.sendMessage(noteOnMsg(1, 60 + i, 1.f));
        impl.sendMessage(noteOffMsg(1, 24 + i % 3));
        render(impl, settle);
      }
      CHECK(TestHelpers::g_alloc_count.load() == 0);
    }
  }

  // ─── the sampler's first and legato regions (#1474) ───────────────────────

  TEST_CASE("synth keyboard: first and legato regions follow the held notes of the channel") {
    // 0.5 for a first note, 0.25 for a legato one. A choke group leaves the last
    // note alone, so the level tells which it was. Key 24 only switches.
    auto inst = std::make_shared<YSE::SYNTH::samplerInstrument>();
    for (float value : {0.5f, 0.25f}) {
      YSE::DSP::sfzRegion& r = addRegion(*inst, 2000000, [value](long) { return value; });
      r.heldNotes = value == 0.5f ? YSE::DSP::SFZ_HELD_NONE : YSE::DSP::SFZ_HELD_SOME;
      r.pitchKeytrack = 0.f;
      r.lokey = 48;
      r.swLast = 24;
      r.chokeGroup = r.offBy = 1;
    }
    inst->model.initialKeys.last[0] = 24;
    YSE::SYNTH::samplerVoice proto;
    proto.setInstrument(inst);
    auto start = [](implementationObject& impl) {
      SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
      renderBlock(impl, intent);
    };
    // The level once a choke, and the panner's glide, are over.
    auto level = [](implementationObject& impl) {
      render(impl, 20);
      YSE::DSP::buffer& out = impl.getOutputSource().samples[0];
      return out.getPtr()[out.getLength() - 1];
    };

    implementationObject impl(nullptr);
    impl.addVoiceGroup(&proto, 4, 0, 0, 127);
    impl.setup();
    start(impl);
    impl.sendMessage(noteOnMsg(1, 60, 1.f));
    const float first = level(impl); // 0.5 through the panner
    REQUIRE(first > 0.f);
    // Whether a note on `note` is legato.
    auto legato = [&](int note, int channel = 1) {
      impl.sendMessage(noteOnMsg(channel, note, 1.f));
      const float heard = level(impl);
      const bool yes = heard < 0.75f * first;
      CHECK(heard == doctest::Approx(yes ? 0.5f * first : first).epsilon(1e-3));
      return yes;
    };

    SUBCASE("overlapping notes, until all keys are up") {
      CHECK(legato(62));
      impl.sendMessage(noteOffMsg(1, 60));
      CHECK(legato(64)); // 62 is still down
      impl.sendMessage(noteOffMsg(1, 62));
      impl.sendMessage(noteOffMsg(1, 64));
      CHECK_FALSE(legato(65));
    }
    SUBCASE("in one block the second note is legato") {
      impl.sendMessage(noteOffMsg(1, 60));
      impl.sendMessage(noteOnMsg(1, 62, 1.f));
      CHECK(legato(64));
    }
    SUBCASE("the sustain pedal holds a note, but a repeat of it is not legato") {
      impl.sendMessage(sustainMsg(1, true));
      impl.sendMessage(noteOffMsg(1, 60));
      CHECK_FALSE(legato(60));
      impl.sendMessage(noteOffMsg(1, 60));
      CHECK(legato(62));
      impl.sendMessage(noteOffMsg(1, 62));
      impl.sendMessage(sustainMsg(1, false));
      CHECK_FALSE(legato(64));
    }
    SUBCASE("the sostenuto pedal holds the notes it caught") {
      impl.sendMessage(sostenutoMsg(1, true));
      impl.sendMessage(noteOffMsg(1, 60));
      CHECK(legato(62));
      impl.sendMessage(noteOffMsg(1, 62)); // not caught
      impl.sendMessage(sostenutoMsg(1, false));
      CHECK_FALSE(legato(64));
    }
    SUBCASE("a held key switch is no note, nor is a note on another channel") {
      impl.sendMessage(noteOffMsg(1, 60));
      impl.sendMessage(noteOnMsg(1, 24, 1.f));
      CHECK_FALSE(legato(62));
      CHECK_FALSE(legato(64, 2));
      CHECK(legato(65));
    }
    SUBCASE("all notes off, on its channel") {
      messageObject off;
      off.ID = YSE::SYNTH::ALL_NOTES_OFF;
      off.allOff.channel = 2;
      impl.sendMessage(off);
      CHECK(legato(62));
      off.allOff.channel = 1;
      impl.sendMessage(off);
      CHECK_FALSE(legato(64));
    }
    SUBCASE("a held key counts when its voice was stolen, and across a split") {
      implementationObject split(nullptr);
      split.addVoiceGroup(&proto, 1, 1, 0, 59);
      split.addVoiceGroup(&proto, 1, 1, 60, 127);
      split.setup();
      start(split);
      split.sendMessage(noteOnMsg(1, 60, 1.f));
      CHECK(level(split) == doctest::Approx(first).epsilon(1e-3));
      split.sendMessage(noteOnMsg(1, 50, 1.f)); // the other group
      CHECK(level(split) == doctest::Approx(0.5f * first).epsilon(1e-3));
      split.sendMessage(noteOnMsg(1, 52, 1.f)); // steals 50
      render(split, 20);
      split.sendMessage(noteOffMsg(1, 52));
      split.sendMessage(noteOffMsg(1, 60));
      split.sendMessage(noteOnMsg(1, 53, 1.f)); // key 50 is still down
      CHECK(level(split) == doctest::Approx(0.5f * first).epsilon(1e-3));
    }
  }

  // ─── the legato mode (#1474) ──────────────────────────────────────────────

  TEST_CASE("synth keyboard: a slurred line in legato mode has no gap and no jump in level") {
    // A tone that takes 80 ms to speak, as a wind instrument does. A3 at its own
    // pitch; a slur goes from there past the slow attack.
    const float sr = static_cast<float>(YSE::SAMPLERATE);
    auto inst = std::make_shared<YSE::SYNTH::samplerInstrument>();
    YSE::DSP::sfzRegion& r = addRegion(*inst, 3 * static_cast<long>(sr), [sr](long i) {
      const float t = static_cast<float>(i) / sr;
      return std::min(1.f, t / 0.08f) * std::sin(2.f * 3.14159265f * 220.f * t);
    });
    r.pitchKeycenter = 57;
    YSE::SYNTH::samplerVoice proto;
    proto.setInstrument(inst);

    // Five notes of 250 ms, each held 20 ms into the next. Returns the lowest and
    // highest RMS of 30 ms once the first note has spoken, and the largest step.
    struct shape {
      float low, high, step;
    };
    const int perNote = static_cast<int>(0.25f * sr) / static_cast<int>(YSE::STANDARD_BUFFERSIZE);
    const int overlap = static_cast<int>(0.02f * sr) / static_cast<int>(YSE::STANDARD_BUFFERSIZE);
    auto play = [&](const messageObject& mode, bool overlapped, int voices) {
      implementationObject impl(nullptr);
      impl.addVoiceGroup(&proto, voices, 0, 0, 127);
      impl.setup();
      SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
      renderBlock(impl, intent);
      impl.sendMessage(mode);
      std::vector<float> heard;
      auto run = [&](int blocks) {
        for (int i = 0; i < blocks; ++i) {
          YSE::DSP::buffer& out = renderBlock(impl, intent);
          heard.insert(heard.end(), out.getPtr(), out.getPtr() + out.getLength());
        }
      };
      const int line[] = {57, 60, 64, 62, 57};
      for (int k = 0; k < 5; ++k) {
        if (k > 0 && !overlapped) impl.sendMessage(noteOffMsg(1, line[k - 1]));
        impl.sendMessage(noteOnMsg(1, line[k], 1.f));
        run(overlap);
        if (k > 0 && overlapped) impl.sendMessage(noteOffMsg(1, line[k - 1]));
        run(perNote - overlap);
      }
      shape s{1e9f, 0.f, 0.f};
      const size_t window = static_cast<size_t>(0.03f * sr);
      for (size_t at = static_cast<size_t>(0.1f * sr); at + window <= heard.size();
           at += window / 8) {
        double sum = 0.0;
        for (size_t i = at; i < at + window; ++i) {
          sum += static_cast<double>(heard[i]) * static_cast<double>(heard[i]);
          s.step = std::max(s.step, std::fabs(heard[i] - heard[i - 1]));
        }
        const float rms = static_cast<float>(std::sqrt(sum / static_cast<double>(window)));
        s.low = std::min(s.low, rms);
        s.high = std::max(s.high, rms);
      }
      return s;
    };

    const shape off = play(legatoMsg(false), true, 4);
    REQUIRE(off.high > 0.f);
    CHECK(off.low < 0.7f * off.high); // each note starts from silence

    // A slur between two pitches holds the power, so the level is as even as the
    // window measures it. With a glide they start at one pitch, and beat a little.
    for (float glide : {0.f, 0.03f}) {
      CAPTURE(glide);
      const shape on = play(legatoMsg(true, 0.1f, 0.05f, glide), true, 4);
      CHECK(on.low > (glide > 0.f ? 0.7f : 0.8f) * off.high);
      CHECK(on.high < (glide > 0.f ? 1.45f : 1.25f) * on.low);
      // No click: no steeper than the highest of the tones, but for the sum of two.
      const float peak = on.high * std::sqrt(2.f);
      CHECK(on.step < 1.5f * peak * 2.f * 3.14159265f * 329.6f / sr);
    }

    // Detached notes keep their attack.
    CHECK(play(legatoMsg(true), false, 4).low < 0.7f * off.high);
    // Two voices are enough for a line.
    CHECK(play(legatoMsg(true), true, 2).low > 0.8f * off.high);
  }

  TEST_CASE("synth keyboard: legato mode leaves one note per channel, and never a stuck one") {
    // Each key plays its own level: key 60 1/16, 61 2/16, 62 4/16, 63 8/16.
    auto inst = std::make_shared<YSE::SYNTH::samplerInstrument>();
    for (int k = 0; k < 4; ++k) {
      const float value = static_cast<float>(1 << k) / 16.f;
      YSE::DSP::sfzRegion& r = addRegion(*inst, 2000000, [value](long) { return value; });
      r.lokey = r.hikey = 60 + k;
      r.pitchKeytrack = 0.f;
    }
    YSE::SYNTH::samplerVoice proto;
    proto.setInstrument(inst);
    int voices = 4;
    SUBCASE("free voices") {}
    SUBCASE("one voice, which every note steals") {
      voices = 1;
    }
    CAPTURE(voices);
    implementationObject impl(nullptr);
    impl.addVoiceGroup(&proto, voices, 0, 0, 127);
    impl.setup();
    SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    renderBlock(impl, intent);
    // The level, in sixteenths, once every fade and the panner's glide are over.
    float unit = 0.f;
    auto level = [&] {
      render(impl, 60);
      YSE::DSP::buffer& out = impl.getOutputSource().samples[0];
      const float now = out.getPtr()[out.getLength() - 1];
      return unit > 0.f ? now / unit : now;
    };
    impl.sendMessage(noteOnMsg(1, 60, 1.f));
    unit = level();
    REQUIRE(unit > 0.f);
    impl.sendMessage(legatoMsg(true));

    impl.sendMessage(noteOnMsg(1, 61, 1.f));
    CHECK(level() == doctest::Approx(2.f).epsilon(1e-3));
    impl.sendMessage(noteOffMsg(1, 60)); // it was slurred away: nothing more to release
    CHECK(level() == doctest::Approx(2.f).epsilon(1e-3));

    // Three notes in one block: the last stays.
    impl.sendMessage(noteOnMsg(1, 60, 1.f));
    impl.sendMessage(noteOnMsg(1, 62, 1.f));
    impl.sendMessage(noteOnMsg(1, 63, 1.f));
    CHECK(level() == doctest::Approx(8.f).epsilon(1e-3));
    for (int k = 0; k < 4; ++k)
      impl.sendMessage(noteOffMsg(1, 60 + k));
    CHECK(level() == 0.f);

    // A note during the steal fade or crossfade of the one before.
    impl.sendMessage(noteOnMsg(1, 60, 1.f));
    render(impl, 10);
    impl.sendMessage(noteOnMsg(1, 61, 1.f));
    render(impl, 3);
    impl.sendMessage(noteOnMsg(1, 62, 1.f));
    render(impl, 3);
    impl.sendMessage(noteOnMsg(1, 63, 1.f));
    CHECK(level() == doctest::Approx(8.f).epsilon(1e-3));
    for (int k = 0; k < 4; ++k)
      impl.sendMessage(noteOffMsg(1, 60 + k));
    CHECK(level() == 0.f);

    if (voices > 1) {
      // The pedal holds a note, so the next one takes over from it.
      impl.sendMessage(sustainMsg(1, true));
      impl.sendMessage(noteOnMsg(1, 60, 1.f));
      impl.sendMessage(noteOffMsg(1, 60));
      render(impl, 10);
      impl.sendMessage(noteOnMsg(1, 61, 1.f));
      impl.sendMessage(noteOffMsg(1, 61));
      CHECK(level() == doctest::Approx(2.f).epsilon(1e-3));
      // Another channel is another line.
      impl.sendMessage(noteOnMsg(2, 62, 1.f));
      CHECK(level() == doctest::Approx(6.f).epsilon(1e-3));
      impl.sendMessage(noteOffMsg(2, 62));
      impl.sendMessage(sustainMsg(1, false));
      CHECK(level() == 0.f);
    }

    // Off again: chords.
    if (voices > 1) {
      impl.sendMessage(legatoMsg(false));
      impl.sendMessage(noteOnMsg(1, 60, 1.f));
      impl.sendMessage(noteOnMsg(1, 63, 1.f));
      CHECK(level() == doctest::Approx(9.f).epsilon(1e-3));
    }
  }

  TEST_CASE("synth keyboard: other voices ignore the legato mode") {
    implementationObject impl(nullptr);
    levelVoice proto;
    impl.addVoiceGroup(&proto, 4, 0, 0, 127);
    impl.setup();
    SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    renderBlock(impl, intent);
    impl.sendMessage(noteOnMsg(1, 60, 1.f));
    render(impl, 20);
    YSE::DSP::buffer& out = impl.getOutputSource().samples[0];
    const float one = out.getPtr()[out.getLength() - 1] / 60.f;
    impl.sendMessage(legatoMsg(true));
    impl.sendMessage(noteOnMsg(1, 40, 1.f));
    render(impl, 60);
    CHECK(out.getPtr()[out.getLength() - 1] == doctest::Approx(100.f * one).epsilon(1e-3));
  }

  TEST_CASE("synth keyboard: slurs allocate nothing") {
    auto inst = std::make_shared<YSE::SYNTH::samplerInstrument>();
    addRegion(*inst, 200000, [](long) { return 0.5f; }).trigger = YSE::DSP::SFZ_TRIGGER_RELEASE;
    addRegion(*inst, 200000, [](long) { return 0.5f; }).heldNotes = YSE::DSP::SFZ_HELD_NONE;
    addRegion(*inst, 200000, [](long) { return 0.5f; });
    YSE::SYNTH::samplerVoice proto;
    proto.setInstrument(inst);
    implementationObject impl(nullptr);
    impl.addVoiceGroup(&proto, 2, 0, 0, 127);
    impl.setup();
    SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    renderBlock(impl, intent);
    {
      TestHelpers::ProbeScope probe;
      impl.sendMessage(legatoMsg(true, 0.1f, 0.02f, 0.02f));
      for (int i = 0; i < 8; ++i) {
        impl.sendMessage(sustainMsg(1, i % 3 == 0));
        impl.sendMessage(noteOnMsg(1, 60 + i, 1.f));
        render(impl, i % 2 == 0 ? 1 : 12);
        impl.sendMessage(noteOffMsg(1, 60 + i - 1));
      }
      render(impl, 40);
      CHECK(TestHelpers::g_alloc_count.load() == 0);
    }
  }

  // ─── soft pedal scales the velocity of new notes only ─────────────────────

  TEST_CASE("synth keyboard: the soft pedal lowers the level of notes started under it") {
    implementationObject impl(nullptr);
    sineVoice proto;
    proto.attack(0.001f).decay(0.001f).sustain(1.f).release(0.02f);
    impl.addVoiceGroup(&proto, 2, 0, 0, 127);
    impl.setup();

    // Baseline: full-velocity note.
    impl.sendMessage(noteOnMsg(1, 60, 1.f));
    SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    renderBlock(impl, intent);
    render(impl, 8);
    const float loud = TestHelpers::measureRms(impl.getOutputSource().samples[0]);
    impl.sendMessage(noteOffMsg(1, 60));
    render(impl, 400);

    // Same note, same velocity, but with the soft pedal down.
    impl.sendMessage(softPedalMsg(1, true));
    impl.sendMessage(noteOnMsg(1, 60, 1.f));
    render(impl, 8);
    const float soft = TestHelpers::measureRms(impl.getOutputSource().samples[0]);

    CHECK(impl.getSoftPedal(1));
    CHECK(soft < loud); // quieter…
    CHECK(soft > 0.5f * loud); // …but not silenced (≈0.7×)
  }

  // ─── pitch wheel bends a sounding voice (FFT) ─────────────────────────────

  TEST_CASE("synth keyboard: the pitch wheel measurably bends a sounding sine voice") {
    implementationObject impl(nullptr);
    sineVoice proto;
    proto.attack(0.001f).decay(0.001f).sustain(1.f).release(0.05f);
    impl.addVoiceGroup(&proto, 1, 0, 0, 127);
    impl.setup();

    impl.sendMessage(noteOnMsg(1, 69, 1.f)); // A4, 440 Hz
    SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    renderBlock(impl, intent);
    render(impl, 8);

    const unsigned N = 4096;
    const float a4 = YSE::DSP::MidiToFreq(69.f);
    const float bent = YSE::DSP::MidiToFreq(71.f); // +1.0 wheel → +2 semitones

    // Unbent: energy sits at A4, not at the +2-semitone target.
    {
      YSE::DSP::buffer re(N), im(N);
      im = 0.f;
      captureSpectrum(impl, re, N);
      YSE::DSP::fft f;
      f(re, im);
      CHECK(magAtHz(f, N, a4) > 25.f * magAtHz(f, N, bent));
    }

    // Bend the wheel fully up and let the new pitch settle.
    impl.sendMessage(wheelMsg(1, 1.f));
    render(impl, 8);
    CHECK(impl.getChannelPitchWheel(1) == doctest::Approx(1.f));

    // Bent: the peak has moved up to the +2-semitone frequency.
    {
      YSE::DSP::buffer re(N), im(N);
      im = 0.f;
      captureSpectrum(impl, re, N);
      YSE::DSP::fft f;
      f(re, im);
      CHECK(magAtHz(f, N, bent) > 25.f * magAtHz(f, N, a4));
    }
  }

  // ─── pitch wheel primes newly-started notes ───────────────────────────────

  TEST_CASE("synth keyboard: a note started while the wheel is bent begins in tune with it") {
    implementationObject impl(nullptr);
    sineVoice proto;
    proto.attack(0.001f).decay(0.001f).sustain(1.f).release(0.05f);
    impl.addVoiceGroup(&proto, 1, 0, 0, 127);
    impl.setup();

    impl.sendMessage(wheelMsg(1, 1.f)); // wheel up BEFORE any note
    impl.sendMessage(noteOnMsg(1, 69, 1.f));
    SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    renderBlock(impl, intent);
    render(impl, 8);

    const unsigned N = 4096;
    YSE::DSP::buffer re(N), im(N);
    im = 0.f;
    captureSpectrum(impl, re, N);
    YSE::DSP::fft f;
    f(re, im);
    const float a4 = YSE::DSP::MidiToFreq(69.f);
    const float bent = YSE::DSP::MidiToFreq(71.f);
    CHECK(magAtHz(f, N, bent) > 25.f * magAtHz(f, N, a4));
  }

  // ─── onNoteEvent rewrites the note before it sounds ───────────────────────

  namespace {
    // Captureless: transpose every note up an octave before it is allocated.
    void transposeUpOctave(bool /*noteOn*/, float* note, float* /*velocity*/) {
      *note += 12.f;
    }
  } // namespace

  TEST_CASE("synth keyboard: onNoteEvent transposes a note before it sounds") {
    implementationObject impl(nullptr);
    sineVoice proto;
    proto.attack(0.001f).decay(0.001f).sustain(1.f).release(0.05f);
    impl.addVoiceGroup(&proto, 1, 0, 0, 127);
    impl.setup();

    impl.setNoteCallback(&transposeUpOctave);
    impl.sendMessage(noteOnMsg(1, 60, 1.f)); // C4 → rewritten to C5
    SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    renderBlock(impl, intent);
    render(impl, 8);

    const unsigned N = 4096;
    YSE::DSP::buffer re(N), im(N);
    im = 0.f;
    captureSpectrum(impl, re, N);
    YSE::DSP::fft f;
    f(re, im);
    const float c4 = YSE::DSP::MidiToFreq(60.f);
    const float c5 = YSE::DSP::MidiToFreq(72.f);
    CHECK(magAtHz(f, N, c5) > 25.f * magAtHz(f, N, c4)); // sounds an octave up

    // The rewrite is symmetric: a note-off rewritten the same way releases it.
    impl.sendMessage(noteOffMsg(1, 60)); // → 72, matches the sounding voice
    render(impl, 400);
    CHECK(TestHelpers::decaysToSilence(impl.getOutputSource().samples[0], 1e-4f));
  }

  TEST_CASE("synth keyboard: clearing onNoteEvent restores pass-through") {
    implementationObject impl(nullptr);
    sineVoice proto;
    proto.attack(0.001f).decay(0.001f).sustain(1.f).release(0.05f);
    impl.addVoiceGroup(&proto, 1, 0, 0, 127);
    impl.setup();

    impl.setNoteCallback(&transposeUpOctave);
    impl.setNoteCallback(nullptr); // cleared → note passes through unmodified
    impl.sendMessage(noteOnMsg(1, 60, 1.f));
    SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    renderBlock(impl, intent);
    render(impl, 8);

    const unsigned N = 4096;
    YSE::DSP::buffer re(N), im(N);
    im = 0.f;
    captureSpectrum(impl, re, N);
    YSE::DSP::fft f;
    f(re, im);
    const float c4 = YSE::DSP::MidiToFreq(60.f);
    const float c5 = YSE::DSP::MidiToFreq(72.f);
    CHECK(magAtHz(f, N, c4) > 25.f * magAtHz(f, N, c5)); // sounds at C4
  }

  // ─── aftertouch reaches the sounding voice ────────────────────────────────

  TEST_CASE("synth keyboard: aftertouch is delivered per-note and channel-wide") {
    implementationObject impl(nullptr);
    probeVoice proto(ProbeInput::Aftertouch);
    impl.addVoiceGroup(&proto, 2, 0, 0, 127);
    impl.setup();

    impl.sendMessage(noteOnMsg(1, 60, 1.f));
    SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    renderBlock(impl, intent);
    render(impl, 2);
    CHECK(TestHelpers::measureRms(impl.getOutputSource().samples[0]) < 1e-3f); // no pressure yet

    // Per-note pressure reaches the voice sounding note 60. The aggregate is now
    // a per-voice-panned device-width bed (Route 2, issue #169), so measure the
    // note's amplitude across the whole bed — combinedRms is pan-invariant.
    impl.sendMessage(aftertouchMsg(1, 60, 0.8f));
    render(impl, 2);
    CHECK(impl.getChannelAftertouch(1) == 0.f); // that note's, not the channel's
    CHECK(TestHelpers::combinedRms(impl.getOutputSource().samples) ==
          doctest::Approx(0.8f).epsilon(0.02));

    // A wrong-note message does not touch it.
    impl.sendMessage(aftertouchMsg(1, 61, 0.2f));
    render(impl, 2);
    CHECK(TestHelpers::combinedRms(impl.getOutputSource().samples) ==
          doctest::Approx(0.8f).epsilon(0.02));

    // Channel-wide (note -1) reaches it.
    impl.sendMessage(aftertouchMsg(1, -1, 0.4f));
    render(impl, 2);
    CHECK(impl.getChannelAftertouch(1) == doctest::Approx(0.4f));
    CHECK(TestHelpers::combinedRms(impl.getOutputSource().samples) ==
          doctest::Approx(0.4f).epsilon(0.02));
  }

  // ─── a new note does not inherit the pressure of the last one (#1492) ─────

  TEST_CASE("synth keyboard: a new note starts at its channel's pressure, not its voice's last") {
    implementationObject impl(nullptr);
    probeVoice proto(ProbeInput::Aftertouch);
    onsetPressureHandler handler;
    impl.addVoiceGroup(&proto, 1, 0, 0, 127);
    impl.setPositionHandler(&handler);
    impl.setup();
    // The pressure at the end of the block just rendered: the panner fades a new
    // note in over its first 50 samples.
    auto level = [&] {
      float sum = 0.f;
      for (YSE::DSP::buffer& out : impl.getOutputSource().samples) {
        const float x = out.getPtr()[out.getLength() - 1];
        sum += x * x;
      }
      return std::sqrt(sum);
    };
    // The blocks of a stolen note's fade; the new one starts in the next.
    const int blockLen = static_cast<int>(YSE::STANDARD_BUFFERSIZE);
    const int fade = (static_cast<int>(YSE::SAMPLERATE * 0.005f) + blockLen - 1) / blockLen;

    impl.sendMessage(noteOnMsg(1, 60, 1.f));
    render(impl, 1);
    impl.sendMessage(aftertouchMsg(1, 60, 0.8f));
    render(impl, 1);
    REQUIRE(level() == doctest::Approx(0.8f).epsilon(1e-3));

    SUBCASE("on a free voice, after per-note pressure") {
      impl.sendMessage(noteOffMsg(1, 60));
      render(impl, 2);
      impl.sendMessage(noteOnMsg(1, 62, 1.f));
      render(impl, 1);
      CHECK(level() == 0.f);
      CHECK(impl.getVoicePosition(1, 62).x == 0.f);
    }
    SUBCASE("on a stolen voice, after per-note pressure") {
      impl.sendMessage(noteOnMsg(1, 62, 1.f));
      render(impl, fade + 1);
      CHECK(level() == 0.f);
      CHECK(impl.getVoicePosition(1, 62).x == 0.f);
    }
    SUBCASE("on a free voice, with channel pressure") {
      impl.sendMessage(noteOffMsg(1, 60));
      render(impl, 2);
      impl.sendMessage(aftertouchMsg(1, -1, 0.4f)); // while nothing sounds
      impl.sendMessage(aftertouchMsg(2, -1, 0.6f)); // another channel
      impl.sendMessage(noteOnMsg(1, 62, 1.f));
      render(impl, 1);
      CHECK(level() == doctest::Approx(0.4f).epsilon(1e-3));
      CHECK(impl.getVoicePosition(1, 62).x == doctest::Approx(0.4f));
    }
    SUBCASE("on a stolen voice, with channel pressure that came in during the fade") {
      impl.sendMessage(noteOnMsg(2, 62, 1.f));
      impl.sendMessage(aftertouchMsg(2, -1, 0.4f));
      render(impl, fade + 1);
      CHECK(level() == doctest::Approx(0.4f).epsilon(1e-3));
      CHECK(impl.getVoicePosition(2, 62).x == doctest::Approx(0.4f));
    }
  }

  // ─── a waiting note gets its position and pressure (#1500) ────────────────

  TEST_CASE("synth keyboard: position and pressure reach a note that waits for a steal fade") {
    implementationObject impl(nullptr);
    probeVoice proto(ProbeInput::Aftertouch);
    onsetPressureHandler handler;
    impl.addVoiceGroup(&proto, 1, 0, 0, 127);
    bool steered = false;
    SUBCASE("without a handler") {}
    SUBCASE("with a handler") {
      steered = true;
      impl.setPositionHandler(&handler);
    }
    CAPTURE(steered);
    impl.setup();
    auto pressure = [&] {
      float sum = 0.f;
      for (YSE::DSP::buffer& out : impl.getOutputSource().samples) {
        const float x = out.getPtr()[out.getLength() - 1];
        sum += x * x;
      }
      return std::sqrt(sum);
    };
    const int blockLen = static_cast<int>(YSE::STANDARD_BUFFERSIZE);
    const int fade = (static_cast<int>(YSE::SAMPLERATE * 0.005f) + blockLen - 1) / blockLen;
    REQUIRE(fade > 1);
    const YSE::Pos oldPos(-1.f, 0.f, 0.f);
    const YSE::Pos newPos(3.f, 1.f, -2.f);

    impl.sendMessage(noteOnMsg(1, 60, 1.f));
    render(impl, 1);
    if (!steered) {
      impl.sendMessage(positionMsg(1, 60, oldPos));
      render(impl, 1);
      REQUIRE(impl.getVoicePosition(1, 60) == oldPos);
    }

    // A handler places the note itself, from the pressure it starts with.
    SUBCASE("in the block of the note-on") {
      impl.sendMessage(noteOnMsg(1, 72, 1.f));
      impl.sendMessage(positionMsg(1, 72, newPos));
      impl.sendMessage(aftertouchMsg(1, 72, 0.5f));
      render(impl, fade);
      CHECK(impl.getVoicePosition(1, 72) == (steered ? YSE::Pos(0.5f, 0.f, 0.f) : newPos));
    }
    SUBCASE("later in the fade, the stolen note at its end already") {
      impl.sendMessage(noteOffMsg(1, 60));
      impl.sendMessage(noteOnMsg(1, 72, 1.f));
      render(impl, 1);
      impl.sendMessage(positionMsg(1, 72, newPos));
      impl.sendMessage(aftertouchMsg(1, 72, 0.5f));
      render(impl, fade - 1);
      CHECK(impl.getVoicePosition(1, 72) == (steered ? YSE::Pos(0.5f, 0.f, 0.f) : newPos));
    }
    SUBCASE("the same key again: the stolen note stays where it is") {
      impl.sendMessage(noteOnMsg(1, 60, 1.f));
      impl.sendMessage(positionMsg(1, 60, newPos));
      impl.sendMessage(aftertouchMsg(1, 60, 0.5f));
      render(impl, 1);
      if (!steered) CHECK(impl.getVoicePosition(1, 60) == oldPos);
      CHECK(pressure() == 0.f);
      render(impl, fade - 1);
      CHECK(impl.getVoicePosition(1, 60) == (steered ? YSE::Pos(0.5f, 0.f, 0.f) : newPos));
    }
    SUBCASE("what the stolen note gets is not for the waiting one") {
      impl.sendMessage(noteOnMsg(1, 72, 1.f));
      impl.sendMessage(positionMsg(1, 60, newPos));
      impl.sendMessage(aftertouchMsg(1, 60, 0.5f));
      impl.sendMessage(positionMsg(2, 72, newPos)); // another channel
      impl.sendMessage(aftertouchMsg(2, 72, 0.5f));
      render(impl, 1);
      if (!steered) CHECK(impl.getVoicePosition(1, 60) == newPos);
      render(impl, fade);
      CHECK(impl.getVoicePosition(1, 72) == YSE::Pos(0.f));
      CHECK(pressure() == 0.f);
    }
    SUBCASE("a later note does not start with them") {
      impl.sendMessage(noteOnMsg(1, 72, 1.f));
      impl.sendMessage(positionMsg(1, 72, newPos));
      impl.sendMessage(aftertouchMsg(1, 72, 0.5f));
      render(impl, fade + 1);
      impl.sendMessage(noteOnMsg(1, 74, 1.f));
      render(impl, fade + 1);
      CHECK(impl.getVoicePosition(1, 74) == YSE::Pos(0.f));
      CHECK(pressure() == 0.f);
    }
  }

  TEST_CASE("synth keyboard: a waiting note starts at the last pressure it was sent") {
    implementationObject impl(nullptr);
    probeVoice proto(ProbeInput::Aftertouch);
    impl.addVoiceGroup(&proto, 1, 0, 0, 127);
    impl.setup();
    impl.sendMessage(noteOnMsg(1, 60, 1.f));
    render(impl, 1);
    impl.sendMessage(aftertouchMsg(1, -1, 0.2f));
    impl.sendMessage(noteOnMsg(1, 72, 1.f));
    float expected = 0.2f;
    SUBCASE("the channel's") {}
    SUBCASE("its own") {
      impl.sendMessage(aftertouchMsg(1, 72, 0.5f));
      expected = 0.5f;
    }
    SUBCASE("its own, then the channel's") {
      impl.sendMessage(aftertouchMsg(1, 72, 0.5f));
      impl.sendMessage(aftertouchMsg(1, -1, 0.4f));
      expected = 0.4f;
    }
    SUBCASE("the channel's, then its own") {
      impl.sendMessage(aftertouchMsg(1, -1, 0.4f));
      impl.sendMessage(aftertouchMsg(1, 72, 0.5f));
      expected = 0.5f;
    }
    render(impl, 10); // past the fade and the panner's gain ramp
    CHECK(TestHelpers::combinedRms(impl.getOutputSource().samples) ==
          doctest::Approx(expected).epsilon(0.02));
  }

  // ─── a note that is stolen before it sounds leaves nothing (#1501) ────────

  TEST_CASE("synth keyboard: a note that steals one from its own block takes its place at once") {
    // Each voice renders the level of its note, negative with its key up.
    levelVoice proto;
    int voices = 1;
    std::vector<messageObject> both, alone; // with the stolen note, and without
    SUBCASE("the voice was free") {
      both = {noteOnMsg(1, 60, 1.f), noteOnMsg(1, 72, 1.f)};
      alone = {noteOnMsg(1, 72, 1.f)};
    }
    SUBCASE("let go before it is stolen, and after") {
      both = {noteOnMsg(1, 60, 1.f), noteOffMsg(1, 60), noteOnMsg(1, 72, 1.f), noteOffMsg(1, 60)};
      alone = {noteOnMsg(1, 72, 1.f)};
    }
    SUBCASE("a pedal held the stolen note") {
      both = {sustainMsg(1, true), noteOnMsg(1, 60, 1.f), noteOffMsg(1, 60), noteOnMsg(1, 72, 1.f),
              sustainMsg(1, false)};
      alone = {noteOnMsg(1, 72, 1.f)};
    }
    SUBCASE("a position for each") {
      both = {noteOnMsg(1, 60, 1.f), positionMsg(1, 60, YSE::Pos(-2.f, 0.f, 0.f)),
              noteOnMsg(1, 72, 1.f), positionMsg(1, 72, YSE::Pos(3.f, 0.f, 1.f))};
      alone = {noteOnMsg(1, 72, 1.f), positionMsg(1, 72, YSE::Pos(3.f, 0.f, 1.f))};
    }
    SUBCASE("a position for the stolen note only") {
      both = {noteOnMsg(1, 60, 1.f), positionMsg(1, 60, YSE::Pos(-2.f, 0.f, 0.f)),
              noteOnMsg(1, 72, 1.f)};
      alone = {noteOnMsg(1, 72, 1.f)};
    }
    SUBCASE("a run of notes: the last one stays") {
      both = {noteOnMsg(1, 60, 1.f), noteOnMsg(1, 62, 1.f), noteOnMsg(1, 64, 1.f),
              noteOnMsg(1, 72, 1.f)};
      alone = {noteOnMsg(1, 72, 1.f)};
    }
    SUBCASE("a chord with one note too many loses its first") {
      voices = 2;
      both = {noteOnMsg(1, 60, 1.f), noteOnMsg(1, 64, 1.f), noteOnMsg(1, 72, 1.f)};
      alone = {noteOnMsg(1, 72, 1.f), noteOnMsg(1, 64, 1.f)};
    }

    implementationObject stolen(nullptr), plain(nullptr);
    for (implementationObject* impl : {&stolen, &plain}) {
      impl->addVoiceGroup(&proto, voices, 0, 0, 127);
      impl->setup();
      render(*impl, 1);
    }
    for (const messageObject& m : both)
      stolen.sendMessage(m);
    for (const messageObject& m : alone)
      plain.sendMessage(m);
    for (int b = 0; b < 20; ++b) {
      CAPTURE(b);
      render(stolen, 1);
      render(plain, 1);
      YSE::DSP::buffer& is = stolen.getOutputSource().samples[0];
      YSE::DSP::buffer& wanted = plain.getOutputSource().samples[0];
      REQUIRE(wanted.getPtr()[wanted.getLength() - 1] != 0.f);
      float apart = 0.f;
      for (UInt i = 0; i < is.getLength(); ++i)
        apart = std::max(apart, std::fabs(is.getPtr()[i] - wanted.getPtr()[i]));
      CHECK(apart == 0.f);
    }
  }

  TEST_CASE(
      "synth keyboard: a sampler note stolen before its first block is not heard as the next one") {
    // Keys play 0.5, or 0.25 after key switch 25. The pedal's noise has two takes,
    // 0.125 and 0.0625, each longer than the test.
    auto inst = std::make_shared<YSE::SYNTH::samplerInstrument>();
    for (float value : {0.5f, 0.25f, 0.125f, 0.0625f}) {
      const int index = static_cast<int>(inst->samples.size());
      YSE::DSP::sfzRegion& r = addRegion(*inst, 2000000, [value](long) { return value; });
      r.pitchKeytrack = 0.f;
      if (index < 2) {
        r.lokey = 48;
        r.swLast = 24 + index;
      } else {
        r.lokey = r.hikey = -1;
        r.ccTriggers.push_back({64, 64, 127});
        r.seqLength = 2;
        r.seqPosition = index - 1;
      }
    }
    inst->model.initialKeys.last[0] = 24;
    YSE::SYNTH::samplerVoice proto;
    proto.setInstrument(inst);

    // The blocks of a steal fade; the new note starts in the next.
    const int blockLen = static_cast<int>(YSE::STANDARD_BUFFERSIZE);
    const int fade = (static_cast<int>(YSE::SAMPLERATE * 0.005f) + blockLen - 1) / blockLen;
    // The level at the end of each block.
    auto listen = [&](const std::vector<messageObject>& events, bool afterFade,
                      const std::vector<messageObject>& later = {}) {
      implementationObject impl(nullptr);
      impl.addVoiceGroup(&proto, 1, 0, 0, 127);
      impl.setup();
      render(impl, 1);
      if (afterFade) {
        // The note that is stolen waited for a fade itself. That is over now, and
        // its first block is the next one.
        impl.sendMessage(noteOnMsg(1, 50, 1.f));
        render(impl, 4);
        impl.sendMessage(noteOnMsg(1, 60, 1.f));
        render(impl, fade);
      }
      std::vector<float> heard;
      for (const std::vector<messageObject>& part : {events, later}) {
        for (const messageObject& m : part)
          impl.sendMessage(m);
        for (int b = 0; b < 20; ++b) {
          render(impl, 1);
          YSE::DSP::buffer& out = impl.getOutputSource().samples[0];
          heard.push_back(out.getPtr()[out.getLength() - 1]);
        }
      }
      return heard;
    };
    bool afterFade = false;
    SUBCASE("on a free voice") {}
    SUBCASE("after waiting for a steal fade") {
      afterFade = true;
    }
    CAPTURE(afterFade);

    const std::vector<float> plain = listen({noteOnMsg(1, 60, 1.f)}, false);
    REQUIRE(plain.back() > 0.f);

    SUBCASE("a pedal noise sounds once, and counts once") {
      const std::vector<float> heard = listen({noteOnMsg(1, 60, 1.f), ccMsg(1, 64, 1.f)}, afterFade,
                                              {ccMsg(1, 64, 0.f), ccMsg(1, 64, 1.f)});
      for (size_t b = 0; b < 20; ++b) {
        CAPTURE(b);
        CHECK(heard[b] == doctest::Approx(0.25f * plain[b]).epsilon(1e-3));
      }
      CHECK(heard.back() == doctest::Approx(0.125f * plain.back()).epsilon(1e-3)); // the next take
    }
    SUBCASE("a note played after a key switch") {
      const std::vector<float> heard =
          listen({noteOnMsg(1, 60, 1.f), noteOnMsg(1, 25, 1.f), noteOnMsg(1, 62, 1.f)}, afterFade);
      for (size_t b = 0; b < heard.size(); ++b) {
        CAPTURE(b);
        CHECK(heard[b] == doctest::Approx(0.5f * plain[b]).epsilon(1e-3));
      }
    }
    SUBCASE("nothing allocates") {
      implementationObject impl(nullptr);
      impl.addVoiceGroup(&proto, 1, 0, 0, 127);
      impl.setup();
      render(impl, 1);
      TestHelpers::ProbeScope probe;
      for (int i = 0; i < 4; ++i) {
        impl.sendMessage(noteOnMsg(1, 60 + i, 1.f));
        impl.sendMessage(noteOnMsg(1, 70 + i, 1.f));
        impl.sendMessage(ccMsg(1, 64, i % 2 == 0 ? 1.f : 0.f));
        render(impl, i % 2 == 0 ? 1 : 10);
      }
      CHECK(TestHelpers::g_alloc_count.load() == 0);
    }
  }

  TEST_CASE("synth keyboard: a handler places the note that replaces an unheard one") {
    implementationObject impl(nullptr);
    probeVoice proto;
    onsetPressureHandler handler;
    impl.addVoiceGroup(&proto, 1, 0, 0, 127);
    impl.setPositionHandler(&handler);
    impl.setup();
    impl.sendMessage(noteOnMsg(1, 60, 1.f));
    impl.sendMessage(aftertouchMsg(1, 60, 0.75f)); // that note's own
    impl.sendMessage(aftertouchMsg(2, -1, 0.5f));
    impl.sendMessage(noteOnMsg(2, 72, 1.f));
    render(impl, 1);
    CHECK(impl.getVoicePosition(1, 60) == YSE::Pos(0.f));
    CHECK(impl.getVoicePosition(2, 72) == YSE::Pos(0.5f, 0.f, 0.f));
  }

  // ─── while every voice fades, the last note replaces one that waits (#1527) ──

  TEST_CASE("synth keyboard: a note played while every voice fades replaces one that waits") {
    // Each voice renders the level of its note, negative with its key up. The
    // handler places a note by the pressure it starts with.
    levelVoice proto;
    onsetPressureHandler handler;
    bool steered = false;
    SUBCASE("without a handler") {}
    SUBCASE("with a handler") {
      steered = true;
    }
    CAPTURE(steered);
    int between = 0; // blocks
    SUBCASE("in one block") {}
    SUBCASE("later in the fade") {
      between = 1;
    }
    CAPTURE(between);

    // What is sent before and after those blocks, and what sounds the same without
    // the note that is replaced.
    int voices = 1;
    std::vector<messageObject> before = {noteOnMsg(1, 70, 1.f)};
    std::vector<messageObject> after = {noteOnMsg(1, 72, 1.f)};
    std::vector<messageObject> alone = {noteOnMsg(1, 72, 1.f)};
    std::vector<messageObject> aloneAfter;
    SUBCASE("the last note sounds") {}
    SUBCASE("a note-off is for its own note only") {
      after.push_back(noteOffMsg(1, 70));
    }
    SUBCASE("let go before it is replaced") {
      before.push_back(noteOffMsg(1, 70));
    }
    SUBCASE("the new note can be let go") {
      after.push_back(noteOffMsg(1, 72));
      aloneAfter.push_back(noteOffMsg(1, 72));
    }
    SUBCASE("a pedal held the replaced note") {
      before = {sustainMsg(1, true), noteOnMsg(1, 70, 1.f), sostenutoMsg(1, true),
                noteOffMsg(1, 70)};
      after = {noteOnMsg(1, 72, 1.f), sustainMsg(1, false), noteOffMsg(1, 72)};
      aloneAfter = {noteOffMsg(1, 72)};
    }
    SUBCASE("its position and pressure go with it") {
      before.push_back(positionMsg(1, 70, YSE::Pos(-2.f, 0.f, 0.f)));
      before.push_back(aftertouchMsg(1, 70, 1.f));
      after.push_back(positionMsg(1, 70, YSE::Pos(-3.f, 0.f, 0.f)));
      after.push_back(aftertouchMsg(1, 70, 0.75f));
    }
    SUBCASE("the new note gets its own") {
      before.push_back(positionMsg(1, 70, YSE::Pos(-2.f, 0.f, 0.f)));
      before.push_back(aftertouchMsg(1, 70, 1.f));
      for (std::vector<messageObject>* events : {&after, &alone}) {
        events->push_back(positionMsg(1, 72, YSE::Pos(3.f, 0.f, 1.f)));
        events->push_back(aftertouchMsg(1, 72, 0.5f));
      }
    }
    SUBCASE("the channel's pressure stays") {
      before.push_back(aftertouchMsg(1, -1, 0.5f));
      before.push_back(aftertouchMsg(1, 70, 1.f));
      alone = {aftertouchMsg(1, -1, 0.5f), noteOnMsg(1, 72, 1.f)};
    }
    SUBCASE("the same key again") {
      before = {noteOnMsg(1, 72, 1.f), positionMsg(1, 72, YSE::Pos(-2.f, 0.f, 0.f)),
                aftertouchMsg(1, 72, 1.f), noteOffMsg(1, 72)};
    }
    SUBCASE("on another channel") {
      after = {noteOnMsg(2, 72, 1.f), noteOffMsg(1, 72)};
      alone = {noteOnMsg(2, 72, 1.f)};
    }
    SUBCASE("a run of notes") {
      after = {noteOnMsg(1, 65, 1.f), noteOnMsg(1, 67, 1.f), noteOnMsg(1, 72, 1.f)};
    }
    SUBCASE("the oldest of two gives way") {
      voices = 2;
      before = {noteOnMsg(1, 70, 1.f), noteOnMsg(1, 71, 1.f)};
      alone = {noteOnMsg(1, 72, 1.f), noteOnMsg(1, 71, 1.f)};
    }
    SUBCASE("a released one gives way before an older one") {
      voices = 2;
      before = {noteOnMsg(1, 71, 1.f), noteOnMsg(1, 70, 1.f), noteOffMsg(1, 70)};
      alone = {noteOnMsg(1, 71, 1.f), noteOnMsg(1, 72, 1.f)};
    }

    implementationObject replaced(nullptr), plain(nullptr);
    for (implementationObject* impl : {&replaced, &plain}) {
      impl->addVoiceGroup(&proto, voices, 0, 0, 127);
      if (steered) impl->setPositionHandler(&handler);
      impl->setup();
      for (int v = 0; v < voices; ++v)
        impl->sendMessage(noteOnMsg(1, 50 + v, 1.f));
      render(*impl, 10);
    }
    auto play = [&](const std::vector<messageObject>& with,
                    const std::vector<messageObject>& without, int blocks) {
      for (const messageObject& m : with)
        replaced.sendMessage(m);
      for (const messageObject& m : without)
        plain.sendMessage(m);
      // The same samples: the old note fades on, and the new one does not wait
      // longer than for that.
      for (int b = 0; b < blocks; ++b) {
        CAPTURE(b);
        render(replaced, 1);
        render(plain, 1);
        float apart = 0.f;
        for (size_t c = 0; c < plain.getOutputSource().samples.size(); ++c) {
          YSE::DSP::buffer& is = replaced.getOutputSource().samples[c];
          YSE::DSP::buffer& wanted = plain.getOutputSource().samples[c];
          for (UInt i = 0; i < is.getLength(); ++i)
            apart = std::max(apart, std::fabs(is.getPtr()[i] - wanted.getPtr()[i]));
        }
        CHECK(apart == 0.f);
      }
    };
    play(before, alone, between);
    play(after, aloneAfter, 20);
    // It is still there: only its own note-off ends it.
    if (aloneAfter.empty()) {
      YSE::DSP::buffer& out = replaced.getOutputSource().samples[0];
      CHECK(out.getPtr()[out.getLength() - 1] > 0.f);
    }
  }

  TEST_CASE("synth keyboard: a sampler note replaced while it waits counts for nothing") {
    // Low keys play a pad (0.5) that key 70 (0.125) chokes. Key 72 alternates 0.25
    // and 0.0625; after key switch 101 it plays 0.03125.
    auto inst = std::make_shared<YSE::SYNTH::samplerInstrument>();
    for (float value : {0.5f, 0.125f, 0.25f, 0.0625f, 0.03125f}) {
      const int index = static_cast<int>(inst->samples.size());
      YSE::DSP::sfzRegion& r = addRegion(*inst, 2000000, [value](long) { return value; });
      r.pitchKeytrack = 0.f;
      if (index == 0) {
        r.lokey = 0;
        r.hikey = 59;
        r.offBy = 1;
      } else if (index == 1) {
        r.lokey = r.hikey = 70;
        r.chokeGroup = 1;
      } else {
        r.lokey = r.hikey = 72;
        r.swLast = index < 4 ? 100 : 101;
        if (index < 4) {
          r.seqLength = 2;
          r.seqPosition = index - 1;
        }
      }
    }
    inst->model.initialKeys.last[0] = 100;
    YSE::SYNTH::samplerVoice proto;
    proto.setInstrument(inst);
    implementationObject impl(nullptr);
    impl.addVoiceGroup(&proto, 1, 0, 0, 59);
    impl.addVoiceGroup(&proto, 1, 0, 60, 127);
    impl.setup();
    // The level once every fade, and the panner's glide, are over.
    float unit = 1.f;
    auto level = [&] {
      render(impl, 40);
      YSE::DSP::buffer& out = impl.getOutputSource().samples[0];
      return out.getPtr()[out.getLength() - 1] / unit;
    };
    SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    renderBlock(impl, intent);
    impl.sendMessage(noteOnMsg(1, 40, 1.f));
    unit = level() / 0.5f;
    REQUIRE(unit > 0.f);
    impl.sendMessage(noteOnMsg(1, 72, 1.f));
    REQUIRE(level() == doctest::Approx(0.75f).epsilon(1e-3)); // the first take

    SUBCASE("it chokes nothing") {
      impl.sendMessage(noteOnMsg(1, 70, 1.f));
      render(impl, 1);
      impl.sendMessage(noteOnMsg(1, 72, 1.f));
      CHECK(level() == doctest::Approx(0.5625f).epsilon(1e-3));
    }
    SUBCASE("it steps no round robin") {
      impl.sendMessage(noteOnMsg(1, 72, 1.f));
      render(impl, 1);
      impl.sendMessage(noteOnMsg(1, 72, 1.f));
      CHECK(level() == doctest::Approx(0.5625f).epsilon(1e-3));
    }
    SUBCASE("the new note plays the articulation of its own key switch") {
      impl.sendMessage(noteOnMsg(1, 72, 1.f));
      render(impl, 1);
      impl.sendMessage(noteOnMsg(1, 101, 1.f));
      impl.sendMessage(noteOnMsg(1, 72, 1.f));
      impl.sendMessage(noteOnMsg(1, 100, 1.f));
      CHECK(level() == doctest::Approx(0.53125f).epsilon(1e-3));
    }
    SUBCASE("nothing allocates") {
      TestHelpers::ProbeScope probe;
      for (int i = 0; i < 6; ++i) {
        impl.sendMessage(legatoMsg(i % 2 == 0));
        impl.sendMessage(noteOnMsg(1, 70, 1.f));
        render(impl, i % 3 == 0 ? 0 : 1);
        impl.sendMessage(noteOnMsg(1, 72, 1.f));
        render(impl, 10);
      }
      CHECK(TestHelpers::g_alloc_count.load() == 0);
    }
  }

  // ─── controllers: pedal CCs intercepted, others stored ────────────────────

  TEST_CASE("synth keyboard: CC 64 acts as sustain; other CCs are stored per channel") {
    implementationObject impl(nullptr);
    sineVoice proto;
    proto.attack(0.001f).decay(0.001f).sustain(1.f).release(0.02f);
    impl.addVoiceGroup(&proto, 2, 0, 0, 127);
    impl.setup();

    // A non-pedal CC is stored as the channel's last value.
    impl.sendMessage(ccMsg(1, 20, 0.6f));
    SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    renderBlock(impl, intent);
    CHECK(impl.getChannelController(1, 20) == doctest::Approx(0.6f));

    // CC 64 IS the sustain pedal — it holds notes, and voices can read it.
    impl.sendMessage(ccMsg(1, 64, 1.f));
    impl.sendMessage(noteOnMsg(1, 60, 1.f));
    renderBlock(impl, intent);
    render(impl, 6);
    CHECK(impl.getSustain(1));
    impl.sendMessage(noteOffMsg(1, 60));
    render(impl, 80);
    CHECK(TestHelpers::measureRms(impl.getOutputSource().samples[0]) > 0.05f); // sustained

    impl.sendMessage(ccMsg(1, 64, 0.f)); // pedal up
    render(impl, 400);
    CHECK_FALSE(impl.getSustain(1));
    CHECK(TestHelpers::decaysToSilence(impl.getOutputSource().samples[0], 1e-4f));
  }

  // ─── controllers reach the voices (#1472) ─────────────────────────────────

  TEST_CASE("synth keyboard: a user voice reads its channel's controllers, from the first block") {
    probeVoice proto(ProbeInput::ModWheel);
    CHECK(proto.getController(1) == 0.f); // no synth
    implementationObject impl(nullptr);
    impl.addVoiceGroup(&proto, 1, 0, 0, 127);
    impl.setup();
    // The level at the end of the block just rendered: the panner fades a new
    // note in over its first 50 samples.
    auto levelOf = [](implementationObject& synth) {
      float sum = 0.f;
      for (YSE::DSP::buffer& out : synth.getOutputSource().samples) {
        const float x = out.getPtr()[out.getLength() - 1];
        sum += x * x;
      }
      return std::sqrt(sum);
    };
    auto level = [&] { return levelOf(impl); };

    SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    renderBlock(impl, intent);
    impl.sendMessage(ccMsg(1, 1, 0.5f));
    impl.sendMessage(ccMsg(2, 1, 0.25f));
    impl.sendMessage(noteOnMsg(1, 60, 1.f));
    render(impl, 1);
    CHECK(level() == doctest::Approx(0.5f).epsilon(1e-3));
    impl.sendMessage(ccMsg(1, 1, 0.8f)); // while it sounds
    render(impl, 1);
    CHECK(level() == doctest::Approx(0.8f).epsilon(1e-3));
    impl.sendMessage(ccMsg(2, 1, 0.3f)); // another channel
    render(impl, 1);
    CHECK(level() == doctest::Approx(0.8f).epsilon(1e-3));

    impl.sendMessage(noteOnMsg(2, 62, 1.f)); // steals the voice for channel 2
    render(impl, 20);
    CHECK(level() == doctest::Approx(0.3f).epsilon(1e-3));

    // The pedals are controllers too, typed or raw.
    probeVoice pedalProto(ProbeInput::SustainPedal);
    implementationObject pedal(nullptr);
    pedal.addVoiceGroup(&pedalProto, 1, 0, 0, 127);
    pedal.setup();
    intent = YSE::SS_WANTSTOPLAY;
    renderBlock(pedal, intent);
    pedal.sendMessage(sustainMsg(1, true));
    pedal.sendMessage(noteOnMsg(1, 60, 1.f));
    render(pedal, 1);
    CHECK(levelOf(pedal) == doctest::Approx(1.f).epsilon(1e-3));
    CHECK(pedal.getSustain(1));
    pedal.sendMessage(ccMsg(1, 64, 0.25f)); // half way up: not held any more
    render(pedal, 1);
    CHECK(levelOf(pedal) == doctest::Approx(0.25f).epsilon(1e-3));
    CHECK_FALSE(pedal.getSustain(1));
  }

  TEST_CASE("synth keyboard: an instrument's start values, crossfade and pedal noise") {
    // Two layers on the mod wheel, which starts at the top; the pedal's noise.
    auto inst = std::make_shared<YSE::SYNTH::samplerInstrument>();
    inst->model = YSE::DSP::parseSFZ("<control> set_cc1=127\n"
                                     "<global> sample=*silence amp_veltrack=0\n"
                                     "<region> xfout_locc1=0 xfout_hicc1=127\n"
                                     "<region> xfin_locc1=0 xfin_hicc1=127\n"
                                     "<region> hikey=-1 on_locc64=64 on_hicc64=127\n",
                                     "");
    REQUIRE(inst->model.regions.size() == 3);
    const float values[] = {0.25f, 0.5f, 0.125f};
    for (int i = 0; i < 3; ++i) {
      YSE::SYNTH::residentSample rs;
      YSE::DSP::fileBuffer b;
      rs.frames = i < 2 ? 2000000 : 5000;
      b.resize(static_cast<UInt>(rs.frames));
      static_cast<YSE::DSP::buffer&>(b) = values[i];
      rs.loaded = true;
      rs.channels.push_back(b);
      inst->samples.push_back(std::move(rs));
      inst->model.regions[static_cast<size_t>(i)].sampleIndex = i;
    }
    YSE::SYNTH::samplerVoice proto;
    proto.setInstrument(inst);
    auto level = [](implementationObject& impl) {
      YSE::DSP::buffer& out = impl.getOutputSource().samples[0];
      return out.getPtr()[out.getLength() - 1];
    };
    auto start = [](implementationObject& impl) {
      SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
      renderBlock(impl, intent);
    };

    implementationObject impl(nullptr);
    impl.addVoiceGroup(&proto, 2, 3, 0, 127);
    impl.setup();
    CHECK(impl.getChannelController(3, 1) == 1.f);
    CHECK(impl.getChannelController(1, 1) == 0.f); // not its channel
    start(impl);
    impl.sendMessage(noteOnMsg(3, 60, 1.f));
    render(impl, 20);
    const float loud = level(impl); // 0.5 through the panner
    REQUIRE(loud > 0.f);

    SUBCASE("the wheel fades to the soft layer without a jump") {
      impl.sendMessage(ccMsg(3, 1, 0.f));
      float previous = loud, step = 0.f;
      for (int b = 0; b < 60; ++b) {
        render(impl, 1);
        YSE::DSP::buffer& out = impl.getOutputSource().samples[0];
        for (UInt k = 0; k < out.getLength(); ++k) {
          step = std::max(step, std::fabs(out.getPtr()[k] - previous));
          previous = out.getPtr()[k];
        }
      }
      CHECK(level(impl) == doctest::Approx(0.5f * loud).epsilon(1e-3));
      CHECK(step < 0.01f * loud);
    }
    SUBCASE("the pedal sounds on its way down, typed or raw, and ends by itself") {
      for (bool typed : {true, false}) {
        CAPTURE(typed);
        impl.sendMessage(typed ? sustainMsg(3, true) : ccMsg(3, 64, 0.6f));
        impl.sendMessage(ccMsg(3, 64, 0.9f)); // further down
        impl.sendMessage(sustainMsg(1, true)); // another channel
        render(impl, 5);
        CHECK(level(impl) == doctest::Approx(1.25f * loud).epsilon(1e-3));
        impl.sendMessage(sustainMsg(3, false));
        render(impl, 60);
        CHECK(level(impl) == doctest::Approx(loud).epsilon(1e-3));
      }
    }
    SUBCASE("the pedal sounds after stealing a voice, whose key then holds nothing") {
      impl.sendMessage(noteOnMsg(3, 61, 1.f)); // both voices taken
      impl.sendMessage(sustainMsg(3, true));
      render(impl, 10);
      CHECK(level(impl) == doctest::Approx(1.25f * loud).epsilon(1e-3)); // 60 was stolen
      render(impl, 60);
      CHECK(level(impl) == doctest::Approx(loud).epsilon(1e-3));
    }
    SUBCASE("a split instrument sounds its pedal once") {
      implementationObject split(nullptr);
      split.addVoiceGroup(&proto, 1, 3, 0, 59);
      split.addVoiceGroup(&proto, 1, 3, 60, 127);
      split.setup();
      start(split);
      split.sendMessage(sustainMsg(3, true));
      render(split, 5);
      CHECK(level(split) == doctest::Approx(0.25f * loud).epsilon(1e-3));
    }
    SUBCASE("nothing allocates") {
      TestHelpers::ProbeScope probe;
      for (int i = 0; i < 4; ++i) {
        impl.sendMessage(ccMsg(3, 1, i % 2 == 0 ? 0.f : 1.f));
        impl.sendMessage(sustainMsg(3, i % 2 == 0));
        impl.sendMessage(noteOnMsg(3, 60 + i, 1.f));
        render(impl, 10);
      }
      CHECK(TestHelpers::g_alloc_count.load() == 0);
    }
  }

  // ─── real-time discipline on the keyboard paths ───────────────────────────

  TEST_CASE("synth keyboard: control ops do not allocate on the audio thread") {
    implementationObject impl(nullptr);
    sineVoice proto;
    proto.attack(0.002f).decay(0.002f).sustain(0.8f).release(0.05f);
    impl.addVoiceGroup(&proto, 8, 0, 0, 127);
    impl.setup();

    // Warm up.
    impl.sendMessage(noteOnMsg(1, 60, 1.f));
    SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    renderBlock(impl, intent);
    render(impl, 8);
    // Construct the suite's pacing reference before the probe is armed: its
    // first use allocates on the calling thread (issue #753).
    TestHelpers::paceTicks();

    {
      TestHelpers::ProbeScope probe;
      impl.sendMessage(wheelMsg(1, 0.5f));
      impl.sendMessage(aftertouchMsg(1, 60, 0.7f));
      impl.sendMessage(aftertouchMsg(1, -1, 0.3f));
      impl.sendMessage(ccMsg(1, 21, 0.9f));
      impl.sendMessage(sustainMsg(1, true));
      impl.sendMessage(noteOnMsg(1, 64, 1.f));
      impl.sendMessage(noteOffMsg(1, 64));
      impl.sendMessage(sostenutoMsg(1, true));
      impl.sendMessage(noteOnMsg(1, 67, 1.f));
      impl.sendMessage(softPedalMsg(1, true));
      impl.sendMessage(noteOnMsg(1, 72, 1.f));
      impl.sendMessage(sustainMsg(1, false));
      impl.sendMessage(sostenutoMsg(1, false));
      impl.sendMessage(softPedalMsg(1, false));
      render(impl, 40);
      CHECK(TestHelpers::g_alloc_count.load() == 0);
    }
  }

  // ─── public interface smoke test (needs a live engine) ────────────────────

  namespace {
    // Pump the managers over a window of `n` * 5 deliveries of the suite's
    // reference timer rather than of `n` * 5 milliseconds (issue #753): the
    // drain stretches with machine load exactly as the managers' own workers
    // do, while a wedged worker still fails the caller's check.
    void drainSynth(int n = 16) {
      TestHelpers::pacedPump(
          n * 5, [] { return false; },
          [] {
            YSE::INTERNAL::Time().update();
            YSE::SOUND::Manager().update();
            YSE::SYNTH::Manager().update();
          },
          5);
    }
  } // namespace

  TEST_CASE("synth keyboard: the public interface routes pedals, wheel and onNoteEvent") {
    if (!TestHelpers::engineInit()) return;
    {
      sineVoice proto;
      proto.attack(0.005f).release(0.1f);
      YSE::synth syn;
      syn.create().addVoices(proto, 8);
      YSE::sound snd;
      snd.create(syn);
      drainSynth();
      CHECK(syn.getNumVoices() == 8);
      snd.play();

      // Exercise the whole control surface; the point is that none of these
      // crash or block and the chain returns *this.
      syn.onNoteEvent(&transposeUpOctave);
      syn.sustain(1, true).softPedal(1, true);
      syn.noteOn(1, 60, 0.9f);
      syn.pitchWheel(1, 0.5f);
      syn.aftertouch(1, 72, 0.6f); // note is transposed to 72 by the hook
      syn.controller(1, 20, 0.5f);
      drainSynth();
      syn.noteOff(1, 60);
      syn.sustain(1, false);
      syn.sostenuto(1, true).sostenuto(1, false);
      syn.legato(true).legato(false, NAN, -1.f, 100.f);
      syn.allNotesOff();
      syn.onNoteEvent(nullptr);
      snd.stop();
      drainSynth();
    }
    drainSynth();
    CHECK(true);
  }

} // TEST_SUITE("synth")
