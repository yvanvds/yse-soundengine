// A new output layout, while the engine plays: the audio callback that changes to
// it allocates nothing, and everything changes together (issue #1634).
//
// The test thread is the audio thread here: it renders the blocks itself, and no
// render worker helps, so a ProbeScope sees all that a callback does. What the
// insert chains need is tested in Tests/sound/test_insert_prepare.cpp (#1632). A
// synth has buffers of its own for the layout (issue #1646).

#include <doctest/doctest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "channel/channelInterface.hpp"
#include "dsp/buffer.hpp"
#include "dsp/dspObject.hpp"
#include "reverb/reverbInterface.hpp"
#include "sound/soundInterface.hpp"
#include "sound/soundManager.h"
#include "synth/positionHandlers.hpp"
#include "synth/sineVoice.hpp"
#include "synth/synthInterface.hpp"
#include "support/alloc_probe.hpp"
#include "support/null_device.hpp"
#include "support/timer_pacing.hpp"
#include "yse.hpp"

namespace {

  // Plays 0.25 on each of its channels. For one sound: two that play at the same
  // time cannot share a source. It has to outlive that sound in the mix too.
  struct Steady : YSE::DSP::dspSourceObject {
    explicit Steady(int channels) : dspSourceObject(channels) {}
    void process(YSE::SOUND_STATUS& intent) override {
      if (intent == YSE::SS_WANTSTOPLAY || intent == YSE::SS_WANTSTORESTART)
        intent = YSE::SS_PLAYING;
      if (intent == YSE::SS_WANTSTOSTOP) intent = YSE::SS_STOPPED;
      if (intent == YSE::SS_WANTSTOPAUSE) intent = YSE::SS_PAUSED;
      for (auto& b : samples)
        b = 0.25f;
    }
    void frequency(Flt) override {}
  };

  struct Layout {
    YSE::CHANNEL_TYPE type;
    int outputs;
  };
  constexpr Layout STEREO{YSE::CT_STEREO, 2};
  constexpr Layout L51{YSE::CT_51, 6};
  constexpr Layout L51SIDE{YSE::CT_51SIDE, 6};
  constexpr Layout L71{YSE::CT_71, 8};

  void set(const Layout& layout) {
    YSE::System().setChannelConfiguration(layout.type, layout.outputs);
  }

  void render(int blocks) {
    for (int i = 0; i < blocks; ++i) {
      YSE::System().update();
      YSE::System().renderOffline(1);
    }
  }

  bool renderUntil(const std::function<bool()>& done) {
    return TestHelpers::pacedPump(3000, done, [] { render(1); }, 2);
  }

  // Leaves a stereo engine with its own number of render workers behind.
  struct EngineGuard {
    int threads = YSE::System().renderThreads();
    explicit EngineGuard(int count) {
      YSE::System().renderThreads(count);
    }
    ~EngineGuard() {
      set(STEREO);
      render(3);
      YSE::System().renderThreads(threads);
    }
    EngineGuard(const EngineGuard&) = delete;
    EngineGuard& operator=(const EngineGuard&) = delete;
  };

  // No stream may render beside the test thread.
  bool ready() {
    if (!TestHelpers::engineInit()) return false;
    if (YSE::System().getActiveSampleRate() == 0.0) return true;
    MESSAGE("skipped: an audio stream is live in this process");
    return false;
  }

  void playAhead(YSE::sound& s) {
    s.relative(true);
    s.doppler(false);
    s.size(10.f);
    s.pos(YSE::Pos(0.f, 0.f, 1.f));
    s.play();
  }

  // The global reverb is on for as long as this lives.
  struct Reverb {
    explicit Reverb(YSE::channel& ch) {
      YSE::System()
          .getGlobalReverb()
          .setActive(true)
          .setPreset(YSE::REVERB_HALL)
          .setModulation(2.f, 5.f);
      ch.attachReverb();
    }
    ~Reverb() {
      YSE::System().getGlobalReverb().setPreset(YSE::REVERB_OFF).setActive(false);
      YSE::ChannelMaster().attachReverb();
      render(3);
    }
    Reverb(const Reverb&) = delete;
    Reverb& operator=(const Reverb&) = delete;
  };

  // A channel in a channel that sends to a return, with a sound of each kind.
  struct Scene {
    Steady mono{1};
    Steady quad{4};
    YSE::DSP::buffer sample{4800};
    YSE::channel bus, nested, back;
    YSE::sound onNested, onBus, onMaster;

    Scene() {
      sample = 0.25f;
      bus.create("layout1634bus", YSE::ChannelMaster());
      nested.create("layout1634nested", bus);
      back.makeReturn("layout1634return");
      nested.send(0, back, 1.f);
      onNested.create(mono, &nested);
      onBus.create(quad, &bus);
      onMaster.create(sample, &YSE::ChannelMaster(), true);
      for (YSE::sound* s : {&onNested, &onBus, &onMaster})
        playAhead(*s);
    }

    bool playing() {
      return onNested.isPlaying() && onBus.isPlaying() && onMaster.isPlaying() &&
             back.getPeakLinearPost() > 0.f;
    }

    std::vector<YSE::channel*> channels() {
      return {&YSE::ChannelMaster(), &bus, &nested, &back};
    }
  };

  // A synth in a channel of its own that holds a chord, all of it ahead.
  struct Chord {
    static constexpr int VOICES = 4;
    YSE::SYNTH::sineVoice voice;
    YSE::SYNTH::staticHandler ahead;
    YSE::channel bus;
    YSE::synth syn;
    YSE::sound out;

    explicit Chord(const char* name) {
      voice.attack(0.001f).decay(0.001f).sustain(1.f);
      ahead.position(YSE::Pos(0.f, 0.f, 1.f));
      bus.create(name, YSE::ChannelMaster());
      syn.create();
    }

    void play() {
      syn.positionHandler(ahead).addVoices(voice, VOICES);
      out.create(syn, &bus);
      out.play();
      for (int i = 0; i < VOICES; ++i)
        syn.noteOn(1, 60 + 4 * i, 0.5f);
    }

    bool playing() {
      return syn.getNumVoices() == VOICES && bus.getPeakLinearPost() > 0.f;
    }
  };

  std::vector<float> peaks(YSE::channel& ch) {
    std::vector<float> all;
    all.reserve(static_cast<std::size_t>(ch.getNumOutputs()));
    for (int i = 0; i < ch.getNumOutputs(); ++i)
      all.push_back(ch.getPeakLinearPost(i));
    return all;
  }

} // namespace

TEST_SUITE("channel") {

  TEST_CASE("layout change: the callback that takes it allocates nothing (#1634)") {
    if (!ready()) return;
    const EngineGuard guard(0);
    Scene scene;
    const Reverb reverb(scene.bus);
    REQUIRE(renderUntil([&] { return scene.playing(); }));
    render(20);

    // Wider and narrower than all before it, and one that was there.
    for (const Layout& layout :
         {L51, STEREO, L71, Layout{YSE::CT_MONO, 1}, L71, Layout{YSE::CT_AUTO, 12}, L51}) {
      CAPTURE(layout.outputs);
      set(layout);
      YSE::System().update();
      int first = -1;
      int second = -1;
      {
        const TestHelpers::ProbeScope probe;
        YSE::System().renderOffline(1);
        first = TestHelpers::g_alloc_count.load();
        YSE::System().renderOffline(1);
        second = TestHelpers::g_alloc_count.load() - first;
      }
      CHECK(first == 0);
      CHECK(second == 0);
      for (YSE::channel* ch : scene.channels())
        CHECK(ch->getNumOutputs() == layout.outputs);
      render(5);
    }
  }

  TEST_CASE("layout change: every channel plays on the outputs of the new layout (#1634)") {
    if (!ready()) return;
    const EngineGuard guard(0);
    Scene scene;
    REQUIRE(renderUntil([&] { return scene.playing(); }));

    // All but the LFE. The return did not follow a new layout at all.
    set(L51);
    render(20);
    std::vector<std::vector<float>> before;
    for (YSE::channel* ch : scene.channels()) {
      const std::vector<float> now = peaks(*ch);
      REQUIRE(now.size() == 6);
      for (std::size_t i = 0; i < now.size(); ++i) {
        CAPTURE(i);
        if (i == 3) {
          CHECK(now[i] == 0.f);
        } else {
          CHECK(now[i] > 0.f);
        }
      }
      before.push_back(now);
    }

    // The same when it comes back from others.
    for (const Layout& layout : {STEREO, L71, L51}) {
      set(layout);
      render(20);
    }
    const auto channels = scene.channels();
    for (std::size_t i = 0; i < channels.size(); ++i)
      CHECK(peaks(*channels[i]) == before[i]);
  }

  TEST_CASE("layout change: a layout with as many outputs takes effect (#1634)") {
    if (!ready()) return;
    const EngineGuard guard(0);
    Scene scene;
    REQUIRE(renderUntil([&] { return scene.playing(); }));
    set(L51);
    render(20);
    const std::vector<float> behind = peaks(scene.nested);
    set(L51SIDE);
    render(20);
    const std::vector<float> aside = peaks(scene.nested);
    REQUIRE(behind.size() == 6);
    REQUIRE(aside.size() == 6);
    // The sound is ahead, and a speaker beside the listener is closer to it than
    // one behind.
    CHECK(aside[4] > behind[4] * 1.1f);
    CHECK(aside[5] > behind[5] * 1.1f);
  }

  TEST_CASE("layout change: the global reverb on a return follows (#1634)") {
    // The reverb went to eight channels and the return stayed at two.
    if (!ready()) return;
    const EngineGuard guard(0);
    Scene scene;
    const Reverb reverb(scene.back);
    REQUIRE(renderUntil([&] { return scene.playing(); }));
    for (const Layout& layout : {L71, STEREO, L71}) {
      set(layout);
      render(20);
      const std::vector<float> now = peaks(scene.back);
      REQUIRE(static_cast<int>(now.size()) == layout.outputs);
      for (std::size_t i = 0; i < now.size(); ++i) {
        CAPTURE(i);
        if (layout.outputs == 8 && i == 3) continue;
        CHECK(now[i] > 0.f);
      }
    }
  }

  TEST_CASE("layout change: it does not wait for a sound (#1634)") {
    if (!ready()) return;
    const EngineGuard guard(0);
    YSE::channel ch;
    ch.create("layout1634idle", YSE::ChannelMaster());
    Steady source(1);
    {
      // The channel has its outputs before it is in the mix. A sound that is heard
      // on it shows that it is.
      YSE::sound s;
      s.create(source, &ch);
      playAhead(s);
      REQUIRE(renderUntil([&] { return ch.getPeakLinearPost() > 0.f; }));
    }
    REQUIRE(renderUntil([] { return YSE::SOUND::Manager().empty(); }));
    REQUIRE(ch.getNumOutputs() == 2);
    set(L51);
    render(1);
    CHECK(YSE::SOUND::Manager().empty());
    CHECK(YSE::ChannelMaster().getNumOutputs() == 6);
    CHECK(ch.getNumOutputs() == 6);
  }

  TEST_CASE("layout change: what is created around it gets the new layout (#1634)") {
    if (!ready()) return;
    const EngineGuard guard(0);
    std::vector<std::unique_ptr<Steady>> sources;
    std::vector<std::unique_ptr<YSE::channel>> channels;
    std::vector<std::unique_ptr<YSE::sound>> sounds;
    int nr = 0;
    const auto add = [&](YSE::channel& parent) {
      channels.push_back(std::make_unique<YSE::channel>());
      channels.back()->create(("layout1634c" + std::to_string(nr++)).c_str(), parent);
      sounds.push_back(std::make_unique<YSE::sound>());
      sources.push_back(std::make_unique<Steady>(2));
      sounds.back()->create(*sources.back(), channels.back().get());
      playAhead(*sounds.back());
    };
    add(YSE::ChannelMaster());
    // Before, between and after the steps of a change, with the setup job at any
    // point beside it.
    for (int round = 0; round < 12; ++round) {
      const Layout layout = round % 3 == 0 ? L71 : round % 3 == 1 ? STEREO : L51;
      add(YSE::ChannelMaster());
      if (round % 2 == 0) YSE::System().update();
      set(layout);
      add(*channels.back());
      render(1);
      add(YSE::ChannelMaster());
      REQUIRE(renderUntil([&] {
        for (auto& s : sounds)
          if (!s->isPlaying()) return false;
        for (auto& ch : channels)
          if (ch->getNumOutputs() != layout.outputs || ch->getPeakLinearPost() <= 0.f) return false;
        return true;
      }));
    }
    sounds.clear();
    channels.clear();
    CHECK(renderUntil([] { return YSE::SOUND::Manager().empty(); }));
  }

  TEST_CASE("layout change: a synth allocates nothing in the callback that takes it (#1646)") {
    if (!ready()) return;
    const EngineGuard guard(0);
    Chord playing("layout1646playing");
    Chord paused("layout1646paused");
    const Chord idle("layout1646idle"); // no sound has it
    playing.play();
    paused.play();
    REQUIRE(renderUntil([&] { return playing.playing() && paused.playing(); }));
    paused.out.pause();
    REQUIRE(renderUntil([&] { return paused.out.isPaused(); }));
    render(20);

    for (const Layout& layout :
         {L51, L51SIDE, STEREO, L71, Layout{YSE::CT_MONO, 1}, L71, Layout{YSE::CT_AUTO, 12}, L51}) {
      CAPTURE(layout.outputs);
      set(layout);
      YSE::System().update();
      int first = -1;
      int second = -1;
      {
        const TestHelpers::ProbeScope probe;
        YSE::System().renderOffline(1);
        first = TestHelpers::g_alloc_count.load();
        YSE::System().renderOffline(1);
        second = TestHelpers::g_alloc_count.load() - first;
      }
      CHECK(first == 0);
      CHECK(second == 0);
      CHECK(playing.bus.getPeakLinearPost() > 0.f);
      render(5);
    }

    // The one that was silent plays in the layout of now too.
    paused.out.play();
    CHECK(renderUntil([&] { return paused.bus.getPeakLinearPost(5) > 0.f; }));
  }

  TEST_CASE("layout change: the voices of a synth use the angles of the new layout (#1646)") {
    if (!ready()) return;
    const EngineGuard guard(0);
    Chord chord("layout1646angles");
    chord.play();
    REQUIRE(renderUntil([&] { return chord.playing(); }));

    // The largest peak of a while: the notes of the chord beat.
    const auto listen = [&] {
      render(20);
      std::vector<float> most(6, 0.f);
      for (int i = 0; i < 100; ++i) {
        render(1);
        const std::vector<float> now = peaks(chord.bus);
        REQUIRE(now.size() == most.size());
        for (std::size_t j = 0; j < now.size(); ++j)
          most[j] = std::max(most[j], now[j]);
      }
      return most;
    };

    // A speaker beside the listener is closer to what is ahead than one behind.
    set(L51);
    const std::vector<float> behind = listen();
    set(L51SIDE);
    const std::vector<float> aside = listen();
    CHECK(aside[4] > behind[4] * 1.1f);
    CHECK(aside[5] > behind[5] * 1.1f);

    // The same when it comes back from others.
    for (const Layout& layout : {STEREO, L71, L51}) {
      set(layout);
      render(20);
    }
    const std::vector<float> again = listen();
    for (std::size_t j = 0; j < again.size(); ++j) {
      CAPTURE(j);
      CHECK(again[j] == doctest::Approx(behind[j]).epsilon(0.05));
      if (j == 3) {
        CHECK(again[j] == 0.f);
      } else {
        CHECK(again[j] > 0.f);
      }
    }
  }

  TEST_CASE("layout change: a synth made around it gets the new layout (#1646)") {
    if (!ready()) return;
    const EngineGuard guard(0);
    std::vector<std::unique_ptr<Chord>> chords;
    const auto add = [&] {
      chords.push_back(
          std::make_unique<Chord>(("layout1646c" + std::to_string(chords.size())).c_str()));
      return chords.back().get();
    };
    for (int round = 0; round < 6; ++round) {
      CAPTURE(round);
      const Layout layout = round % 3 == 0 ? L71 : round % 3 == 1 ? STEREO : L51;
      Chord* const before = add();
      if (round % 2 == 0) YSE::System().update();
      set(layout);
      before->play();
      // Made for a layout that is gone again before the audio thread sees it, which
      // in every other round renders the one that comes back.
      if (round % 2 != 0) render(1);
      set(L51SIDE);
      Chord* const between = add();
      if (round % 2 == 0) between->play();
      set(layout);
      if (round % 2 != 0) between->play();
      render(1);
      add()->play();
      REQUIRE(renderUntil([&] {
        for (auto& chord : chords) {
          if (!chord->playing() || chord->bus.getNumOutputs() != layout.outputs) return false;
          for (int i = 0; i < layout.outputs; ++i)
            if (!(layout.outputs > 2 && i == 3) && chord->bus.getPeakLinearPost(i) <= 0.f)
              return false;
        }
        return true;
      }));
    }
    chords.clear();
    CHECK(renderUntil([] { return YSE::SOUND::Manager().empty(); }));
  }

  TEST_CASE("layout change: many while another thread renders (#1634)") {
    // For the sanitizers.
    if (!ready()) return;
    const EngineGuard guard(1);
    std::vector<std::unique_ptr<Steady>> sources;
    {
      Scene scene;
      const Reverb reverb(scene.back);
      REQUIRE(renderUntil([&] { return scene.playing(); }));

      std::atomic<bool> stop{false};
      std::thread renderer([&] {
        while (!stop) {
          YSE::System().renderOffline(1);
          std::this_thread::yield();
        }
      });
      constexpr Layout layouts[] = {L51, L51SIDE, STEREO, L71, Layout{YSE::CT_MONO, 1}};
      for (int round = 0; round < 200; ++round) {
        YSE::System().update();
        YSE::channel ch;
        ch.create("layout1634brief", scene.bus);
        YSE::sound s;
        sources.push_back(std::make_unique<Steady>(1));
        s.create(*sources.back(), &ch);
        playAhead(s);
        set(layouts[round % 5]);
        if (round % 4 != 0) std::this_thread::sleep_for(std::chrono::microseconds(300));
        set(layouts[round % 3]);
        YSE::System().update();
        std::this_thread::sleep_for(std::chrono::microseconds(200));
      }
      stop = true;
      renderer.join();
      set(L51);
      render(20);
      for (YSE::channel* ch : scene.channels())
        CHECK(ch->getNumOutputs() == 6);
    }
    CHECK(renderUntil([] { return YSE::SOUND::Manager().empty(); }));
  }

  TEST_CASE("layout change: many while another thread renders synths (#1646)") {
    // For the sanitizers.
    if (!ready()) return;
    const EngineGuard guard(1);
    Chord lasting("layout1646lasting");
    lasting.play();
    REQUIRE(renderUntil([&] { return lasting.playing(); }));

    std::atomic<bool> stop{false};
    std::thread renderer([&] {
      while (!stop) {
        YSE::System().renderOffline(1);
        std::this_thread::yield();
      }
    });
    constexpr Layout layouts[] = {L51, L51SIDE, STEREO, L71, Layout{YSE::CT_MONO, 1}};
    std::vector<std::unique_ptr<Chord>> brief;
    for (int round = 0; round < 200; ++round) {
      YSE::System().update();
      brief.push_back(std::make_unique<Chord>(("layout1646b" + std::to_string(round)).c_str()));
      if (round % 3 != 0) set(layouts[round % 5]);
      brief.back()->play();
      if (round % 4 != 0) std::this_thread::sleep_for(std::chrono::microseconds(300));
      set(layouts[round % 3]);
      YSE::System().update();
      std::this_thread::sleep_for(std::chrono::microseconds(200));
      if (brief.size() > 4) brief.erase(brief.begin());
    }
    stop = true;
    renderer.join();
    set(L51);
    REQUIRE(renderUntil([&] {
      for (auto& chord : brief)
        if (!chord->playing() || chord->bus.getPeakLinearPost(5) <= 0.f) return false;
      return true;
    }));
    CHECK(lasting.bus.getPeakLinearPost(5) > 0.f);
    brief.clear();
    lasting.out.stop();
    CHECK(renderUntil([&] { return lasting.out.isStopped(); }));
  }

} // TEST_SUITE("channel")
