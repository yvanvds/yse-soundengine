// The MIDI channel mode messages in YSE::synth (issue #1619, docs/design/synth_core.md
// §5): all sound off (120), reset all controllers (121) and all notes off (123 to 127).
//
// These cases drive a SYNTH::implementationObject directly, block by block. A MIDI file
// that sends the messages is in test_midi_synth.cpp.

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <memory>
#include <random>
#include <vector>

#include "yse.hpp"
#include "headers/constants.hpp"
#include "support/alloc_probe.hpp"
#include "support/audio_helpers.hpp"
#include "synth/samplerVoice.hpp"
#include "synth/synthImplementation.h"
#include "synth/synthMessage.h"

namespace {

  using YSE::SOUND_STATUS;
  using namespace YSE::SYNTH;

  constexpr int kBlock = static_cast<int>(YSE::STANDARD_BUFFERSIZE);
  constexpr int kSoundOff = 120, kReset = 121, kLocal = 122, kNotesOff = 123;

  // What a voice heard in its last block.
  struct Heard {
    bool sounds = false;
    bool released = false;
    int note = -1;
    int starts = 0;
    float wheel = 0.f, bend = 0.f, pressure = 0.f, timbre = 0.f;
    std::array<float, 128> cc{};
  };

  // A steady level, 0.001 for each note number, which goes on for `tail` blocks after its
  // release.
  class steadyVoice final : public dspVoice {
  public:
    steadyVoice(std::vector<std::unique_ptr<Heard>>* list, int tailBlocks)
      : dspVoice(1), all(list), tail(tailBlocks) {}
    dspVoice* clone() override {
      auto* copy = new steadyVoice(*this);
      all->push_back(std::make_unique<Heard>());
      copy->mine = all->back().get();
      return copy;
    }
    void takenAway() override {
      mine->sounds = false;
    }
    void process(SOUND_STATUS& intent) override {
      if (intent == YSE::SS_WANTSTOPLAY || intent == YSE::SS_WANTSTORESTART) {
        intent = YSE::SS_PLAYING;
        left = tail;
        ++mine->starts;
      }
      mine->released = intent != YSE::SS_PLAYING;
      if (mine->released && left-- <= 0) intent = YSE::SS_STOPPED;
      mine->sounds = intent != YSE::SS_STOPPED;
      mine->note = static_cast<int>(std::lround(69. + 12. * std::log2(getFrequency() / 440.)));
      mine->wheel = getPitchWheel();
      mine->bend = getPitchBend();
      mine->pressure = getAftertouch();
      mine->timbre = getTimbre();
      for (int i = 0; i < 128; ++i)
        mine->cc[static_cast<std::size_t>(i)] = getController(i);
      samples[0] = mine->sounds ? 0.001f * static_cast<float>(mine->note) : 0.f;
    }

  private:
    steadyVoice(const steadyVoice&) = default;
    std::vector<std::unique_ptr<Heard>>* all;
    Heard* mine = nullptr;
    int tail;
    int left = 0;
  };

  // One voice group without an engine, played by hand.
  struct Keys {
    std::vector<std::unique_ptr<Heard>> all;
    steadyVoice own;
    implementationObject impl{nullptr};
    SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;

    // Voices with a release that is much longer than a test.
    explicit Keys(int voices = 8, int tail = 100000) : own(&all, tail) {
      Start(own, voices);
    }
    Keys(dspVoice& voice, int voices) : own(&all, 0) {
      Start(voice, voices);
    }
    void Start(dspVoice& voice, int voices) {
      impl.addVoiceGroup(&voice, voices, 0, 0, 127);
      impl.setup();
      Render(1);
    }
    static messageObject Message(MESSAGE id) {
      messageObject m;
      m.ID = id;
      return m;
    }
    void On(int channel, int note) {
      messageObject m = Message(NOTE_ON);
      m.noteOn = {channel, note, 1.f};
      impl.sendMessage(m);
    }
    void Off(int channel, int note) {
      messageObject m = Message(NOTE_OFF);
      m.noteOff = {channel, note, 0.f};
      impl.sendMessage(m);
    }
    void AllNotesOff(int channel) {
      messageObject m = Message(ALL_NOTES_OFF);
      m.allOff = {channel};
      impl.sendMessage(m);
    }
    void CC(int channel, int number, float value = 0.f) {
      messageObject m = Message(CONTROLLER);
      m.cc = {channel, number, value};
      impl.sendMessage(m);
    }
    void Wheel(int channel, float value) {
      messageObject m = Message(PITCH_WHEEL);
      m.wheel = {channel, value};
      impl.sendMessage(m);
    }
    void Pressure(int channel, float value, int note = -1) {
      messageObject m = Message(AFTERTOUCH);
      m.touch = {channel, note, value};
      impl.sendMessage(m);
    }
    void Range(int channel, float semitones) {
      messageObject m = Message(BEND_RANGE);
      m.bendRange = {channel, semitones};
      impl.sendMessage(m);
    }
    void Mpe(int lower, int upper) {
      messageObject m = Message(MPE);
      m.mpe = {lower, upper};
      impl.sendMessage(m);
    }
    void Mono(MONO_MODE mode) {
      messageObject m = Message(MONO);
      m.mono = {mode, PRIORITY_LAST};
      impl.sendMessage(m);
    }
    void Render(int blocks) {
      for (int i = 0; i < blocks; ++i)
        impl.getOutputSource().process(intent);
    }
    std::vector<float> Hear(int blocks) {
      std::vector<float> heard;
      for (int i = 0; i < blocks; ++i) {
        Render(1);
        const float* p = impl.getOutputSource().samples[0].getPtr();
        heard.insert(heard.end(), p, p + kBlock);
      }
      return heard;
    }
    // The level at the end of the next `blocks`.
    float Level(int blocks = 1) {
      return Hear(blocks).back();
    }
    void Pause() {
      intent = YSE::SS_WANTSTOPAUSE;
      Render(1);
    }
    void Resume() {
      intent = YSE::SS_WANTSTOPLAY;
      Render(1);
    }

    // The voice that sounds a note, or null.
    const Heard* Of(int note) const {
      for (const auto& h : all)
        if (h->sounds && h->note == note) return h.get();
      return nullptr;
    }
    // The notes that sound, from low to high: those that are held, or the released ones.
    std::vector<int> Notes(bool released) const {
      std::vector<int> notes;
      for (const auto& h : all)
        if (h->sounds && h->released == released) notes.push_back(h->note);
      std::sort(notes.begin(), notes.end());
      return notes;
    }
    std::vector<int> Held() const {
      return Notes(false);
    }
    std::vector<int> Released() const {
      return Notes(true);
    }
  };

  using Notes = std::vector<int>;

  // The blocks of a steal fade, 5 ms.
  int FadeBlocks() {
    return (static_cast<int>(static_cast<float>(YSE::SAMPLERATE) * 0.005f) + kBlock - 1) / kBlock;
  }

  float LargestStep(const std::vector<float>& heard, float before) {
    float largest = 0.f;
    for (const float s : heard) {
      largest = std::max(largest, std::abs(s - before));
      before = s;
    }
    return largest;
  }

} // namespace

TEST_SUITE("synth") {

  // ─── all notes off (123 to 127) ───────────────────────────────────────────

  TEST_CASE("synth mode messages: 123 to 127 release the keys of their channel (#1619)") {
    for (int number = kNotesOff; number <= 127; ++number) {
      for (const float value : {0.f, 1.f}) {
        CAPTURE(number);
        CAPTURE(value);
        Keys keys;
        keys.On(1, 60);
        keys.On(1, 64);
        keys.On(2, 67);
        keys.Render(2);
        keys.CC(1, number, value);
        keys.Render(1);
        CHECK(keys.Released() == Notes{60, 64}); // not cut
        CHECK(keys.Held() == Notes{67});
        // The keys are up: what still comes of them does nothing.
        keys.Off(1, 60);
        keys.On(1, 72);
        keys.Render(1);
        CHECK(keys.Held() == Notes{67, 72});
      }
    }
  }

  TEST_CASE("synth mode messages: local control (122) lets no note go (#1619)") {
    Keys keys;
    keys.On(1, 60);
    keys.CC(1, kLocal);
    keys.Render(2);
    CHECK(keys.Held() == Notes{60});
  }

  TEST_CASE("synth mode messages: a pedal keeps its notes through all notes off (#1619)") {
    Keys keys;
    int pedal = 64;
    SUBCASE("sustain") {}
    SUBCASE("sostenuto") {
      pedal = 66;
    }
    keys.On(1, 60);
    keys.On(1, 64);
    keys.Render(1);
    keys.CC(1, pedal, 1.f);
    keys.Off(1, 60);
    SUBCASE("it is down") {
      keys.CC(1, kNotesOff);
      keys.Render(1);
      CHECK(keys.Held() == Notes{60, 64});
      keys.CC(1, pedal, 0.f);
      keys.Render(1);
      CHECK(keys.Released() == Notes{60, 64});
    }
    SUBCASE("a new note after it is not the pedal's to keep, with sostenuto") {
      keys.CC(1, kNotesOff);
      keys.On(1, 67);
      keys.Render(1);
      keys.CC(1, kNotesOff);
      keys.Render(1);
      CHECK(keys.Held() == (pedal == 64 ? Notes{60, 64, 67} : Notes{60, 64}));
    }
    SUBCASE("allNotesOff() lets them go") {
      keys.AllNotesOff(1);
      keys.Render(1);
      CHECK(keys.Released() == Notes{60, 64});
    }
  }

  // ─── all sound off (120) ──────────────────────────────────────────────────

  TEST_CASE("synth mode messages: 120 silences its channel without a click (#1619)") {
    for (const unsigned int rate : {44100u, 48000u}) {
      CAPTURE(rate);
      const TestHelpers::ScopedSampleRate scoped(rate);
      Keys keys;
      keys.On(2, 40);
      const float other = keys.Level(20);
      REQUIRE(other > 0.f);
      keys.On(1, 60); // held
      keys.On(1, 64); // in its release
      keys.Render(2);
      keys.Off(1, 64);
      keys.CC(1, 64, 1.f);
      keys.On(1, 67); // the pedal's
      keys.Off(1, 67);
      const float before = keys.Level(20);
      REQUIRE(before > 5.f * other / 2.f);

      keys.CC(1, kSoundOff);
      const std::vector<float> heard = keys.Hear(FadeBlocks());
      CHECK(heard[0] > 0.9f * before); // a fade, not a cut
      CHECK(LargestStep(heard, before) < 0.02f * before);
      CHECK(keys.Level() == doctest::Approx(other).epsilon(1e-3)); // the other channel goes on
      CHECK(keys.Held() == Notes{40});
      CHECK(keys.Released().empty());
      // The pedal and its notes: nothing comes back.
      keys.CC(1, 64, 0.f);
      CHECK(keys.Level(4) == doctest::Approx(other).epsilon(1e-3));
    }
  }

  TEST_CASE("synth mode messages: a note can follow 120 at once (#1619)") {
    SUBCASE("in the only voice, after the fade") {
      Keys keys(1);
      keys.On(1, 60);
      keys.Render(20);
      keys.CC(1, kSoundOff);
      keys.On(1, 72);
      keys.Render(FadeBlocks() + 1);
      CHECK(keys.Held() == Notes{72});
      CHECK(keys.all[0]->starts == 2);
      keys.Off(1, 72);
      keys.Render(1);
      CHECK(keys.Released() == Notes{72});
    }
    SUBCASE("without stealing a voice of another channel") {
      Keys keys(2);
      keys.On(2, 40); // the oldest
      keys.On(1, 60);
      keys.Render(20);
      keys.CC(1, kSoundOff);
      keys.On(1, 72);
      keys.Render(FadeBlocks() + 1);
      CHECK(keys.Held() == Notes{40, 72});
    }
    SUBCASE("and 120 after it silences that too") {
      Keys keys(1);
      keys.On(1, 60);
      keys.Render(20);
      keys.CC(1, kSoundOff);
      keys.On(1, 72);
      keys.CC(1, kSoundOff);
      CHECK(keys.Level(FadeBlocks() + 1) == 0.f);
      CHECK(keys.all[0]->starts == 1);
      keys.On(1, 74);
      keys.Render(1);
      CHECK(keys.Held() == Notes{74});
    }
  }

  TEST_CASE("synth mode messages: 120 and a note that has not sounded yet (#1619)") {
    SUBCASE("in the same block: it is not heard") {
      Keys keys;
      keys.On(1, 60);
      keys.CC(1, kSoundOff);
      CHECK(keys.Level() == 0.f);
      CHECK(keys.all[0]->starts == 0);
    }
    SUBCASE("it waits for a stolen voice of another channel, which fades on") {
      Keys keys(1);
      keys.On(2, 60);
      const float before = keys.Level(20);
      keys.On(1, 72);
      const std::vector<float> first = keys.Hear(1);
      keys.CC(1, kSoundOff);
      const std::vector<float> rest = keys.Hear(FadeBlocks() - 1);
      CHECK(LargestStep(first, before) < 0.02f * before);
      if (!rest.empty()) CHECK(LargestStep(rest, first.back()) < 0.02f * before);
      CHECK(keys.Level(4) == 0.f);
      CHECK(keys.all[0]->starts == 1);
    }
    SUBCASE("on another channel than the stolen note: it starts") {
      Keys keys(1);
      keys.On(1, 60);
      keys.Render(20);
      keys.On(2, 72);
      keys.CC(1, kSoundOff);
      keys.Render(FadeBlocks() + 1);
      CHECK(keys.Held() == Notes{72});
    }
  }

  // ─── reset all controllers (121) ──────────────────────────────────────────

  TEST_CASE("synth mode messages: 121 resets what RP-015 lists, and leaves the rest (#1619)") {
    Keys keys;
    keys.Range(1, 12.f);
    keys.On(1, 60);
    keys.On(2, 40);
    for (const int channel : {1, 2}) {
      for (int number = 0; number < 120; ++number) {
        // 6, 38 and 96 to 101 are about parameters: the bend range would change.
        if (number != 6 && number != 38 && (number < 96 || number > 101))
          keys.CC(channel, number, 0.25f);
      }
      keys.Wheel(channel, 0.5f);
      keys.Pressure(channel, 0.75f);
    }
    keys.Pressure(1, 0.6f, 60); // the note's own
    keys.Render(1);
    REQUIRE(keys.Of(60) != nullptr);
    CHECK(keys.Of(60)->bend == 6.f);
    CHECK(keys.Of(60)->pressure == 0.6f);

    keys.CC(1, kReset);
    keys.On(1, 72);
    keys.Render(1);
    for (const int note : {60, 72}) { // the note that sounds, and the next one
      CAPTURE(note);
      const Heard* heard = keys.Of(note);
      REQUIRE(heard != nullptr);
      CHECK(heard->wheel == 0.f);
      CHECK(heard->bend == 0.f);
      CHECK(heard->pressure == 0.f);
      CHECK(heard->timbre == 0.25f);
      for (int number = 0; number < 120; ++number) {
        CAPTURE(number);
        const bool stays = number == 0 || number == 32 || number == 7 || number == 39 ||
                           number == 10 || number == 42 || (number >= 70 && number <= 79) ||
                           (number >= 91 && number <= 95);
        const bool full = number == 11 || (number >= 98 && number <= 101);
        CHECK(heard->cc[static_cast<std::size_t>(number)] == (stays ? 0.25f : full ? 1.f : 0.f));
      }
    }
    // The bend range is a parameter, which stays.
    keys.Wheel(1, 1.f);
    keys.Render(1);
    CHECK(keys.Of(60)->bend == 12.f);
    // The other channel has what it had.
    REQUIRE(keys.Of(40) != nullptr);
    CHECK(keys.Of(40)->wheel == 0.5f);
    CHECK(keys.Of(40)->pressure == 0.75f);
    CHECK(keys.Of(40)->cc[1] == 0.25f);
  }

  TEST_CASE("synth mode messages: 121 lifts the pedals and keeps the keys (#1619)") {
    Keys keys;
    keys.On(1, 60);
    keys.On(1, 64);
    keys.Render(1);
    keys.CC(1, 66, 1.f); // caught both
    keys.CC(1, 64, 1.f);
    keys.CC(1, 67, 1.f);
    keys.On(1, 67);
    keys.Off(1, 60);
    keys.Off(1, 67);
    keys.Render(1);
    REQUIRE(keys.Held() == Notes{60, 64, 67});
    keys.CC(1, kReset);
    keys.Render(1);
    CHECK(keys.Held() == Notes{64});
    CHECK(keys.Released() == Notes{60, 67});
    CHECK_FALSE(keys.impl.getSustain(1));
    CHECK_FALSE(keys.impl.getSostenuto(1));
    CHECK_FALSE(keys.impl.getSoftPedal(1));
  }

  TEST_CASE("synth mode messages: after 121 data entry has no parameter to set (#1619)") {
    Keys keys;
    keys.On(1, 60);
    keys.Wheel(1, 1.f);
    keys.CC(1, 101, 0.f);
    keys.CC(1, 100, 0.f);
    keys.CC(1, 6, 12.f / 127.f);
    keys.CC(1, kReset);
    keys.CC(1, 6, 24.f / 127.f);
    keys.Wheel(1, 1.f);
    keys.Render(1);
    REQUIRE(keys.Of(60) != nullptr);
    CHECK(keys.Of(60)->bend == 12.f);
  }

  // ─── MPE, mono modes, a silent sound ──────────────────────────────────────

  TEST_CASE("synth mode messages: a master channel counts for its zone (#1619)") {
    Keys keys;
    keys.Mpe(4, 4);
    keys.On(2, 60);
    keys.On(3, 64);
    keys.On(15, 67); // the other zone
    keys.Wheel(2, 0.5f);
    keys.Wheel(1, 0.5f);
    keys.Pressure(3, 0.5f);
    keys.CC(1, 1, 0.5f);
    keys.CC(2, 74, 0.75f);
    keys.Wheel(15, 0.5f);
    keys.Render(2);
    REQUIRE(keys.Held() == Notes{60, 64, 67});

    SUBCASE("on a member channel they do nothing") {
      for (const int number : {kSoundOff, kReset, kNotesOff, 124, 125, 126, 127})
        keys.CC(2, number);
      keys.Render(4);
      CHECK(keys.Held() == Notes{60, 64, 67});
      CHECK(keys.Of(60)->bend == 25.f);
    }
    SUBCASE("all notes off") {
      SUBCASE("with the pedals up") {
        keys.CC(1, kNotesOff);
      }
      SUBCASE("with the pedal of the zone down, until it comes up") {
        keys.CC(1, 64, 1.f);
        keys.CC(1, kNotesOff);
        keys.Render(1);
        CHECK(keys.Held() == Notes{60, 64, 67});
        keys.CC(1, 64, 0.f);
      }
      keys.Render(1);
      CHECK(keys.Released() == Notes{60, 64});
      CHECK(keys.Held() == Notes{67});
    }
    SUBCASE("all sound off") {
      keys.CC(1, kSoundOff);
      keys.Render(FadeBlocks() + 1);
      CHECK(keys.Released().empty());
      CHECK(keys.Held() == Notes{67});
    }
    SUBCASE("reset all controllers, also for a note in its release") {
      keys.Off(2, 60);
      keys.Render(1);
      keys.CC(1, kReset);
      keys.On(2, 72);
      keys.Render(1);
      for (const int note : {60, 64, 72}) {
        CAPTURE(note);
        REQUIRE(keys.Of(note) != nullptr);
        CHECK(keys.Of(note)->bend == 0.f);
        CHECK(keys.Of(note)->pressure == 0.f);
        CHECK(keys.Of(note)->cc[1] == 0.f);
        CHECK(keys.Of(note)->cc[11] == 1.f);
        // The timbre stays, each its own.
        CHECK(keys.Of(note)->timbre == (note == 64 ? 0.5f : 0.75f));
        CHECK(keys.Of(note)->cc[74] == (note == 64 ? 0.f : 0.75f));
      }
      CHECK(keys.Of(67)->bend == 24.f);
      // So do the zones and their bend ranges.
      keys.Wheel(3, 1.f);
      keys.Render(1);
      CHECK(keys.Of(64)->bend == 48.f);
    }
  }

  TEST_CASE("synth mode messages: a mono line does not go back to a key (#1619)") {
    for (const MONO_MODE mode : {MONO_LEGATO, MONO_RETRIGGER}) {
      for (const int number : {kNotesOff, kSoundOff}) {
        CAPTURE(static_cast<int>(mode));
        CAPTURE(number);
        Keys keys(4);
        keys.Mono(mode);
        keys.On(1, 60);
        keys.On(1, 64);
        keys.Render(8);
        REQUIRE(keys.Held() == Notes{64});
        keys.CC(1, number);
        keys.Render(8);
        CHECK(keys.Held().empty());
        CHECK(keys.Released() == (number == kNotesOff ? Notes{64} : Notes{}));
        // The keys come up later, and leave the next note alone.
        keys.On(1, 67);
        keys.Off(1, 64);
        keys.Off(1, 60);
        keys.Render(8);
        CHECK(keys.Held() == Notes{67});
        keys.Off(1, 67);
        keys.Render(1);
        CHECK(keys.Held().empty());
      }
    }
  }

  TEST_CASE("synth mode messages: a pedal that 121 lifts sends a mono line back (#1619)") {
    Keys keys(4);
    keys.Mono(MONO_LEGATO);
    keys.On(1, 60);
    keys.On(1, 64);
    keys.CC(1, 64, 1.f);
    keys.Off(1, 64);
    keys.Render(8);
    REQUIRE(keys.Held() == Notes{64});
    keys.CC(1, kReset);
    keys.Render(1);
    CHECK(keys.Held() == Notes{60}); // as when the pedal comes up
  }

  TEST_CASE("synth mode messages: they count while the sound is silent (#1619)") {
    Keys keys;
    keys.On(1, 60); // sounds when the pause comes
    keys.On(2, 40);
    keys.Render(4);
    keys.Pause();
    keys.On(1, 64); // struck in the pause
    keys.Wheel(1, 0.5f);

    SUBCASE("all notes off") {
      keys.CC(1, kNotesOff);
      keys.Render(3);
      keys.Resume();
      CHECK(keys.Released() == Notes{60});
      CHECK(keys.Held() == Notes{40});
    }
    SUBCASE("all notes off, with the pedal down") {
      keys.CC(1, 64, 1.f);
      keys.CC(1, kNotesOff);
      keys.Render(3);
      SUBCASE("until it comes up") {
        keys.Resume();
        CHECK(keys.Held() == Notes{40, 60, 64});
        keys.CC(1, 64, 0.f);
        keys.Render(1);
      }
      SUBCASE("121 lifts it in the pause") {
        keys.CC(1, kReset);
        keys.Resume();
        CHECK(keys.all[2]->starts == 0);
      }
      CHECK(keys.Held() == Notes{40});
    }
    SUBCASE("all sound off: nothing of the channel is heard any more") {
      keys.CC(1, kSoundOff);
      keys.Render(3);
      keys.Resume();
      CHECK(keys.Released().empty());
      CHECK(keys.Held() == Notes{40});
      CHECK(keys.all[0]->starts + keys.all[2]->starts == 1);
    }
    SUBCASE("reset all controllers") {
      keys.CC(1, kReset);
      keys.Resume();
      REQUIRE(keys.Of(64) != nullptr);
      CHECK(keys.Of(60)->bend == 0.f);
      CHECK(keys.Of(64)->bend == 0.f);
    }
  }

  // ─── a full inbox ─────────────────────────────────────────────────────────

  TEST_CASE("synth mode messages: they let notes go when the inbox is full (#1619)") {
    Keys keys;
    keys.On(1, 60);
    keys.On(2, 40);
    keys.CC(1, 64, 1.f);
    keys.On(1, 64);
    keys.Off(1, 64); // the pedal's
    keys.Render(4);
    const auto flood = [&keys] {
      for (int i = 0; i < 3000; ++i)
        keys.CC(3, 7, 0.5f);
    };
    flood();
    SUBCASE("all sound off") {
      keys.CC(1, kSoundOff);
      keys.Render(FadeBlocks() + 1);
      CHECK(keys.Released().empty());
      CHECK(keys.Held() == Notes{40});
      CHECK(keys.impl.getSustain(1));
    }
    SUBCASE("all notes off, which the pedal outlasts") {
      keys.CC(1, 126);
      keys.Render(1);
      CHECK(keys.Held() == Notes{40, 60, 64});
      flood();
      keys.CC(1, 64, 0.f);
      keys.Render(1);
      CHECK(keys.Held() == Notes{40});
    }
    SUBCASE("reset all controllers, which lifts the pedals") {
      SUBCASE("once") {
        keys.CC(1, kReset);
        keys.Render(1);
        CHECK_FALSE(keys.impl.getSustain(1));
      }
      SUBCASE("and the pedal goes down again after it") {
        keys.CC(1, kReset);
        keys.CC(1, 64, 1.f);
        keys.Render(1);
        CHECK(keys.impl.getSustain(1));
      }
      CHECK(keys.Held() == Notes{40, 60});
    }
    SUBCASE("local control does nothing, nor does a number that is no controller") {
      keys.CC(1, kLocal);
      keys.CC(1, 128);
      keys.Render(1);
      CHECK(keys.Held() == Notes{40, 60, 64});
    }
    // The keyboard works as before.
    keys.On(1, 72);
    keys.Render(1);
    CHECK(keys.Of(72) != nullptr);
  }

  // ─── instruments ──────────────────────────────────────────────────────────

  // An instrument of steady samples: the level of each region is that of its index.
  static YSE::DSP::sfzRegion& AddRegion(samplerInstrument & inst, float level) {
    residentSample rs;
    YSE::DSP::fileBuffer b;
    const long frames = 400000;
    b.resize(static_cast<UInt>(frames));
    static_cast<YSE::DSP::buffer&>(b) = level;
    rs.frames = frames;
    rs.loaded = true;
    rs.channels.push_back(b);
    inst.samples.push_back(std::move(rs));
    YSE::DSP::sfzRegion r;
    r.sampleIndex = static_cast<int>(inst.samples.size()) - 1;
    r.ampVeltrack = 0.f;
    r.pitchKeytrack = 0.f;
    r.egRelease = 0.01f;
    inst.model.regions.push_back(r);
    inst.model.valid = true;
    return inst.model.regions.back();
  }

  TEST_CASE("synth mode messages: an SFZ instrument hears them as controllers too (#1619)") {
    for (const int number : {kSoundOff, kReset, kNotesOff, 124, 127}) {
      CAPTURE(number);
      auto inst = std::make_shared<samplerInstrument>();
      YSE::DSP::sfzRegion& r = AddRegion(*inst, 0.5f);
      r.lokey = r.hikey = -1;
      r.ccTriggers.push_back({number, 64, 127}); // on_loccN=64
      samplerVoice voice;
      voice.setInstrument(inst);
      Keys keys(voice, 2);
      keys.CC(1, number, 0.f);
      CHECK(keys.Level(20) == 0.f);
      keys.CC(1, number, 1.f);
      CHECK(keys.Level(20) > 0.1f);
      CHECK(keys.impl.getChannelController(1, number) == 1.f);
    }
  }

  TEST_CASE("synth mode messages: 121 gives an instrument its start values, silently (#1619)") {
    auto inst = std::make_shared<samplerInstrument>();
    AddRegion(*inst, 0.25f);
    YSE::DSP::sfzRegion& pedalUp = AddRegion(*inst, 0.5f); // the noise of a pedal
    pedalUp.lokey = pedalUp.hikey = -1;
    pedalUp.ccTriggers.push_back({64, 0, 63});
    for (const auto& [number, start] : {std::pair{20, 0.5f}, {7, 0.75f}, {1, 0.5f}}) {
      YSE::DSP::sfzController c;
      c.number = number;
      c.start = start;
      inst->model.controllers.push_back(c);
      inst->model.startControllers[static_cast<std::size_t>(number)] = start;
    }
    samplerVoice voice;
    voice.setInstrument(inst);
    Keys keys(voice, 4);
    keys.On(1, 60);
    keys.CC(1, 64, 1.f);
    for (const int number : {20, 7, 1})
      keys.CC(1, number, 0.25f);
    const float before = keys.Level(20);
    REQUIRE(before > 0.f);
    keys.CC(1, kReset);
    CHECK(keys.Level(20) == doctest::Approx(before).epsilon(1e-3)); // no pedal noise
    CHECK(keys.impl.getChannelController(1, 20) == 0.5f);
    CHECK(keys.impl.getChannelController(1, 7) == 0.25f); // the volume stays
    CHECK(keys.impl.getChannelController(1, 1) == 0.f); // RP-015 says so
  }

  TEST_CASE("synth mode messages: a sound that a controller started ends with 120 (#1619)") {
    auto inst = std::make_shared<samplerInstrument>();
    YSE::DSP::sfzRegion& r = AddRegion(*inst, 0.5f);
    r.lokey = r.hikey = -1;
    r.ccTriggers.push_back({20, 64, 127});
    samplerVoice voice;
    voice.setInstrument(inst);
    Keys keys(voice, 2);
    keys.CC(1, 20, 1.f);
    REQUIRE(keys.Level(20) > 0.1f);
    // It has no key, and plays to its end like a drum.
    keys.CC(1, kNotesOff);
    CHECK(keys.Level(20) > 0.1f);
    keys.CC(1, kSoundOff);
    CHECK(keys.Level(FadeBlocks() + 1) == 0.f);
  }

  // ─── the whole ────────────────────────────────────────────────────────────

  TEST_CASE("synth mode messages: any play leaves silence after 120, or 121 and 123 (#1619)") {
    std::mt19937 random(1619); // NOLINT(cert-msc51-cpp,bugprone-random-generator-seed): repeatable
    const auto pick = [&random](int from, int to) {
      return std::uniform_int_distribution<int>(from, to)(random);
    };
    for (int run = 0; run < 150; ++run) {
      CAPTURE(run);
      Keys keys(pick(1, 5), pick(0, 6));
      if (run % 3 == 1) keys.Mpe(2, 0);
      for (int i = 0; i < 80; ++i) {
        const int channel = pick(1, 3), note = pick(60, 66);
        switch (pick(0, 11)) {
        case 0:
          keys.CC(channel, pick(64, 67), static_cast<float>(pick(0, 1)));
          break;
        case 1:
          keys.CC(channel, pick(120, 127));
          break;
        case 2:
          keys.Mono(static_cast<MONO_MODE>(pick(0, 2)));
          break;
        case 3:
          if (keys.intent == YSE::SS_PAUSED)
            keys.Resume();
          else
            keys.Pause();
          break;
        case 4:
        case 5:
          keys.Render(1);
          break;
        case 6:
        case 7:
        case 8:
          keys.Off(channel, note);
          break;
        default:
          keys.On(channel, note);
        }
      }
      for (int channel = 1; channel <= 3; ++channel) {
        if (run % 2 == 0) {
          keys.CC(channel, kSoundOff);
        } else {
          keys.CC(channel, kReset);
          keys.CC(channel, kNotesOff);
        }
      }
      if (keys.intent == YSE::SS_PAUSED) keys.Resume();
      CHECK(keys.Level(run % 2 == 0 ? FadeBlocks() + 1 : 16) == 0.f);
      // Every voice is there for the next notes.
      const auto voices = keys.all.size();
      keys.Mono(MONO_OFF);
      for (std::size_t i = 0; i < voices; ++i)
        keys.On(1, 70 + static_cast<int>(i));
      keys.Render(1);
      CHECK(keys.Held().size() == voices);
    }
  }

  TEST_CASE("synth mode messages: nothing allocates on the audio thread (#1619)") {
    auto inst = std::make_shared<samplerInstrument>();
    AddRegion(*inst, 0.25f);
    samplerVoice voice;
    voice.setInstrument(inst);
    Keys keys(voice, 3);
    TestHelpers::ProbeScope probe;
    for (const int lower : {0, 3}) {
      keys.Mpe(lower, 0);
      for (int number = 120; number <= 127; ++number) {
        for (int channel = 1; channel <= 4; ++channel)
          keys.On(channel, 60 + channel);
        keys.CC(1, 64, 1.f);
        keys.Render(3);
        keys.CC(1, number);
        keys.On(1, 72);
        keys.Render(3);
      }
    }
    CHECK(TestHelpers::g_alloc_count.load() == 0);
  }
}
