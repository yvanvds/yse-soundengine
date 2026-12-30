// The engine prepares an insert chain before the audio thread has it, so that the
// first block of an effect allocates nothing (issue #1632). What a module does in
// prepare() is in Tests/dsp/test_module_prepare.cpp.
//
// A chain is measured where it runs, on the audio thread or on a render worker:
// `probeStart` is linked in front of it and `probeEnd` behind it. A chain runs on
// one thread, so what they count is what the modules between them allocate.

#include <doctest/doctest.h>

#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <sndfile.hh>

#include "channel/channelInterface.hpp"
#include "dsp/buffer.hpp"
#include "dsp/dspObject.hpp"
#include "dsp/modules/chorus.hpp"
#include "dsp/modules/delay/feedbackDelay.hpp"
#include "dsp/modules/delay/lowpassDelay.hpp"
#include "dsp/modules/filters/sweep.hpp"
#include "dsp/modules/granulator.hpp"
#include "dsp/modules/morphingReverb.hpp"
#include "dsp/modules/phaser.hpp"
#include "dsp/modules/plateReverb.hpp"
#include "dsp/modules/saturation.hpp"
#include "sound/soundInterface.hpp"
#include "support/alloc_probe.hpp"
#include "support/null_device.hpp"
#include "support/temp_root.hpp"
#include "support/timer_pacing.hpp"
#include "synth/sineVoice.hpp"
#include "synth/synthInterface.hpp"
#include "yse.hpp"

namespace {

  namespace MODULES = YSE::DSP::MODULES;

  struct probeStart : YSE::DSP::dspObject {
    void create() override {}
    void process(MULTICHANNELBUFFER&) override {
      TestHelpers::detail::probeArm();
    }
  };

  struct probeEnd : YSE::DSP::dspObject {
    void create() override {}
    void process(MULTICHANNELBUFFER& buffer) override {
      TestHelpers::detail::probeDisarm();
      allocations += TestHelpers::detail::probeCount();
      width = static_cast<int>(buffer.size());
      ++blocks;
    }
    std::atomic<int> allocations{0};
    std::atomic<int> width{0};
    std::atomic<int> blocks{0};
  };

  // The modules that allocated the most, between the two ends.
  struct Rack {
    probeStart start;
    MODULES::sweepFilter sweep;
    MODULES::lowPassDelay delay;
    MODULES::feedbackDelay feedback;
    MODULES::chorus chorus;
    MODULES::phaser phaser;
    MODULES::saturation saturation;
    MODULES::plateReverb plate;
    MODULES::morphingReverb reverb;
    probeEnd end;

    Rack() {
      YSE::DSP::dspObject* last = &start;
      for (YSE::DSP::dspObject* next : std::initializer_list<YSE::DSP::dspObject*>{
               &sweep, &delay, &feedback, &chorus, &phaser, &saturation, &plate, &reverb, &end}) {
        last->link(*next);
        last = next;
      }
    }
  };

  // Tells when and for how many channels it was prepared.
  struct Recorder : YSE::DSP::dspObject {
    void create() override {
      ++created;
    }
    void prepare(UInt channels) override {
      dspObject::prepare(channels);
      preparedFor.push_back(channels);
      preparedOn = std::this_thread::get_id();
    }
    void process(MULTICHANNELBUFFER& buffer) override {
      // The engine must have prepared it, for this many channels or more.
      if (created != 1 || preparedFor.empty() || preparedFor.back() < buffer.size()) ++unprepared;
      ++blocks;
    }
    int created = 0;
    std::vector<UInt> preparedFor;
    std::thread::id preparedOn;
    std::atomic<int> unprepared{0};
    std::atomic<int> blocks{0};
  };

  // Silent, and as wide as it is told.
  struct Source : YSE::DSP::dspSourceObject {
    explicit Source(int channels) : dspSourceObject(channels) {}
    void process(YSE::SOUND_STATUS& intent) override {
      if (intent == YSE::SS_WANTSTOPLAY || intent == YSE::SS_WANTSTORESTART)
        intent = YSE::SS_PLAYING;
      if (intent == YSE::SS_WANTSTOSTOP) intent = YSE::SS_STOPPED;
      if (intent == YSE::SS_WANTSTOPAUSE) intent = YSE::SS_PAUSED;
    }
    void frequency(Flt) override {}
  };

  // Leaves the stereo layout behind.
  struct LayoutGuard {
    ~LayoutGuard() {
      set(2);
    }
    static void set(int outputs) {
      YSE::System().setChannelConfiguration(outputs == 2 ? YSE::CT_STEREO : YSE::CT_AUTO, outputs);
      render(3);
    }
    static void render(int blocks) {
      for (int i = 0; i < blocks; ++i) {
        YSE::System().update();
        YSE::System().renderOffline(1);
      }
    }
  };

  // The test thread is the audio thread: no stream may render beside it.
  bool ready() {
    if (!TestHelpers::engineInit()) return false;
    if (YSE::System().getActiveSampleRate() == 0.0) return true;
    MESSAGE("skipped: an audio stream is live in this process");
    return false;
  }

  bool renderUntil(const std::function<bool()>& done) {
    return TestHelpers::pacedPump(3000, done, [] { LayoutGuard::render(1); }, 2);
  }

  void placeAndPlay(YSE::sound& s) {
    s.relative(true);
    s.doppler(false);
    s.size(10.f);
    s.pos(YSE::Pos(0.f, 0.f, 1.f));
    s.play();
  }

  // Keeps the engine rendering: it skips the block when there is no sound at all.
  struct Company {
    Source source{1};
    YSE::sound sound;
    explicit Company(YSE::channel& ch) {
      sound.create(source, &ch);
      placeAndPlay(sound);
    }
  };

} // namespace

TEST_SUITE("sound") {

  TEST_CASE("insert: the first block of a chain on a channel allocates nothing (#1632)") {
    if (!ready()) return;
    const LayoutGuard guard;
    YSE::channel ch;
    ch.create("prepare1632", YSE::ChannelMaster());
    const Company company(ch);
    auto rack = std::make_unique<Rack>();
    ch.setDSP(&rack->start);
    REQUIRE(renderUntil([&] { return rack->end.blocks > 10; }));
    CHECK(rack->end.width.load() == 2);
    CHECK(rack->end.allocations.load() == 0);

    // Another layout: the chain is prepared before the first block that has it.
    for (int outputs : {6, 2, 8, 1, 8}) {
      CAPTURE(outputs);
      LayoutGuard::set(outputs);
      REQUIRE(renderUntil([&] { return rack->end.width == outputs; }));
      LayoutGuard::render(5);
      CHECK(rack->end.allocations.load() == 0);
    }
    ch.setDSP(nullptr);
    LayoutGuard::render(2);
  }

  TEST_CASE("insert: the first block of a chain on a sound allocates nothing (#1632)") {
    if (!ready()) return;
    YSE::channel ch;
    ch.create("prepare1632s", YSE::ChannelMaster());

    const std::string path =
        (std::filesystem::path(TestHelpers::tempRoot()) / "prepare1632.wav").string();
    {
      SndfileHandle file(path, SFM_WRITE, SF_FORMAT_WAV | SF_FORMAT_FLOAT, 3, 48000);
      const std::vector<float> samples(3 * 48000, 0.1f);
      REQUIRE(file.writef(samples.data(), 48000) == 48000);
    }
    YSE::DSP::buffer mono(48000);
    mono = 0.1f;
    MULTICHANNELBUFFER stereo(2, YSE::DSP::buffer(48000));
    Source quad(4);

    struct Kind {
      std::string name;
      int width;
      std::function<void(YSE::sound&)> create;
    };
    const std::vector<Kind> kinds = {
        {"file", 3, [&](YSE::sound& s) { s.create(path.c_str(), &ch, true); }},
        {"streaming file", 3, [&](YSE::sound& s) { s.create(path.c_str(), &ch, true, 1.f, true); }},
        {"buffer", 1, [&](YSE::sound& s) { s.create(mono, &ch, true); }},
        {"buffers", 2, [&](YSE::sound& s) { s.create(stereo, &ch, true); }},
        {"dsp source", 4, [&](YSE::sound& s) { s.create(quad, &ch); }},
    };
    for (const Kind& kind : kinds) {
      CAPTURE(kind.name);
      // Before the sound is loaded, when nobody knows its channels, and while it
      // plays.
      for (bool playing : {false, true}) {
        CAPTURE(playing);
        auto rack = std::make_unique<Rack>();
        YSE::sound s;
        kind.create(s);
        REQUIRE(s.isValid());
        if (!playing) s.setDSP(&rack->start);
        placeAndPlay(s);
        if (playing) {
          REQUIRE(renderUntil([&] { return s.isReady() && s.isPlaying(); }));
          LayoutGuard::render(2);
          s.setDSP(&rack->start);
        }
        REQUIRE(renderUntil([&] { return rack->end.blocks > 10; }));
        CHECK(rack->end.width.load() == kind.width);
        CHECK(rack->end.allocations.load() == 0);
        s.setDSP(nullptr);
        LayoutGuard::render(2);
      }
    }
  }

  TEST_CASE("insert: a granulator on a stereo sound plays both sides (#1640)") {
    if (!ready()) return;
    // The right side is half as loud as the left one, before and after.
    struct Sides : Source {
      Sides() : Source(2) {}
      void process(YSE::SOUND_STATUS& intent) override {
        Source::process(intent);
        samples[0] = 0.5f;
        samples[1] = 0.25f;
      }
    };
    struct Listener : YSE::DSP::dspObject {
      void create() override {}
      void process(MULTICHANNELBUFFER& buffer) override {
        if (buffer.size() != 2) return;
        const Flt* const left = buffer[0].getPtr();
        const Flt* const right = buffer[1].getPtr();
        for (UInt i = 0; i < buffer[0].getLength(); ++i) {
          if (right[i] != 0.5f * left[i]) ++different;
          if (left[i] == 0.f) ++silent; // the input never is
          if (left[i] != 0.f) ++heard;
        }
      }
      std::atomic<int> different{0};
      std::atomic<int> silent{0};
      std::atomic<int> heard{0};
    };
    probeStart start;
    MODULES::granulator granulator(4800, 8);
    granulator.grainFrequency(20).grainLength(1000);
    probeEnd end;
    Listener listener;
    start.link(granulator);
    granulator.link(end);
    end.link(listener);

    Sides source;
    YSE::sound s;
    s.create(source);
    s.setDSP(&start);
    placeAndPlay(s);
    REQUIRE(renderUntil([&] { return end.blocks > 200; }));
    CHECK(end.width.load() == 2);
    CHECK(end.allocations.load() == 0);
    CHECK(listener.different.load() == 0);
    CHECK(listener.heard.load() > 1000);
    CHECK(listener.silent.load() > 1000);
    s.setDSP(nullptr);
    LayoutGuard::render(2);
  }

  TEST_CASE("insert: the LFO of an insert on a stereo sound runs at its own rate (#1642)") {
    if (!ready()) return;
    struct Ones : YSE::DSP::dspObject {
      void create() override {}
      void process(MULTICHANNELBUFFER& buffer) override {
        for (YSE::DSP::buffer& b : buffer)
          b = 1.f;
      }
    };
    // Hears 1 minus the LFO. Keeps the end of the block a quarter second in.
    struct Listener : YSE::DSP::dspObject {
      void create() override {}
      void process(MULTICHANNELBUFFER& buffer) override {
        if (done || buffer.size() != 2) return;
        heard += buffer[0].getLength();
        if (heard < YSE::SAMPLERATE / 4) return;
        left = 1.f - buffer[0].getBack();
        right = 1.f - buffer[1].getBack();
        done = true;
      }
      UInt heard = 0;
      Flt left = 0.f;
      Flt right = 0.f;
      std::atomic<bool> done{false};
    };
    Ones ones;
    MODULES::granulator granulator(4800, 1);
    granulator.gain(0.f);
    granulator.lfoType(YSE::DSP::LFO_SAW).lfoFrequency(1.f);
    Listener listener;
    ones.link(granulator);
    granulator.link(listener);

    Source source(2);
    YSE::sound s;
    s.create(source);
    s.setDSP(&ones);
    placeAndPlay(s);
    REQUIRE(renderUntil([&] { return listener.done.load(); }));
    // The saw falls from 1 to 0 in a second.
    CHECK(listener.left == doctest::Approx(0.75f).epsilon(0.02));
    CHECK(listener.right == listener.left);
    s.setDSP(nullptr);
    LayoutGuard::render(2);
  }

  TEST_CASE("insert: getLFO() in an insert of one's own runs at the rate of the LFO (#1655)") {
    if (!ready()) return;
    // Reads the LFO and mixes with it, for a quarter of a second.
    struct Custom : YSE::DSP::dspObject {
      void create() override {}
      void process(MULTICHANNELBUFFER& buffer) override {
        if (done || buffer.size() != 2) return;
        TestHelpers::detail::probeArm();
        const Flt value = getLFO().getBack();
        for (std::size_t ch = 0; ch < 2; ++ch) {
          buffer[ch] = 1.f;
          wet = 0.f;
          calculateImpact(buffer[ch], wet, ch);
        }
        TestHelpers::detail::probeDisarm();
        allocations += TestHelpers::detail::probeCount();
        heard += buffer[0].getLength();
        if (heard < YSE::SAMPLERATE / 4) return;
        read = value;
        left = 1.f - buffer[0].getBack();
        right = 1.f - buffer[1].getBack();
        done = true;
      }
      YSE::DSP::buffer wet;
      UInt heard = 0;
      int allocations = 0;
      Flt read = 0.f;
      Flt left = 0.f;
      Flt right = 0.f;
      std::atomic<bool> done{false};
    };
    Custom custom;
    custom.lfoType(YSE::DSP::LFO_SAW).lfoFrequency(1.f);

    Source source(2);
    YSE::sound s;
    s.create(source);
    s.setDSP(&custom);
    placeAndPlay(s);
    REQUIRE(renderUntil([&] { return custom.done.load(); }));
    // The saw falls from 1 to 0 in a second.
    CHECK(custom.read == doctest::Approx(0.75f).epsilon(0.02));
    CHECK(custom.left == doctest::Approx(custom.read));
    CHECK(custom.right == custom.left);
    CHECK(custom.allocations == 0);
    s.setDSP(nullptr);
    LayoutGuard::render(2);
  }

  TEST_CASE("insert: a plate reverb on a sound of 4 channels is as wet in each pair (#1654)") {
    if (!ready()) return;
    // The same tone in each channel.
    struct Tone : Source {
      Tone() : Source(4) {}
      void process(YSE::SOUND_STATUS& intent) override {
        Source::process(intent);
        for (UInt i = 0; i < samples[0].getLength(); ++i, ++at) {
          const Flt value = 0.5f * std::sin(0.05f * static_cast<Flt>(at % 100000));
          for (YSE::DSP::buffer& b : samples)
            b.getPtr()[i] = value;
        }
      }
      UInt at = 0;
    };
    struct Listener : YSE::DSP::dspObject {
      void create() override {}
      void process(MULTICHANNELBUFFER& buffer) override {
        if (buffer.size() != 4) return;
        for (UInt i = 0; i < buffer[0].getLength(); ++i) {
          for (std::size_t ch : {0u, 1u})
            if (buffer[ch].getPtr()[i] != buffer[ch + 2].getPtr()[i]) ++different;
          // The sides of the plate differ, so this is reverb.
          if (std::abs(buffer[0].getPtr()[i] - buffer[1].getPtr()[i]) > 1e-3f) ++wet;
        }
      }
      std::atomic<int> different{0};
      std::atomic<int> wet{0};
    };
    probeStart start;
    MODULES::plateReverb plate;
    plate.impact(0.5f);
    probeEnd end;
    Listener listener;
    start.link(plate);
    plate.link(end);
    end.link(listener);

    Tone source;
    YSE::sound s;
    s.create(source);
    s.setDSP(&start);
    placeAndPlay(s);
    REQUIRE(renderUntil([&] { return end.blocks > 100; }));
    CHECK(end.width.load() == 4);
    CHECK(end.allocations.load() == 0);
    CHECK(listener.wet.load() > 1000);
    CHECK(listener.different.load() == 0);
    s.setDSP(nullptr);
    LayoutGuard::render(2);
  }

  TEST_CASE("insert: the chain of a synth follows the output layout without allocating (#1632)") {
    if (!ready()) return;
    const LayoutGuard guard;
    YSE::SYNTH::sineVoice voice;
    YSE::synth syn;
    syn.create().addVoices(voice, 4);
    auto rack = std::make_unique<Rack>();
    YSE::sound s;
    s.create(syn);
    s.setDSP(&rack->start);
    s.play();
    REQUIRE(renderUntil([&] { return rack->end.blocks > 10; }));
    syn.noteOn(1, 60, 0.8f);
    LayoutGuard::render(5);
    CHECK(rack->end.width.load() == 2);
    CHECK(rack->end.allocations.load() == 0);
    for (int outputs : {6, 2, 6}) {
      CAPTURE(outputs);
      LayoutGuard::set(outputs);
      REQUIRE(renderUntil([&] { return rack->end.width == outputs; }));
      LayoutGuard::render(5);
      CHECK(rack->end.allocations.load() == 0);
    }
    s.setDSP(nullptr);
    LayoutGuard::render(2);
  }

  TEST_CASE("insert: setDSP prepares the whole chain before it returns (#1632)") {
    if (!ready()) return;
    const LayoutGuard guard;
    YSE::channel ch;
    ch.create("prepare1632w", YSE::ChannelMaster());
    const Company company(ch);
    Recorder first;
    Recorder second;
    Recorder later;
    second.bypass(true); // it can be switched on at any block
    first.link(second);
    ch.setDSP(&first);
    for (const Recorder* r : {&first, &second}) {
      CHECK(r->created == 1);
      REQUIRE(r->preparedFor.size() == 1);
      CHECK(r->preparedFor[0] == 2);
      CHECK(r->preparedOn == std::this_thread::get_id());
    }

    // One linked to a chain that is attached.
    CHECK(later.created == 0);
    second.link(later);
    CHECK(later.created == 1);
    CHECK(later.preparedFor == std::vector<UInt>{2});

    // A wider layout prepares them all again, a narrower one does not have to.
    YSE::System().setChannelConfiguration(YSE::CT_51, 6);
    for (const Recorder* r : {&first, &second, &later}) {
      CHECK(r->created == 1);
      CHECK(r->preparedFor == std::vector<UInt>{2, 6});
    }
    YSE::System().setChannelConfiguration(YSE::CT_STEREO, 2);
    CHECK(first.preparedFor == std::vector<UInt>{2, 6});

    REQUIRE(renderUntil([&] { return later.blocks > 5; }));
    CHECK(first.unprepared.load() == 0);
    CHECK(later.unprepared.load() == 0);

    // Detached, the layout is no longer its business.
    ch.setDSP(nullptr);
    YSE::System().setChannelConfiguration(YSE::CT_71, 8);
    CHECK(first.preparedFor == std::vector<UInt>{2, 6});
    LayoutGuard::render(2);
  }

  TEST_CASE("insert: a chain that moves is prepared for its new owner (#1632)") {
    if (!ready()) return;
    const LayoutGuard guard;
    YSE::channel ch;
    ch.create("prepare1632m", YSE::ChannelMaster());
    Source mono(1);
    Source quad(4);
    YSE::sound narrow;
    YSE::sound wide;
    narrow.create(mono, &ch);
    wide.create(quad, &ch);
    placeAndPlay(narrow);
    placeAndPlay(wide);
    REQUIRE(renderUntil([&] { return narrow.isPlaying() && wide.isPlaying(); }));

    Recorder fx;
    narrow.setDSP(&fx);
    CHECK(fx.preparedFor == std::vector<UInt>{1});
    narrow.setDSP(nullptr);
    LayoutGuard::render(2);
    wide.setDSP(&fx);
    CHECK(fx.preparedFor == std::vector<UInt>{1, 4});
    LayoutGuard::render(5);
    CHECK(fx.blocks.load() > 0);
    CHECK(fx.unprepared.load() == 0);

    // The first owner has nothing to do with it any more.
    wide.setDSP(nullptr);
    LayoutGuard::render(2);
    ch.setDSP(&fx);
    CHECK(fx.preparedFor == std::vector<UInt>{1, 4, 2});
    ch.setDSP(nullptr);
    LayoutGuard::render(2);
  }

  TEST_CASE("insert: an owner forgets a chain that is destroyed, and the other way (#1632)") {
    // Each half is a use after free for ASan if it does not.
    if (!ready()) return;
    const LayoutGuard guard;
    auto ch = std::make_unique<YSE::channel>();
    ch->create("prepare1632d", YSE::ChannelMaster());
    const Company company(YSE::ChannelMaster());
    auto inside = std::make_unique<Company>(*ch); // or the insert does not run
    {
      Recorder gone;
      ch->setDSP(&gone);
      REQUIRE(renderUntil([&] { return gone.blocks > 0; }));
    }
    YSE::System().setChannelConfiguration(YSE::CT_51, 6);
    LayoutGuard::render(2);

    Recorder fx;
    ch->setDSP(&fx);
    REQUIRE(renderUntil([&] { return fx.blocks > 0; }));
    inside.reset();
    ch.reset();
    const std::vector<UInt> before = fx.preparedFor;
    LayoutGuard::render(10);
    YSE::System().setChannelConfiguration(YSE::CT_71, 8);
    CHECK(fx.preparedFor == before);

    Source source(1);
    auto s = std::make_unique<YSE::sound>();
    s->create(source);
    placeAndPlay(*s);
    {
      Recorder gone;
      s->setDSP(&gone); // the sound is still loading: its setup job prepares it
      REQUIRE(renderUntil([&] { return gone.blocks > 0; }));
    }
    s->setDSP(&fx);
    s.reset();
    LayoutGuard::render(10);
    Recorder other;
    fx.link(other);
    fx.unlink();
  }

} // TEST_SUITE("sound")
