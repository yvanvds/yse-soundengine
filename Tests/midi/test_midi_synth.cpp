// End-to-end MIDI -> synth routing tests (issue #155).
//
// These drive the *whole* path: a MIDI source (file playback or device input)
// pushes MESSAGE ops onto a real synth's inbox, the synth renders them offline,
// and we assert the note sequence the synth actually received via an
// onNoteEvent log. This is the acceptance-criterion "event log comparison on a
// test synth".
//
// ISOLATION: like the "synthlifecycle" suite, these run as a dedicated ctest
// process (excluded from the combined run) because they call System::close(),
// which permanently stops the global thread pools. Keeping them in their own
// process also contains the pre-existing SOUND/CHANNEL static-teardown
// fragility (issue #298) that constructing the synth + sound managers can
// expose at exit.
//
// initOffline() needs no audio hardware, so these run in CI; if it returns
// false on some host the case bails out and doctest counts it as a pass.

#include <doctest/doctest.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <map>
#include <memory>
#include <thread>
#include <vector>

#include "yse.hpp"
#include "channel/channelInterface.hpp"
#include "clip/clip.hpp"
#include "headers/defines.hpp"
#include "sound/soundInterface.hpp"
#include "synth/sineVoice.hpp"
#include "synth/synthInterface.hpp"
#include "midi/midifile.hpp"
#include "internal/time.h"
#include "support/temp_root.hpp"
#include "support/timer_pacing.hpp"

// The MIDI file C API (yse_midi_file_*) is platform-agnostic — unlike MIDI
// device I/O it is not RtMidi-gated — so its C headers are included
// unconditionally for the #372 file->synth C-API case below.
#include "yse_c/yse_midi.h"
#include "yse_c/yse_synth.h"
#include "yse_c/yse_sound.h"

#if YSE_ENABLE_MIDI_DEVICE
#include "midi/device.hpp"
#include "support/midi_dispatch_tester.hpp"
#endif

using namespace std::chrono_literals;

namespace {

  // onNoteEvent is a captureless function pointer, so it logs into this
  // process-static buffer. The offline render loop is single-threaded (the
  // test thread), so no synchronisation is needed.
  struct NoteLogEntry {
    bool on;
    int note;
  };
  std::vector<NoteLogEntry> g_noteLog;

  void logNote(bool on, float* noteNumber, float* /*velocity*/) {
    g_noteLog.push_back({on, static_cast<int>(*noteNumber + 0.5f)});
  }

  // Same note log, reached through the flat C ABI note-rewrite hook
  // (YseSynthNoteCallback: `int note_on` instead of the C++ `bool on`). Used by
  // the #372 C-API case so it can observe note delivery without an engine synth
  // handle. Captureless, as the hook contract requires.
  void YSE_C_CALLBACK cLogNote(int on, float* noteNumber, float* /*velocity*/) {
    g_noteLog.push_back({on != 0, static_cast<int>(std::lround(*noteNumber))});
  }

  // Bring a synth attached to a sound up to OBJECT_READY (voice cloning is
  // async on the slow pool). Returns true once its voices are allocated. The
  // budget is counted in deliveries of the suite's reference timer rather than
  // in milliseconds, so it stretches with machine load (issue #753).
  bool bringReady(YSE::synth& syn, int expectedVoices) {
    return TestHelpers::pacedPump(
        2000, [&] { return syn.getNumVoices() == expectedVoices; },
        [] {
          YSE::System().update();
          YSE::System().renderOffline(1);
        },
        5);
  }

  // Drain the engine so released impls are fully deleted before teardown. The
  // window is counted in reference ticks rather than in milliseconds, for the
  // same reason (issue #753).
  void drain(int budget = 500) {
    TestHelpers::pacedPump(
        budget, [] { return false; },
        [] {
          YSE::System().update();
          YSE::System().renderOffline(1);
        },
        2);
  }

  // The bend in semitones that the voices got, by key. The offline render loop is on
  // the test thread, so no synchronisation is needed.
  std::map<int, float> g_bends;

  class bendVoice final : public YSE::SYNTH::dspVoice {
  public:
    YSE::SYNTH::dspVoice* clone() override {
      return new bendVoice(*this);
    }
    void process(YSE::SOUND_STATUS& intent) override {
      intent = intent == YSE::SS_WANTSTOSTOP ? YSE::SS_STOPPED : YSE::SS_PLAYING;
      const float key = 69.f + 12.f * std::log2(getFrequency() / 440.f);
      g_bends[static_cast<int>(std::lround(key))] = getPitchBend();
      samples[0] = 0.f;
    }
  };

  // A type 0 MIDI file with these messages, all at the start but the last, which comes
  // `lastAfter` ticks later (480 are half a second).
  std::string writeMidiFile(const std::string& name,
                            const std::vector<std::vector<std::uint8_t>>& messages,
                            std::uint8_t lastAfter = 0) {
    std::vector<std::uint8_t> track;
    for (const std::vector<std::uint8_t>& m : messages) {
      track.push_back(&m == &messages.back() ? lastAfter : 0); // time after the one before
      track.insert(track.end(), m.begin(), m.end());
    }
    track.insert(track.end(), {0, 0xFF, 0x2F, 0});
    const auto length = static_cast<std::uint32_t>(track.size());
    std::vector<std::uint8_t> bytes = {'M', 'T', 'h', 'd', 0,    0,   0,   6,   0,
                                       0,   0,   1,   1,   0xE0, 'M', 'T', 'r', 'k'};
    for (int shift = 24; shift >= 0; shift -= 8)
      bytes.push_back(static_cast<std::uint8_t>(length >> shift));
    bytes.insert(bytes.end(), track.begin(), track.end());
    const std::string path = (TestHelpers::tempRoot() / name).string();
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(bytes.data()),
              static_cast<std::streamsize>(bytes.size()));
    return path;
  }

} // namespace

TEST_SUITE("midisynth") {

  // ─── clip -> synth ────────────────────────────────────────────────────────

  TEST_CASE("midisynth: a clip handover releases a shared pitch before playing it (#1428)") {
    // Two clips on one synth with the same pitch: the old one stops on the beat
    // the new one starts on. The synth must get the note-off first, or it cuts
    // the note that has just started. Creation order decides the order the
    // engine advances the two in, so both are run.
    YSE::System().close();
    if (!YSE::System().initOffline()) return;

    YSE::SYNTH::sineVoice proto; // declared first: outlives the synth
    proto.attack(0.005f).release(0.05f);
    {
      YSE::synth syn;
      syn.create().addVoices(proto, 8);
      syn.onNoteEvent(logNote);
      {
        YSE::sound snd;
        snd.create(syn);
        REQUIRE(bringReady(syn, 8));
        snd.play();

        for (const bool oldFirst : {false, true}) {
          CAPTURE(oldFirst);
          g_noteLog.clear();
          REQUIRE(YSE::System().createClock("midisynth.handover", 600.f));
          YSE::clip a;
          YSE::clip b;
          YSE::clip& from = oldFirst ? a : b;
          YSE::clip& to = oldFirst ? b : a;
          for (YSE::clip* c : {&a, &b}) {
            REQUIRE(c->create("midisynth.handover"));
            YSE::clipEvent e;
            e.durationBeats = 4.0; // beat 0, pitch 60
            c->setEvents({e}).loopLength(4.0).connect(syn);
          }
          from.playAt(1.0).stopAt(2.5);
          to.playAt(2.5);
          YSE::System().update(); // hands the sound's play() to the engine
          for (int i = 0; i < 4000 && YSE::System().beatPosition("midisynth.handover") < 3.0; ++i)
            YSE::System().renderOffline(1);

          CHECK_FALSE(from.isPlaying());
          CHECK(to.isPlaying());
          REQUIRE(g_noteLog.size() == 3);
          CHECK(g_noteLog[0].on);
          CHECK_FALSE(g_noteLog[1].on);
          CHECK(g_noteLog[2].on);

          to.stop();
          YSE::System().renderOffline(2);
          CHECK(g_noteLog.size() == 4);
          YSE::System().destroyClock("midisynth.handover");
          YSE::System().renderOffline(2);
        }

        snd.stop();
        YSE::System().renderOffline(8);
      } // sound destroyed first (§9 order)
      drain();
    } // synth destroyed after its sound
    drain();
    YSE::System().close();
  }

  TEST_CASE("midisynth: disconnecting a playing clip's synth releases its note (#1443)") {
    // The clip's note is far longer than the test, so only the release the
    // clip owes the synth it lets go of can end it. Once through the C++
    // interface, once with the synth connected a second time in between, so the
    // release waits for the slot that still holds it.
    for (const bool twice : {false, true}) {
      CAPTURE(twice);
      YSE::System().close();
      if (!YSE::System().initOffline()) return;

      YSE::SYNTH::sineVoice proto; // declared first: outlives the synth
      proto.attack(0.005f).decay(0.001f).sustain(1.f).release(0.05f);
      {
        YSE::synth syn;
        syn.create().addVoices(proto, 8);
        syn.onNoteEvent(logNote);
        {
          YSE::sound snd;
          snd.create(syn);
          REQUIRE(bringReady(syn, 8));
          snd.play();
          g_noteLog.clear();

          REQUIRE(YSE::System().createClock("midisynth.letgo", 120.f));
          YSE::clip c;
          REQUIRE(c.create("midisynth.letgo"));
          YSE::clipEvent e;
          e.startBeat = 1.0; // pitch 60
          e.durationBeats = 1000.0;
          c.setEvents({e}).connect(syn).play();
          YSE::System().update(); // hands the sound's play() to the engine
          for (int i = 0; i < 400 && g_noteLog.empty(); ++i)
            YSE::System().renderOffline(1);
          REQUIRE(g_noteLog.size() == 1); // the note-on
          float sounding = 0.f;
          for (int i = 0; i < 20; ++i) {
            YSE::System().renderOffline(1);
            sounding = std::max(sounding, YSE::ChannelMaster().getPeakLinearPost());
          }
          REQUIRE(sounding > 0.01f);

          if (twice) {
            c.disconnect(syn).connect(syn); // queued, but connected again
            YSE::System().renderOffline(4);
            CHECK(g_noteLog.size() == 1); // still playing into it
          }
          c.disconnect(syn);

          // A fifth of a second: well past the release.
          const int blocks = static_cast<int>(YSE::SAMPLERATE / 5 / YSE::STANDARD_BUFFERSIZE);
          for (int i = 0; i < blocks; ++i) {
            YSE::System().update();
            YSE::System().renderOffline(1);
          }
          float after = 0.f;
          for (int i = 0; i < 10; ++i) {
            YSE::System().renderOffline(1);
            after = std::max(after, YSE::ChannelMaster().getPeakLinearPost());
          }
          CHECK(after < 1e-4f);
          REQUIRE(g_noteLog.size() >= 2);
          CHECK_FALSE(g_noteLog[1].on);
          CHECK(g_noteLog[1].note == 60);

          c.stop(); // the clip still holds the note: its note-off reaches no synth
          YSE::System().renderOffline(2);
          YSE::System().destroyClock("midisynth.letgo");
          YSE::System().renderOffline(2);
          snd.stop();
          YSE::System().renderOffline(8);
        } // sound destroyed first (§9 order)
        drain();
      } // synth destroyed after its sound
      drain();
    }
    YSE::System().close();
  }

  TEST_CASE("midisynth: a player destroyed just before System::close() releases its note "
            "(#1453)") {
    // The clip or MIDI file goes and the session closes with no block in
    // between, while its note sounds in a synth that outlives the session. In
    // the next session the synth, behind a new sound, must not play the note
    // on. A clip's release used to be dropped at the close: CLIP::Manager()
    // freed the transport unretired. A MIDI file is kept for the next session's
    // first block, which releases it.
    for (const bool clip : {true, false}) {
      CAPTURE(clip);
      YSE::System().close();
      if (!YSE::System().initOffline()) return;

      YSE::SYNTH::sineVoice proto; // declared first: outlives the synth
      proto.attack(0.005f).decay(0.001f).sustain(1.f).release(0.05f);
      {
        YSE::synth syn;
        syn.create().addVoices(proto, 8);
        syn.onNoteEvent(logNote);
        {
          auto snd = std::make_unique<YSE::sound>();
          snd->create(syn);
          REQUIRE(bringReady(syn, 8));
          snd->play();
          g_noteLog.clear();

          std::unique_ptr<YSE::clip> c;
          std::unique_ptr<YSE::MIDI::file> mf;
          if (clip) {
            REQUIRE(YSE::System().createClock("midisynth.close", 120.f));
            c = std::make_unique<YSE::clip>();
            REQUIRE(c->create("midisynth.close"));
            YSE::clipEvent e;
            e.startBeat = 1.0; // pitch 60
            e.durationBeats = 1000.0;
            c->setEvents({e}).connect(syn).play();
          } else {
            // The fixture's note-off is half a second after its note-on.
            mf = std::make_unique<YSE::MIDI::file>();
            REQUIRE(mf->create(std::string(YSE_TEST_FIXTURES_DIR) + "/test_type0.mid"));
            mf->connect(syn);
            mf->play();
          }
          YSE::System().update(); // hands the play()s to the engine
          for (int i = 0; i < 400 && g_noteLog.empty(); ++i)
            YSE::System().renderOffline(1);
          REQUIRE(g_noteLog.size() == 1); // the note-on
          float sounding = 0.f;
          for (int i = 0; i < 20; ++i) {
            YSE::System().renderOffline(1);
            sounding = std::max(sounding, YSE::ChannelMaster().getPeakLinearPost());
          }
          REQUIRE(sounding > 0.01f);

          // The sound does not outlive a session, so it goes first (§9 order);
          // then the player, then the session, with no block in between.
          snd.reset();
          c.reset();
          mf.reset();
          YSE::System().close();
        }

        REQUIRE(YSE::System().initOffline());
        {
          YSE::sound snd;
          snd.create(syn);
          REQUIRE(TestHelpers::pacedPump(
              2000, [&snd] { return snd.isReady(); },
              [] {
                YSE::System().update();
                YSE::System().renderOffline(1);
              },
              5));
          snd.play();
          // A fifth of a second: well past the release.
          const int blocks = static_cast<int>(YSE::SAMPLERATE / 5 / YSE::STANDARD_BUFFERSIZE);
          for (int i = 0; i < blocks; ++i) {
            YSE::System().update();
            YSE::System().renderOffline(1);
          }
          float after = 0.f;
          for (int i = 0; i < 10; ++i) {
            YSE::System().renderOffline(1);
            after = std::max(after, YSE::ChannelMaster().getPeakLinearPost());
          }
          CHECK(after < 1e-4f); // the note played on before the fix (clip)
          if (clip) {
            REQUIRE(g_noteLog.size() >= 2);
            CHECK_FALSE(g_noteLog[1].on);
            CHECK(g_noteLog[1].note == 60);
          }

          // The sound renders the synth: a new note is heard.
          syn.noteOn(1, 72, 1.f);
          float played = 0.f;
          for (int i = 0; i < 20; ++i) {
            YSE::System().renderOffline(1);
            played = std::max(played, YSE::ChannelMaster().getPeakLinearPost());
          }
          CHECK(played > 0.01f);
          syn.noteOff(1, 72, 0.f);
          snd.stop();
          YSE::System().renderOffline(8);
        } // sound destroyed first (§9 order)
        drain();
      } // synth destroyed after its sound
      drain();
    }
    YSE::System().close();
  }

  // ─── MIDI file -> synth ───────────────────────────────────────────────────

  TEST_CASE("midisynth: MIDI file playback drives the note on/off sequence into a synth") {
    YSE::System().close();
    if (!YSE::System().initOffline()) return;
    g_noteLog.clear();

    YSE::SYNTH::sineVoice proto; // declared first: outlives the synth
    proto.attack(0.005f).release(0.05f);
    {
      YSE::synth syn;
      syn.create().addVoices(proto, 8);
      syn.onNoteEvent(logNote);
      {
        YSE::sound snd;
        snd.create(syn);
        REQUIRE(bringReady(syn, 8));
        snd.play();

        YSE::MIDI::file mf;
        REQUIRE(mf.create(std::string(YSE_TEST_FIXTURES_DIR) + "/test_type0.mid"));
        mf.connect(syn);
        mf.play();

        // One update() drains the file into the MIDI manager's audio-thread
        // list; then render blocks until both note events land (or a generous
        // cap — the fixture's note-off is half a second in).
        YSE::System().update();
        for (int i = 0; i < 4000 && g_noteLog.size() < 2; ++i)
          YSE::System().renderOffline(1);

        mf.disconnect(syn);
        snd.stop();
        YSE::System().renderOffline(8);
      } // sound destroyed first (§9 order)
      drain();
    } // synth destroyed after its sound
    drain();
    YSE::System().close();

    REQUIRE(g_noteLog.size() == 2);
    CHECK(g_noteLog[0].on == true);
    CHECK(g_noteLog[0].note == 60);
    CHECK(g_noteLog[1].on == false);
    CHECK(g_noteLog[1].note == 60);
  }

  TEST_CASE("midisynth: a MIDI file sets MPE zones and bend ranges with RPN 6 and 0 (#1591)") {
    const std::string path = writeMidiFile("mpe.mid", {
                                                          {0xB0, 101, 0},
                                                          {0xB0, 100, 6},
                                                          {0xB0, 6, 2}, // two members
                                                          {0xB1, 101, 0},
                                                          {0xB1, 100, 0},
                                                          {0xB1, 6, 24}, // semitones
                                                          {0xE0, 0, 0x60}, // half a turn up
                                                          {0xE1, 0, 0x60},
                                                          {0xE2, 0, 0x20}, // and down
                                                          {0xE3, 0, 0x60},
                                                          {0x91, 60, 100},
                                                          {0x92, 64, 100},
                                                          {0x93, 67, 100},
                                                      });
    const unsigned int requested = YSE::System().requestSampleRate();
    for (const unsigned int rate : {44100u, 48000u}) {
      for (const bool mpe : {false, true}) {
        CAPTURE(rate);
        CAPTURE(mpe);
        YSE::System().close();
        YSE::System().requestSampleRate(rate);
        if (!YSE::System().initOffline()) break;
        g_bends.clear();

        bendVoice proto; // declared first: outlives the synth
        {
          YSE::synth syn;
          syn.create().addVoices(proto, 8);
          if (mpe) syn.mpe(15);
          {
            YSE::sound snd;
            snd.create(syn);
            REQUIRE(bringReady(syn, 8));
            snd.play();
            // The file ends in its first block and releases its notes. A sound that starts
            // in that block does not play notes that are over (#1502), so it starts before.
            YSE::System().update();
            YSE::System().renderOffline(1);

            YSE::MIDI::file mf;
            REQUIRE(mf.create(path));
            mf.connect(syn);
            mf.play();
            YSE::System().update();
            for (int i = 0; i < 4000 && g_bends.size() < 3; ++i)
              YSE::System().renderOffline(1);

            mf.disconnect(syn);
            snd.stop();
            YSE::System().renderOffline(8);
          } // sound destroyed first (§9 order)
          drain();
        } // synth destroyed after its sound
        drain();

        REQUIRE(g_bends.size() == 3);
        // With MPE the range is that of both members, and the master adds a semitone.
        // The third channel is out of the zone that the file sets.
        CHECK(g_bends[60] == (mpe ? 13.f : 12.f));
        CHECK(g_bends[64] == (mpe ? -11.f : -1.f));
        CHECK(g_bends[67] == 1.f);
      }
    }
    YSE::System().close();
    YSE::System().requestSampleRate(requested);
    std::filesystem::remove(path);
  }

  TEST_CASE("midisynth: a MIDI file silences and resets a synth with CC 120, 121 and 123 (#1619)") {
    // Two channels, each with a note under the pedal and one whose key is down, and the
    // wheel turned. What follows is for channel 1 only.
    const std::vector<std::vector<std::uint8_t>> notes = {
        {0xE0, 0, 0x60}, {0xE1, 0, 0x60}, {0xB0, 64, 127}, {0xB1, 64, 127}, {0x90, 60, 100},
        {0x91, 72, 100}, {0x80, 60, 0},   {0x81, 72, 0},   {0x90, 64, 100}, {0x91, 76, 100},
    };
    struct Case {
      std::vector<std::vector<std::uint8_t>> ending;
      bool pedalNote, keyNote; // of channel 1, afterwards
      float bend; // of its next note
    };
    const std::vector<Case> cases = {
        {{}, true, true, 1.f},
        {{{0xB0, 123, 0}}, true, true, 1.f}, // the pedal is down
        {{{0xB0, 121, 0}}, false, true, 0.f},
        {{{0xB0, 123, 0}, {0xB0, 121, 0}}, false, false, 0.f},
        {{{0xB0, 120, 0}}, false, false, 1.f},
    };
    for (std::size_t i = 0; i < cases.size(); ++i) {
      CAPTURE(i);
      std::vector<std::vector<std::uint8_t>> messages = notes;
      messages.insert(messages.end(), cases[i].ending.begin(), cases[i].ending.end());
      messages.push_back({0x90, 67, 100}); // a mark, and the note that shows the bend
      // The file releases all notes itself after its last message.
      messages.push_back({0xBF, 1, 0});
      const std::string path = writeMidiFile("modes.mid", messages, 100);
      YSE::System().close();
      if (!YSE::System().initOffline()) break;
      g_bends.clear();

      bendVoice proto; // declared first: outlives the synth
      {
        YSE::synth syn;
        syn.create().addVoices(proto, 8);
        {
          YSE::sound snd;
          snd.create(syn);
          REQUIRE(bringReady(syn, 8));
          snd.play();

          YSE::MIDI::file mf;
          REQUIRE(mf.create(path));
          mf.connect(syn);
          mf.play();
          YSE::System().update();
          for (int b = 0; b < 4000 && g_bends.count(67) == 0; ++b)
            YSE::System().renderOffline(1);
          YSE::System().renderOffline(4); // past the block in which a note ends
          g_bends.clear();
          YSE::System().renderOffline(1);
          const std::map<int, float> sounding = g_bends;

          mf.disconnect(syn);
          snd.stop();
          YSE::System().renderOffline(8);

          CHECK((sounding.count(60) == 1) == cases[i].pedalNote);
          CHECK((sounding.count(64) == 1) == cases[i].keyNote);
          REQUIRE(sounding.count(67) == 1);
          CHECK(sounding.at(67) == cases[i].bend);
          // The other channel plays on.
          REQUIRE(sounding.count(72) == 1);
          REQUIRE(sounding.count(76) == 1);
          CHECK(sounding.at(76) == 1.f);
        } // sound destroyed first (§9 order)
        drain();
      } // synth destroyed after its sound
      drain();
      std::filesystem::remove(path);
    }
    YSE::System().close();
  }

  TEST_CASE("midisynth: a destroyed MIDI file sends nothing more to its synth (#1440)") {
    // The host may destroy the synth as soon as the file is gone, but the audio
    // thread keeps the file's implementation in its list until it handles the
    // next System::update(). No update() runs here between the two, so every
    // block below is rendered with the implementation still listed.
    YSE::System().close();
    if (!YSE::System().initOffline()) return;

    YSE::SYNTH::sineVoice proto; // declared first: outlives the synth
    proto.attack(0.005f).release(0.05f);
    {
      YSE::synth syn;
      syn.create().addVoices(proto, 8);
      syn.onNoteEvent(logNote);
      {
        YSE::sound snd;
        snd.create(syn);
        REQUIRE(bringReady(syn, 8));
        snd.play();
        g_noteLog.clear();

        {
          YSE::MIDI::file mf;
          REQUIRE(mf.create(std::string(YSE_TEST_FIXTURES_DIR) + "/test_type0.mid"));
          mf.connect(syn);
          YSE::System().update(); // puts the file in the audio thread's list
          YSE::System().renderOffline(1);
          mf.play();
        }
        YSE::System().renderOffline(400); // past the fixture's last event
        CHECK(g_noteLog.empty());

        snd.stop();
        YSE::System().renderOffline(8);
      } // sound destroyed first (§9 order)
      drain();
    } // synth destroyed after its sound
    drain();
    YSE::System().close();
  }

  TEST_CASE("midisynth: letting go of a playing MIDI file's synth releases its note (#1442)") {
    // The fixture's note-off is half a second after its note-on. Each case lets
    // go of the synth in between, so the note-off never reaches it and only the
    // release the file owes it can end the note.
    enum class Way { disconnect, destroy, stopThenDestroy };
    for (const Way way : {Way::disconnect, Way::destroy, Way::stopThenDestroy}) {
      CAPTURE(static_cast<int>(way));
      YSE::System().close();
      if (!YSE::System().initOffline()) return;

      YSE::SYNTH::sineVoice proto; // declared first: outlives the synth
      proto.attack(0.005f).decay(0.001f).sustain(1.f).release(0.05f);
      {
        YSE::synth syn;
        syn.create().addVoices(proto, 8);
        syn.onNoteEvent(logNote);
        {
          YSE::sound snd;
          snd.create(syn);
          REQUIRE(bringReady(syn, 8));
          snd.play();
          g_noteLog.clear();

          auto mf = std::make_unique<YSE::MIDI::file>();
          REQUIRE(mf->create(std::string(YSE_TEST_FIXTURES_DIR) + "/test_type0.mid"));
          mf->connect(syn);
          mf->play();
          YSE::System().update(); // puts the file in the audio thread's list
          for (int i = 0; i < 400 && g_noteLog.empty(); ++i)
            YSE::System().renderOffline(1);
          REQUIRE(g_noteLog.size() == 1); // the note-on, and nothing after it
          float sounding = 0.f;
          for (int i = 0; i < 20; ++i) {
            YSE::System().renderOffline(1);
            sounding = std::max(sounding, YSE::ChannelMaster().getPeakLinearPost());
          }
          REQUIRE(sounding > 0.01f);

          switch (way) {
          case Way::disconnect:
            mf->disconnect(syn);
            break;
          case Way::destroy:
            mf.reset();
            break;
          case Way::stopThenDestroy:
            mf->stop(); // only stores the intent: no block runs before the reset
            mf.reset();
            break;
          }

          // A fifth of a second: well past the release, short of the note-off.
          const int blocks = static_cast<int>(YSE::SAMPLERATE / 5 / YSE::STANDARD_BUFFERSIZE);
          for (int i = 0; i < blocks; ++i) {
            YSE::System().update();
            YSE::System().renderOffline(1);
          }
          float after = 0.f;
          for (int i = 0; i < 10; ++i) {
            YSE::System().renderOffline(1);
            after = std::max(after, YSE::ChannelMaster().getPeakLinearPost());
          }
          CHECK(after < 1e-4f);
          CHECK(g_noteLog.size() == 1);

          mf.reset();
          snd.stop();
          YSE::System().renderOffline(8);
        } // sound destroyed first (§9 order)
        drain();
      } // synth destroyed after its sound
      drain();
    }
    YSE::System().close();
  }

  TEST_CASE("midisynth: a MIDI file releases a let-go synth only once no block plays into it "
            "(#1449)") {
    // A block that runs between disconnect()'s queue post and its slot store
    // finds the synth in both places. Connecting it again before any block
    // gives the audio thread the same view, deterministically. Such a block
    // must leave the entry queued: the synth still hears the file, so a release
    // now would come before events still to reach it (here it cuts the note the
    // file is playing). The disconnect that follows must still end the note.
    YSE::System().close();
    if (!YSE::System().initOffline()) return;

    YSE::SYNTH::sineVoice proto; // declared first: outlives the synth
    proto.attack(0.005f).decay(0.001f).sustain(1.f).release(0.05f);
    {
      YSE::synth syn;
      syn.create().addVoices(proto, 8);
      syn.onNoteEvent(logNote);
      {
        YSE::sound snd;
        snd.create(syn);
        REQUIRE(bringReady(syn, 8));
        snd.play();
        g_noteLog.clear();

        YSE::MIDI::file mf;
        REQUIRE(mf.create(std::string(YSE_TEST_FIXTURES_DIR) + "/test_type0.mid"));
        mf.connect(syn);
        mf.play();
        YSE::System().update(); // puts the file in the audio thread's list
        for (int i = 0; i < 400 && g_noteLog.empty(); ++i)
          YSE::System().renderOffline(1);
        REQUIRE(g_noteLog.size() == 1); // the note-on: the note-off is half a second in

        const auto peakOver = [](int blocks) {
          float peak = 0.f;
          for (int i = 0; i < blocks; ++i) {
            YSE::System().update();
            YSE::System().renderOffline(1);
            peak = std::max(peak, YSE::ChannelMaster().getPeakLinearPost());
          }
          return peak;
        };
        // A tenth of a second: well past the release, short of the note-off.
        const int tenth = static_cast<int>(YSE::SAMPLERATE / 10 / YSE::STANDARD_BUFFERSIZE);
        REQUIRE(peakOver(tenth) > 0.01f);

        mf.disconnect(syn); // queued for release...
        mf.connect(syn); // ...but in its slot again before any block runs
        // Only the tail of the window counts: a release would have ended the
        // note by then.
        peakOver(tenth);
        CHECK(peakOver(4) > 0.01f);
        CHECK(g_noteLog.size() == 1);

        mf.disconnect(syn);
        peakOver(tenth);
        CHECK(peakOver(4) < 1e-4f);
        CHECK(g_noteLog.size() == 1); // ended by the release, not the file's note-off

        snd.stop();
        YSE::System().renderOffline(8);
      } // file, then sound destroyed (§9 order)
      drain();
    } // synth destroyed after its sound
    drain();
    YSE::System().close();
  }

  // ─── C API surface: yse_midi_file_connect_synth / disconnect_synth (#372) ───
  //
  // Drives the SAME MIDI file -> synth route as the engine-level case above, but
  // wires it entirely through the flat C ABI (yse_midi_file_* + yse_synth_* +
  // yse_sound_*), proving the new C wrappers bridge the opaque YseMidiFile /
  // YseSynth handles into the engine's routing table and actually deliver notes.
  // Unlike the device path in the #371 case, the MIDI file path needs no RtMidi
  // port, so the full note-delivery semantics ARE reachable and asserted at the C
  // layer. The note-rewrite hook (cLogNote) records what the synth received.
  TEST_CASE("midisynth: C API routes MIDI file playback into a synth (#372)") {
    YSE::System().close();
    if (!YSE::System().initOffline()) return;
    g_noteLog.clear();

    YseSynth* syn = yse_synth_create();
    REQUIRE(syn != nullptr);
    // 8-voice omni pool, snappy envelope so the note-off tail resolves quickly.
    REQUIRE(yse_synth_add_voices_sine(syn, 8, 0, 0, 127, 0.005f, 0.001f, 1.0f, 0.05f) == YSE_OK);
    yse_synth_set_note_callback(syn, &cLogNote);

    YseSound* snd = yse_sound_create();
    REQUIRE(snd != nullptr);
    REQUIRE(yse_synth_attach_to_sound(syn, snd, nullptr, 0.8f) == YSE_OK);
    yse_sound_play(snd);

    // Setup pool clones the voices asynchronously; pump until the pool is ready.
    {
      TestHelpers::pacedPump(
          2000, [&] { return yse_synth_get_num_voices(syn) >= 8; },
          [] {
            YSE::System().update();
            YSE::System().renderOffline(1);
          },
          5);
      REQUIRE(yse_synth_get_num_voices(syn) == 8);
    }

    YseMidiFile* mf = yse_midi_file_create();
    REQUIRE(mf != nullptr);
    REQUIRE(yse_midi_file_load(
                mf, (std::string(YSE_TEST_FIXTURES_DIR) + "/test_type0.mid").c_str()) == YSE_OK);
    yse_midi_file_connect_synth(mf, syn);
    yse_midi_file_connect_synth(mf, syn); // already connected -> no-op (idempotent)
    yse_midi_file_play(mf);

    // One update() drains the file into the MIDI manager's audio-thread list;
    // then render blocks until both note events land (or a generous cap — the
    // fixture's note-off is half a second in).
    YSE::System().update();
    for (int i = 0; i < 4000 && g_noteLog.size() < 2; ++i)
      YSE::System().renderOffline(1);

    yse_midi_file_disconnect_synth(mf, syn);
    yse_midi_file_disconnect_synth(mf, syn); // disconnect when not connected: safe

    // Null-safety matrix: any NULL handle / NULL synth combination is a no-op.
    yse_midi_file_connect_synth(nullptr, syn);
    yse_midi_file_connect_synth(mf, nullptr);
    yse_midi_file_connect_synth(nullptr, nullptr);
    yse_midi_file_disconnect_synth(nullptr, syn);
    yse_midi_file_disconnect_synth(mf, nullptr);

    yse_sound_stop(snd);
    YSE::System().renderOffline(8);

    yse_midi_file_destroy(mf);
    yse_sound_destroy(snd); // sound must go before the synth it renders
    yse_synth_destroy(syn);
    drain();
    YSE::System().close();

    REQUIRE(g_noteLog.size() == 2);
    CHECK(g_noteLog[0].on == true);
    CHECK(g_noteLog[0].note == 60);
    CHECK(g_noteLog[1].on == false);
    CHECK(g_noteLog[1].note == 60);
  }

#if YSE_ENABLE_MIDI_DEVICE

  // ─── MIDI device -> synth ──────────────────────────────────────────────────

  TEST_CASE("midisynth: device MIDI note on/off is routed into a connected synth") {
    YSE::System().close();
    if (!YSE::System().initOffline()) return;
    g_noteLog.clear();

    YSE::SYNTH::sineVoice proto;
    proto.attack(0.005f).release(0.05f);
    {
      YSE::synth syn;
      syn.create().addVoices(proto, 8);
      syn.onNoteEvent(logNote);
      {
        YSE::sound snd;
        snd.create(syn);
        REQUIRE(bringReady(syn, 8));
        snd.play();

        YSE::midiIn in; // no real port opened — dispatch() is driven directly
        in.connect(syn); // omni

        const unsigned char noteOn[3] = {0x90, 60, 100}; // ch 1 note-on
        MidiInDispatchTester::dispatch(in, 0.0, noteOn, 3);
        YSE::System().update();
        for (int i = 0; i < 8; ++i)
          YSE::System().renderOffline(1);

        const unsigned char noteOff[3] = {0x80, 60, 0}; // ch 1 note-off
        MidiInDispatchTester::dispatch(in, 0.0, noteOff, 3);
        for (int i = 0; i < 8; ++i)
          YSE::System().renderOffline(1);

        in.disconnect(syn);
        snd.stop();
        YSE::System().renderOffline(8);
      }
      drain();
    }
    drain();
    YSE::System().close();

    REQUIRE(g_noteLog.size() == 2);
    CHECK(g_noteLog[0].on == true);
    CHECK(g_noteLog[0].note == 60);
    CHECK(g_noteLog[1].on == false);
    CHECK(g_noteLog[1].note == 60);
  }

  TEST_CASE("midisynth: device channel filter drops messages on other channels") {
    YSE::System().close();
    if (!YSE::System().initOffline()) return;
    g_noteLog.clear();

    YSE::SYNTH::sineVoice proto;
    proto.attack(0.005f).release(0.05f);
    {
      YSE::synth syn;
      syn.create().addVoices(proto, 8);
      syn.onNoteEvent(logNote);
      {
        YSE::sound snd;
        snd.create(syn);
        REQUIRE(bringReady(syn, 8));
        snd.play();

        YSE::midiIn in;
        in.connect(syn, /*channelFilter*/ 2); // accept MIDI channel 2 only

        // Channel 1 (status nibble channel 0) — filtered out.
        const unsigned char ch1[3] = {0x90, 60, 100};
        MidiInDispatchTester::dispatch(in, 0.0, ch1, 3);
        YSE::System().update();
        for (int i = 0; i < 8; ++i)
          YSE::System().renderOffline(1);
        CHECK(g_noteLog.empty());

        // Channel 2 (status nibble channel 1) — accepted.
        const unsigned char ch2[3] = {0x91, 62, 100};
        MidiInDispatchTester::dispatch(in, 0.0, ch2, 3);
        for (int i = 0; i < 8; ++i)
          YSE::System().renderOffline(1);
        REQUIRE(g_noteLog.size() == 1);
        CHECK(g_noteLog[0].on == true);
        CHECK(g_noteLog[0].note == 62);

        in.disconnect(syn);
        snd.stop();
        YSE::System().renderOffline(8);
      }
      drain();
    }
    drain();
    YSE::System().close();
    CHECK(true);
  }

  // ─── C API surface: yse_midi_in_connect_synth / disconnect_synth (#371) ─────
  //
  // Mirrors the "device MIDI -> connected synth" wiring above, but drives the
  // connect / disconnect through the flat C ABI (yse_midi_in_* + yse_synth_*),
  // proving the C wrapper bridges the opaque YseSynth / YseMidiIn handles into
  // the engine's routing table and is null-safe. The note-delivery semantics
  // (channel offset, filter, normalization) are pinned by the engine-level
  // cases above and by test_midi_synth_routing.cpp; they are not reachable at
  // the C layer, because the opaque YseMidiIn hides the inner YSE::midiIn the
  // dispatch tester needs and no RtMidi port is available in CI.
  TEST_CASE("midisynth: C API routes a MIDI input device into a synth (#371)") {
    YSE::System().close();
    if (!YSE::System().initOffline()) return;

    YseSynth* syn = yse_synth_create();
    REQUIRE(syn != nullptr);
    YseMidiIn* in = yse_midi_in_create();
    REQUIRE(in != nullptr);

    // Connect omni, then re-connect to exercise the engine's idempotent
    // "already connected -> refresh channel filter" path, then disconnect.
    yse_midi_in_connect_synth(in, syn, 0);
    yse_midi_in_connect_synth(in, syn, 2); // update filter to MIDI channel 2
    yse_midi_in_disconnect_synth(in, syn);
    yse_midi_in_disconnect_synth(in, syn); // disconnect when not connected: safe

    // Null-safety matrix: any NULL handle / NULL synth combination is a no-op.
    yse_midi_in_connect_synth(nullptr, syn, 0);
    yse_midi_in_connect_synth(in, nullptr, 0);
    yse_midi_in_connect_synth(nullptr, nullptr, 5);
    yse_midi_in_disconnect_synth(nullptr, syn);
    yse_midi_in_disconnect_synth(in, nullptr);

    // Destroy the port before the synth (the port holds the routing pointer).
    yse_midi_in_destroy(in);
    yse_synth_destroy(syn);

    drain();
    YSE::System().close();
    CHECK(true);
  }

#endif // YSE_ENABLE_MIDI_DEVICE

} // TEST_SUITE("midisynth")
