// Golden-file tests for the SFZ parser + region model (issue #173).
//
// The region-resolution golden tables are the PRIMARY contract (spec §5/§14):
// "for note N, velocity V, hit#, which region SET sounds?". Expected sets are
// keyed by (note, velocity, hit#) and validated against sfizz's documented
// layering behaviour. The fixtures use sample=*silence for the mapping cases
// so the tables are exact and need no audio device; the de-dup fixture uses
// the real test_mono_44100.wav.
//
// No engine init and no audio device: parsing and resolution are pure offline
// functions over an immutable table.

#include <doctest/doctest.h>

#include <algorithm>
#include <string>
#include <vector>

#include "dsp/sfzModel.hpp"

#ifndef YSE_TEST_FIXTURES_DIR
#define YSE_TEST_FIXTURES_DIR "../../Tests/support/fixtures"
#endif

using namespace YSE::DSP;

namespace {

  std::string fixturesDir() {
    return std::string(YSE_TEST_FIXTURES_DIR);
  }

  sfzInstrument loadFixture(const char* name) {
    return loadSFZ(fixturesDir() + "/" + name);
  }

  // Resolve a layer set and return it as a sorted vector of region indices.
  // The default trigger is the note-on, the default keyboard the instrument's own.
  std::vector<int> layers(const sfzInstrument& inst, int note, int vel, int hit = 0,
                          float random = 0.0f, int trigger = SFZ_TRIGGER_ATTACK) {
    int out[YSE_MAX_REGION_LAYERS];
    int n = resolveLayers(inst, note, vel, hit, random, inst.initialKeys, nullptr, trigger, out);
    return std::vector<int>(out, out + n);
  }

  // Press key `note`, with another note held or not, and resolve the note's layers.
  std::vector<int> press(const sfzInstrument& inst, sfzKeyState& keys, int note,
                         bool legato = false) {
    const sfzKeyState seen = pressKey(inst, keys, note, legato);
    int out[YSE_MAX_REGION_LAYERS];
    int n = resolveLayers(inst, note, 100, 0, 0.0f, seen, nullptr, SFZ_TRIGGER_ATTACK, out);
    return std::vector<int>(out, out + n);
  }

} // namespace

TEST_SUITE("dsp") {

  // ─── one region ──────────────────────────────────────────────────────────

  TEST_CASE("sfz: minimal one-region instrument maps every key/velocity") {
    sfzInstrument inst = loadFixture("sfz_one_region.sfz");
    REQUIRE(inst.valid);
    REQUIRE(inst.regions.size() == 1);
    CHECK(inst.regions[0].pitchKeycenter == 60);
    CHECK(inst.regions[0].lokey == 0);
    CHECK(inst.regions[0].hikey == 127);

    CHECK(layers(inst, 0, 1) == std::vector<int>{0});
    CHECK(layers(inst, 60, 64) == std::vector<int>{0});
    CHECK(layers(inst, 127, 127) == std::vector<int>{0});
  }

  // ─── key split + group inheritance ────────────────────────────────────────

  TEST_CASE("sfz: key split inherits group opcodes and maps by key") {
    sfzInstrument inst = loadFixture("sfz_key_split.sfz");
    REQUIRE(inst.valid);
    REQUIRE(inst.regions.size() == 2);

    // group defaults inherited by both regions
    CHECK(inst.regions[0].loopMode == SFZ_LOOP_CONTINUOUS);
    CHECK(inst.regions[1].loopMode == SFZ_LOOP_CONTINUOUS);
    CHECK(inst.regions[0].egRelease == doctest::Approx(0.3f));
    CHECK(inst.defaultPath == "samples/");

    CHECK(inst.regions[0].lokey == 0);
    CHECK(inst.regions[0].hikey == 47);
    CHECK(inst.regions[1].lokey == 48);

    CHECK(layers(inst, 40, 64) == std::vector<int>{0}); // bass
    CHECK(layers(inst, 60, 64) == std::vector<int>{1}); // lead
    CHECK(layers(inst, 47, 1) == std::vector<int>{0}); // boundary inclusive
    CHECK(layers(inst, 48, 1) == std::vector<int>{1});
  }

  // ─── velocity split + global inheritance ──────────────────────────────────

  TEST_CASE("sfz: velocity layers select by velocity and inherit global") {
    sfzInstrument inst = loadFixture("sfz_velocity_split.sfz");
    REQUIRE(inst.regions.size() == 2);
    CHECK(inst.regions[0].pitchKeycenter == 60); // from <global>
    CHECK(inst.regions[1].pitchKeycenter == 60);

    CHECK(layers(inst, 60, 30) == std::vector<int>{0}); // soft
    CHECK(layers(inst, 60, 63) == std::vector<int>{0}); // boundary
    CHECK(layers(inst, 60, 64) == std::vector<int>{1}); // hard
    CHECK(layers(inst, 60, 127) == std::vector<int>{1});
  }

  // ─── four-level inheritance (global/master/group/region) ──────────────────

  TEST_CASE("sfz: <master> gives four-level inheritance, innermost wins") {
    sfzInstrument inst = loadFixture("sfz_master.sfz");
    REQUIRE(inst.regions.size() == 2);

    // region 0 inherits every level
    CHECK(inst.regions[0].egRelease == doctest::Approx(0.5f)); // <global>
    CHECK(inst.regions[0].volumeDb == doctest::Approx(-3.0f)); // <master>
    CHECK(inst.regions[0].pitchKeycenter == 48); // <master>
    CHECK(inst.regions[0].loopMode == SFZ_ONE_SHOT); // <group>

    // region 1 overrides the master volume with its own
    CHECK(inst.regions[1].volumeDb == doctest::Approx(-6.0f)); // <region> wins
    CHECK(inst.regions[1].pitchKeycenter == 48); // still inherited
    CHECK(inst.regions[1].egRelease == doctest::Approx(0.5f));
    CHECK(inst.regions[1].loopMode == SFZ_ONE_SHOT);
  }

  TEST_CASE("sfz: key replaces the inherited lokey, hikey and pitch_keycenter") {
    auto first = [](const std::string& text) {
      const sfzInstrument inst = parseSFZ(text, "");
      REQUIRE(inst.regions.size() == 1);
      return inst.regions[0];
    };
    auto checkKeys = [](const sfzRegion& r, int lokey, int hikey, int keycenter) {
      CHECK(r.lokey == lokey);
      CHECK(r.hikey == hikey);
      CHECK(r.pitchKeycenter == keycenter);
    };

    // From every outer header.
    checkKeys(first("<global> lokey=48\n<region> sample=*silence key=62\n"), 62, 62, 62);
    checkKeys(first("<global> lokey=48 <master> pitch_keycenter=50 <group> hikey=70\n"
                    "<region> sample=*silence key=62\n"),
              62, 62, 62);
    // A key that is itself inherited does the same to the headers outside it.
    checkKeys(first("<global> lokey=48 pitch_keycenter=50 <group> key=62\n"
                    "<region> sample=*silence\n"),
              62, 62, 62);

    // In the same header, or further in, the three refine key.
    checkKeys(first("<region> sample=*silence lokey=60 hikey=65 key=62 pitch_keycenter=61\n"), 60,
              65, 61);
    checkKeys(first("<global> key=62\n<region> sample=*silence hikey=70\n"), 62, 70, 62);
    checkKeys(first("<global> lokey=10 <group> key=62 lokey=60\n"
                    "<region> sample=*silence hikey=70\n"),
              60, 70, 62);

    // A malformed key replaces nothing.
    checkKeys(first("<global> lokey=48 hikey=70 pitch_keycenter=50\n"
                    "<region> sample=*silence key=nope\n"),
              48, 70, 50);
  }

  TEST_CASE("sfz: the spellings of one opcode merge as one, innermost wins") {
    const sfzInstrument inst = parseSFZ("<global> tune=10 polyphony_group=1\n"
                                        "<region> sample=*silence pitch=20 group=2\n"
                                        "<global> pitch=10 group=1\n"
                                        "<region> sample=*silence tune=20 polyphony_group=2\n",
                                        "");
    REQUIRE(inst.regions.size() == 2);
    for (const sfzRegion& r : inst.regions) {
      CHECK(r.tuneCents == doctest::Approx(20.0f));
      CHECK(r.chokeGroup == 2);
    }
  }

  // ─── round-robin + choke ──────────────────────────────────────────────────

  TEST_CASE("sfz: round-robin cycles samples on successive hits (keyed by hit#)") {
    sfzInstrument inst = loadFixture("sfz_hihat.sfz");
    REQUIRE(inst.regions.size() == 3);

    CHECK(inst.regions[0].seqLength == 2);
    CHECK(inst.regions[0].seqPosition == 1);
    CHECK(inst.regions[1].seqPosition == 2);

    // key 42 alternates the two closed-hat regions across hits
    CHECK(layers(inst, 42, 100, 0) == std::vector<int>{0});
    CHECK(layers(inst, 42, 100, 1) == std::vector<int>{1});
    CHECK(layers(inst, 42, 100, 2) == std::vector<int>{0});
    CHECK(layers(inst, 42, 100, 3) == std::vector<int>{1});

    // open hat is a separate region on key 46
    CHECK(layers(inst, 46, 100, 0) == std::vector<int>{2});
  }

  TEST_CASE("sfz: choke opcodes parse onto the region model") {
    sfzInstrument inst = loadFixture("sfz_hihat.sfz");
    REQUIRE(inst.regions.size() == 3);

    CHECK(inst.regions[0].chokeGroup == 1);
    CHECK(inst.regions[0].offBy == 2);
    CHECK(inst.regions[0].offMode == SFZ_OFF_FAST); // default

    CHECK(inst.regions[2].chokeGroup == 2);
    CHECK(inst.regions[2].offBy == 1);
    CHECK(inst.regions[2].loopMode == SFZ_ONE_SHOT);
  }

  // ─── velocity crossfades ──────────────────────────────────────────────────

  TEST_CASE("sfz: crossfaded layers overlap and parse xf opcodes") {
    sfzInstrument inst = loadFixture("sfz_crossfade.sfz");
    REQUIRE(inst.regions.size() == 2);

    CHECK(inst.regions[0].xfinLovel == 1);
    CHECK(inst.regions[0].xfinHivel == 20);
    CHECK(inst.regions[0].xfoutLovel == 60);
    CHECK(inst.regions[0].xfoutHivel == 80);
    CHECK(inst.regions[0].xfVelcurve == SFZ_CURVE_POWER); // default
    CHECK(inst.regions[1].xfVelcurve == SFZ_CURVE_GAIN);

    // overlap region: both layer
    CHECK(layers(inst, 60, 70) == std::vector<int>{0, 1});
    CHECK(layers(inst, 60, 30) == std::vector<int>{0});
    CHECK(layers(inst, 60, 120) == std::vector<int>{1});
  }

  // ─── overlapping layers below the bound ───────────────────────────────────

  TEST_CASE("sfz: all matching regions sound as layers (below the 4-layer bound)") {
    sfzInstrument inst = loadFixture("sfz_overlap.sfz");
    REQUIRE(inst.regions.size() == 3);
    CHECK_FALSE(inst.layerOverflowWarning);

    CHECK(layers(inst, 65, 64) == std::vector<int>{0, 1, 2}); // inside all three
    CHECK(layers(inst, 61, 64) == std::vector<int>{0, 1}); // outside region 2
  }

  // ─── random layers (issue #1470) ──────────────────────────────────────────

  TEST_CASE("sfz: lorand/hirand select one region by the note's random number") {
    sfzInstrument inst = parseSFZ("<group> lorand=0.0 hirand=0.5\n<region> sample=*silence\n"
                                  "<group> lorand=0.5 hirand=1.0\n<region> sample=*silence\n",
                                  "");
    REQUIRE(inst.regions.size() == 2);
    CHECK(inst.regions[0].hirand == doctest::Approx(0.5f));
    CHECK(inst.regions[1].lorand == doctest::Approx(0.5f));

    CHECK(layers(inst, 60, 64, 0, 0.0f) == std::vector<int>{0});
    CHECK(layers(inst, 60, 64, 0, 0.4999f) == std::vector<int>{0});
    CHECK(layers(inst, 60, 64, 0, 0.5f) == std::vector<int>{1}); // half-open
    CHECK(layers(inst, 60, 64, 0, 0.9999f) == std::vector<int>{1});
    CHECK(layers(inst, 60, 64, 0, 1.0f) == std::vector<int>{1}); // hirand=1 covers the top
  }

  TEST_CASE("sfz: random range defaults to always and survives malformed values") {
    sfzInstrument inst = parseSFZ("<region> sample=*silence\n"
                                  "<region> sample=*silence lorand=x hirand=y\n",
                                  "");
    REQUIRE(inst.regions.size() == 2);
    CHECK(layers(inst, 60, 64, 0, 0.0f) == std::vector<int>{0, 1});
    CHECK(layers(inst, 60, 64, 0, 0.9999f) == std::vector<int>{0, 1});
  }

  TEST_CASE("sfz: random range combines with round-robin, key and velocity") {
    sfzInstrument inst =
        parseSFZ("<group> seq_length=2 seq_position=1 hikey=60\n"
                 "<region> sample=*silence hirand=0.5\n<region> sample=*silence lorand=0.5\n"
                 "<group> seq_length=2 seq_position=2 lovel=64\n"
                 "<region> sample=*silence hirand=0.5\n<region> sample=*silence lorand=0.5\n",
                 "");
    REQUIRE(inst.regions.size() == 4);
    CHECK(layers(inst, 60, 64, 0, 0.2f) == std::vector<int>{0});
    CHECK(layers(inst, 60, 64, 0, 0.7f) == std::vector<int>{1});
    CHECK(layers(inst, 60, 64, 1, 0.2f) == std::vector<int>{2});
    CHECK(layers(inst, 60, 64, 1, 0.7f) == std::vector<int>{3});
    CHECK(layers(inst, 61, 64, 0, 0.2f).empty()); // key outside
    CHECK(layers(inst, 60, 63, 1, 0.2f).empty()); // velocity outside
  }

  TEST_CASE("sfz: random alternatives do not count as simultaneous layers") {
    std::string split;
    for (int i = 0; i < 5; ++i)
      split += "<region> sample=*silence lorand=0." + std::to_string(2 * i) +
               " hirand=" + (i == 4 ? "1" : "0." + std::to_string(2 * i + 2)) + "\n";
    CHECK_FALSE(parseSFZ(split, "").layerOverflowWarning);

    // Five ranges that all hold 0.4 .. 0.5 do sound together.
    std::string overlap;
    for (int i = 0; i < 5; ++i)
      overlap += "<region> sample=*silence lorand=0." + std::to_string(i) + " hirand=0.5\n";
    CHECK(parseSFZ(overlap, "").layerOverflowWarning);
  }

  // ─── release triggers (issue #1469) ───────────────────────────────────────

  TEST_CASE("sfz: trigger and rt_decay parse, and each trigger resolves its own regions") {
    sfzInstrument inst = parseSFZ("<global> trigger=attack\n"
                                  "<region> sample=*silence\n"
                                  "<group> trigger=release rt_decay=5\n"
                                  "<region> sample=*silence hivel=63\n"
                                  "<region> sample=*silence lovel=64 rt_decay=-3\n"
                                  "<group> trigger=Release_Key\n<region> sample=*silence\n"
                                  "<group> trigger=sometimes\n<region> sample=*silence\n",
                                  "");
    REQUIRE(inst.regions.size() == 5);
    CHECK(inst.regions[0].trigger == SFZ_TRIGGER_ATTACK);
    CHECK(inst.regions[0].rtDecay == 0.0f);
    CHECK(inst.regions[1].trigger == SFZ_TRIGGER_RELEASE);
    CHECK(inst.regions[1].rtDecay == doctest::Approx(5.0f));
    CHECK(inst.regions[2].rtDecay == 0.0f); // never louder
    CHECK(inst.regions[3].trigger == SFZ_TRIGGER_RELEASE_KEY);
    CHECK(inst.regions[4].trigger == SFZ_TRIGGER_ATTACK); // not supported: as without it

    CHECK(layers(inst, 60, 40) == std::vector<int>{0, 4});
    CHECK(layers(inst, 60, 40, 0, 0.0f, SFZ_TRIGGER_RELEASE) == std::vector<int>{1});
    CHECK(layers(inst, 60, 90, 0, 0.0f, SFZ_TRIGGER_RELEASE) == std::vector<int>{2});
    CHECK(layers(inst, 60, 40, 0, 0.0f, SFZ_TRIGGER_RELEASE_KEY) == std::vector<int>{3});
  }

  TEST_CASE("sfz: release regions neither push out attack layers nor count with them") {
    std::string text;
    for (int i = 0; i < 4; ++i)
      text += "<region> sample=*silence trigger=attack\n";
    // Narrower, so by the priority rule they would win every layer.
    for (int i = 0; i < 4; ++i)
      text += "<region> sample=*silence trigger=release key=60\n";
    sfzInstrument inst = parseSFZ(text, "");
    CHECK_FALSE(inst.layerOverflowWarning);
    CHECK(layers(inst, 60, 64) == std::vector<int>{0, 1, 2, 3});
    CHECK(layers(inst, 60, 64, 0, 0.0f, SFZ_TRIGGER_RELEASE) == std::vector<int>{4, 5, 6, 7});

    // Five release layers on one key do overflow.
    text += "<region> sample=*silence trigger=release\n";
    CHECK(parseSFZ(text, "").layerOverflowWarning);
  }

  // ─── trigger=first / legato (issue #1474) ─────────────────────────────────

  TEST_CASE("sfz: first and legato regions follow whether another note is held") {
    // A plain layer, a first note, and transitions chosen by the note before.
    sfzInstrument inst = parseSFZ("<global> lokey=48\n<region> sample=*silence\n"
                                  "<group> trigger=First\n<region> sample=*silence\n"
                                  "<group> trigger=legato\n"
                                  "<region> sample=*silence lokey=62 hikey=62 sw_previous=60\n"
                                  "<region> sample=*silence lokey=62 hikey=62 sw_previous=64\n"
                                  "<region> sample=*silence lokey=62 hikey=62 trigger=attack\n",
                                  "");
    REQUIRE(inst.regions.size() == 5);
    CHECK(inst.regions[0].heldNotes == SFZ_HELD_ANY);
    CHECK(inst.regions[1].heldNotes == SFZ_HELD_NONE);
    CHECK(inst.regions[2].heldNotes == SFZ_HELD_SOME);
    CHECK(inst.regions[4].heldNotes == SFZ_HELD_ANY); // the inner trigger wins whole
    for (const sfzRegion& r : inst.regions)
      CHECK(r.trigger == SFZ_TRIGGER_ATTACK); // all start at the note-on

    sfzKeyState keys = inst.initialKeys;
    CHECK(press(inst, keys, 60) == std::vector<int>{0, 1});
    CHECK(press(inst, keys, 62, true) == std::vector<int>{0, 2, 4});
    CHECK(press(inst, keys, 64, true) == std::vector<int>{0});
    CHECK(press(inst, keys, 62, true) == std::vector<int>{0, 3, 4});
    CHECK(press(inst, keys, 60) == std::vector<int>{0, 1}); // it is not remembered
    CHECK(layers(inst, 60, 64) == std::vector<int>{0, 1}); // without a player: a first note
  }

  TEST_CASE("sfz: a switch key with only a legato region needs a voice only when legato") {
    sfzInstrument inst = parseSFZ("<region> sample=*silence lokey=60 sw_last=24\n"
                                  "<region> sample=*silence key=24 trigger=legato\n",
                                  "");
    for (bool legato : {false, true}) {
      sfzKeyState keys = inst.initialKeys;
      const sfzKeyState seen = pressKey(inst, keys, 24, legato);
      CHECK(needsVoice(inst, seen, nullptr, 24, 100) == legato);
    }
  }

  TEST_CASE("sfz: first and legato regions do not count as simultaneous layers") {
    auto text = [](int first, int legato, int attack) {
      std::string t;
      for (int i = 0; i < first; ++i)
        t += "<region> sample=*silence trigger=first\n";
      for (int i = 0; i < legato; ++i)
        t += "<region> sample=*silence trigger=legato\n";
      for (int i = 0; i < attack; ++i)
        t += "<region> sample=*silence\n";
      return t;
    };
    CHECK_FALSE(parseSFZ(text(4, 4, 0), "").layerOverflowWarning);
    CHECK_FALSE(parseSFZ(text(2, 2, 2), "").layerOverflowWarning);
    CHECK(parseSFZ(text(1, 3, 2), "").layerOverflowWarning); // 5 when legato
  }

  TEST_CASE("sfz: a controller starts its region whatever its trigger says") {
    sfzInstrument inst =
        parseSFZ("<region> sample=*silence hikey=-1 on_locc64=64 trigger=legato\n", "");
    REQUIRE(inst.regions.size() == 1);
    CHECK(needsVoice(inst, inst.initialKeys, nullptr, sfzControllerEvent{64, 1.0f, 0.0f}));
  }

  // ─── key switches (issue #1471) ───────────────────────────────────────────

  TEST_CASE("sfz: a Clarinet-KS shaped file resolves every sample and lists its switches") {
    sfzInstrument inst = loadFixture("sfz_key_switch.sfz");
    REQUIRE(inst.valid);
    CHECK(inst.droppedRegions == 0);
    REQUIRE(inst.regions.size() == 3);

    // The second <control> moves default_path: the same name is another file.
    REQUIRE(inst.samples.size() == 2);
    CHECK(inst.samples[0].path.find("key_switch/susLong/clar_A3.wav") != std::string::npos);
    CHECK(inst.samples[1].path.find("key_switch/stac/clar_A3.wav") != std::string::npos);
    CHECK(inst.regions[0].sampleIndex == 0);
    CHECK(inst.regions[1].sampleIndex == 1);
    CHECK(inst.regions[2].sampleIndex == 1);

    REQUIRE(inst.keySwitches.size() == 2);
    CHECK(inst.keySwitches[0].key == 36);
    CHECK(inst.keySwitches[0].label == "C2 Sustain Long");
    CHECK(inst.keySwitches[0].isDefault);
    CHECK(inst.keySwitches[1].key == 37);
    CHECK(inst.keySwitches[1].label == "C#2 Staccato");
    CHECK_FALSE(inst.keySwitches[1].isDefault);

    sfzKeyState keys = inst.initialKeys;
    CHECK(press(inst, keys, 60) == std::vector<int>{0}); // the default
    CHECK(press(inst, keys, 37).empty()); // the switch has no region
    CHECK(press(inst, keys, 60) == std::vector<int>{1});
    CHECK(press(inst, keys, 72) == std::vector<int>{1}); // it stays
    CHECK(press(inst, keys, 36).empty());
    CHECK(press(inst, keys, 60) == std::vector<int>{0});
  }

  TEST_CASE("sfz: sw_last without a default is silent until a switch is pressed") {
    sfzInstrument inst = parseSFZ("<global> lokey=48 sw_lokey=24 sw_hikey=30\n"
                                  "<region> sample=*silence sw_last=24\n"
                                  "<region> sample=*silence sw_last=25\n"
                                  "<region> sample=*silence\n",
                                  "");
    REQUIRE(inst.keySwitches.size() == 2);
    CHECK_FALSE(inst.keySwitches[0].isDefault);
    CHECK(inst.keySwitches[0].label.empty());

    sfzKeyState keys = inst.initialKeys;
    CHECK(press(inst, keys, 60) == std::vector<int>{2}); // no condition: always
    press(inst, keys, 25);
    releaseKey(keys, 25);
    CHECK(press(inst, keys, 60) == std::vector<int>{1, 2});
    // A key of the range that no region names selects nothing.
    press(inst, keys, 28);
    CHECK(press(inst, keys, 60) == std::vector<int>{1, 2});
    press(inst, keys, 24);
    CHECK(press(inst, keys, 60) == std::vector<int>{0, 2});
  }

  TEST_CASE("sfz: switch ranges are independent, and a switch in both serves both") {
    sfzInstrument inst =
        parseSFZ("<group> lokey=60 sw_lokey=24 sw_hikey=27 sw_default=24\n"
                 "<region> sample=*silence sw_last=24\n<region> sample=*silence sw_last=25\n"
                 "<group> lokey=60 sw_lokey=36 sw_hikey=37 sw_default=37\n"
                 "<region> sample=*silence sw_last=36\n<region> sample=*silence sw_last=37\n"
                 "<group> lokey=60 sw_lokey=20 sw_hikey=40\n<region> sample=*silence sw_last=25\n",
                 "");
    REQUIRE(inst.keySwitches.size() == 4);
    CHECK(inst.keySwitches[0].isDefault); // 24
    CHECK(inst.keySwitches[3].isDefault); // 37

    sfzKeyState keys = inst.initialKeys;
    CHECK(press(inst, keys, 60) == std::vector<int>{0, 3});
    press(inst, keys, 25);
    CHECK(press(inst, keys, 60) == std::vector<int>{1, 3, 4});
    press(inst, keys, 36); // not in 24..27, but it is in 20..40
    CHECK(press(inst, keys, 60) == std::vector<int>{1, 2});
  }

  TEST_CASE("sfz: more switch ranges than the engine keeps apart still parse and play") {
    std::string text;
    for (int i = 0; i < SFZ_MAX_SWITCH_RANGES + 2; ++i) {
      const std::string key = std::to_string(i);
      text += "<region> sample=*silence lokey=60";
      for (const char* opcode : {" sw_lokey=", " sw_hikey=", " sw_last="})
        text.append(opcode).append(key);
      text += "\n";
    }
    sfzInstrument inst = parseSFZ(text, "");
    REQUIRE(inst.regions.size() == static_cast<size_t>(SFZ_MAX_SWITCH_RANGES + 2));
    for (const sfzRegion& r : inst.regions)
      REQUIRE(r.switchRange < SFZ_MAX_SWITCH_RANGES);
    sfzKeyState keys = inst.initialKeys;
    press(inst, keys, SFZ_MAX_SWITCH_RANGES + 1);
    CHECK(press(inst, keys, 60) == std::vector<int>{SFZ_MAX_SWITCH_RANGES + 1});
  }

  TEST_CASE("sfz: sw_down and sw_up follow a held key, sw_previous the note before") {
    sfzInstrument inst = parseSFZ("<global> lokey=48\n"
                                  "<region> sample=*silence sw_down=c1\n"
                                  "<region> sample=*silence sw_up=24\n"
                                  "<region> sample=*silence sw_previous=d#4\n",
                                  "");
    REQUIRE(inst.regions.size() == 3);
    CHECK(inst.regions[0].swDown == 24);
    CHECK(inst.regions[2].swPrevious == 63);
    CHECK(inst.keySwitches.empty()); // these are held, not selected

    sfzKeyState keys = inst.initialKeys;
    CHECK(press(inst, keys, 60) == std::vector<int>{1});
    press(inst, keys, 24);
    CHECK(press(inst, keys, 60) == std::vector<int>{0});
    CHECK(press(inst, keys, 63) == std::vector<int>{0}); // not its own previous
    CHECK(press(inst, keys, 60) == std::vector<int>{0, 2});
    releaseKey(keys, 24);
    CHECK(press(inst, keys, 60) == std::vector<int>{1});
  }

  TEST_CASE("sfz: only a switch key that sounds nothing needs no voice") {
    sfzInstrument inst = parseSFZ("<region> sample=*silence lokey=60 sw_last=24\n"
                                  "<region> sample=*silence key=25 sw_last=25\n"
                                  "<region> sample=*silence lokey=60 sw_down=26 sw_up=27\n",
                                  "");
    auto needs = [&](int note) {
      sfzKeyState keys = inst.initialKeys;
      const sfzKeyState seen = pressKey(inst, keys, note);
      return needsVoice(inst, seen, nullptr, note, 100);
    };
    CHECK_FALSE(needs(24));
    CHECK(needs(25)); // a switch with a region of its own
    CHECK_FALSE(needs(26));
    CHECK_FALSE(needs(27));
    CHECK(needs(40)); // no region, no switch: an ordinary note, dropped by its voice
  }

  TEST_CASE("sfz: malformed key-switch values are ignored") {
    sfzInstrument inst = parseSFZ("<global> sw_default=200\n"
                                  "<region> sample=*silence sw_last=128 sw_down=-1 sw_up=h2 "
                                  "sw_previous=x sw_lokey=300 sw_hikey=\n",
                                  "");
    REQUIRE(inst.regions.size() == 1);
    CHECK(inst.regions[0].swLast == SFZ_NO_KEY);
    CHECK(inst.regions[0].swLokey == 0);
    CHECK(inst.regions[0].swHikey == 127);
    CHECK(layers(inst, 60, 64) == std::vector<int>{0});

    // A default that names no switch selects nothing.
    inst = parseSFZ("<region> sample=*silence sw_last=24 sw_default=30\n", "");
    CHECK(layers(inst, 60, 64).empty());
  }

  TEST_CASE("sfz: articulations do not count as simultaneous layers") {
    auto five = [](const char* opcode) {
      std::string text;
      for (int i = 0; i < 5; ++i)
        text.append("<region> sample=*silence ")
            .append(opcode)
            .append("=" + std::to_string(24 + i) + "\n");
      return text;
    };
    const std::string always = "<region> sample=*silence\n";
    CHECK_FALSE(parseSFZ(five("sw_last"), "").layerOverflowWarning);
    CHECK_FALSE(parseSFZ(always + always + always + five("sw_last"), "").layerOverflowWarning);
    CHECK_FALSE(parseSFZ(five("sw_previous"), "").layerOverflowWarning);
    CHECK(parseSFZ(five("sw_down"), "").layerOverflowWarning); // all can be held

    // One articulation too many layers deep, and not the first.
    std::string deep = "<region> sample=*silence sw_last=24\n";
    for (int i = 0; i < 5; ++i)
      deep += "<region> sample=*silence sw_last=25\n";
    CHECK(parseSFZ(deep, "").layerOverflowWarning);

    // Held or not: four either way.
    std::string held;
    for (int i = 0; i < 4; ++i)
      held += "<region> sample=*silence sw_down=24\n<region> sample=*silence sw_up=24\n";
    CHECK_FALSE(parseSFZ(held, "").layerOverflowWarning);
  }

  // ─── controllers (issue #1472) ────────────────────────────────────────────

  TEST_CASE("sfz: a file's controllers, their labels and their start values") {
    sfzInstrument inst = loadFixture("sfz_controllers.sfz");
    REQUIRE(inst.valid);
    REQUIRE(inst.regions.size() == 4);

    REQUIRE(inst.controllers.size() == 4);
    const std::vector<int> numbers{inst.controllers[0].number, inst.controllers[1].number,
                                   inst.controllers[2].number, inst.controllers[3].number};
    CHECK(numbers == std::vector<int>{1, 11, 20, 64});
    CHECK(inst.controllers[0].label == "Mod Wheel");
    CHECK(inst.controllers[0].start == doctest::Approx(32.0f / 127.0f));
    CHECK(inst.controllers[1].label == "Expression");
    CHECK(inst.controllers[1].start == 1.0f); // expression rests at its top
    CHECK(inst.controllers[2].label == "Unused Knob");
    CHECK(inst.controllers[2].start == 0.0f);
    CHECK(inst.controllers[3].label.empty());
    CHECK(inst.startControllers[1] == inst.controllers[0].start);
    CHECK(inst.startControllers[11] == 1.0f);
    CHECK(inst.startControllers[7] == 0.0f); // not one of this instrument's

    // gain_cc11 and volume_oncc11 are one opcode: the inner one wins.
    REQUIRE(inst.regions[0].volumeCC.size() == 1);
    CHECK(inst.regions[0].volumeCC[0].controller == 11);
    CHECK(inst.regions[0].volumeCC[0].depth == 6.0f);
    REQUIRE(inst.regions[1].volumeCC.size() == 1);
    CHECK(inst.regions[1].volumeCC[0].depth == -6.0f);

    CHECK(inst.regions[0].xfCccurve == SFZ_CURVE_GAIN);
    REQUIRE(inst.regions[0].ccFades.size() == 1);
    CHECK(inst.regions[0].ccFades[0].controller == 1);
    CHECK(inst.regions[0].ccFades[0].inHi == 0);
    CHECK(inst.regions[0].ccFades[0].outLo == 0);
    CHECK(inst.regions[0].ccFades[0].outHi == 127);
    CHECK(inst.regions[1].ccFades[0].inHi == 127);

    // An instrument without controllers lists none.
    CHECK(loadFixture("sfz_key_split.sfz").controllers.empty());
  }

  TEST_CASE("sfz: controller opcodes: spellings, limits and what is not one") {
    sfzInstrument inst =
        parseSFZ("<control> set_cc7=200 set_cc3=oops label_cc200=Beyond\n"
                 "<global> set_cc5=64\n"
                 "<region> sample=*silence amplitude_cc007=50 pan_cc2=-30 pitch_oncc2=1200 "
                 "tune_oncc4=99999 locc1=x hicc1=nan on_locc9=x volume_oncc3=inf locc131=5 "
                 "resonance_cc6=1 amplitude_oncc8=-20 bend_up=700 bend_down=-1200 xf_cccurve=gain\n"
                 "<region> sample=*silence bend_up=x xf_cccurve=x\n",
                 "");
    REQUIRE(inst.regions.size() == 2);
    const sfzRegion& r = inst.regions[0];
    REQUIRE(r.amplitudeCC.size() == 2);
    CHECK(r.amplitudeCC[0].controller == 7);
    CHECK(r.amplitudeCC[0].depth == 50.0f);
    CHECK(r.amplitudeCC[1].depth == 0.0f); // not below silence
    REQUIRE(r.panCC.size() == 1);
    CHECK(r.panCC[0].depth == -30.0f);
    REQUIRE(r.tuneCC.size() == 2);
    CHECK(r.tuneCC[0].depth == 1200.0f);
    CHECK(r.tuneCC[1].depth == 12000.0f);
    CHECK(r.bendUp == 700.0f);
    CHECK(r.bendDown == -1200.0f);
    CHECK(r.xfCccurve == SFZ_CURVE_GAIN);
    // Malformed or beyond 127: as if absent, so nothing is gated or triggered.
    CHECK(r.ccRanges.empty());
    CHECK(r.ccTriggers.empty());
    CHECK(r.volumeCC.empty());

    CHECK(inst.regions[1].bendUp == 200.0f);
    CHECK(inst.regions[1].bendDown == -200.0f);
    CHECK(inst.regions[1].xfCccurve == SFZ_CURVE_POWER);

    CHECK(inst.startControllers[7] == 1.0f); // held to the top
    CHECK(inst.startControllers[5] == 0.0f); // set_ccN belongs in <control>
    REQUIRE(inst.controllers.size() == 4); // 2, 4, 7, 8
    CHECK(inst.controllers[0].number == 2);
    CHECK(inst.controllers[3].number == 8);
  }

  TEST_CASE("sfz: locc / hicc gate a region, without a gap between neighbours") {
    sfzInstrument inst = parseSFZ("<region> sample=*silence locc64=0 hicc64=63\n"
                                  "<region> sample=*silence locc64=64\n"
                                  "<region> sample=*silence locc64=64 hicc1=10\n",
                                  "");
    REQUIRE(inst.regions.size() == 3);
    auto at = [&](float pedal, float wheel) {
      sfzControllerValues cc{};
      cc[64] = pedal;
      cc[1] = wheel;
      int out[YSE_MAX_REGION_LAYERS];
      const int n = resolveLayers(inst, 60, 100, 0, 0.0f, inst.initialKeys, cc.data(),
                                  SFZ_TRIGGER_ATTACK, out);
      return std::vector<int>(out, out + n);
    };
    CHECK(at(0.0f, 0.0f) == std::vector<int>{0});
    CHECK(at(1.0f, 0.0f) == std::vector<int>{1, 2}); // all conditions hold
    CHECK(at(1.0f, 1.0f) == std::vector<int>{1});
    for (int step = 0; step < 128; ++step) { // each 7-bit step, and just below the next
      CAPTURE(step);
      const std::vector<int> expected{step < 64 ? 0 : 1};
      CHECK(at(static_cast<float>(step) / 127.0f, 1.0f) == expected);
      CHECK(at((static_cast<float>(step) + 0.9f) / 127.0f, 1.0f) == expected);
    }
    CHECK(at(-3.0f, 1.0f) == std::vector<int>{0});
    CHECK(at(7.0f, 1.0f) == std::vector<int>{1});
    CHECK(layers(inst, 60, 100) == std::vector<int>{0, 1, 2}); // null: not asked
  }

  TEST_CASE("sfz: on_locc starts a region when the controller enters its range") {
    sfzInstrument inst =
        parseSFZ("<group> hikey=-1\n"
                 "<region> sample=*silence on_locc64=64 seq_length=2 seq_position=1\n"
                 "<region> sample=*silence on_locc64=64 seq_length=2 seq_position=2\n"
                 "<region> sample=*silence on_locc64=0 on_hicc64=63 sw_last=24\n"
                 "<group>\n<region> sample=*silence on_locc64=64 locc1=64\n",
                 "");
    REQUIRE(inst.regions.size() == 4);
    sfzControllerValues cc{};
    sfzKeyState keys = inst.initialKeys;
    auto started = [&](int number, float previous, float value, int hit = 0) {
      const sfzControllerEvent event{number, value, previous};
      int out[YSE_MAX_REGION_LAYERS];
      const int n = resolveLayers(inst, event, hit, 0.0f, keys, cc.data(), out);
      const std::vector<int> found(out, out + n);
      CHECK(needsVoice(inst, keys, cc.data(), event) == !found.empty());
      return found;
    };
    CHECK(started(64, 0.0f, 1.0f) == std::vector<int>{0});
    CHECK(started(64, 0.0f, 1.0f, 1) == std::vector<int>{1}); // round robin
    CHECK(started(64, 0.6f, 1.0f).empty()); // it was down already
    CHECK(started(64, 0.0f, 0.3f).empty()); // still up
    CHECK(started(66, 0.0f, 1.0f).empty()); // another controller
    CHECK(started(64, 1.0f, 0.0f).empty()); // its key switch was not pressed
    pressKey(inst, keys, 24);
    CHECK(started(64, 1.0f, 0.0f) == std::vector<int>{2});
    cc[1] = 1.0f;
    CHECK(started(64, 0.0f, 1.0f) == std::vector<int>{0, 3});

    // hikey=-1 keeps keys away; without it a key plays the region too.
    CHECK(layers(inst, 60, 100) == std::vector<int>{3});
  }

  TEST_CASE("sfz: controller variants do not count as simultaneous layers") {
    auto ranges = [](const char* lo, const char* hi, int overlap) {
      std::string text;
      for (int i = 0; i < 6; ++i)
        text += std::string("<region> sample=*silence ") + lo + "=" + std::to_string(i * 20) + " " +
                hi + "=" + std::to_string(i * 20 + 19 + overlap) + "\n";
      return text;
    };
    CHECK_FALSE(parseSFZ(ranges("locc1", "hicc1", 0), "").layerOverflowWarning);
    CHECK(parseSFZ(ranges("locc1", "hicc1", 90), "").layerOverflowWarning);
    const std::string noKeys = "<global> hikey=-1\n";
    CHECK_FALSE(parseSFZ(noKeys + ranges("on_locc1", "on_hicc1", 0), "").layerOverflowWarning);
    CHECK(parseSFZ(noKeys + ranges("on_locc1", "on_hicc1", 90), "").layerOverflowWarning);
    // A crossfade does not keep a layer silent: all of them sound.
    CHECK(parseSFZ(ranges("xfin_locc1", "xfin_hicc1", 0), "").layerOverflowWarning);
  }

  // ─── >4-layer cell: truncation + parse warning ────────────────────────────

  TEST_CASE("sfz: over-bound cell truncates by priority and warns at parse time") {
    sfzInstrument inst = loadFixture("sfz_overflow.sfz");
    REQUIRE(inst.regions.size() == 5);
    CHECK(inst.layerOverflowWarning);

    // At (60,64) all five match. Priority: narrowest velocity range (region 2,
    // vel 64..64), then narrowest key range among the rest (region 1 key 60,
    // region 3 key 59..61, region 4 key 60..72), dropping the widest (region 0).
    std::vector<int> got = layers(inst, 60, 64);
    REQUIRE(got.size() == static_cast<size_t>(YSE_MAX_REGION_LAYERS));
    CHECK(got == std::vector<int>{1, 2, 3, 4});
    CHECK(std::find(got.begin(), got.end(), 0) == got.end()); // widest dropped

    // A non-overflowing cell resolves normally.
    CHECK(layers(inst, 65, 64) == std::vector<int>{0, 4});
  }

  // ─── filter, envelopes, LFOs (issue #1473) ────────────────────────────────

  TEST_CASE("sfz: filter, envelope and LFO opcodes land in the region") {
    sfzInstrument inst = parseSFZ(
        "<global> sample=*silence cutoff=2000 fil_type=HPF_1p\n"
        "<region> resonance=6 fil_keytrack=100 fil_keycenter=c5 fil_veltrack=-2400 cutoff_cc2=600\n"
        "fileg_delay=1 fileg_attack=2 fileg_hold=3 fileg_decay=4 fileg_sustain=50 fileg_release=6\n"
        "fileg_depth=-1200 fileg_vel2depth=2400 fileg_vel2attack=-0.5 fileg_vel2sustain=25\n"
        "pitcheg_attack=0.5 pitcheg_depth=70 pitcheg_vel2depth=7 pitcheg_vel2delay=0.1\n"
        "ampeg_vel2delay=0.1 ampeg_vel2attack=0.2 ampeg_vel2hold=0.3 ampeg_vel2decay=0.4\n"
        "ampeg_vel2sustain=-50 ampeg_vel2release=0.6\n"
        "amplfo_delay=1 amplfo_fade=2 amplfo_freq=3 amplfo_depth=4\n"
        "fillfo_freq=5 fillfo_depth=-600 pitchlfo_freq=6 pitchlfo_depth=20\n"
        "<region>\n",
        "");
    REQUIRE(inst.regions.size() == 2);
    const sfzRegion& r = inst.regions[0];
    CHECK(r.cutoff == 2000.0f);
    CHECK(r.filterType == SFZ_FILTER_HPF_1P);
    CHECK(r.resonance == 6.0f);
    CHECK(r.filterKeytrack == 100.0f);
    CHECK(r.filterKeycenter == 72);
    CHECK(r.filterVeltrack == -2400.0f);
    REQUIRE(r.cutoffCC.size() == 1);
    CHECK(r.cutoffCC[0].depth == 600.0f);
    REQUIRE(inst.controllers.size() == 1); // a host can show it
    CHECK(inst.controllers[0].number == 2);

    CHECK(r.filterEg.delay == 1.0f);
    CHECK(r.filterEg.attack == 2.0f);
    CHECK(r.filterEg.hold == 3.0f);
    CHECK(r.filterEg.decay == 4.0f);
    CHECK(r.filterEg.sustain == doctest::Approx(0.5f));
    CHECK(r.filterEg.release == 6.0f);
    CHECK(r.filterEg.depthAt(0.0f) == -1200.0f);
    CHECK(r.filterEg.depthAt(1.0f) == 1200.0f);
    CHECK(r.filterEg.velocity.attack == -0.5f);
    CHECK(r.filterEg.velocity.sustain == doctest::Approx(0.25f));
    CHECK(r.pitchEg.attack == 0.5f);
    CHECK(r.pitchEg.sustain == 1.0f);
    CHECK(r.pitchEg.depthAt(1.0f) == 77.0f);
    CHECK(r.pitchEg.velocity.delay == 0.1f);
    CHECK(r.egVelocity.delay == 0.1f);
    CHECK(r.egVelocity.attack == 0.2f);
    CHECK(r.egVelocity.hold == 0.3f);
    CHECK(r.egVelocity.decay == 0.4f);
    CHECK(r.egVelocity.sustain == doctest::Approx(-0.5f));
    CHECK(r.egVelocity.release == 0.6f);

    CHECK(r.ampLfo.delay == 1.0f);
    CHECK(r.ampLfo.fade == 2.0f);
    CHECK(r.ampLfo.freq == 3.0f);
    CHECK(r.ampLfo.depth == 4.0f);
    CHECK(r.filterLfo.freq == 5.0f);
    CHECK(r.filterLfo.depth == -600.0f);
    CHECK(r.pitchLfo.freq == 6.0f);
    CHECK(r.pitchLfo.depth == 20.0f);

    CHECK(inst.regions[1].cutoff == 2000.0f); // inherited, as any opcode
    CHECK(inst.regions[1].filterEg.depth == 0.0f);
  }

  TEST_CASE("sfz: controllers move the depth and the frequency of an LFO (#1518)") {
    sfzInstrument inst =
        parseSFZ("<global> sample=*silence pitchlfo_depthcc1=30 pitchlfo_freqcc2=4\n"
                 "<region> pitchlfo_freq=5 pitchlfo_depth_oncc1=50\n"
                 "amplfo_depthcc3=-3 amplfo_freq_cc4=500 amplfo_freqcc5=x\n"
                 "fillfo_depth_cc6=99999 fillfo_freq_oncc7=-2\n"
                 "<region>\n"
                 "<region> pitchlfo_delaycc1=1 fileg_depthcc1=1 pitchlfo_depthccx=1\n",
                 "");
    REQUIRE(inst.regions.size() == 3);
    auto only = [](const std::vector<YSE::DSP::sfzControllerDepth>& list, int controller) {
      REQUIRE(list.size() == 1);
      CHECK(list[0].controller == controller);
      return list[0].depth;
    };
    const sfzRegion& r = inst.regions[0];
    CHECK(only(r.pitchLfo.depthCC, 1) == 50.0f); // one opcode, however it is spelled
    CHECK(only(r.pitchLfo.freqCC, 2) == 4.0f);
    CHECK(only(r.ampLfo.depthCC, 3) == -3.0f);
    CHECK(only(r.ampLfo.freqCC, 4) == 200.0f);
    CHECK(only(r.filterLfo.depthCC, 6) == 12000.0f);
    CHECK(only(r.filterLfo.freqCC, 7) == -2.0f);
    CHECK(only(inst.regions[1].pitchLfo.depthCC, 1) == 30.0f);

    // The LFO can be all a region has, with nothing but its controllers.
    CHECK(inst.regions[1].shaped());
    CHECK(inst.regions[1].pitchLfo.active());
    CHECK_FALSE(parseSFZ("<region> sample=*silence pitchlfo_depthcc1=9", "").regions[0].shaped());

    std::vector<int> numbers; // for a host to show
    numbers.reserve(inst.controllers.size());
    for (const auto& c : inst.controllers)
      numbers.push_back(c.number);
    CHECK(numbers == std::vector<int>{1, 2, 3, 4, 6, 7});
    CHECK(inst.skipped.size() == 3);
    REQUIRE(inst.badValues.size() == 1);
    CHECK(inst.badValues[0].name == "amplfo_freqcc5");
  }

  TEST_CASE("sfz: a region is filtered only with a cutoff and a type that exists") {
    sfzInstrument inst = parseSFZ("<global> sample=*silence\n"
                                  "<region> fil_type=lpf_2p resonance=10 fileg_depth=1200\n"
                                  "<region> cutoff=0\n"
                                  "<region> cutoff=x\n"
                                  "<region> cutoff=500 fil_type=lpf_24p\n"
                                  "<region> cutoff=500 fil_type=brf_1p\n"
                                  "<region> pitchlfo_depth=100\n"
                                  "<region> pitcheg_vel2depth=100\n"
                                  "<region> amplfo_depth=1 amplfo_freq=1\n",
                                  "");
    REQUIRE(inst.regions.size() == 8);
    const std::vector<bool> filtered{false, true, false, false, true, false, false, false};
    // An LFO without a frequency stands still.
    const std::vector<bool> shaped{false, true, false, false, true, false, true, true};
    for (size_t i = 0; i < inst.regions.size(); ++i) {
      CAPTURE(i);
      CHECK(inst.regions[i].filtered() == filtered[i]);
      CHECK(inst.regions[i].shaped() == shaped[i]);
    }
    CHECK(inst.regions[4].filterType == SFZ_FILTER_BRF_2P); // the two are one
  }

  TEST_CASE("sfz: filter and modulation values are held to their range") {
    sfzInstrument inst =
        parseSFZ("<region> sample=*silence cutoff=99999 resonance=400 fil_veltrack=-99999 "
                 "fil_keytrack=9999 fileg_attack=-2 fileg_sustain=300 fileg_release=nan "
                 "pitcheg_depth=inf pitchlfo_freq=1e9 pitchlfo_depth=50000 amplfo_depth=x "
                 "ampeg_vel2sustain=-900 fil_keycenter=h2 cutoff_oncc1=99999\n",
                 "");
    REQUIRE(inst.regions.size() == 1);
    const sfzRegion& r = inst.regions[0];
    CHECK(r.cutoff == 20000.0f);
    CHECK(r.resonance == 60.0f);
    CHECK(r.filterVeltrack == -12000.0f);
    CHECK(r.filterKeytrack == 1200.0f);
    CHECK(r.filterEg.attack == 0.0f);
    CHECK(r.filterEg.sustain == doctest::Approx(1.0f));
    CHECK(r.filterEg.release == 0.0f);
    CHECK(r.pitchEg.depth == 0.0f);
    CHECK(r.pitchLfo.freq == 100.0f);
    CHECK(r.pitchLfo.depth == 12000.0f);
    CHECK(r.ampLfo.depth == 0.0f);
    CHECK(r.egVelocity.sustain == doctest::Approx(-1.0f));
    CHECK(r.filterKeycenter == 60);
    CHECK(r.cutoffCC[0].depth == 12000.0f);
  }

  // ─── lenient error policy ─────────────────────────────────────────────────

  TEST_CASE("sfz: lenient parse keeps valid regions, drops/skips the rest") {
    sfzInstrument inst = loadFixture("sfz_lenient.sfz");
    REQUIRE(inst.valid);
    CHECK(inst.regions.size() == 1); // one valid *silence region
    CHECK(inst.droppedRegions == 2); // missing-sample + no-sample regions

    // OUT opcodes ignored, malformed known value falls back to the default.
    CHECK(inst.regions[0].pitchKeycenter == 48);
    CHECK(inst.regions[0].lovel == 1); // "notanumber" rejected -> default kept
    CHECK(inst.regions[0].cutoff == 800.0f);

    // What it did not use, for the caller (#1475).
    REQUIRE(inst.skipped.size() == 3);
    CHECK(inst.skipped[0].name == "<weird>");
    CHECK(inst.skipped[1].name == "eq1_freq");
    CHECK(inst.skipped[1].value == "50");
    CHECK(inst.skipped[1].count == 1);
    REQUIRE(inst.badValues.size() == 1);
    CHECK(inst.badValues[0].name == "lovel");
    REQUIRE(inst.missingSamples.size() == 1);
  }

  TEST_CASE("sfz: every unusable opcode and value reaches the caller") {
    sfzInstrument inst = parseSFZ(
        "<control> set_cc1=loud volume=3 #include\n"
        "<global> eq1_gain=1 pan_oncc200=50\n"
        "<region> sample=*silence eq1_gain=2 fil_type=lpf_4p trigger=never volume_oncc7=x\n"
        "<region> sample=*silence pitch=high sw_default=99999\n",
        "");
    REQUIRE(inst.regions.size() == 2);
    auto names = [](const std::vector<YSE::DSP::sfzSkipped>& list) {
      std::vector<std::string> out;
      out.reserve(list.size());
      for (const auto& s : list)
        out.push_back(s.name + "=" + s.value + " x" + std::to_string(s.count));
      return out;
    };
    // `volume` in <control> has no region to act on; #include reads as part of its value.
    CHECK(names(inst.skipped) ==
          std::vector<std::string>{"eq1_gain=1 x2", "pan_oncc200=50 x1", "volume=3 #include x1"});
    CHECK(names(inst.badValues) ==
          std::vector<std::string>{"fil_type=lpf_4p x1", "set_cc1=loud x1", "sw_default=99999 x1",
                                   "trigger=never x1", "tune=high x1", "volume_oncc7=x x1"});

    CHECK(parseSFZ("<region> sample=*silence volume=3", "").skipped.empty());
  }

  // ─── buffer de-dup + note names + real file ───────────────────────────────

  TEST_CASE("sfz: identical sample paths share one buffer; note names parse") {
    sfzInstrument inst = loadFixture("sfz_dedup.sfz");
    REQUIRE(inst.valid);
    REQUIRE(inst.regions.size() == 2);

    // both regions name the same real file -> one de-duplicated sample entry
    REQUIRE(inst.samples.size() == 1);
    CHECK_FALSE(inst.samples[0].silence);
    CHECK(inst.regions[0].sampleIndex == inst.regions[1].sampleIndex);

    // key=c4 shorthand -> lokey = hikey = pitch_keycenter = 60
    CHECK(inst.regions[0].lokey == 60);
    CHECK(inst.regions[0].hikey == 60);
    CHECK(inst.regions[0].pitchKeycenter == 60);

    // c5 = 72, c6 = 84
    CHECK(inst.regions[1].lokey == 72);
    CHECK(inst.regions[1].hikey == 84);
    CHECK(inst.regions[1].pitchKeycenter == 72);

    CHECK(inst.regions[0].loopMode == SFZ_LOOP_CONTINUOUS); // from <group>
  }

  // ─── hard failures / empty input ──────────────────────────────────────────

  TEST_CASE("sfz: unreadable file and empty text are invalid, never crash") {
    sfzInstrument missing = loadSFZ(fixturesDir() + "/does_not_exist_at_all.sfz");
    CHECK_FALSE(missing.valid);
    CHECK(missing.regions.empty());

    sfzInstrument empty = parseSFZ("", fixturesDir(), "empty");
    CHECK_FALSE(empty.valid);
    CHECK(empty.regions.empty());

    // No matching region -> empty layer set, no stuck voice.
    sfzInstrument inst = loadFixture("sfz_velocity_split.sfz");
    CHECK(layers(inst, 60, 64, 0).size() >= 1);
    int out[YSE_MAX_REGION_LAYERS];
    // velocity 0 is below every region's lovel (1) -> no match
    CHECK(resolveLayers(inst, 60, 0, 0, 0.0f, inst.initialKeys, nullptr, SFZ_TRIGGER_ATTACK, out) ==
          0);
  }

  // ─── note-name parsing edge cases via a synthetic instrument ──────────────

  TEST_CASE("sfz: note names, sharps/flats, and octave -1 parse to MIDI numbers") {
    // c-1 = 0, a-1 = 9, f#3 = 54, bb2 = 46, c4 = 60
    const char* text = "<region> sample=*silence key=c-1\n"
                       "<region> sample=*silence lokey=f#3 hikey=bb2 pitch_keycenter=c4\n";
    sfzInstrument inst = parseSFZ(text, fixturesDir(), "notenames");
    REQUIRE(inst.regions.size() == 2);
    CHECK(inst.regions[0].lokey == 0); // c-1
    CHECK(inst.regions[1].lokey == 54); // f#3
    CHECK(inst.regions[1].hikey == 46); // bb2
    CHECK(inst.regions[1].pitchKeycenter == 60); // c4
  }

} // TEST_SUITE
