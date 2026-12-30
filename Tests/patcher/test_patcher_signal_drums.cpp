// Tests for the patcher objects ~kick, ~snare, ~tom, ~hat and ~clap
// (patcher/generatorObjects/dDrums), issue #1599. The sound is that of the DSP::drum
// classes and is tested in Tests/dsp/test_drums.cpp; these show that the hits,
// numbers, messages and arguments reach it, alone and in a rendered patch after a
// JSON round trip.

#include <doctest/doctest.h>
#include <algorithm>
#include <cmath>
#include <memory>
#include <string>
#include "patcher/patcher.hpp"
#include "patcher/patcherImplementation.h"
#include "patcher/pHandle.hpp"
#include "patcher/pObjectList.hpp"
#include "patcher/pRegistry.h"
#include "patcher/generatorObjects/dDrums.h"
#include "headers/constants.hpp"
#include "support/alloc_probe.hpp"
#include "support/audio_helpers.hpp"
#include "utils/misc.hpp"
#include "rendered_patcher.hpp"
#include "sinks.hpp"

using TestHelpers::BufferSink;
using YSE::DSP::buffer;
using YSE::DSP::drum;
using YSE::PATCHER::patcherImplementation;
using YSE::PATCHER::pObject;

namespace {
  constexpr unsigned int N = YSE::STANDARD_BUFFERSIZE;
  constexpr unsigned int SEED = 1599;

  float Peak(buffer& b) {
    float peak = 0.f;
    for (unsigned int i = 0; i < b.getLength(); ++i)
      peak = std::max(peak, std::fabs(b.getPtr()[i]));
    return peak;
  }

  const std::string TYPES[] = {YSE::OBJ::D_KICK, YSE::OBJ::D_SNARE, YSE::OBJ::D_TOM,
                               YSE::OBJ::D_HAT, YSE::OBJ::D_CLAP};

  std::unique_ptr<drum> MakeDrum(const std::string& type) {
    if (type == "~kick") return std::make_unique<YSE::DSP::kickDrum>();
    if (type == "~snare") return std::make_unique<YSE::DSP::snareDrum>();
    if (type == "~tom") return std::make_unique<YSE::DSP::tomDrum>();
    if (type == "~hat") return std::make_unique<YSE::DSP::hiHat>();
    return std::make_unique<YSE::DSP::handClap>();
  }

  // An object next to the DSP class, with the same random sequence, which gets what the
  // object should pass on.
  struct Rig {
    BufferSink out;
    std::unique_ptr<pObject> obj;
    std::unique_ptr<drum> reference;

    explicit Rig(const std::string& type) {
      YSE::RandomSeed(SEED);
      obj.reset(YSE::PATCHER::Register().Get(type));
      REQUIRE(obj != nullptr);
      YSE::RandomSeed(SEED);
      reference = MakeDrum(type);
      TestHelpers::Wire(*obj, 0, out);
    }
    float Step(int blocks = 1) {
      float peak = 0.f;
      for (int i = 0; i < blocks; ++i) {
        obj->ResetDSP();
        obj->Calculate(YSE::T_DSP);
        REQUIRE(out.received != nullptr);
        CHECK(TestHelpers::buffersNearlyEqual(*out.received, reference->process(), 0.f));
        peak = std::max(peak, Peak(*out.received));
      }
      return peak;
    }
    void Send(const std::string& message) {
      obj->GetInlet(0)->SetMessage(message, YSE::T_GUI);
    }
  };
} // namespace

TEST_SUITE("patcher") {

  TEST_CASE("~kick ~snare ~tom ~hat ~clap: registry and shape (#1599)") {
    const char* const names[] = {"~kick", "~snare", "~tom", "~hat", "~clap"};
    for (int t = 0; t < 5; ++t) {
      CAPTURE(names[t]);
      CHECK(TYPES[t] == names[t]);
      YSE::patcher p;
      p.create(1);
      YSE::pHandle* obj = p.CreateObject(TYPES[t].c_str());
      REQUIRE(obj != nullptr);
      CHECK(std::string(obj->Type()) == names[t]);
      CHECK(obj->GetInputs() == 3);
      CHECK(obj->GetOutputs() == 1);
      CHECK(obj->OutputDataType(0) == YSE::OUT_TYPE::BUFFER);

      const std::unique_ptr<pObject> o(YSE::PATCHER::Register().Get(TYPES[t]));
      REQUIRE(o != nullptr);
      CHECK(o->GetCategory() == YSE::PATCHER::pCategory::OSC);
      CHECK(o->IsDSPObject());
      CHECK(o->GetParamCount() == 2);
      // Every setting that is a message is in the documentation of the inlet.
      const std::string doc = o->GetInlet(0)->GetDocDescription();
      const std::unique_ptr<drum> d = MakeDrum(names[t]);
      for (UInt i = drum::DYNAMICS; i < d->settings(); ++i) {
        CAPTURE(d->setting(i).name);
        CHECK(doc.find("'" + std::string(d->setting(i).name) + "'") != std::string::npos);
      }
    }
  }

  TEST_CASE("~kick ~snare ~tom ~hat ~clap: hits and chokes against the DSP class (#1599)") {
    const TestHelpers::ScopedSampleRate rate(48000);
    for (const std::string& type : TYPES) {
      CAPTURE(type);
      Rig rig(type);
      CHECK(rig.Step() == 0.f); // quiet until it is hit
      rig.obj->GetInlet(0)->SetBang(YSE::T_GUI);
      rig.reference->trigger();
      CHECK(rig.Step(10) > 0.2f);
      rig.obj->GetInlet(0)->SetFloat(0.6f, YSE::T_GUI);
      rig.reference->trigger(0.6f);
      CHECK(rig.Step(10) > 0.05f);
      rig.obj->GetInlet(0)->SetInt(1, YSE::T_GUI);
      rig.reference->trigger(1.f);
      CHECK(rig.Step(10) > 0.2f);
      rig.Send("choke");
      rig.reference->choke();
      rig.Step(4);
      CHECK(rig.Step() == 0.f);

      // Nothing sounds at velocity 0 or after a message that it does not know.
      rig.obj->GetInlet(0)->SetFloat(0.f, YSE::T_GUI);
      rig.obj->GetInlet(0)->SetInt(0, YSE::T_GUI);
      rig.obj->GetInlet(0)->SetInt(-1, YSE::T_GUI);
      rig.Send("hit 1");
      rig.Send("");
      CHECK(rig.Step() == 0.f);

      // The last one before a block counts.
      rig.obj->GetInlet(0)->SetFloat(1.f, YSE::T_GUI);
      rig.Send("choke");
      CHECK(rig.Step() == 0.f);
      rig.Send("choke");
      rig.obj->GetInlet(0)->SetFloat(1.f, YSE::T_GUI);
      rig.obj->GetInlet(0)->SetFloat(0.5f, YSE::T_GUI);
      rig.reference->trigger(0.5f);
      CHECK(rig.Step(4) > 0.f);
    }
  }

  TEST_CASE("~kick ~snare ~tom ~hat ~clap: every setting, by message and inlet (#1599)") {
    const TestHelpers::ScopedSampleRate rate(44100);
    for (const std::string& type : TYPES) {
      CAPTURE(type);
      Rig rig(type);
      const auto hit = [&rig] {
        rig.obj->GetInlet(0)->SetFloat(0.7f, YSE::T_GUI);
        rig.reference->trigger(0.7f);
        CHECK(rig.Step(12) > 0.01f);
      };
      for (UInt i = 0; i < rig.reference->settings(); ++i) {
        const YSE::DSP::drumSetting& s = rig.reference->setting(i);
        CAPTURE(s.name);
        rig.Send(std::string(s.name) + " " + std::to_string(s.lowest));
        rig.reference->set(i, s.lowest);
        hit();
        rig.Send(std::string(s.name) + " 100000"); // held to its range, while it sounds
        rig.reference->set(i, s.highest);
        rig.Step(4);
        hit();
        rig.Send(s.name); // no number: as it was
        rig.Send(std::string(s.name) + " loud");
        hit();
        rig.Send(std::string(s.name) + " " + std::to_string(s.initial));
        rig.reference->set(i, std::stof(std::to_string(s.initial)));
      }
      rig.obj->GetInlet(1)->SetFloat(310.5f, YSE::T_GUI);
      rig.reference->set(drum::PITCH, 310.5f);
      hit();
      rig.obj->GetInlet(1)->SetInt(350, YSE::T_GUI);
      rig.reference->set(drum::PITCH, 350.f);
      hit();
      rig.obj->GetInlet(2)->SetFloat(0.4f, YSE::T_GUI);
      rig.reference->set(drum::DECAY, 0.4f);
      hit();
      rig.obj->GetInlet(2)->SetInt(2, YSE::T_GUI);
      rig.reference->set(drum::DECAY, 2.f);
      hit();
      // A list from a message box is the same message.
      rig.obj->GetInlet(0)->SetList("dynamics 1", YSE::T_GUI);
      rig.reference->dynamics(1.f);
      hit();
    }
  }

  TEST_CASE("~kick ~snare ~tom ~hat ~clap: the arguments are the pitch and the decay (#1599)") {
    const TestHelpers::ScopedSampleRate rate(48000);
    for (const std::string& type : TYPES) {
      CAPTURE(type);
      for (const char* const args : {"", "350", "350 0.25"}) {
        CAPTURE(args);
        Rig rig(type);
        rig.obj->SetParams(args);
        const std::string given(args);
        if (!given.empty()) rig.reference->set(drum::PITCH, 350.f);
        if (given.size() > 3) rig.reference->set(drum::DECAY, 0.25f);
        rig.obj->GetInlet(0)->SetBang(YSE::T_GUI);
        rig.reference->trigger();
        CHECK(rig.Step(20) > 0.2f);
      }
    }
  }

  TEST_CASE("~kick ~snare ~tom ~hat ~clap: in a rendered patch, after a JSON round trip "
            "(#1599)") {
    const TestHelpers::ScopedSampleRate rate(48000);
    for (const std::string& type : TYPES) {
      CAPTURE(type);
      std::string dump;
      {
        patcherImplementation src(1, nullptr);
        YSE::pHandle* hit = src.CreateObject(YSE::OBJ::G_RECEIVE, "hit1599");
        YSE::pHandle* pitch = src.CreateObject(YSE::OBJ::G_RECEIVE, "pitch1599");
        YSE::pHandle* decay = src.CreateObject(YSE::OBJ::G_RECEIVE, "decay1599");
        YSE::pHandle* object = src.CreateObject(type.c_str(), "380 0.3");
        YSE::pHandle* dac = src.CreateObject(YSE::OBJ::D_DAC, "");
        for (YSE::pHandle* handle : {hit, pitch, decay, object, dac})
          REQUIRE(handle != nullptr);
        src.Connect(hit, 0, object, 0);
        src.Connect(pitch, 0, object, 1);
        src.Connect(decay, 0, object, 2);
        src.Connect(object, 0, dac, 0);
        dump = src.DumpJSON();
      }
      YSE::RandomSeed(SEED);
      TestHelpers::RenderedPatcher dst(1);
      dst.ParseJSON(dump);
      YSE::RandomSeed(SEED);
      const std::unique_ptr<drum> reference = MakeDrum(type);
      reference->set(drum::PITCH, 380.f).set(drum::DECAY, 0.3f);
      for (int block = 0; block < 40; ++block) {
        CAPTURE(block);
        if (block == 2) {
          REQUIRE(dst.PassData(0.8f, "hit1599", YSE::T_GUI));
          reference->trigger(0.8f);
        }
        if (block == 12) {
          REQUIRE(dst.PassData(330.f, "pitch1599", YSE::T_GUI));
          REQUIRE(dst.PassData(1.f, "decay1599", YSE::T_GUI));
          reference->set(drum::PITCH, 330.f).set(drum::DECAY, 1.f);
        }
        if (block == 20) {
          REQUIRE(dst.PassData("dynamics 0", "hit1599", YSE::T_GUI));
          REQUIRE(dst.PassData(0.4f, "hit1599", YSE::T_GUI));
          reference->dynamics(0.f).trigger(0.4f);
        }
        dst.Calculate(YSE::T_DSP);
        CHECK(TestHelpers::buffersNearlyEqual(dst.output[0], reference->process(), 0.f));
        CHECK((Peak(dst.output[0]) > 0.f) == (block >= 2));
      }
    }
  }

  TEST_CASE("~kick ~snare ~tom ~hat ~clap: the audio thread allocates nothing (#1599)") {
    for (const std::string& type : TYPES) {
      CAPTURE(type);
      Rig rig(type);
      rig.obj->SetParams("300 1");
      rig.obj->Calculate(YSE::T_DSP);
      const std::string messages[] = {"pitch 200",  "decay 2",       "dynamics 1", "variation 1",
                                      "drop 4",     "brightness 1",  "bursts 3",   "metal 0.2",
                                      "snap 0.123", "drop_time 0.1", "unknown 3",  "choke"};
      const TestHelpers::ProbeScope probe;
      for (int inlet = 0; inlet < 3; ++inlet) {
        rig.obj->GetInlet(inlet)->SetFloat(0.5f, YSE::T_DSP);
        rig.obj->GetInlet(inlet)->SetInt(1, YSE::T_DSP);
      }
      for (const std::string& message : messages) {
        rig.obj->GetInlet(0)->SetMessage(message, YSE::T_DSP);
        rig.obj->GetInlet(0)->SetBang(YSE::T_DSP);
        rig.obj->ResetDSP();
        rig.obj->Calculate(YSE::T_DSP);
      }
      CHECK(TestHelpers::g_alloc_count.load() == 0);
    }
  }

} // TEST_SUITE("patcher")
