// Tests for the ~modal patcher object (patcher/generatorObjects/dModal), issue
// #1595. The resonances are DSP::modalResonator's and are tested in
// Tests/dsp/test_modal_resonator.cpp; these show that the strikes, signals, numbers,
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
#include "patcher/generatorObjects/dModal.h"
#include "dsp/physical/modalResonator.hpp"
#include "headers/constants.hpp"
#include "support/alloc_probe.hpp"
#include "support/audio_helpers.hpp"
#include "rendered_patcher.hpp"
#include "sinks.hpp"

using TestHelpers::BufferSink;
using YSE::DSP::buffer;
using YSE::DSP::modalResonator;
using YSE::PATCHER::dModal;
using YSE::PATCHER::patcherImplementation;

namespace {
  constexpr unsigned int N = YSE::STANDARD_BUFFERSIZE;

  float Peak(buffer& b) {
    float peak = 0.f;
    for (unsigned int i = 0; i < b.getLength(); ++i)
      peak = std::max(peak, std::fabs(b.getPtr()[i]));
    return peak;
  }

  // A ~modal next to the DSP class, which gets what the object should pass on.
  struct Rig {
    BufferSink left;
    BufferSink right;
    dModal obj;
    modalResonator reference;
    float hz = 220.f;
    float where = 0.3f;
    int blocks = 0;

    Rig() {
      TestHelpers::Wire(obj, 0, left);
      TestHelpers::Wire(obj, 1, right);
    }
    // One block; a null signal is a number, or nothing for the excitation.
    void Step(buffer* play = nullptr, buffer* frequency = nullptr, buffer* position = nullptr) {
      CAPTURE(blocks);
      ++blocks;
      obj.ResetDSP();
      buffer* signals[] = {play, frequency, position};
      for (int i = 0; i < 3; ++i)
        if (signals[i] != nullptr) obj.GetInlet(i)->SetBuffer(signals[i], YSE::T_GUI);
      obj.Calculate(YSE::T_DSP);
      REQUIRE(left.received != nullptr);
      REQUIRE(right.received != nullptr);
      buffer in = TestHelpers::makeBuffer(N);
      buffer pitch = TestHelpers::makeBuffer(N, hz);
      buffer place = TestHelpers::makeBuffer(N, where);
      if (play != nullptr) in = *play;
      if (frequency != nullptr) pitch = *frequency;
      if (position != nullptr) place = *position;
      CHECK(TestHelpers::buffersNearlyEqual(*left.received, reference(in, pitch, place), 0.f));
      CHECK(TestHelpers::buffersNearlyEqual(*right.received, reference.right(), 0.f));
    }
    void Send(const std::string& message) {
      obj.GetInlet(0)->SetMessage(message, YSE::T_GUI);
    }
    void Steps(int count = 10) {
      for (int i = 0; i < count; ++i)
        Step();
    }
  };
} // namespace

TEST_SUITE("patcher") {

  TEST_CASE("~modal: registry and shape (#1595)") {
    CHECK(std::string(YSE::OBJ::D_MODAL) == "~modal");
    YSE::patcher p;
    p.create(1);
    YSE::pHandle* obj = p.CreateObject(YSE::OBJ::D_MODAL);
    REQUIRE(obj != nullptr);
    CHECK(std::string(obj->Type()) == "~modal");
    CHECK(obj->GetInputs() == 3);
    CHECK(obj->GetOutputs() == 2);
    for (unsigned int i = 0; i < 3; ++i)
      CHECK(obj->IsDSPInput(i));
    CHECK(obj->OutputDataType(0) == YSE::OUT_TYPE::BUFFER);
    CHECK(obj->OutputDataType(1) == YSE::OUT_TYPE::BUFFER);

    const std::unique_ptr<YSE::PATCHER::pObject> o(YSE::PATCHER::Register().Get(YSE::OBJ::D_MODAL));
    REQUIRE(o != nullptr);
    CHECK(o->GetCategory() == YSE::PATCHER::pCategory::OSC);
    CHECK(o->IsDSPObject());
    CHECK(o->GetParamCount() == 3);
  }

  TEST_CASE("~modal: a bang, a number and a message strike it (#1595)") {
    const TestHelpers::ScopedSampleRate rate(48000);
    Rig rig;
    rig.Step();
    CHECK(Peak(*rig.left.received) == 0.f); // quiet until it is struck

    const auto struck = [&rig](float velocity) {
      rig.reference.frequency(rig.hz).strike(velocity);
      rig.Steps(6);
      CHECK(Peak(*rig.left.received) > 0.01f);
      rig.Send("clear");
      rig.reference.clear();
      rig.Step();
      CHECK(Peak(*rig.left.received) == 0.f);
    };
    rig.obj.GetInlet(0)->SetBang(YSE::T_GUI);
    struck(1.f);
    rig.obj.GetInlet(0)->SetFloat(0.4f, YSE::T_GUI);
    struck(0.4f);
    rig.obj.GetInlet(0)->SetInt(1, YSE::T_GUI);
    struck(1.f);
    rig.Send("strike 0.3");
    struck(0.3f);
    rig.Send("strike");
    struck(1.f);

    // Nothing sounds at velocity 0, a wrong message or a wrong number.
    rig.obj.GetInlet(0)->SetFloat(0.f, YSE::T_GUI);
    rig.Send("strike hard");
    rig.Send("hit 1");
    rig.Send("");
    rig.Step();
    CHECK(Peak(*rig.left.received) == 0.f);

    // The last of two in a block.
    rig.obj.GetInlet(0)->SetFloat(0.9f, YSE::T_GUI);
    rig.obj.GetInlet(0)->SetFloat(0.2f, YSE::T_GUI);
    rig.reference.frequency(rig.hz).strike(0.2f);
    rig.Steps(2);
  }

  TEST_CASE("~modal: numbers, messages and signals against the DSP class (#1595, #1036)") {
    const TestHelpers::ScopedSampleRate rate(44100);
    Rig rig;
    rig.Send("table bell");
    rig.Send("decay 2.5");
    rig.Send("structure 0.3");
    rig.Send("brightness 0.8");
    rig.Send("hardness 0.9");
    rig.Send("modes 20");
    rig.Send("spread 0.6");
    rig.obj.GetInlet(1)->SetFloat(330.f, YSE::T_GUI);
    rig.obj.GetInlet(2)->SetFloat(0.1f, YSE::T_GUI);
    rig.hz = 330.f;
    rig.where = 0.1f;
    rig.reference.table(YSE::DSP::MODAL_BELL).decay(2.5f).structure(0.3f).brightness(0.8f);
    rig.reference.hardness(0.9f).modes(20).spread(0.6f).frequency(330.f).position(0.1f);
    rig.obj.GetInlet(0)->SetBang(YSE::T_GUI);
    rig.reference.strike();
    rig.Steps();
    CHECK(Peak(*rig.left.received) > 0.05f);
    CHECK_FALSE(TestHelpers::buffersNearlyEqual(*rig.left.received, *rig.right.received, 1e-3f));

    // While it sounds; a list from a message box is the same message.
    rig.obj.GetInlet(1)->SetInt(294, YSE::T_GUI);
    rig.obj.GetInlet(2)->SetInt(1, YSE::T_GUI);
    rig.hz = 294.f;
    rig.where = 1.f;
    rig.Steps();
    rig.obj.GetInlet(0)->SetList("damping 0.4", YSE::T_GUI);
    rig.reference.damping(0.4f);
    rig.Steps();
    rig.Send("decay"); // no number: as it was
    rig.Send("brightness loud");
    rig.Send("table organ");
    rig.Send("modes -5"); // held to its range
    rig.reference.modes(1);
    rig.Steps();

    // Signals win over the numbers for as long as they are connected.
    buffer play(N);
    buffer bend(N);
    buffer place(N);
    for (unsigned int i = 0; i < N; ++i) {
      const auto k = static_cast<float>(i);
      play.getPtr()[i] = 0.2f * std::sin(k * 0.3f);
      bend.getPtr()[i] = 150.f + 0.1f * k;
      place.getPtr()[i] = 0.001f * k;
    }
    for (int i = 0; i < 5; ++i)
      rig.Step(&play, &bend, &place);
    rig.Step(&play);
    rig.Step(nullptr, &bend);
    rig.Step(nullptr, nullptr, &place);
    rig.Steps();
  }

  TEST_CASE("~modal: modes of its own (#1595)") {
    const TestHelpers::ScopedSampleRate rate(48000);
    Rig rig;
    rig.obj.SetParams("own 300 1");
    rig.hz = 300.f;
    rig.reference.table(YSE::DSP::MODAL_OWN).frequency(300.f).decay(1.f);
    const auto strike = [&rig] {
      rig.obj.GetInlet(0)->SetBang(YSE::T_GUI);
      rig.reference.strike();
      rig.Steps();
      return Peak(*rig.left.received);
    };
    CHECK(strike() == 0.f); // none is set
    rig.Send("mode 0 1");
    rig.reference.mode(0, {1.f, 1.f, 1.f});
    CHECK(strike() > 0.1f);
    rig.Send("mode 1 2.7 0.5");
    rig.Send("mode 63 5.1 -0.3 0.2");
    rig.reference.mode(1, {2.7f, 0.5f, 1.f}).mode(63, {5.1f, -0.3f, 0.2f});
    CHECK(strike() > 0.1f);
    // Wrong ones change nothing.
    for (const char* const wrong : {"mode", "mode 0", "mode 64 1", "mode -1 1", "mode 0.5 1",
                                    "mode 0 high", "mode 0 1 loud", "mode 0 1 1 long"})
      rig.Send(wrong);
    CHECK(strike() > 0.1f);
  }

  TEST_CASE("~modal: the arguments are the table, the frequency and the decay (#1595)") {
    const TestHelpers::ScopedSampleRate rate(48000);
    const auto check = [](const std::string& args, YSE::DSP::MODAL_TABLE table, float hz,
                          float decay) {
      CAPTURE(args);
      Rig rig;
      rig.obj.SetParams(args);
      rig.hz = hz;
      rig.reference.table(table).frequency(hz).decay(decay).strike();
      rig.obj.GetInlet(0)->SetBang(YSE::T_GUI);
      rig.Steps(20);
    };
    check("", YSE::DSP::MODAL_BAR, 220.f, 2.f);
    check("bell", YSE::DSP::MODAL_BELL, 220.f, 2.f);
    check("glass 700 0.5", YSE::DSP::MODAL_GLASS, 700.f, 0.5f);
    check("organ 90", YSE::DSP::MODAL_BAR, 90.f, 2.f);
    const char* const names[] = {"string", "bar",      "marimba", "bell",
                                 "plate",  "membrane", "glass",   "box"};
    for (int i = 0; i < YSE::DSP::MODAL_OWN; ++i)
      check(names[i], static_cast<YSE::DSP::MODAL_TABLE>(i), 220.f, 2.f);
  }

  TEST_CASE("~modal: in a rendered patch, struck and tuned from receives, after a JSON round "
            "trip (#1595)") {
    const TestHelpers::ScopedSampleRate rate(48000);
    std::string dump;
    {
      patcherImplementation src(1, nullptr);
      YSE::pHandle* play = src.CreateObject(YSE::OBJ::G_RECEIVE, "play1595");
      YSE::pHandle* pitch = src.CreateObject(YSE::OBJ::G_RECEIVE, "pitch1595");
      YSE::pHandle* place = src.CreateObject(YSE::OBJ::D_SIG, "0.1");
      YSE::pHandle* modal = src.CreateObject(YSE::OBJ::D_MODAL, "plate 147 0.6");
      YSE::pHandle* dac = src.CreateObject(YSE::OBJ::D_DAC, "");
      for (YSE::pHandle* handle : {play, pitch, place, modal, dac})
        REQUIRE(handle != nullptr);
      src.Connect(play, 0, modal, 0);
      src.Connect(pitch, 0, modal, 1);
      src.Connect(place, 0, modal, 2);
      src.Connect(modal, 0, dac, 0);
      dump = src.DumpJSON();
    }
    TestHelpers::RenderedPatcher dst(1);
    dst.ParseJSON(dump);

    modalResonator reference;
    reference.table(YSE::DSP::MODAL_PLATE).decay(0.6f);
    buffer in = TestHelpers::makeBuffer(N);
    buffer hz = TestHelpers::makeBuffer(N, 147.f);
    buffer place = TestHelpers::makeBuffer(N, 0.1f);
    for (int block = 0; block < 40; ++block) {
      CAPTURE(block);
      if (block == 2) {
        REQUIRE(dst.PassData(0.8f, "play1595", YSE::T_GUI));
        reference.frequency(147.f).strike(0.8f);
      }
      if (block == 15) {
        REQUIRE(dst.PassData(165.f, "pitch1595", YSE::T_GUI));
        hz = 165.f;
      }
      if (block == 25) {
        REQUIRE(dst.PassData("strike 0.5", "play1595", YSE::T_GUI));
        reference.frequency(165.f).strike(0.5f);
      }
      dst.Calculate(YSE::T_DSP);
      CHECK(TestHelpers::buffersNearlyEqual(dst.output[0], reference(in, hz, place), 0.f));
      CHECK((Peak(dst.output[0]) > 0.f) == (block >= 2));
    }
  }

  TEST_CASE("~modal: numbers, messages and blocks on the audio thread allocate nothing "
            "(#1595)") {
    BufferSink out;
    dModal obj;
    TestHelpers::Wire(obj, 0, out);
    obj.SetParams("bell 100 2");
    obj.Calculate(YSE::T_DSP);
    buffer in = TestHelpers::makeBuffer(N, 0.1f);
    buffer hz = TestHelpers::makeBuffer(N, 90.f);
    buffer place = TestHelpers::makeBuffer(N, 0.1f);
    const std::string messages[] = {"strike 0.7",    "strike",     "decay 1",      "brightness 1",
                                    "structure 0.4", "table own",  "hardness 0.3", "mode 3 2 0.5 1",
                                    "modes 12",      "spread 0.4", "damping 0.1",  "clear"};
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
    obj.GetInlet(2)->SetBuffer(&place, YSE::T_DSP);
    obj.Calculate(YSE::T_DSP);
    CHECK(TestHelpers::g_alloc_count.load() == 0);
  }

} // TEST_SUITE("patcher")
