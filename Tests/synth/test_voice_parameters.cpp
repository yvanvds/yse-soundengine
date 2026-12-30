// The parameters of a voice type by name (issue #1586): SYNTH::voiceParameters,
// the list of the virtual-analog voice, createVoice() and the voice groups of a
// synth. Without an engine; the bus addresses are tested in test_synth_bus.cpp
// and the C API in test_c_api_synth.cpp.

#include <doctest/doctest.h>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <limits>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "synth/samplerVoice.hpp"
#include "synth/synthImplementation.h"
#include "synth/synthMessage.h"
#include "synth/vaVoice.hpp"
#include "synth/voiceFactory.hpp"
#include "synth/voiceParameters.hpp"
#include "support/alloc_probe.hpp"

namespace {

  using YSE::SYNTH::implementationObject;
  using YSE::SYNTH::vaParams;
  using YSE::SYNTH::vaSettings;
  using YSE::SYNTH::vaVoice;
  using YSE::SYNTH::voiceParameter;
  using YSE::SYNTH::voiceParameters;

  constexpr float kNaN = std::numeric_limits<float>::quiet_NaN();
  constexpr float kInfinity = std::numeric_limits<float>::infinity();

  // The engine rate for one test.
  struct ScopedRate {
    UInt saved = YSE::SAMPLERATE;
    explicit ScopedRate(UInt rate) {
      YSE::SAMPLERATE = rate;
    }
    ~ScopedRate() {
      YSE::SAMPLERATE = saved;
    }
    ScopedRate(const ScopedRate&) = delete;
    ScopedRate& operator=(const ScopedRate&) = delete;
  };

  // A field of vaParams by the name it should have.
  struct Field {
    std::string name;
    const aFlt* number = nullptr;
    const aInt* choice = nullptr;

    float read() const {
      return choice != nullptr ? static_cast<float>(choice->load()) : number->load();
    }
  };

  std::vector<Field> fieldsOf(const vaParams& p) {
    std::vector<Field> fields;
    for (int i = 0; i < vaParams::kNumOsc; ++i) {
      const std::string osc = "osc" + std::to_string(i + 1) + "_";
      fields.push_back({osc + "wave", nullptr, &p.oscWave[i]});
      fields.push_back({osc + "detune", &p.oscDetune[i]});
      fields.push_back({osc + "level", &p.oscLevel[i]});
      fields.push_back({osc + "pulse_width", &p.oscPulseWidth[i]});
    }
    fields.push_back({"wavetable_position", &p.wavetablePosition});
    fields.push_back({"filter_model", nullptr, &p.filterModel});
    fields.push_back({"filter_mode", nullptr, &p.filterMode});
    fields.push_back({"filter_drive", &p.filterDrive});
    fields.push_back({"filter_cutoff", &p.cutoff});
    fields.push_back({"filter_resonance", &p.resonance});
    fields.push_back({"filter_key_tracking", &p.keyTracking});
    fields.push_back({"filter_env_amount", &p.filterEnvAmount});
    fields.push_back({"filter_velocity_amount", &p.filterVelAmount});
    fields.push_back({"amp_attack", &p.ampAttack});
    fields.push_back({"amp_decay", &p.ampDecay});
    fields.push_back({"amp_sustain", &p.ampSustain});
    fields.push_back({"amp_release", &p.ampRelease});
    fields.push_back({"amp_velocity_amount", &p.ampVelAmount});
    fields.push_back({"filter_attack", &p.filterAttack});
    fields.push_back({"filter_decay", &p.filterDecay});
    fields.push_back({"filter_sustain", &p.filterSustain});
    fields.push_back({"filter_release", &p.filterRelease});
    fields.push_back({"lfo_shape", nullptr, &p.lfoType});
    fields.push_back({"lfo_rate", &p.lfoRate});
    fields.push_back({"lfo_to_pitch", &p.lfoToPitch});
    fields.push_back({"lfo_to_cutoff", &p.lfoToCutoff});
    fields.push_back({"lfo_to_wavetable", &p.lfoToWavetable});
    fields.push_back({"gain", &p.gain});
    fields.push_back({"drift", &p.drift});
    return fields;
  }

  // A synth that plays one held note of `proto`, block by block.
  struct Player {
    implementationObject impl{nullptr};

    explicit Player(vaVoice& proto) {
      impl.addVoiceGroup(&proto, 2, 0, 0, 127);
      impl.setup();
      YSE::SYNTH::messageObject m;
      m.ID = YSE::SYNTH::NOTE_ON;
      m.noteOn.channel = 1;
      m.noteOn.note = 60;
      m.noteOn.velocity = 1.f;
      impl.sendMessage(m);
      YSE::SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
      impl.getOutputSource().process(intent);
      for (int i = 0; i < 20; ++i)
        block();
    }
    YSE::DSP::buffer& block() {
      YSE::SOUND_STATUS intent = YSE::SS_PLAYING;
      impl.getOutputSource().process(intent);
      return impl.getOutputSource().samples[0];
    }
  };

  float largestDifference(YSE::DSP::buffer& a, YSE::DSP::buffer& b) {
    REQUIRE(a.getLength() == b.getLength());
    float most = 0.f;
    for (UInt i = 0; i < a.getLength(); ++i)
      most = std::max(most, std::fabs(a.getPtr()[i] - b.getPtr()[i]));
    return most;
  }

} // namespace

TEST_SUITE("synth") {

  TEST_CASE("voice parameters: every setting of the VA voice has an entry of its own (#1586)") {
    vaVoice voice;
    const std::shared_ptr<vaParams> patch = voice.patch();
    const std::shared_ptr<voiceParameters> list = voice.parameterList();
    REQUIRE(list != nullptr);
    const std::vector<Field> fields = fieldsOf(*patch);

    // vaSettings has nothing but atomics of one size, so its size counts its
    // fields. A new field without an entry fails here. Give it one in vaEntries(),
    // and a line in fieldsOf().
    static_assert(sizeof(aInt) == sizeof(aFlt), "the fields must have one size");
    CHECK(sizeof(vaSettings) / sizeof(aFlt) == static_cast<std::size_t>(list->size()));
    REQUIRE(static_cast<std::size_t>(list->size()) == fields.size());

    for (std::size_t i = 0; i < fields.size(); ++i) {
      const Field& field = fields[i];
      CAPTURE(field.name);
      const int index = list->find(field.name);
      REQUIRE(index >= 0);
      const voiceParameter& info = *list->info(index);
      CHECK(info.defaultValue == field.read());

      // To the end of the range that it is not at. Nothing else moves.
      std::vector<float> before;
      before.reserve(fields.size());
      for (const Field& f : fields)
        before.push_back(f.read());
      const float target = field.read() == info.maximum ? info.minimum : info.maximum;
      REQUIRE(list->set(field.name, target));
      for (std::size_t other = 0; other < fields.size(); ++other)
        CHECK(fields[other].read() == (other == i ? target : before[other]));
    }
  }

  TEST_CASE("voice parameters: the fields and the list show one value (#1586)") {
    vaVoice voice;
    const auto list = voice.parameterList();
    voice.parameters().resonance.store(0.7f);
    voice.parameters().oscWave[1].store(YSE::SYNTH::VA_NOISE);
    voice.parameters().cutoff.store(30000.f); // the field takes what the list would not
    float value = 0.f;
    CHECK(list->get("filter_resonance", value));
    CHECK(value == 0.7f);
    CHECK(list->get("osc2_wave", value));
    CHECK(value == static_cast<float>(YSE::SYNTH::VA_NOISE));
    CHECK(list->info(list->find("osc2_wave"))->labels[static_cast<std::size_t>(value)] == "noise");
    CHECK(list->get("filter_cutoff", value));
    CHECK(value == 30000.f);
    // The labels are as many as the enums have values.
    CHECK(list->info(list->find("osc1_wave"))->labels.size() ==
          static_cast<std::size_t>(YSE::SYNTH::VA_WAVEFORM_COUNT_));
    CHECK(list->info(list->find("lfo_shape"))->labels.size() ==
          static_cast<std::size_t>(YSE::DSP::LFO_COUNT_));
    CHECK(list->info(list->find("filter_model"))->labels.size() ==
          static_cast<std::size_t>(YSE::SYNTH::VA_FILTER_COUNT_));
    CHECK(list->info(list->find("filter_mode"))->labels.size() ==
          static_cast<std::size_t>(YSE::DSP::analogFilter::NOTCH + 1));
  }

  TEST_CASE("voice parameters: the list of every voice type is well formed (#1586)") {
    for (int type = 0; type < YSE::SYNTH::VOICE_TYPE_COUNT_; ++type) {
      CAPTURE(type);
      const auto voice = YSE::SYNTH::createVoice(static_cast<YSE::SYNTH::VOICE_TYPE>(type));
      REQUIRE(voice != nullptr);
      const auto list = voice->parameterList();
      CHECK((list != nullptr) ==
            (type == YSE::SYNTH::VOICE_VA || type == YSE::SYNTH::VOICE_STRING ||
             type == YSE::SYNTH::VOICE_MODAL || type == YSE::SYNTH::VOICE_REED ||
             type == YSE::SYNTH::VOICE_WAVETABLE || type == YSE::SYNTH::VOICE_DRUMS ||
             type == YSE::SYNTH::VOICE_GRANULAR || type == YSE::SYNTH::VOICE_MATRIX_FM));
      if (list == nullptr) continue;

      // A clone plays the same settings.
      const std::unique_ptr<YSE::SYNTH::dspVoice> clone(voice->clone());
      CHECK(clone->parameterList() == list);

      std::set<std::string> names;
      for (int i = 0; i < list->size(); ++i) {
        const voiceParameter& info = *list->info(i);
        CAPTURE(info.name);
        CHECK(names.insert(info.name).second);
        CHECK_FALSE(info.name.empty());
        CHECK(info.name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_") ==
              std::string::npos);
        CHECK(list->find(info.name) == i);
        CHECK(info.minimum < info.maximum);
        CHECK(info.defaultValue >= info.minimum);
        CHECK(info.defaultValue <= info.maximum);
        if (!info.labels.empty()) CHECK(info.maximum == static_cast<float>(info.labels.size() - 1));
      }
    }
    CHECK(YSE::SYNTH::createVoice(YSE::SYNTH::VOICE_TYPE_COUNT_) == nullptr);
    CHECK(YSE::SYNTH::samplerVoice().parameterList() == nullptr);
  }

  TEST_CASE("voice parameters: what set() does with a value, and with a wrong name (#1586)") {
    aFlt decay{2.f};
    aInt metal{1};
    voiceParameters list{
        {{"decay", decay, 0.5f, 20.f, "s"}, {"metal", metal, {"brass", "steel", "tin"}}}};
    REQUIRE(list.size() == 2);
    CHECK(list.info(0)->defaultValue == 2.f);
    CHECK(list.info(0)->unit == "s");
    CHECK(list.info(0)->labels.empty());
    CHECK(list.info(1)->defaultValue == 1.f);
    CHECK(list.info(1)->minimum == 0.f);
    CHECK(list.info(1)->maximum == 2.f);

    CHECK(list.set("decay", 100.f));
    CHECK(decay.load() == 20.f);
    CHECK(list.set(0, -1.f));
    CHECK(decay.load() == 0.5f);
    CHECK(list.set("metal", 1.6f));
    CHECK(metal.load() == 2);
    CHECK(list.set("metal", 0.4f));
    CHECK(metal.load() == 0);
    CHECK(list.set("metal", 9.f));
    CHECK(metal.load() == 2);
    CHECK(list.set("metal", -9.f));
    CHECK(metal.load() == 0);

    // The value stays as it was.
    for (const float bad : {kNaN, kInfinity, -kInfinity}) {
      CHECK_FALSE(list.set("decay", bad));
      CHECK_FALSE(list.set(1, bad));
    }
    CHECK(decay.load() == 0.5f);
    CHECK(metal.load() == 0);

    float value = 7.f;
    CHECK_FALSE(list.set("Decay", 1.f));
    CHECK_FALSE(list.set("", 1.f));
    CHECK_FALSE(list.set(-1, 1.f));
    CHECK_FALSE(list.set(2, 1.f));
    CHECK_FALSE(list.get("deca", value));
    CHECK_FALSE(list.get(-1, value));
    CHECK_FALSE(list.get(2, value));
    CHECK(value == 7.f);
    CHECK(list.info(-1) == nullptr);
    CHECK(list.info(2) == nullptr);
    CHECK(list.find("steel") == -1);
    CHECK(list.get(0, value));
    CHECK(value == 0.5f);
  }

  TEST_CASE("voice parameters: a synth keeps the list of each group (#1586)") {
    std::shared_ptr<voiceParameters> first;
    {
      implementationObject impl(nullptr);
      CHECK(impl.getNumGroups() == 0);
      CHECK(impl.getParameterList(0) == nullptr);
      auto proto = std::make_unique<vaVoice>();
      vaVoice other;
      const auto sine = YSE::SYNTH::createVoice(YSE::SYNTH::VOICE_SINE);
      impl.addVoiceGroup(proto.get(), 2, 0, 0, 59);
      impl.addVoiceGroup(sine.get(), 2, 0, 0, 127);
      impl.addVoiceGroup(&other, 0, 0, 0, 127); // no voices, so no group
      impl.addVoiceGroup(&other, 2, 0, 60, 127);
      REQUIRE(impl.getNumGroups() == 3);
      first = impl.getParameterList(0);
      CHECK(first == proto->parameterList());
      CHECK(impl.getParameterList(1) == nullptr);
      CHECK(impl.getParameterList(2) == other.parameterList());
      CHECK(impl.getParameterList(-1) == nullptr);
      CHECK(impl.getParameterList(3) == nullptr);

      // Each group has its own values.
      CHECK(first->set("gain", 0.25f));
      CHECK(other.parameters().gain.load() == 0.8f);

      impl.setup();
      proto.reset();
      CHECK(impl.getParameterList(0) == first);
      CHECK(first->set("gain", 0.5f));
    }
    // The list outlives the prototype and the synth.
    float value = 0.f;
    CHECK(first->get("gain", value));
    CHECK(value == 0.5f);
  }

  TEST_CASE("voice parameters: a note that sounds has the new value in its next block (#1586)") {
    for (const UInt rate : {44100u, 48000u}) {
      CAPTURE(rate);
      const ScopedRate scoped(rate);
      vaVoice changed;
      vaVoice same;
      Player a(changed);
      Player b(same);
      REQUIRE(largestDifference(a.block(), b.block()) == 0.f);

      const auto list = a.impl.getParameterList(0);
      int allocated = 0;
      {
        const TestHelpers::ProbeScope probe;
        list->set("filter_cutoff", 200.f);
        a.block();
        allocated = TestHelpers::g_alloc_count.load();
      }
      CHECK(allocated == 0);
      CHECK(largestDifference(a.impl.getOutputSource().samples[0], b.block()) > 0.01f);
    }
  }

} // TEST_SUITE("synth")
