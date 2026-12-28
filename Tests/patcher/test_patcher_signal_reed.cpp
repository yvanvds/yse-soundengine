// Tests for the ~reed patcher object (patcher/generatorObjects/dReed), issue #1596.
// The clarinet itself is DSP::reedModel's and is tested in
// Tests/dsp/test_reed_model.cpp; these show that the breath, the signals, numbers,
// messages and arguments reach it, alone and in a rendered patch after a JSON round
// trip.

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
#include "patcher/generatorObjects/dReed.h"
#include "dsp/physical/reedModel.hpp"
#include "headers/constants.hpp"
#include "support/alloc_probe.hpp"
#include "support/audio_helpers.hpp"
#include "support/generator_seed.hpp"
#include "rendered_patcher.hpp"
#include "sinks.hpp"

using TestHelpers::BufferSink;
using YSE::DSP::buffer;
using YSE::DSP::reedModel;
using YSE::PATCHER::dReed;
using YSE::PATCHER::patcherImplementation;

namespace {
  constexpr unsigned int N = YSE::STANDARD_BUFFERSIZE;

  float Peak(buffer& b) {
    float peak = 0.f;
    for (unsigned int i = 0; i < b.getLength(); ++i)
      peak = std::max(peak, std::fabs(b.getPtr()[i]));
    return peak;
  }

  // Makes what is built next start with the same noise each time.
  struct SameNoise {
    SameNoise() {
      TestHelpers::nextGeneratorSeed();
    }
  };

  // A ~reed next to the DSP class, which gets what the object should pass on.
  struct Rig {
    BufferSink out;
    SameNoise first;
    dReed obj;
    SameNoise second;
    reedModel reference;
    float number[4] = {0.f, 220.f, 0.5f, 0.5f};

    Rig() {
      TestHelpers::Wire(obj, 0, out);
    }
    // Blocks with the numbers, but for a signal at inlet `at`.
    void Run(int blocks, int at = -1, buffer* signal = nullptr) {
      buffer in[4] = {TestHelpers::makeBuffer(N, number[0]), TestHelpers::makeBuffer(N, number[1]),
                      TestHelpers::makeBuffer(N, number[2]), TestHelpers::makeBuffer(N, number[3])};
      if (at >= 0) in[at] = *signal;
      for (int i = 0; i < blocks; ++i) {
        CAPTURE(i);
        obj.ResetDSP();
        if (at >= 0) obj.GetInlet(at)->SetBuffer(signal, YSE::T_GUI);
        obj.Calculate(YSE::T_DSP);
        REQUIRE(out.received != nullptr);
        REQUIRE(TestHelpers::buffersNearlyEqual(*out.received,
                                                reference(in[0], in[1], in[2], in[3]), 0.f));
      }
    }
    void Set(int inlet, float value) {
      obj.GetInlet(inlet)->SetFloat(value, YSE::T_GUI);
      number[inlet] = value;
    }
    void Send(const std::string& message) {
      obj.GetInlet(0)->SetMessage(message, YSE::T_GUI);
    }
  };
} // namespace

TEST_SUITE("patcher") {

  TEST_CASE("~reed: registry and shape (#1596)") {
    CHECK(std::string(YSE::OBJ::D_REED) == "~reed");
    YSE::patcher p;
    p.create(1);
    YSE::pHandle* obj = p.CreateObject(YSE::OBJ::D_REED);
    REQUIRE(obj != nullptr);
    CHECK(std::string(obj->Type()) == "~reed");
    CHECK(obj->GetInputs() == 4);
    CHECK(obj->GetOutputs() == 1);
    for (unsigned int i = 0; i < 4; ++i)
      CHECK(obj->IsDSPInput(i));
    CHECK(obj->OutputDataType(0) == YSE::OUT_TYPE::BUFFER);

    const std::unique_ptr<YSE::PATCHER::pObject> o(YSE::PATCHER::Register().Get(YSE::OBJ::D_REED));
    REQUIRE(o != nullptr);
    CHECK(o->GetCategory() == YSE::PATCHER::pCategory::OSC);
    CHECK(o->IsDSPObject());
    CHECK(o->GetParamCount() == 1);
  }

  TEST_CASE("~reed: numbers, messages and signals against the DSP class (#1596, #1036)") {
    const TestHelpers::ScopedSampleRate rate(44100);
    Rig rig;
    rig.Run(3);
    CHECK(Peak(*rig.out.received) == 0.f); // quiet until it is blown
    rig.Set(0, 0.7f);
    rig.Run(100);
    CHECK(Peak(*rig.out.received) > 0.05f);
    rig.Set(1, 330.f);
    rig.Set(2, 0.8f);
    rig.Set(3, 0.3f);
    rig.Run(20);
    rig.Send("noise 0.9");
    rig.Send("bell 0.8");
    rig.Send("vibrato 40 7");
    rig.reference.noise(0.9f).bell(0.8f).vibratoDepth(40.f).vibratoRate(7.f);
    rig.Run(40);
    // The rate stays without a second number; a list from a message box is a message.
    rig.obj.GetInlet(0)->SetList("vibrato 10", YSE::T_GUI);
    rig.reference.vibratoDepth(10.f);
    rig.Run(20);
    // What is no message, or has no number, changes nothing.
    for (const char* wrong : {"vibrato", "vibrato deep 3", "vibrato 90 fast", "noise loud", "bell",
                              "blow 1", "vibratory 3 3", ""})
      rig.Send(wrong);
    rig.Run(20);
    rig.obj.GetInlet(0)->SetInt(1, YSE::T_GUI);
    rig.obj.GetInlet(1)->SetInt(262, YSE::T_GUI);
    rig.obj.GetInlet(2)->SetInt(0, YSE::T_GUI);
    rig.obj.GetInlet(3)->SetInt(1, YSE::T_GUI);
    rig.number[0] = 1.f;
    rig.number[1] = 262.f;
    rig.number[2] = 0.f;
    rig.number[3] = 1.f;
    rig.Run(20);
    CHECK(Peak(*rig.out.received) > 0.05f);

    // A signal wins over the number for as long as it is connected.
    buffer signal(N);
    const float from[] = {0.4f, 250.f, 0.1f, 0.9f};
    const float step[] = {0.003f, 0.2f, 0.005f, -0.005f};
    for (int inlet = 0; inlet < 4; ++inlet) {
      CAPTURE(inlet);
      for (unsigned int i = 0; i < N; ++i)
        signal.getPtr()[i] = from[inlet] + step[inlet] * static_cast<float>(i);
      rig.Run(10, inlet, &signal);
      rig.Run(5);
    }

    rig.Send("clear");
    rig.reference.clear();
    rig.Run(2);
    CHECK(Peak(*rig.out.received) < 0.2f); // from silence, and still blown
    rig.Set(0, 0.f);
    rig.Run(100);
    CHECK(Peak(*rig.out.received) == 0.f);
  }

  TEST_CASE("~reed: the argument is the frequency (#1596)") {
    const TestHelpers::ScopedSampleRate rate(48000);
    for (const float hz : {220.f, 392.f}) {
      CAPTURE(hz);
      Rig rig;
      rig.obj.SetParams(hz == 220.f ? "" : "392");
      rig.number[1] = hz;
      rig.Set(0, 0.6f);
      rig.Run(50);
      CHECK(Peak(*rig.out.received) > 0.02f);
    }
  }

  TEST_CASE("~reed: in a rendered patch, blown by a ramp and slurred from a receive, after a JSON "
            "round trip (#1596)") {
    const TestHelpers::ScopedSampleRate rate(48000);
    std::string dump;
    {
      patcherImplementation src(1, nullptr);
      YSE::pHandle* blow = src.CreateObject(YSE::OBJ::G_RECEIVE, "blow1596");
      YSE::pHandle* ramp = src.CreateObject(YSE::OBJ::D_LINE, "");
      YSE::pHandle* pitch = src.CreateObject(YSE::OBJ::G_RECEIVE, "pitch1596");
      YSE::pHandle* stiff = src.CreateObject(YSE::OBJ::D_SIG, "0.3");
      YSE::pHandle* reed = src.CreateObject(YSE::OBJ::D_REED, "294");
      YSE::pHandle* dac = src.CreateObject(YSE::OBJ::D_DAC, "");
      for (YSE::pHandle* handle : {blow, ramp, pitch, stiff, reed, dac})
        REQUIRE(handle != nullptr);
      src.Connect(blow, 0, ramp, 0);
      src.Connect(ramp, 0, reed, 0);
      src.Connect(pitch, 0, reed, 1);
      src.Connect(stiff, 0, reed, 2);
      src.Connect(reed, 0, dac, 0);
      dump = src.DumpJSON();
    }
    TestHelpers::RenderedPatcher dst(1);
    dst.ParseJSON(dump);
    float level = 0.f;
    const auto run = [&dst, &level](int blocks) {
      float lowest = 1e9f;
      for (int i = 0; i < blocks; ++i) {
        dst.Calculate(YSE::T_DSP);
        level = Peak(dst.output[0]);
        lowest = std::min(lowest, level);
      }
      return lowest;
    };
    // How often the output goes up through 0 in a second, without its high partials.
    const auto pitch = [&dst] {
      int count = 0;
      float low = 0.f;
      float lower = 0.f;
      for (int i = 0; i < 375; ++i) {
        dst.Calculate(YSE::T_DSP);
        for (unsigned int s = 0; s < N; ++s) {
          const float before = lower;
          low += 0.02f * (dst.output[0].getPtr()[s] - low);
          lower += 0.02f * (low - lower);
          if (before < 0.f && lower >= 0.f) ++count;
        }
      }
      return count;
    };
    run(5);
    CHECK(level == 0.f);
    REQUIRE(dst.PassData("0.7 50", "blow1596", YSE::T_GUI)); // in 50 ms
    run(8);
    CHECK(level < 0.02f);
    run(80);
    CHECK(level > 0.05f);
    CHECK(std::abs(pitch() - 294) <= 2);
    REQUIRE(dst.PassData(440.f, "pitch1596", YSE::T_GUI));
    CHECK(run(40) > 0.03f);
    CHECK(std::abs(pitch() - 440) <= 2);
    REQUIRE(dst.PassData("0 50", "blow1596", YSE::T_GUI));
    run(150);
    CHECK(level == 0.f);
  }

  TEST_CASE("~reed: numbers, messages and blocks on the audio thread allocate nothing (#1596)") {
    BufferSink out;
    dReed obj;
    TestHelpers::Wire(obj, 0, out);
    obj.SetParams("100");
    obj.Calculate(YSE::T_DSP);
    buffer in = TestHelpers::makeBuffer(N, 0.6f);
    const std::string messages[] = {"noise 0.7", "bell 0.3", "vibrato 20 6", "vibrato 3", "clear"};
    const TestHelpers::ProbeScope probe;
    for (int inlet = 0; inlet < 4; ++inlet) {
      obj.GetInlet(inlet)->SetInt(1, YSE::T_DSP);
      obj.GetInlet(inlet)->SetFloat(0.5f, YSE::T_DSP);
    }
    for (const std::string& message : messages) {
      obj.GetInlet(0)->SetMessage(message, YSE::T_DSP);
      obj.ResetDSP();
      obj.Calculate(YSE::T_DSP);
    }
    obj.ResetDSP();
    for (int inlet = 0; inlet < 4; ++inlet)
      obj.GetInlet(inlet)->SetBuffer(&in, YSE::T_DSP);
    obj.Calculate(YSE::T_DSP);
    CHECK(TestHelpers::g_alloc_count.load() == 0);
  }

} // TEST_SUITE("patcher")
