// Tests for the ~vafilter patcher object (patcher/filters/dVafilter), issue #1590.
// The filtering is DSP::analogFilter's and is tested in Tests/dsp/test_analog_filter.cpp;
// these show that the signals, numbers, words, lists, clear and arguments reach it, alone
// and in a rendered patch after a JSON round trip.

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
#include "patcher/filters/dVafilter.h"
#include "dsp/filters/analogFilter.hpp"
#include "headers/constants.hpp"
#include "support/alloc_probe.hpp"
#include "support/audio_helpers.hpp"
#include "rendered_patcher.hpp"
#include "sinks.hpp"

using TestHelpers::BufferSink;
using YSE::DSP::analogFilter;
using YSE::DSP::buffer;
using YSE::PATCHER::dVafilter;
using YSE::PATCHER::patcherImplementation;

namespace {
  constexpr unsigned int N = YSE::STANDARD_BUFFERSIZE;

  float Peak(buffer& b) {
    float most = 0.f;
    for (unsigned int i = 0; i < b.getLength(); ++i)
      most = std::max(most, std::fabs(b.getPtr()[i]));
    return most;
  }

  // The object next to a DSP class of its own, on the same input.
  struct Rig {
    BufferSink out;
    dVafilter obj;
    analogFilter reference;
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
    void Step(buffer* cutoff = nullptr, buffer* resonance = nullptr, buffer* drive = nullptr) {
      obj.ResetDSP(); // as the patcher does before every block
      for (unsigned int i = 0; i < N; ++i) {
        const auto n = static_cast<float>(start + i);
        objIn.getPtr()[i] = 0.4f * std::sin(n * 0.01f) + 0.2f * std::sin(n * 0.9f);
        refIn.getPtr()[i] = objIn.getPtr()[i];
      }
      start += N;
      buffer* const settings[] = {cutoff, resonance, drive};
      obj.GetInlet(0)->SetBuffer(&objIn, YSE::T_GUI);
      for (int i = 0; i < 3; ++i)
        if (settings[i] != nullptr) obj.GetInlet(i + 1)->SetBuffer(settings[i], YSE::T_GUI);
      obj.Calculate(YSE::T_DSP);
      buffer& expected = reference(refIn, cutoff, resonance, drive);
      REQUIRE(out.received != nullptr);
      CHECK(Peak(expected) > 0.f);
      CHECK(TestHelpers::buffersNearlyEqual(*out.received, expected, 0.f));
    }
  };
} // namespace

TEST_SUITE("patcher") {

  TEST_CASE("~vafilter: registry and shape (#1590)") {
    CHECK(std::string(YSE::OBJ::D_VAFILTER) == "~vafilter");
    YSE::patcher p;
    p.create(1);
    YSE::pHandle* obj = p.CreateObject(YSE::OBJ::D_VAFILTER);
    REQUIRE(obj != nullptr);
    CHECK(std::string(obj->Type()) == "~vafilter");
    CHECK(obj->GetInputs() == 4);
    CHECK(obj->GetOutputs() == 1);
    for (unsigned int i = 0; i < 4; ++i)
      CHECK(obj->IsDSPInput(i));
    CHECK(obj->OutputDataType(0) == YSE::OUT_TYPE::BUFFER);

    const std::unique_ptr<YSE::PATCHER::pObject> o(
        YSE::PATCHER::Register().Get(YSE::OBJ::D_VAFILTER));
    REQUIRE(o != nullptr);
    CHECK(o->GetCategory() == YSE::PATCHER::pCategory::FILTER);
    CHECK(o->IsDSPObject());
    CHECK(o->GetParamCount() == 1);
  }

  TEST_CASE("~vafilter: numbers, words, lists and signals against the DSP class (#1590, #1036)") {
    const TestHelpers::ScopedSampleRate rate(48000);
    Rig rig;
    analogFilter& reference = rig.reference;
    rig.Step(); // the defaults are those of the class

    // Numbers in the right inlets; ints too. Each is reached in a straight line.
    rig.obj.GetInlet(1)->SetFloat(700.f, YSE::T_GUI);
    rig.obj.GetInlet(2)->SetFloat(0.6f, YSE::T_GUI);
    rig.obj.GetInlet(3)->SetFloat(6.f, YSE::T_GUI);
    reference.cutoff(700.f).resonance(0.6f).drive(6.f);
    rig.Step();
    rig.obj.GetInlet(1)->SetInt(2000, YSE::T_GUI);
    rig.obj.GetInlet(2)->SetInt(0, YSE::T_GUI);
    rig.obj.GetInlet(3)->SetInt(12, YSE::T_GUI);
    reference.cutoff(2000.f).resonance(0.f).drive(12.f);
    rig.Step();

    // Every model and mode, in any inlet and letter case, and more than one in a message.
    rig.Send(0, "bandpass");
    reference.mode(analogFilter::BANDPASS);
    rig.Step();
    rig.Send(1, "HighPass");
    reference.mode(analogFilter::HIGHPASS);
    rig.Step();
    rig.Send(0, "lowpass12");
    reference.mode(analogFilter::LOWPASS_12);
    rig.Step();
    rig.Send(3, "diode lowpass24 900 0.5 3");
    reference.model(analogFilter::DIODE_LADDER).cutoff(900.f).resonance(0.5f).drive(3.f);
    rig.Step();
    rig.Send(0, "sallenkey highpass");
    reference.model(analogFilter::SALLEN_KEY).mode(analogFilter::HIGHPASS);
    rig.Step();
    rig.Send(0, "statevariable notch");
    reference.model(analogFilter::STATE_VARIABLE).mode(analogFilter::NOTCH);
    rig.Step();
    // A mode that a model does not have waits for one that does.
    rig.Send(0, "sallenkey");
    reference.model(analogFilter::SALLEN_KEY);
    CHECK(reference.mode() == analogFilter::LOWPASS_12);
    rig.Step();
    rig.Send(0, "transistor");
    reference.model(analogFilter::TRANSISTOR_LADDER).mode(analogFilter::LOWPASS_24);
    rig.Step();
    rig.Send(0, "statevariable");
    reference.model(analogFilter::STATE_VARIABLE).mode(analogFilter::NOTCH);
    rig.Step();
    // A plain low-pass is the steepest one.
    rig.Send(0, "lowpass");
    reference.mode(analogFilter::LOWPASS_12);
    rig.Step();
    rig.Send(0, "transistor");
    reference.model(analogFilter::TRANSISTOR_LADDER).mode(analogFilter::LOWPASS_24);
    rig.Step();

    // The words with a number, and a command that arrives as a list.
    rig.Send(0, "cutoff 1200 resonance 0.8");
    rig.Send(2, "drive 18");
    reference.cutoff(1200.f).resonance(0.8f).drive(18.f);
    rig.Step();
    rig.obj.GetInlet(0)->SetList("makeup 1", YSE::T_GUI);
    reference.makeup(true);
    rig.Step();
    rig.Send(0, "makeup 0");
    reference.makeup(false);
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
    buffer cutoff(N);
    buffer resonance(N);
    buffer drive(N);
    for (unsigned int i = 0; i < N; ++i) {
      const float part = static_cast<float>(i) / static_cast<float>(N);
      cutoff.getPtr()[i] = 400.f + 2000.f * part;
      resonance.getPtr()[i] = part;
      drive.getPtr()[i] = 24.f * part;
    }
    rig.Step(&cutoff, &resonance, &drive);
    rig.Step(nullptr, &resonance);
    rig.Step(&cutoff);
    rig.Step(); // and back to the numbers

    // What means nothing is ignored, with what comes after it.
    for (const char* message : {"cutoff", "cutoff nan", "cutoff abc 500", "Q 0.3", "nan 5",
                                "ladder 300", "", "1200 0.8 18 40"})
      rig.Send(0, message);
    for (int inlet = 1; inlet < 4; ++inlet)
      rig.obj.GetInlet(inlet)->SetFloat(std::nanf(""), YSE::T_GUI);
    rig.Step();
    rig.Step();

    // Unconnected input: silence.
    dVafilter idle;
    BufferSink idleOut;
    TestHelpers::Wire(idle, 0, idleOut);
    idle.Calculate(YSE::T_DSP);
    REQUIRE(idleOut.received != nullptr);
    CHECK(Peak(*idleOut.received) == 0.f);
  }

  TEST_CASE("~vafilter: the arguments are a model, a mode and three numbers (#1590)") {
    const TestHelpers::ScopedSampleRate rate(48000);
    const auto check = [](const std::string& args, const analogFilter& expected) {
      CAPTURE(args);
      BufferSink out;
      dVafilter obj;
      TestHelpers::Wire(obj, 0, out);
      obj.SetParams(args);
      CHECK(obj.GetParams() == args);
      analogFilter reference(expected);
      buffer objIn(N);
      buffer refIn(N);
      for (unsigned int block = 0; block < 3; ++block) {
        for (unsigned int i = 0; i < N; ++i) {
          objIn.getPtr()[i] = std::sin(static_cast<float>(block * N + i) * 0.05f);
          refIn.getPtr()[i] = objIn.getPtr()[i];
        }
        obj.ResetDSP();
        obj.GetInlet(0)->SetBuffer(&objIn, YSE::T_GUI);
        obj.Calculate(YSE::T_DSP);
        REQUIRE(out.received != nullptr);
        CHECK(TestHelpers::buffersNearlyEqual(*out.received, reference(refIn), 0.f));
      }
    };

    analogFilter expected;
    check("", expected);
    check("transistor lowpass24", expected);
    expected.mode(analogFilter::HIGHPASS).cutoff(400.f);
    check("transistor highpass 400", expected);
    check("cutoff 400 highpass", expected);
    check("highpass 400 nonsense 0.7", expected);
    expected.model(analogFilter::DIODE_LADDER).cutoff(800.f).resonance(0.7f).drive(12.f);
    check("diode lowpass24 800 0.7 12", expected);
    check("Diode 800 drive 12 0.7", expected);
    expected.makeup(true).oversampling(4);
    check("diode lowpass 800 0.7 12 makeup 1 oversampling 4", expected);
  }

  TEST_CASE("~vafilter: in a rendered patch it sings in tune, is swept by a signal and takes "
            "words from a receive, after a JSON round trip (#1590)") {
    const TestHelpers::ScopedSampleRate rate(48000);
    std::string dump;
    {
      patcherImplementation src(1, nullptr);
      YSE::pHandle* blip = src.CreateObject(YSE::OBJ::G_RECEIVE, "blip1590");
      YSE::pHandle* ramp = src.CreateObject(YSE::OBJ::D_LINE, "");
      YSE::pHandle* words = src.CreateObject(YSE::OBJ::G_RECEIVE, "words1590");
      YSE::pHandle* sweep = src.CreateObject(YSE::OBJ::G_RECEIVE, "sweep1590");
      YSE::pHandle* cutoff = src.CreateObject(YSE::OBJ::D_LINE, "440");
      YSE::pHandle* filter = src.CreateObject(YSE::OBJ::D_VAFILTER, "transistor lowpass24 440 1");
      YSE::pHandle* dac = src.CreateObject(YSE::OBJ::D_DAC, "");
      for (YSE::pHandle* handle : {blip, ramp, words, sweep, cutoff, filter, dac})
        REQUIRE(handle != nullptr);
      src.Connect(blip, 0, ramp, 0);
      src.Connect(ramp, 0, filter, 0);
      src.Connect(words, 0, filter, 0);
      src.Connect(sweep, 0, cutoff, 0);
      src.Connect(cutoff, 0, filter, 1);
      src.Connect(filter, 0, dac, 0);
      dump = src.DumpJSON();
    }
    TestHelpers::RenderedPatcher dst(1);
    dst.ParseJSON(dump);
    float level = 0.f;
    const auto run = [&dst, &level](int blocks) {
      for (int i = 0; i < blocks; ++i) {
        dst.Calculate(YSE::T_DSP);
        level = Peak(dst.output[0]);
      }
    };
    // How often the output goes up through 0 in a second.
    const auto pitch = [&dst] {
      int count = 0;
      float before = 0.f;
      for (int i = 0; i < 375; ++i) {
        dst.Calculate(YSE::T_DSP);
        for (unsigned int s = 0; s < N; ++s) {
          const float now = dst.output[0].getPtr()[s];
          if (before < 0.f && now >= 0.f) ++count;
          before = now;
        }
      }
      return count;
    };
    run(5);
    CHECK(level == 0.f);
    // A short bump at the input sets it off, and it goes on by itself.
    REQUIRE(dst.PassData("0.5 1 0 1", "blip1590", YSE::T_GUI));
    run(750);
    CHECK(level > 0.1f);
    CHECK(std::abs(pitch() - 437) <= 3); // 9 cents flat
    REQUIRE(dst.PassData("880 20", "sweep1590", YSE::T_GUI));
    run(100);
    CHECK(level > 0.1f);
    CHECK(std::abs(pitch() - 875) <= 5);
    // Less resonance, and it dies away; another model with more of it does the same.
    REQUIRE(dst.PassData("resonance 0.5", "words1590", YSE::T_GUI));
    run(200);
    CHECK(level < 1e-5f);
    REQUIRE(dst.PassData("sallenkey resonance 1", "words1590", YSE::T_GUI));
    REQUIRE(dst.PassData("0.5 1 0 1", "blip1590", YSE::T_GUI));
    run(750);
    CHECK(level > 0.1f);
    CHECK(std::abs(pitch() - 880) <= 2);
  }

  TEST_CASE("~vafilter: numbers, messages and blocks on the audio thread allocate nothing "
            "(#1590)") {
    BufferSink out;
    dVafilter obj;
    TestHelpers::Wire(obj, 0, out);
    obj.SetParams("diode lowpass24 800 0.7 12");
    obj.Calculate(YSE::T_DSP);
    buffer in = TestHelpers::makeBuffer(N, 0.6f);
    const std::string messages[] = {"statevariable notch",
                                    "transistor bandpass 300 0.4 6",
                                    "sallenkey",
                                    "cutoff 400 resonance 0.9",
                                    "makeup 1",
                                    "oversampling 4",
                                    "clear",
                                    "nonsense 3"};
    const TestHelpers::ProbeScope probe;
    for (int inlet = 1; inlet < 4; ++inlet) {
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
    for (int inlet = 0; inlet < 4; ++inlet)
      obj.GetInlet(inlet)->SetBuffer(&in, YSE::T_DSP);
    obj.Calculate(YSE::T_DSP);
    CHECK(TestHelpers::g_alloc_count.load() == 0);
  }

} // TEST_SUITE("patcher")
