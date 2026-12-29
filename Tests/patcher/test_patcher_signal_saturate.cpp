// Tests for the ~saturate patcher object (patcher/math/dSaturate), issue #1589. The curves
// are DSP::saturator's and are tested in Tests/dsp/test_saturator.cpp; these show that the
// signals, numbers, words, lists, clear and arguments reach it, alone and in a rendered patch
// after a JSON round trip.

#include <doctest/doctest.h>
#include <algorithm>
#include <cmath>
#include <memory>
#include <string>
#include <vector>
#include "patcher/patcher.hpp"
#include "patcher/patcherImplementation.h"
#include "patcher/pHandle.hpp"
#include "patcher/pObjectList.hpp"
#include "patcher/pRegistry.h"
#include "patcher/math/dSaturate.h"
#include "dsp/operators/saturator.hpp"
#include "headers/constants.hpp"
#include "support/alloc_probe.hpp"
#include "support/audio_helpers.hpp"
#include "support/spectrum.hpp"
#include "rendered_patcher.hpp"
#include "sinks.hpp"

using TestHelpers::BufferSink;
using YSE::DSP::buffer;
using YSE::DSP::saturator;
using YSE::PATCHER::dSaturate;
using YSE::PATCHER::patcherImplementation;

namespace {
  constexpr unsigned int N = YSE::STANDARD_BUFFERSIZE;

  float Peak(buffer& b) {
    float most = 0.f;
    for (unsigned int i = 0; i < b.getLength(); ++i)
      most = std::max(most, std::fabs(b.getPtr()[i]));
    return most;
  }

  void Fill(buffer& b, unsigned int start) {
    for (unsigned int i = 0; i < b.getLength(); ++i) {
      const auto n = static_cast<float>(start + i);
      b.getPtr()[i] = 0.4f * std::sin(n * 0.01f) + 0.2f * std::sin(n * 0.9f);
    }
  }

  // The object next to a DSP class of its own, on the same input.
  struct Rig {
    BufferSink out;
    dSaturate obj;
    saturator reference;
    buffer objIn{N};
    buffer refIn{N};
    unsigned int start = 0;

    Rig() {
      TestHelpers::Wire(obj, 0, out);
    }
    void Send(int inlet, const std::string& message) {
      obj.GetInlet(inlet)->SetMessage(message, YSE::T_GUI);
    }
    // One block of both, with a signal for a setting where there is one.
    void Step(buffer* drive = nullptr, buffer* bias = nullptr) {
      obj.ResetDSP(); // as the patcher does before every block
      Fill(objIn, start);
      Fill(refIn, start);
      start += N;
      obj.GetInlet(0)->SetBuffer(&objIn, YSE::T_GUI);
      if (drive != nullptr) obj.GetInlet(1)->SetBuffer(drive, YSE::T_GUI);
      if (bias != nullptr) obj.GetInlet(2)->SetBuffer(bias, YSE::T_GUI);
      obj.Calculate(YSE::T_DSP);
      buffer& expected = reference(refIn, drive, bias);
      REQUIRE(out.received != nullptr);
      CHECK(Peak(expected) > 0.f);
      CHECK(TestHelpers::buffersNearlyEqual(*out.received, expected, 0.f));
    }
  };
} // namespace

TEST_SUITE("patcher") {

  TEST_CASE("~saturate: registry and shape (#1589)") {
    CHECK(std::string(YSE::OBJ::D_SATURATE) == "~saturate");
    YSE::patcher p;
    p.create(1);
    YSE::pHandle* obj = p.CreateObject(YSE::OBJ::D_SATURATE);
    REQUIRE(obj != nullptr);
    CHECK(std::string(obj->Type()) == "~saturate");
    CHECK(obj->GetInputs() == 3);
    CHECK(obj->GetOutputs() == 1);
    for (unsigned int i = 0; i < 3; ++i)
      CHECK(obj->IsDSPInput(i));
    CHECK(obj->OutputDataType(0) == YSE::OUT_TYPE::BUFFER);

    const std::unique_ptr<YSE::PATCHER::pObject> o(
        YSE::PATCHER::Register().Get(YSE::OBJ::D_SATURATE));
    REQUIRE(o != nullptr);
    CHECK(o->GetCategory() == YSE::PATCHER::pCategory::MATH);
    CHECK(o->IsDSPObject());
    CHECK(o->GetParamCount() == 1);
  }

  TEST_CASE("~saturate: numbers, words, lists and signals against the DSP class (#1589, #1036)") {
    const TestHelpers::ScopedSampleRate rate(48000);
    Rig rig;
    saturator& reference = rig.reference;
    rig.Step(); // the defaults are those of the class

    // Numbers in the right inlets; ints too.
    rig.obj.GetInlet(1)->SetFloat(7.5f, YSE::T_GUI);
    rig.obj.GetInlet(2)->SetFloat(0.3f, YSE::T_GUI);
    reference.drive(7.5f).bias(0.3f);
    rig.Step();
    rig.obj.GetInlet(1)->SetInt(20, YSE::T_GUI);
    rig.obj.GetInlet(2)->SetInt(-1, YSE::T_GUI);
    reference.drive(20.f).bias(-1.f);
    rig.Step();

    // Every shape, in any inlet and letter case, and more than one word in a message.
    rig.Send(0, "hard");
    reference.shape(saturator::HARD);
    rig.Step();
    rig.Send(1, "Asymmetric 12 0.2");
    reference.shape(saturator::ASYMMETRIC).drive(12.f).bias(0.2f);
    rig.Step();
    rig.Send(2, "fold drive 18");
    reference.shape(saturator::FOLD).drive(18.f);
    rig.Step();
    rig.Send(0, "bias 0 soft");
    reference.shape(saturator::SOFT).bias(0.f);
    rig.Step();

    // The words with a number, and a command that arrives as a list.
    rig.obj.GetInlet(0)->SetList("output -6", YSE::T_GUI);
    reference.output(-6.f);
    rig.Step();
    rig.Send(0, "oversampling 4");
    reference.oversampling(4);
    rig.Step();
    rig.Send(0, "oversampling 1");
    reference.oversampling(1);
    rig.Step();
    rig.Send(0, "clear");
    reference.clear();
    rig.Step();

    // Signals win over the numbers and are read for each sample.
    buffer drive(N);
    buffer bias(N);
    for (unsigned int i = 0; i < N; ++i) {
      const float part = static_cast<float>(i) / static_cast<float>(N);
      drive.getPtr()[i] = 24.f * part;
      bias.getPtr()[i] = part - 0.5f;
    }
    rig.Step(&drive, &bias);
    rig.Step(nullptr, &bias);
    rig.Step(&drive);
    rig.Step(); // and back to the numbers

    // What means nothing is ignored, with what comes after it.
    for (const char* message :
         {"drive", "drive nan", "drive abc 5", "tone 0.3", "nan 5", "", "18 0 40"})
      rig.Send(0, message);
    for (int inlet = 1; inlet < 3; ++inlet)
      rig.obj.GetInlet(inlet)->SetFloat(std::nanf(""), YSE::T_GUI);
    rig.Step();
    rig.Step();

    // Unconnected input: silence, also with a bias.
    dSaturate idle;
    BufferSink idleOut;
    TestHelpers::Wire(idle, 0, idleOut);
    idle.SetParams("asymmetric 20 0.5");
    idle.Calculate(YSE::T_DSP);
    REQUIRE(idleOut.received != nullptr);
    CHECK(Peak(*idleOut.received) == 0.f);
  }

  TEST_CASE("~saturate: the arguments are a shape, a drive and a bias (#1589)") {
    const TestHelpers::ScopedSampleRate rate(48000);
    const auto check = [](const std::string& args, const saturator& expected) {
      CAPTURE(args);
      BufferSink out;
      dSaturate obj;
      TestHelpers::Wire(obj, 0, out);
      obj.SetParams(args);
      CHECK(obj.GetParams() == args);
      saturator reference(expected);
      buffer objIn(N);
      buffer refIn(N);
      for (unsigned int block = 0; block < 3; ++block) {
        Fill(objIn, block * N);
        Fill(refIn, block * N);
        obj.ResetDSP();
        obj.GetInlet(0)->SetBuffer(&objIn, YSE::T_GUI);
        obj.Calculate(YSE::T_DSP);
        REQUIRE(out.received != nullptr);
        CHECK(TestHelpers::buffersNearlyEqual(*out.received, reference(refIn), 0.f));
      }
    };

    saturator expected;
    check("", expected);
    check("soft", expected);
    expected.drive(9.f);
    check("9", expected);
    check("soft 9 nonsense 0.7", expected);
    expected.shape(saturator::ASYMMETRIC).drive(18.f).bias(0.2f);
    check("asymmetric 18 0.2", expected);
    check("bias 0.2 Asymmetric 18", expected);
    expected.shape(saturator::HARD).output(-3.f).oversampling(4);
    check("hard 18 0.2 output -3 oversampling 4", expected);
  }

  TEST_CASE("~saturate: in a rendered patch it makes the harmonics of its shape and takes words "
            "and a drive from receives, after a JSON round trip (#1589)") {
    const TestHelpers::ScopedSampleRate rate(48000);
    std::string dump;
    {
      patcherImplementation src(1, nullptr);
      YSE::pHandle* osc = src.CreateObject(YSE::OBJ::D_CYCLE, "1000");
      YSE::pHandle* words = src.CreateObject(YSE::OBJ::G_RECEIVE, "words1589");
      YSE::pHandle* level = src.CreateObject(YSE::OBJ::G_RECEIVE, "drive1589");
      YSE::pHandle* drive = src.CreateObject(YSE::OBJ::D_LINE, "12");
      YSE::pHandle* saturate = src.CreateObject(YSE::OBJ::D_SATURATE, "asymmetric 0 0");
      YSE::pHandle* dac = src.CreateObject(YSE::OBJ::D_DAC, "");
      for (YSE::pHandle* handle : {osc, words, level, drive, saturate, dac})
        REQUIRE(handle != nullptr);
      src.Connect(osc, 0, saturate, 0);
      src.Connect(words, 0, saturate, 0);
      src.Connect(level, 0, drive, 0);
      src.Connect(drive, 0, saturate, 1);
      src.Connect(saturate, 0, dac, 0);
      dump = src.DumpJSON();
    }
    CHECK(dump.find("asymmetric 0 0") != std::string::npos);
    TestHelpers::RenderedPatcher dst(1);
    dst.ParseJSON(dump);
    // The amplitude of a harmonic, once a second has gone by.
    std::vector<float> y;
    const auto render = [&] {
      y.clear();
      for (int block = 0; block < 450; ++block) {
        dst.Calculate(YSE::T_DSP);
        y.insert(y.end(), dst.output[0].getPtr(), dst.output[0].getPtr() + N);
      }
    };
    const auto harmonic = [&y](int which) {
      return TestHelpers::toneAmplitude(y.data() + y.size() - 4800, 4800, which * 1000.0 / 48000.0);
    };
    render();
    CHECK(harmonic(1) > 1.0);
    CHECK(harmonic(2) > 0.05);
    CHECK(harmonic(3) > 0.1);
    CHECK(harmonic(0) < 1e-3);
    REQUIRE(dst.PassData("soft", "words1589", YSE::T_GUI));
    render();
    CHECK(harmonic(2) < 1e-4);
    const double third = harmonic(3);
    CHECK(third > 0.1);
    REQUIRE(dst.PassData("-12 20", "drive1589", YSE::T_GUI));
    render();
    CHECK(harmonic(3) < 0.05 * third);
    CHECK(harmonic(1) > 0.2);
  }

  TEST_CASE("~saturate: numbers, messages and blocks on the audio thread allocate nothing "
            "(#1589)") {
    BufferSink out;
    dSaturate obj;
    TestHelpers::Wire(obj, 0, out);
    obj.SetParams("asymmetric 18 0.2");
    obj.Calculate(YSE::T_DSP);
    buffer in = TestHelpers::makeBuffer(N, 0.6f);
    const std::string messages[] = {"fold",      "hard 12 0.4",    "drive 40 bias 0.9",
                                    "output -3", "oversampling 4", "clear",
                                    "nonsense 3"};
    const TestHelpers::ProbeScope probe;
    for (int inlet = 1; inlet < 3; ++inlet) {
      obj.GetInlet(inlet)->SetInt(1, YSE::T_DSP);
      obj.GetInlet(inlet)->SetFloat(0.5f, YSE::T_DSP);
    }
    for (const std::string& message : messages) {
      obj.GetInlet(0)->SetMessage(message, YSE::T_DSP);
      obj.GetInlet(2)->SetList(message, YSE::T_DSP);
      obj.ResetDSP();
      obj.Calculate(YSE::T_DSP);
    }
    obj.ResetDSP();
    for (int inlet = 0; inlet < 3; ++inlet)
      obj.GetInlet(inlet)->SetBuffer(&in, YSE::T_DSP);
    obj.Calculate(YSE::T_DSP);
    CHECK(TestHelpers::g_alloc_count.load() == 0);
  }

} // TEST_SUITE("patcher")
