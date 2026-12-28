// End-to-end tests for the generative player driving a synth (issue #156).
//
// #156 reconnects YSE::player to a YSE::synth: player.create(synth&) registers
// the player with the engine and every note it generates is routed through the
// synth's public note API (its lock-free inbox), exactly as MIDI input is
// routed in #155. Two layers are covered here:
//
//   * A cheap, engine-free guard test (TEST_SUITE "music") for the
//     use-before-create null-safety (#156 / #268): calling player methods on a
//     default-constructed player must log and no-op, never dereference a null
//     implementation.
//
//   * Full end-to-end tests (TEST_SUITE "playersynth") that drive the whole
//     path offline: player -> synth inbox -> voice allocator -> aggregate render
//     -> master output. They assert the notes the synth actually received (via
//     an onNoteEvent log) are scale-constrained, that audio is rendered, and
//     that stop() halts generation.
//
// ISOLATION: like the "midisynth" / "synthlifecycle" suites, the playersynth
// cases run as a dedicated ctest process (excluded from the combined run)
// because they call System::close(), which permanently stops the global thread
// pools, and because constructing the synth + sound managers can expose the
// pre-existing SOUND/CHANNEL static-teardown fragility (issue #298) at exit.
// initOffline() needs no audio hardware, so they run in CI; if it returns false
// on some host the case bails out and doctest counts it as a pass.

#include <doctest/doctest.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <new>
#include <memory>
#include <thread>
#include <vector>

#include "support/inflight_delete.hpp"
#include "support/timer_pacing.hpp"
#include "yse.hpp"
#include "channel/channelInterface.hpp"
#include "sound/soundInterface.hpp"
#include "synth/sineVoice.hpp"
#include "synth/synthInterface.hpp"
#include "music/scale/scaleInterface.hpp"
#include "music/motif/motifInterface.hpp"
#include "music/pNote.hpp"
#include "player/playerInterface.hpp"
#include "player/playerMessage.h"
#include "player/playerManager.h"
#include "synth/synthManager.h"
#include "internal/time.h"

namespace {

  // onNoteEvent is a captureless function pointer, so it logs into this
  // process-static buffer. The offline render loop is single-threaded (the test
  // thread also drives the "audio" render), so no synchronisation is needed.
  struct NoteLogEntry {
    bool on;
    int note;
  };
  std::vector<NoteLogEntry> g_noteLog;

  void logNote(bool on, float* noteNumber, float* /*velocity*/) {
    g_noteLog.push_back({on, static_cast<int>(std::lround(*noteNumber))});
  }

  // Pitch classes of a C-major scale (C D E F G A B). A pitch is in-scale iff
  // its pitch class (note % 12) is set here — octave-invariant, so it holds for
  // every octave the player's octave-replicated scale can land on.
  bool inCMajor(int note) {
    static const bool pc[12] = {true,  false, true,  false, true,  true,
                                false, true,  false, true,  false, true};
    return pc[((note % 12) + 12) % 12];
  }

  // Bring a synth attached to a sound up to OBJECT_READY (voice cloning is async
  // on the slow pool). Returns true once its voices are allocated. The budget is
  // counted in reference-timer ticks rather than milliseconds (issue #753), so it
  // stretches with machine load instead of asserting the machine kept up.
  bool bringReady(YSE::synth& syn, int expectedVoices) {
    return TestHelpers::pacedPump(
        2000, [&syn, expectedVoices] { return syn.getNumVoices() == expectedVoices; },
        [] {
          YSE::System().update();
          YSE::System().renderOffline(1);
        },
        5);
  }

  // Advance the engine `blocks` blocks, returning the peak master output level
  // seen across them. Drives System().update() each block so the gated managers
  // (scale / motif drain, synth lifecycle) tick alongside the every-block
  // player generation and synth render.
  float run(int blocks) {
    float peak = 0.f;
    for (int i = 0; i < blocks; ++i) {
      YSE::System().update();
      YSE::System().renderOffline(1);
      peak = std::max(peak, YSE::ChannelMaster().getPeakLinearPost());
    }
    return peak;
  }

  // Drain the engine so released impls are fully deleted before teardown. The
  // window is counted in reference-timer ticks rather than milliseconds
  // (issue #753).
  void drain(int ticks = 500) {
    TestHelpers::pacedPump(
        ticks, [] { return false; },
        [] {
          YSE::System().update();
          YSE::System().renderOffline(1);
        },
        2);
  }

  // Every note-on logged so far is a member of the C-major scale.
  void checkAllNotesInScale() {
    for (const auto& e : g_noteLog) {
      if (e.on) {
        CHECK(inCMajor(e.note));
      }
    }
  }

  void addCMajor(YSE::scale& sc) {
    for (const float pitch : {60.f, 62.f, 64.f, 65.f, 67.f, 69.f, 71.f})
      sc.add(pitch, 12.f);
  }

  bool anyNoteOn() {
    for (const auto& e : g_noteLog)
      if (e.on) return true;
    return false;
  }

} // namespace

// ─── use-before-create guard (no engine) ─────────────────────────────────────

TEST_SUITE("music") {

  TEST_CASE("player: methods before create() log and no-op instead of null-deref (#156/#268)") {
    // A default-constructed player has no implementation. Every public method
    // must guard against the null pimpl rather than dereferencing it — the exact
    // crash issue #268 tracked once yse_player_create() started handing these to
    // bindings. None of the calls below may crash; play state stays false.
    YSE::player p;
    CHECK(p.isPlaying() == false);

    p.play();
    CHECK(p.isPlaying() == false); // play() before create() is a no-op

    p.stop();
    p.setMinimumPitch(48.f);
    p.setMaximumPitch(72.f);
    p.setMinimumVelocity(0.3f);
    p.setMaximumVelocity(0.8f);
    p.setMinimumGap(0.1f);
    p.setMaximumGap(0.2f);
    p.setMinimumLength(0.1f);
    p.setMaximumLength(0.3f);
    p.setVoices(4);
    p.playMotifs(0.5f);
    p.playPartialMotifs(0.5f);
    p.fitMotifsToScale(1.f);

    CHECK(p.isPlaying() == false);
    CHECK(true); // reached here without dereferencing a null implementation
  }

  TEST_CASE("player concurrency: a release marked during an in-flight delete job "
            "is still reclaimed (issue #992)") {
    // PLAYER::Manager().update() cleared its delete request even when the
    // previous delete job was still running, and that job may already have
    // walked past the impl the request was for — which then stayed in the
    // canonical list, so the settle below could not succeed. Staging: see
    // support/inflight_delete.hpp. The slow pool is live from process start,
    // so no engine session is needed; the synth is only the players' target
    // and is never created, since no player here plays.
    //
    // A smaller bulk than the other managers' cases: every player impl
    // preallocates its note / motif / voice pools (issue #195), which makes
    // each one both large and slow to destroy.
    constexpr int kBulk = 200;
    constexpr int kRounds = 5;
    auto& mgr = YSE::PLAYER::Manager();
    auto tick = [&mgr] { mgr.update(0.01f); };
    YSE::synth instrument;

    for (int round = 0; round < kRounds; ++round) {
      const std::size_t before = mgr.implementationCount();

      std::vector<std::unique_ptr<YSE::player>> bulk;
      bulk.reserve(kBulk);
      for (int i = 0; i < kBulk; ++i) {
        bulk.push_back(std::make_unique<YSE::player>());
        bulk.back()->create(instrument);
      }
      auto x = std::make_unique<YSE::player>(); // last: heads the canonical list
      x->create(instrument);
      tick(); // drains the inbox: every impl is in the working list

      REQUIRE(TestHelpers::releaseDuringInFlightDelete(
          tick, [&] { bulk.clear(); }, [&] { x.reset(); }));

      const bool reclaimed = TestHelpers::pacedPump(
          5000, [&mgr, before] { return mgr.implementationCount() <= before; }, tick, 2);
      CHECK_MESSAGE(reclaimed, "round " << round << " stranded a released player impl");
      if (!reclaimed) break;
    }
  }

} // TEST_SUITE("music")

// ─── end-to-end player -> synth -> sound (offline engine) ─────────────────────

TEST_SUITE("playersynth") {

  TEST_CASE("playersynth: player + scale drives in-scale notes into a synth and renders audio") {
    YSE::System().close();
    if (!YSE::System().initOffline()) return;
    g_noteLog.clear();

    // Reference sine voice — declared first so it outlives the synth (§9 order).
    YSE::SYNTH::sineVoice proto;
    proto.attack(0.004f).decay(0.01f).sustain(0.8f).release(0.05f);
    {
      YSE::synth syn;
      syn.create().addVoices(proto, 16);
      syn.onNoteEvent(logNote); // capture every note the player sends the synth
      {
        YSE::sound snd;
        snd.create(syn);
        REQUIRE(bringReady(syn, 16));
        snd.play();

        // A C-major scale: every pitch the player generates is snapped to it, so
        // every note the synth receives must be in-scale.
        YSE::scale sc;
        sc.add(60.f, 12.f); // C
        sc.add(62.f, 12.f); // D
        sc.add(64.f, 12.f); // E
        sc.add(65.f, 12.f); // F
        sc.add(67.f, 12.f); // G
        sc.add(69.f, 12.f); // A
        sc.add(71.f, 12.f); // B

        YSE::player pl;
        pl.create(syn);
        pl.setScale(sc);
        pl.setMinimumPitch(48.f);
        pl.setMaximumPitch(84.f);
        pl.setMinimumVelocity(0.4f);
        pl.setMaximumVelocity(0.9f);
        pl.setMinimumGap(0.f);
        pl.setMaximumGap(0.f);
        pl.setMinimumLength(0.02f);
        pl.setMaximumLength(0.06f);
        pl.setVoices(4);

        // Drain the scale + player-config messages into their impls before we
        // start generating (both are drained on the audio thread).
        run(20);
        pl.play();

        // Generate a stream of notes and render them.
        const float peak = run(3000);

        // 1. play() actually produced notes on the synth.
        REQUIRE(anyNoteOn());
        // 2. every generated note the synth received is in the scale.
        checkAllNotesInScale();
        // 3. the synth rendered audio in response.
        CHECK(peak > 1e-3f);

        // 4. stop() halts generation: no NEW note-ons after it settles.
        pl.stop();
        run(300); // let outstanding notes finish (note-offs only)
        const std::size_t mark = g_noteLog.size();
        run(600);
        std::size_t noteOnsAfterStop = 0;
        for (std::size_t k = mark; k < g_noteLog.size(); ++k)
          if (g_noteLog[k].on) ++noteOnsAfterStop;
        CHECK(noteOnsAfterStop == 0);

        snd.stop();
        YSE::System().renderOffline(8);
      } // sound destroyed first
      drain();
    } // synth destroyed after its sound
    drain();
    YSE::System().close();
  }

  TEST_CASE("playersynth: player + motif generates scale-quantised notes into a synth") {
    YSE::System().close();
    if (!YSE::System().initOffline()) return;
    g_noteLog.clear();

    YSE::SYNTH::sineVoice proto;
    proto.attack(0.004f).decay(0.01f).sustain(0.8f).release(0.05f);
    {
      YSE::synth syn;
      syn.create().addVoices(proto, 16);
      syn.onNoteEvent(logNote);
      {
        YSE::sound snd;
        snd.create(syn);
        REQUIRE(bringReady(syn, 16));
        snd.play();

        YSE::scale sc;
        sc.add(60.f, 12.f);
        sc.add(62.f, 12.f);
        sc.add(64.f, 12.f);
        sc.add(65.f, 12.f);
        sc.add(67.f, 12.f);
        sc.add(69.f, 12.f);
        sc.add(71.f, 12.f);

        // A short motif. Its Eb (63) is deliberately out of C-major; with
        // fitMotifsToScale(1) every emitted motif note is snapped to the scale,
        // so the synth still only ever sees in-scale pitches.
        YSE::motif mot;
        mot.add(YSE::MUSIC::pNote(0.00f, 60.f, 0.8f, 0.05f));
        mot.add(YSE::MUSIC::pNote(0.05f, 63.f, 0.8f, 0.05f));
        mot.add(YSE::MUSIC::pNote(0.10f, 67.f, 0.8f, 0.05f));
        mot.add(YSE::MUSIC::pNote(0.15f, 72.f, 0.8f, 0.05f));
        mot.setLength();

        YSE::player pl;
        pl.create(syn);
        pl.setScale(sc);
        pl.setMinimumPitch(48.f);
        pl.setMaximumPitch(84.f);
        pl.setMinimumVelocity(0.4f);
        pl.setMaximumVelocity(0.9f);
        pl.setMinimumGap(0.f);
        pl.setMaximumGap(0.f);
        pl.setMinimumLength(0.03f);
        pl.setMaximumLength(0.08f);
        pl.setVoices(2);
        pl.addMotif(mot, 4);
        pl.playMotifs(0.9f); // almost always draw from the motif
        pl.fitMotifsToScale(1.f); // snap every motif note to the scale

        // Warm-up: drain the scale, motif and player-config messages into their
        // impls before generation starts, so the motif is populated before the
        // player ever draws from it.
        run(40);
        pl.play();

        run(2500);

        REQUIRE(anyNoteOn());
        checkAllNotesInScale();

        pl.stop();
        run(200);
        snd.stop();
        YSE::System().renderOffline(8);
      }
      drain();
    }
    drain();
    YSE::System().close();
  }

  // Issue #1181. A destroyed player's impl lingers in PLAYER::Manager() until
  // its retirement tick, which flushes note-offs for every note still sounding.
  // That flush used to go through the raw YSE::synth* captured at create(), so
  // a synth destroyed right after the player — before the audio thread ran the
  // tick — was dereferenced after it was freed. ASan reports this one as a
  // heap-use-after-free.
  TEST_CASE("playersynth: destroying the synth right after a sounding player is safe (#1181)") {
    YSE::System().close();
    if (!YSE::System().initOffline()) return;
    g_noteLog.clear();

    YSE::SYNTH::sineVoice proto;
    proto.attack(0.004f).decay(0.01f).sustain(0.8f).release(0.05f);
    auto syn = std::make_unique<YSE::synth>();
    syn->create().addVoices(proto, 8);
    syn->onNoteEvent(logNote);
    auto pl = std::make_unique<YSE::player>();
    {
      YSE::sound snd;
      snd.create(*syn);
      REQUIRE(bringReady(*syn, 8));
      snd.play();

      pl->create(*syn);
      pl->setMinimumGap(0.f);
      pl->setMaximumGap(0.f);
      // Notes far longer than the test, so they are all still sounding (and
      // owed a note-off) when the player goes.
      pl->setMinimumLength(1000.f);
      pl->setMaximumLength(1000.f);
      pl->setVoices(4);
      run(20);
      pl->play();
      run(50);
      REQUIRE(anyNoteOn()); // the synth received the player's notes

      snd.stop();
      YSE::System().renderOffline(8);
    } // the sound goes first, per the synth's own lifetime contract
    drain();

    // Back to back on the control thread, no block rendered in between.
    pl.reset();
    syn.reset();

    run(20); // the player's retirement tick runs here
    drain();
    YSE::System().close();
    CHECK(true); // reached here without touching the freed synth
  }

  // Issue #1181, second path: the player and synth are destroyed and the
  // session is closed before any block renders. The retired player impl
  // survives close() in the process-wide manager and runs its retirement tick
  // in the first render of the next session. The synth lives in storage that
  // is scribbled after its destructor, so a read through the stale pointer
  // faults in every build, not only under ASan.
  TEST_CASE("playersynth: a player retired across close() never touches its freed synth (#1181)") {
    YSE::System().close();
    if (!YSE::System().initOffline()) return;

    const std::size_t playersBefore = YSE::PLAYER::Manager().implementationCount();
    const std::size_t synthsBefore = YSE::SYNTH::Manager().implementationCount();

    YSE::SYNTH::sineVoice proto;
    alignas(YSE::synth) static unsigned char storage[sizeof(YSE::synth)];
    auto* syn = new (storage) YSE::synth();
    syn->create().addVoices(proto, 4);
    {
      YSE::player pl;
      pl.create(*syn);
      pl.setMinimumGap(0.f);
      pl.setMaximumGap(0.f);
      pl.setMinimumLength(1000.f);
      pl.setMaximumLength(1000.f);
      pl.setVoices(4);
      run(5);
      pl.play();
      run(5); // the player now holds sounding notes
    } // player destroyed
    syn->~interfaceObject(); // YSE::synth is an alias of SYNTH::interfaceObject
    std::memset(storage, 0xA5, sizeof(storage));
    YSE::System().close(); // no block rendered since the player went

    if (!YSE::System().initOffline()) return;
    run(20); // the retired player's tick runs in this session

    // Nothing is leaked: both the player impl and the synth impl it fed are
    // reclaimed once the player has retired.
    const bool reclaimed = TestHelpers::pacedPump(
        2000,
        [playersBefore, synthsBefore] {
          return YSE::PLAYER::Manager().implementationCount() <= playersBefore &&
                 YSE::SYNTH::Manager().implementationCount() <= synthsBefore;
        },
        [] {
          YSE::System().update();
          YSE::System().renderOffline(1);
        },
        2);
    CHECK(reclaimed);
    YSE::System().close();
  }

  // Issue #1566. The player stored a pointer into the scale's and the motif's
  // implementation, which the engine deleted once the host destroyed the scale or
  // the motif: the player read freed memory for its next note. ASan reports that.
  // The decoys make a plain build fail too: they are created right after, so they
  // get that memory, with pitches the player must not play.
  TEST_CASE("playersynth: a player goes on with a scale the host has destroyed (#1566)") {
    YSE::System().close();
    if (!YSE::System().initOffline()) return;
    g_noteLog.clear();

    YSE::SYNTH::sineVoice proto;
    {
      YSE::synth syn;
      syn.create().addVoices(proto, 16);
      syn.onNoteEvent(logNote);
      {
        YSE::sound snd;
        snd.create(syn);
        REQUIRE(bringReady(syn, 16));
        snd.play();

        YSE::player pl;
        pl.create(syn);
        pl.setMinimumGap(0.f).setMaximumGap(0.f);
        pl.setMinimumLength(0.01f).setMaximumLength(0.02f);
        bool faded = false;
        SUBCASE("before a block has been rendered") {
          YSE::scale sc;
          addCMajor(sc);
          pl.setScale(sc);
        }
        SUBCASE("while the player plays and no engine update has followed") {
          {
            YSE::scale sc;
            addCMajor(sc);
            pl.setScale(sc);
            pl.play();
          }
          YSE::System().renderOffline(200); // the player has its pitches at once
        }
        SUBCASE("while the player uses it") {
          YSE::scale sc;
          addCMajor(sc);
          pl.setScale(sc);
          run(5);
        }
        SUBCASE("while the player fades to it") {
          YSE::scale first;
          YSE::scale second;
          addCMajor(first);
          addCMajor(second);
          pl.setScale(first);
          pl.setScale(second, 2.f);
          run(5);
          faded = true;
        }
        std::vector<std::unique_ptr<YSE::scale>> decoys;
        for (int i = 0; i < 8; ++i) {
          run(2);
          decoys.push_back(std::make_unique<YSE::scale>());
          decoys.back()->add(66.f, 12.f); // F sharp only
        }
        pl.play();
        run(faded ? 1500 : 500); // the fade takes 690 blocks

        CHECK(anyNoteOn());
        checkAllNotesInScale();
        snd.stop();
        YSE::System().renderOffline(8);
      }
      drain(100);
    }
    drain(100);
    YSE::System().close();
  }

  TEST_CASE("playersynth: a player goes on with a motif the host has destroyed (#1566)") {
    YSE::System().close();
    if (!YSE::System().initOffline()) return;
    g_noteLog.clear();

    YSE::SYNTH::sineVoice proto;
    {
      YSE::synth syn;
      syn.create().addVoices(proto, 16);
      syn.onNoteEvent(logNote);
      {
        YSE::sound snd;
        snd.create(syn);
        REQUIRE(bringReady(syn, 16));
        snd.play();

        YSE::player pl;
        pl.create(syn);
        pl.setMinimumGap(0.f).setMaximumGap(0.f);
        pl.setMinimumLength(0.01f).setMaximumLength(0.02f);
        pl.playMotifs(1.f); // motifs only
        {
          // Two notes a fifth apart, the first of them always a C.
          YSE::scale firstPitch;
          firstPitch.add(60.f, 12.f);
          YSE::motif mot;
          mot.add(YSE::MUSIC::pNote(0.00f, 62.f, 0.8f, 0.01f));
          mot.add(YSE::MUSIC::pNote(0.01f, 69.f, 0.8f, 0.01f));
          mot.setLength().setFirstPitch(firstPitch);
          pl.addMotif(mot);
          SUBCASE("before a block has been rendered") {}
          SUBCASE("while the player uses it") {
            run(5);
          }
          SUBCASE("while the player plays and no engine update has followed") {
            pl.play();
            YSE::System().renderOffline(200); // the player has its notes at once
          }
        }
        std::vector<std::unique_ptr<YSE::scale>> decoyScales;
        std::vector<std::unique_ptr<YSE::motif>> decoyMotifs;
        for (int i = 0; i < 8; ++i) {
          run(2);
          decoyScales.push_back(std::make_unique<YSE::scale>());
          decoyScales.back()->add(66.f, 12.f);
          decoyMotifs.push_back(std::make_unique<YSE::motif>());
          decoyMotifs.back()->add(YSE::MUSIC::pNote(0.f, 66.f, 0.8f, 0.01f)).setLength();
        }
        pl.play();
        run(500);

        int c = 0;
        int g = 0;
        int other = 0;
        for (const auto& e : g_noteLog) {
          if (!e.on) continue;
          const int pitchClass = e.note % 12;
          ++(pitchClass == 0 ? c : pitchClass == 7 ? g : other);
        }
        CHECK(c > 0);
        CHECK(g > 0);
        CHECK(other == 0);
        snd.stop();
        YSE::System().renderOffline(8);
      }
      drain(100);
    }
    drain(100);
    YSE::System().close();
  }

  // Issue #1566. The host's thread added a new scale or motif to the list that the
  // audio thread walked and erased from at that moment. TSan reports the race; in
  // any other build the audio thread could take out the new one instead of the old
  // one, and the next call on it, or its destructor, crashed.
  TEST_CASE("playersynth: scales and motifs are replaced while the engine renders (#1566)") {
    YSE::System().close();
    if (!YSE::System().initOffline()) return;

    YSE::SYNTH::sineVoice proto;
    {
      YSE::synth syn;
      syn.create().addVoices(proto, 4);
      YSE::player pl;
      pl.create(syn);
      pl.setMinimumGap(0.f).setMaximumGap(0.f);
      pl.setMinimumLength(0.01f).setMaximumLength(0.01f);
      pl.playMotifs(0.5f).play();

      std::atomic<bool> stop{false};
      std::thread renderer([&stop] {
        while (!stop.load(std::memory_order_acquire)) {
          YSE::System().renderOffline(1);
          std::this_thread::yield();
        }
      });

      std::unique_ptr<YSE::scale> sc;
      std::unique_ptr<YSE::motif> mot;
      for (int i = 0; i < 2000; ++i) {
        auto nextScale = std::make_unique<YSE::scale>();
        nextScale->add(60.f, 0.f).add(64.f, 0.f);
        pl.setScale(*nextScale, i % 3 == 0 ? 0.01f : 0.f);

        auto nextMotif = std::make_unique<YSE::motif>();
        nextMotif->add(YSE::MUSIC::pNote(0.f, 60.f, 0.8f, 0.01f)).setLength();
        nextMotif->setFirstPitch(*nextScale);
        pl.addMotif(*nextMotif);
        if (mot != nullptr) pl.removeMotif(*mot);

        sc = std::move(nextScale);
        mot = std::move(nextMotif);
        YSE::System().update();
      }
      stop.store(true, std::memory_order_release);
      renderer.join();
      CHECK(sc->size() == 2u);
      CHECK(mot->size() == 1u);
    }
    drain(100);
    YSE::System().close();
  }

  // Issue #1567. A player given fitMotifsToScale() but no scale went through a
  // pointer that was never set, and one that picked a motif without notes read the
  // first note of it. Both crashed on the audio thread.
  TEST_CASE("playersynth: a player without a scale or with an empty motif plays on (#1567)") {
    YSE::System().close();
    if (!YSE::System().initOffline()) return;
    g_noteLog.clear();

    YSE::SYNTH::sineVoice proto;
    {
      YSE::synth syn;
      syn.create().addVoices(proto, 16);
      syn.onNoteEvent(logNote);
      {
        YSE::sound snd;
        snd.create(syn);
        REQUIRE(bringReady(syn, 16));
        snd.play();

        // Two notes a fifth apart, the first of them always a C.
        YSE::scale firstPitch;
        firstPitch.add(60.f, 12.f);
        YSE::motif filled;
        filled.add(YSE::MUSIC::pNote(0.00f, 60.f, 0.8f, 0.01f));
        filled.add(YSE::MUSIC::pNote(0.01f, 67.f, 0.8f, 0.01f));
        filled.setLength().setFirstPitch(firstPitch);
        YSE::motif empty;

        YSE::player pl;
        pl.create(syn);
        pl.setMinimumGap(0.f).setMaximumGap(0.f);
        pl.setMinimumLength(0.01f).setMaximumLength(0.01f);
        pl.playMotifs(1.f); // motifs only

        // The notes logged since the last call, by pitch class.
        struct counts {
          int c = 0;
          int g = 0;
          int other = 0;
        };
        const auto heard = [] {
          counts n;
          for (const auto& e : g_noteLog) {
            if (!e.on) continue;
            const int pitchClass = e.note % 12;
            ++(pitchClass == 0 ? n.c : pitchClass == 7 ? n.g : n.other);
          }
          g_noteLog.clear();
          return n;
        };

        SUBCASE("fitMotifsToScale() without a scale leaves the notes as they are") {
          pl.addMotif(filled);
          pl.fitMotifsToScale(1.f).play();
          run(500);
          const counts n = heard();
          CHECK(n.c > 0);
          CHECK(n.g > 0);
          CHECK(n.other == 0);
        }
        SUBCASE("with only an empty motif it plays random notes") {
          SUBCASE("whole motifs") {}
          SUBCASE("partial motifs") {
            pl.playPartialMotifs(1.f);
          }
          pl.addMotif(empty);
          pl.play();
          run(500);
          CHECK(heard().other > 0);
        }
        SUBCASE("an empty motif is skipped, whatever its weight") {
          pl.addMotif(empty, 100);
          SUBCASE("beside one with a weight") {
            pl.addMotif(filled, 1);
          }
          SUBCASE("beside one with a weight, partial motifs") {
            pl.playPartialMotifs(1.f);
            pl.addMotif(filled, 1);
          }
          SUBCASE("beside one without a weight") {
            pl.addMotif(filled, 0);
          }
          pl.play();
          run(500);
          const counts n = heard();
          CHECK(n.c > 0);
          CHECK(n.other == 0);
        }
        SUBCASE("a motif cleared and filled again while the player has it") {
          pl.addMotif(filled);
          pl.play();
          run(100);
          CHECK(heard().other == 0);

          filled.clear();
          run(20); // what it had started is over
          heard();
          run(500);
          CHECK(heard().other > 0); // random notes

          filled.add(YSE::MUSIC::pNote(0.f, 60.f, 0.8f, 0.01f)).setLength();
          run(20);
          heard();
          run(100);
          const counts n = heard();
          CHECK(n.c > 0);
          CHECK(n.g + n.other == 0);
        }
        snd.stop();
        YSE::System().renderOffline(8);
      }
      drain(100);
    }
    drain(100);
    YSE::System().close();
  }

  // Issue #1568. The player added the block's time to a motif's time twice, so a
  // motif played at twice the speed it was written at.
  TEST_CASE("playersynth: a motif plays at the speed it was written at (#1568)") {
    YSE::System().close();
    if (!YSE::System().initOffline()) return;
    g_noteLog.clear();

    YSE::SYNTH::sineVoice proto;
    {
      YSE::synth syn;
      syn.create().addVoices(proto, 16);
      syn.onNoteEvent(logNote);
      {
        YSE::sound snd;
        snd.create(syn);
        REQUIRE(bringReady(syn, 16));
        snd.play();

        // Four notes half a second apart. The motif ends with the last one, 0.1
        // seconds after that started.
        YSE::motif mot;
        for (int i = 0; i < 4; ++i)
          mot.add(YSE::MUSIC::pNote(static_cast<float>(i) * 0.5f, 60.f, 0.8f, 0.1f));
        mot.setLength();
        CHECK(mot.getLength() == doctest::Approx(1.6f));

        YSE::player pl;
        pl.create(syn);
        pl.setMinimumGap(0.f).setMaximumGap(0.f);
        pl.playMotifs(1.f); // motifs only
        bool partial = false;
        SUBCASE("whole motifs") {}
        SUBCASE("partial motifs") {
          pl.playPartialMotifs(1.f);
          partial = true;
        }
        pl.addMotif(mot).play();

        // When each note starts, in seconds of rendered audio.
        const double block = static_cast<double>(YSE::STANDARD_BUFFERSIZE) /
                             static_cast<double>(YSE::System().getSampleRate());
        const int blocks = static_cast<int>(5.0 / block);
        std::vector<double> starts;
        for (int i = 0; i < blocks; ++i) {
          g_noteLog.clear();
          run(1);
          for (const auto& e : g_noteLog)
            if (e.on) starts.push_back(i * block);
        }

        // A note starts with a block, so each time can be one block off.
        const double slack = 2.0 * block;
        REQUIRE(starts.size() >= 8u);
        for (std::size_t i = 1; i < starts.size(); ++i) {
          const double gap = starts[i] - starts[i - 1];
          CAPTURE(i);
          CAPTURE(gap);
          // To the next note of the motif, or from its last note to the next motif.
          const bool nextNote = std::abs(gap - 0.5) <= slack;
          const bool nextMotif = std::abs(gap - 0.1) <= slack;
          if (partial)
            CHECK((nextNote || nextMotif));
          else
            CHECK((i % 4 == 0 ? nextMotif : nextNote));
        }
        snd.stop();
        YSE::System().renderOffline(8);
      }
      drain(100);
    }
    drain(100);
    YSE::System().close();
  }

} // TEST_SUITE("playersynth")
