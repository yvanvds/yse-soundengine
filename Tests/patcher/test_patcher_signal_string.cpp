// Tests for the ~string patcher object (patcher/generatorObjects/dString), issue
// #1594. The string itself is DSP::stringModel's and is tested in
// Tests/dsp/test_string_model.cpp; these show that the plucks, signals, numbers,
// messages and arguments reach it, alone and in a rendered patch after a JSON
// round trip.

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
#include "patcher/generatorObjects/dString.h"
#include "dsp/physical/stringModel.hpp"
#include "headers/constants.hpp"
#include "support/alloc_probe.hpp"
#include "support/audio_helpers.hpp"
#include "rendered_patcher.hpp"
#include "sinks.hpp"

using TestHelpers::BufferSink;
using YSE::DSP::buffer;
using YSE::DSP::stringModel;
using YSE::PATCHER::dString;
using YSE::PATCHER::patcherImplementation;

namespace {
  constexpr unsigned int N = YSE::STANDARD_BUFFERSIZE;

  float Peak(buffer& b) {
    float peak = 0.f;
    for (unsigned int i = 0; i < b.getLength(); ++i)
      peak = std::max(peak, std::fabs(b.getPtr()[i]));
    return peak;
  }

  // A ~string next to the DSP class, which gets what the object should pass on.
  struct Rig {
    BufferSink out;
    dString obj;
    stringModel reference;
    float hz = 220.f;
    float hand = 0.f;
    int blocks = 0;

    Rig() {
      TestHelpers::Wire(obj, 0, out);
    }
    // One block; a null signal is a number, or nothing for the excitation.
    void Step(buffer* play = nullptr, buffer* frequency = nullptr, buffer* damping = nullptr) {
      CAPTURE(blocks);
      ++blocks;
      obj.ResetDSP();
      buffer* signals[] = {play, frequency, damping};
      for (int i = 0; i < 3; ++i)
        if (signals[i] != nullptr) obj.GetInlet(i)->SetBuffer(signals[i], YSE::T_GUI);
      obj.Calculate(YSE::T_DSP);
      REQUIRE(out.received != nullptr);
      buffer in = TestHelpers::makeBuffer(N);
      buffer pitch = TestHelpers::makeBuffer(N, hz);
      buffer damp = TestHelpers::makeBuffer(N, hand);
      if (play != nullptr) in = *play;
      if (frequency != nullptr) pitch = *frequency;
      if (damping != nullptr) damp = *damping;
      CHECK(TestHelpers::buffersNearlyEqual(*out.received, reference(in, pitch, damp), 0.f));
    }
    void Send(const std::string& message) {
      obj.GetInlet(0)->SetMessage(message, YSE::T_GUI);
    }
  };
} // namespace

TEST_SUITE("patcher") {

  TEST_CASE("~string: registry and shape (#1594)") {
    CHECK(std::string(YSE::OBJ::D_STRING) == "~string");
    YSE::patcher p;
    p.create(1);
    YSE::pHandle* obj = p.CreateObject(YSE::OBJ::D_STRING);
    REQUIRE(obj != nullptr);
    CHECK(std::string(obj->Type()) == "~string");
    CHECK(obj->GetInputs() == 3);
    CHECK(obj->GetOutputs() == 1);
    for (unsigned int i = 0; i < 3; ++i)
      CHECK(obj->IsDSPInput(i));
    CHECK(obj->OutputDataType(0) == YSE::OUT_TYPE::BUFFER);

    const std::unique_ptr<YSE::PATCHER::pObject> o(
        YSE::PATCHER::Register().Get(YSE::OBJ::D_STRING));
    REQUIRE(o != nullptr);
    CHECK(o->GetCategory() == YSE::PATCHER::pCategory::OSC);
    CHECK(o->IsDSPObject());
    CHECK(o->GetParamCount() == 2);
  }

  TEST_CASE("~string: a bang, a number and a message play it (#1594)") {
    const TestHelpers::ScopedSampleRate rate(48000);
    Rig rig;
    rig.Step();
    CHECK(Peak(*rig.out.received) == 0.f); // quiet until it is played

    const auto played = [&rig] {
      rig.reference.frequency(rig.hz);
      for (int i = 0; i < 6; ++i)
        rig.Step();
      CHECK(Peak(*rig.out.received) > 0.01f);
      rig.Send("clear");
      rig.reference.clear();
      rig.Step();
      CHECK(Peak(*rig.out.received) == 0.f);
    };
    rig.obj.GetInlet(0)->SetBang(YSE::T_GUI);
    rig.reference.pluck();
    played();
    rig.obj.GetInlet(0)->SetFloat(0.4f, YSE::T_GUI);
    rig.reference.pluck(0.4f);
    played();
    rig.obj.GetInlet(0)->SetInt(1, YSE::T_GUI);
    rig.reference.pluck();
    played();
    rig.Send("pluck 0.3");
    rig.reference.pluck(0.3f);
    played();
    rig.Send("pluck");
    rig.reference.pluck();
    played();
    rig.Send("strike 0.6");
    rig.reference.strike(0.6f);
    played();
    rig.Send("strike");
    rig.reference.strike();
    played();

    // Nothing plays at velocity 0, a wrong message or a wrong number.
    rig.obj.GetInlet(0)->SetFloat(0.f, YSE::T_GUI);
    rig.Send("strike 0");
    rig.Send("pluck hard");
    rig.Send("pick 1");
    rig.Send("");
    rig.Step();
    CHECK(Peak(*rig.out.received) == 0.f);

    // The last of two in a block, and both of a pluck and a strike.
    rig.obj.GetInlet(0)->SetFloat(0.9f, YSE::T_GUI);
    rig.obj.GetInlet(0)->SetFloat(0.2f, YSE::T_GUI);
    rig.Send("strike 0.1");
    rig.reference.frequency(rig.hz);
    rig.reference.pluck(0.2f).strike(0.1f);
    rig.Step();
    rig.Step();
  }

  TEST_CASE("~string: numbers, messages and signals against the DSP class (#1594, #1036)") {
    const TestHelpers::ScopedSampleRate rate(44100);
    Rig rig;
    const auto steps = [&rig] {
      for (int i = 0; i < 10; ++i)
        rig.Step();
    };
    rig.Send("decay 2.5");
    rig.Send("brightness 0.8");
    rig.Send("stiffness 0.6");
    rig.Send("position 0.3");
    rig.Send("hardness 0.9");
    rig.Send("detune 6");
    rig.obj.GetInlet(1)->SetFloat(110.f, YSE::T_GUI);
    rig.hz = 110.f;
    rig.reference.frequency(110.f).decay(2.5f).brightness(0.8f).stiffness(0.6f);
    rig.reference.position(0.3f).hardness(0.9f).detune(6.f);
    rig.obj.GetInlet(0)->SetBang(YSE::T_GUI);
    rig.reference.pluck();
    steps();
    CHECK(Peak(*rig.out.received) > 0.05f);

    // While it sounds; a list from a message box is the same message.
    rig.obj.GetInlet(1)->SetInt(131, YSE::T_GUI);
    rig.hz = 131.f;
    steps();
    rig.obj.GetInlet(2)->SetFloat(0.4f, YSE::T_GUI);
    rig.hand = 0.4f;
    rig.obj.GetInlet(0)->SetList("decay 1", YSE::T_GUI);
    rig.reference.decay(1.f);
    steps();
    rig.Send("decay"); // no number: as it was
    rig.Send("brightness loud");
    rig.obj.GetInlet(2)->SetInt(0, YSE::T_GUI);
    rig.hand = 0.f;
    steps();

    // Signals win over the numbers for as long as they are connected.
    buffer play(N);
    buffer bend(N);
    buffer hand(N);
    for (unsigned int i = 0; i < N; ++i) {
      const auto k = static_cast<float>(i);
      play.getPtr()[i] = 0.02f * std::sin(k * 0.3f);
      bend.getPtr()[i] = 150.f + 0.1f * k;
      hand.getPtr()[i] = 0.001f * k;
    }
    for (int i = 0; i < 5; ++i)
      rig.Step(&play, &bend, &hand);
    rig.Step(&play);
    rig.Step(nullptr, &bend);
    rig.Step(nullptr, nullptr, &hand);
    steps();
  }

  TEST_CASE("~string: the arguments are the frequency and the decay (#1594)") {
    const TestHelpers::ScopedSampleRate rate(48000);
    const auto check = [](const std::string& args, float hz, float decay) {
      CAPTURE(args);
      Rig rig;
      rig.obj.SetParams(args);
      rig.hz = hz;
      rig.reference.frequency(hz).decay(decay).pluck();
      rig.obj.GetInlet(0)->SetBang(YSE::T_GUI);
      for (int i = 0; i < 20; ++i)
        rig.Step();
    };
    check("", 220.f, 4.f);
    check("90", 90.f, 4.f);
    check("330 0.2", 330.f, 0.2f);
  }

  TEST_CASE("~string: in a rendered patch, played and bent from receives, after a JSON round "
            "trip (#1594)") {
    const TestHelpers::ScopedSampleRate rate(48000);
    std::string dump;
    {
      patcherImplementation src(1, nullptr);
      YSE::pHandle* play = src.CreateObject(YSE::OBJ::G_RECEIVE, "play1594");
      YSE::pHandle* pitch = src.CreateObject(YSE::OBJ::G_RECEIVE, "pitch1594");
      YSE::pHandle* hand = src.CreateObject(YSE::OBJ::D_SIG, "0.25");
      YSE::pHandle* string = src.CreateObject(YSE::OBJ::D_STRING, "147 0.6");
      YSE::pHandle* dac = src.CreateObject(YSE::OBJ::D_DAC, "");
      for (YSE::pHandle* handle : {play, pitch, hand, string, dac})
        REQUIRE(handle != nullptr);
      src.Connect(play, 0, string, 0);
      src.Connect(pitch, 0, string, 1);
      src.Connect(hand, 0, string, 2);
      src.Connect(string, 0, dac, 0);
      dump = src.DumpJSON();
    }
    TestHelpers::RenderedPatcher dst(1);
    dst.ParseJSON(dump);

    stringModel reference;
    reference.decay(0.6f);
    buffer in = TestHelpers::makeBuffer(N);
    buffer hz = TestHelpers::makeBuffer(N, 147.f);
    buffer hand = TestHelpers::makeBuffer(N, 0.25f);
    for (int block = 0; block < 40; ++block) {
      CAPTURE(block);
      if (block == 2) {
        REQUIRE(dst.PassData(0.8f, "play1594", YSE::T_GUI));
        reference.frequency(147.f).pluck(0.8f);
      }
      if (block == 15) {
        REQUIRE(dst.PassData(165.f, "pitch1594", YSE::T_GUI));
        hz = 165.f;
      }
      if (block == 25) {
        REQUIRE(dst.PassData("strike 0.5", "play1594", YSE::T_GUI));
        reference.strike(0.5f);
      }
      dst.Calculate(YSE::T_DSP);
      CHECK(TestHelpers::buffersNearlyEqual(dst.output[0], reference(in, hz, hand), 0.f));
      CHECK((Peak(dst.output[0]) > 0.f) == (block >= 2));
    }
  }

  TEST_CASE("~string: numbers, messages and blocks on the audio thread allocate nothing "
            "(#1594)") {
    BufferSink out;
    dString obj;
    TestHelpers::Wire(obj, 0, out);
    obj.SetParams("100 2");
    obj.Calculate(YSE::T_DSP);
    buffer in = TestHelpers::makeBuffer(N, 0.1f);
    buffer hz = TestHelpers::makeBuffer(N, 90.f);
    buffer hand = TestHelpers::makeBuffer(N, 0.1f);
    const std::string messages[] = {"strike 0.7",   "pluck",         "decay 1",
                                    "brightness 1", "stiffness 0.4", "position 0.2",
                                    "hardness 0.3", "detune 3",      "clear"};
    const TestHelpers::ProbeScope probe;
    for (int inlet = 0; inlet < 3; ++inlet) {
      obj.GetInlet(inlet)->SetFloat(0.5f, YSE::T_DSP);
      obj.GetInlet(inlet)->SetInt(1, YSE::T_DSP);
    }
    for (const std::string& message : messages) {
      obj.GetInlet(0)->SetMessage(message, YSE::T_DSP);
      obj.GetInlet(0)->SetBang(YSE::T_DSP);
      obj.ResetDSP();
      obj.Calculate(YSE::T_DSP);
    }
    obj.ResetDSP();
    obj.GetInlet(0)->SetBuffer(&in, YSE::T_DSP);
    obj.GetInlet(1)->SetBuffer(&hz, YSE::T_DSP);
    obj.GetInlet(2)->SetBuffer(&hand, YSE::T_DSP);
    obj.Calculate(YSE::T_DSP);
    CHECK(TestHelpers::g_alloc_count.load() == 0);
  }

} // TEST_SUITE("patcher")
