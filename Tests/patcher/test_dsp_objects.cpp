// Tests for patcher DSP/generic objects: dNoise, pLine, pBandpass, pHighpass,
// dVcf, pDac.  No audio device required.

#include <doctest/doctest.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <new>
#include <string>
#include <vector>
#include "patcher/patcher.hpp"
#include "patcher/patcherImplementation.h"
#include "patcher/pHandle.hpp"
#include "patcher/pObjectList.hpp"
#include "patcher/generatorObjects/dNoise.h"
#include "patcher/genericObjects/pLine.h"
#include "patcher/genericObjects/pDac.h"
#include "patcher/filters/pBandpass.h"
#include "patcher/filters/pHighpass.h"
#include "patcher/filters/dVcf.h"
#include "dsp/buffer.hpp"
#include "headers/constants.hpp"
#include "support/audio_helpers.hpp"
#include "patcher/sinks.hpp"
#include "utils/misc.hpp"

using TestHelpers::BufferSink;

static constexpr float kPi = 3.14159265358979323846f;

namespace {

  inline void fillSine(YSE::DSP::buffer& buf, float freq, float sr = 44100.0f) {
    float* p = buf.getPtr();
    for (unsigned i = 0; i < buf.getLength(); ++i)
      p[i] = std::sin(2.0f * kPi * freq * static_cast<float>(i) / sr);
  }

  inline float maxAbs(YSE::DSP::buffer& b) {
    float* p = b.getPtr();
    float m = 0.0f;
    for (unsigned i = 0; i < b.getLength(); ++i) {
      float a = std::abs(p[i]);
      if (a > m) m = a;
    }
    return m;
  }

  // `blocks` blocks of a patch's first output channel.
  std::vector<float> Render(YSE::PATCHER::patcherImplementation& p, int blocks) {
    std::vector<float> out;
    for (int b = 0; b < blocks; ++b) {
      p.Calculate(YSE::T_DSP);
      const float* from = p.output[0].getPtr();
      out.insert(out.end(), from, from + p.output[0].getLength());
    }
    return out;
  }

  float Rms(const std::vector<float>& signal) {
    double sum = 0.0;
    for (float v : signal)
      sum += static_cast<double>(v) * v;
    return static_cast<float>(std::sqrt(sum / static_cast<double>(signal.size())));
  }

} // anonymous namespace

TEST_SUITE("patcher") {

  // ─── dNoise ───────────────────────────────────────────────────────────────────

  TEST_CASE("dNoise: type name, input/output count, and output type") {
    YSE::patcher p;
    p.create(2);
    YSE::pHandle* h = p.CreateObject(YSE::OBJ::D_NOISE);
    REQUIRE(h != nullptr);
    CHECK(std::string(h->Type()) == "~noise");
    CHECK(h->GetInputs() == 0);
    CHECK(h->GetOutputs() == 1);
    CHECK(h->OutputDataType(0) == YSE::OUT_TYPE::BUFFER);
  }

  TEST_CASE("dNoise: emits a non-silent, bounded buffer") {
    YSE::PATCHER::dNoise node;
    BufferSink sink;
    node.ConnectOutlet(sink.GetInlet(0), 0);
    sink.ConnectInlet(node.GetOutlet(0), 0);

    node.Calculate(YSE::T_DSP);
    REQUIRE(sink.received != nullptr);

    float peak = maxAbs(*sink.received);
    CHECK(peak > 0.0f);
    CHECK(peak <= 1.5f);
    CHECK_FALSE(sink.received->isSilent());
  }

  TEST_CASE("dNoise: successive calls produce different samples") {
    YSE::PATCHER::dNoise node;
    BufferSink sink;
    node.ConnectOutlet(sink.GetInlet(0), 0);
    sink.ConnectInlet(node.GetOutlet(0), 0);

    node.Calculate(YSE::T_DSP);
    REQUIRE(sink.received != nullptr);
    YSE::DSP::buffer first(*sink.received);

    node.Calculate(YSE::T_DSP);
    REQUIRE(sink.received != nullptr);

    // At least one sample should differ between calls.
    bool anyDifferent = false;
    float* a = first.getPtr();
    float* b = sink.received->getPtr();
    unsigned n = first.getLength();
    for (unsigned i = 0; i < n; ++i) {
      if (a[i] != b[i]) {
        anyDifferent = true;
        break;
      }
    }
    CHECK(anyDifferent);
  }

  TEST_CASE("~noise, ~pink, ~rand: two in a patch are independent (#1493)") {
    for (const char* type : {YSE::OBJ::D_NOISE, YSE::OBJ::D_PINK, YSE::OBJ::D_RAND}) {
      CAPTURE(std::string(type));
      const char* args = std::string(type) == YSE::OBJ::D_RAND ? "12000" : "";
      YSE::PATCHER::patcherImplementation p(2, nullptr);
      YSE::pHandle* left = p.CreateObject(type, args);
      YSE::pHandle* right = p.CreateObject(type, args);
      YSE::pHandle* dac = p.CreateObject(YSE::OBJ::D_DAC, "");
      REQUIRE(left != nullptr);
      REQUIRE(right != nullptr);
      p.Connect(left, 0, dac, 0);
      p.Connect(right, 0, dac, 1);
      p.Calculate(YSE::T_DSP);
      const float* l = p.output[0].getPtr();
      const float* r = p.output[1].getPtr();
      int equal = 0;
      for (unsigned i = 0; i < p.output[0].getLength(); ++i)
        if (l[i] == r[i]) ++equal;
      CHECK(equal <= 1); // ~rand starts at 0 in both
    }
  }

  TEST_CASE("~noise: two patches play different noise, the engine seed repeats one (#1493)") {
    auto render = [] {
      YSE::PATCHER::patcherImplementation p(1, nullptr);
      p.Connect(p.CreateObject(YSE::OBJ::D_NOISE, ""), 0, p.CreateObject(YSE::OBJ::D_DAC, ""), 0);
      return Render(p, 4);
    };
    YSE::RandomSeed(1493);
    const std::vector<float> first = render();
    const std::vector<float> second = render();
    CHECK(first != second);
    YSE::RandomSeed(1493);
    CHECK(render() == first);
    CHECK(render() == second);
  }

  TEST_CASE("~noise: the voices of a ~poly add up to denser noise, not louder (#1493)") {
    auto render = [](const std::string& voices) {
      YSE::PATCHER::patcherImplementation p(1, nullptr);
      YSE::pHandle* dac = p.CreateObject(YSE::OBJ::D_DAC, "");
      YSE::pHandle* poly = p.CreateObject(YSE::OBJ::D_POLY, "v " + voices + " 0 1");
      YSE::pHandle* noise = p.CreateObject(YSE::OBJ::D_NOISE, "");
      YSE::pHandle* out = p.CreateObject(YSE::OBJ::D_VOICE_OUT, "0");
      p.SetObjectContainer(noise, poly);
      p.SetObjectContainer(out, poly);
      p.Connect(noise, 0, out, 0);
      p.Connect(poly, 0, dac, 0);
      return Rms(Render(p, 128));
    };
    YSE::RandomSeed(1493);
    const float one = render("1");
    REQUIRE(one > 0.f);
    // Four equal signals are 4 times as loud, four independent ones twice.
    CHECK(render("4") / one == doctest::Approx(2.f).epsilon(0.05));
  }

  // ─── pLine ────────────────────────────────────────────────────────────────────

  TEST_CASE("pLine: type name, input/output count, and output type") {
    YSE::patcher p;
    p.create(2);
    YSE::pHandle* h = p.CreateObject(YSE::OBJ::D_LINE);
    REQUIRE(h != nullptr);
    CHECK(std::string(h->Type()) == "~line");
    CHECK(h->GetInputs() == 2);
    // The ramp, the done bang and the active signal (#1042).
    CHECK(h->GetOutputs() == 3);
    CHECK(h->OutputDataType(0) == YSE::OUT_TYPE::BUFFER);
  }

  TEST_CASE("pLine: a fresh object is silent whatever its memory held (issue #951)") {
    // `target` and `time` are std::atomic<float>, whose default constructor
    // leaves the value indeterminate before C++20. The constructor did not set
    // them, so a new ~line ramped toward whatever the heap held and rendered it
    // at full scale until its first message. Building the object over memory
    // filled with a non-zero pattern makes that deterministic instead of
    // depending on what the allocator hands back.
    alignas(YSE::PATCHER::pLine) unsigned char storage[sizeof(YSE::PATCHER::pLine)];
    std::memset(storage, 0x6E, sizeof(storage)); // each float reads as ~1.8e28
    auto* line = new (storage) YSE::PATCHER::pLine();

    BufferSink sink;
    line->ConnectOutlet(sink.GetInlet(0), 0);
    sink.ConnectInlet(line->GetOutlet(0), 0);

    line->Calculate(YSE::T_DSP);
    REQUIRE(sink.received != nullptr);
    CHECK(maxAbs(*sink.received) == 0.0f);

    line->~pLine();
  }

  TEST_CASE("pLine: with time=0 reaches target immediately") {
    YSE::PATCHER::pLine line;
    BufferSink sink;
    line.ConnectOutlet(sink.GetInlet(0), 0);
    sink.ConnectInlet(line.GetOutlet(0), 0);

    line.GetInlet(1)->SetFloat(0.0f, YSE::T_GUI); // time
    line.GetInlet(0)->SetFloat(0.75f, YSE::T_GUI); // target
    line.Calculate(YSE::T_DSP);

    REQUIRE(sink.received != nullptr);
    // last sample should equal target since time was 0
    float last = sink.received->getPtr()[sink.received->getLength() - 1];
    CHECK(last == doctest::Approx(0.75f));
  }

  TEST_CASE("pLine: ramps toward target over a finite time") {
    YSE::PATCHER::pLine line;
    BufferSink sink;
    line.ConnectOutlet(sink.GetInlet(0), 0);
    sink.ConnectInlet(line.GetOutlet(0), 0);

    // Take a long time so the first frame should still be well below target.
    line.GetInlet(1)->SetFloat(1000.0f, YSE::T_GUI);
    line.GetInlet(0)->SetFloat(1.0f, YSE::T_GUI);

    line.Calculate(YSE::T_DSP);
    REQUIRE(sink.received != nullptr);
    float firstFrameLast = sink.received->getPtr()[sink.received->getLength() - 1];
    CHECK(firstFrameLast < 1.0f);
    CHECK(firstFrameLast >= 0.0f);

    // After enough iterations, ramp should converge close to target.
    for (int i = 0; i < 5000; ++i)
      line.Calculate(YSE::T_DSP);
    float settled = sink.received->getPtr()[sink.received->getLength() - 1];
    CHECK(settled == doctest::Approx(1.0f).epsilon(1e-3f));
  }

  TEST_CASE("pLine: 'stop' message halts the ramp at the current value") {
    YSE::PATCHER::pLine line;
    BufferSink sink;
    line.ConnectOutlet(sink.GetInlet(0), 0);
    sink.ConnectInlet(line.GetOutlet(0), 0);

    line.GetInlet(1)->SetFloat(1000.0f, YSE::T_GUI);
    line.GetInlet(0)->SetFloat(1.0f, YSE::T_GUI);

    // Run a few iterations so the ramp has advanced but isn't done.
    for (int i = 0; i < 4; ++i)
      line.Calculate(YSE::T_DSP);
    REQUIRE(sink.received != nullptr);
    float midValue = sink.received->getPtr()[sink.received->getLength() - 1];
    REQUIRE(midValue < 1.0f);

    line.SetMessage("stop", 0.f);
    line.Calculate(YSE::T_DSP);
    line.Calculate(YSE::T_DSP);

    float afterStop = sink.received->getPtr()[sink.received->getLength() - 1];
    CHECK(afterStop < 1.0f); // should not have advanced to target
  }

  TEST_CASE("pLine: 'stop' holds until a new target arrives, not for one block (#1019)") {
    // The ramp's stop() only moved the ramp's own target; the object's stored
    // target still held the old value, so the next block's setIfNew() restarted
    // the ramp toward it and the hold lasted a single block.
    YSE::PATCHER::pLine line;
    BufferSink sink;
    line.ConnectOutlet(sink.GetInlet(0), 0);
    sink.ConnectInlet(line.GetOutlet(0), 0);

    line.GetInlet(1)->SetFloat(1000.0f, YSE::T_GUI);
    line.GetInlet(0)->SetFloat(1.0f, YSE::T_GUI);
    for (int i = 0; i < 4; ++i)
      line.Calculate(YSE::T_DSP);

    line.SetMessage("stop", 0.f);
    line.Calculate(YSE::T_DSP);
    REQUIRE(sink.received != nullptr);
    const float held = sink.received->getPtr()[sink.received->getLength() - 1];
    REQUIRE(held > 0.0f);
    REQUIRE(held < 1.0f);

    // Many blocks later (well past the 1000 ms ramp time) it has not moved, and
    // every sample of the block is the held value.
    for (int i = 0; i < 2000; ++i)
      line.Calculate(YSE::T_DSP);
    const float* p = sink.received->getPtr();
    for (unsigned i = 0; i < sink.received->getLength(); ++i) {
      CAPTURE(i);
      REQUIRE(p[i] == held);
    }

    // A time on its own is not a new target: still held.
    line.GetInlet(1)->SetFloat(0.0f, YSE::T_GUI);
    line.Calculate(YSE::T_DSP);
    CHECK(sink.received->getPtr()[sink.received->getLength() - 1] == held);

    // A new target, even the same value as before the stop, resumes.
    line.GetInlet(0)->SetFloat(1.0f, YSE::T_GUI);
    line.Calculate(YSE::T_DSP);
    CHECK(sink.received->getPtr()[sink.received->getLength() - 1] == doctest::Approx(1.0f));

    // A stop followed by a target before the next block: the target wins.
    line.GetInlet(1)->SetFloat(1000.0f, YSE::T_GUI);
    line.GetInlet(0)->SetFloat(0.0f, YSE::T_GUI);
    for (int i = 0; i < 4; ++i)
      line.Calculate(YSE::T_DSP);
    line.SetMessage("stop", 0.f);
    line.GetInlet(1)->SetFloat(0.0f, YSE::T_GUI);
    line.GetInlet(0)->SetFloat(0.25f, YSE::T_GUI);
    line.Calculate(YSE::T_DSP);
    CHECK(sink.received->getPtr()[sink.received->getLength() - 1] == doctest::Approx(0.25f));
  }

  // ─── pBandpass ────────────────────────────────────────────────────────────────

  TEST_CASE("pBandpass: type name, input/output count, and output type") {
    YSE::patcher p;
    p.create(2);
    YSE::pHandle* h = p.CreateObject(YSE::OBJ::D_BANDPASS);
    REQUIRE(h != nullptr);
    CHECK(std::string(h->Type()) == "~bp");
    CHECK(h->GetInputs() == 3);
    CHECK(h->GetOutputs() == 1);
    CHECK(h->OutputDataType(0) == YSE::OUT_TYPE::BUFFER);
  }

  TEST_CASE("pBandpass: an unconnected input reads as silence (#1036)") {
    YSE::PATCHER::pBandpass bp;
    BufferSink sink;
    bp.ConnectOutlet(sink.GetInlet(0), 0);
    sink.ConnectInlet(bp.GetOutlet(0), 0);

    bp.Calculate(YSE::T_DSP);
    REQUIRE(sink.received != nullptr);
    CHECK(sink.received->isSilent());
  }

  TEST_CASE("pBandpass: center-frequency tone is preserved more than far-off tone") {
    YSE::PATCHER::pBandpass onBand, offBand;
    BufferSink sinkOn, sinkOff;
    onBand.ConnectOutlet(sinkOn.GetInlet(0), 0);
    sinkOn.ConnectInlet(onBand.GetOutlet(0), 0);
    offBand.ConnectOutlet(sinkOff.GetInlet(0), 0);
    sinkOff.ConnectInlet(offBand.GetOutlet(0), 0);

    onBand.GetInlet(1)->SetFloat(1000.0f, YSE::T_GUI);
    onBand.GetInlet(2)->SetFloat(2.0f, YSE::T_GUI);
    offBand.GetInlet(1)->SetFloat(1000.0f, YSE::T_GUI);
    offBand.GetInlet(2)->SetFloat(2.0f, YSE::T_GUI);

    YSE::DSP::buffer onIn(128), offIn(128);
    for (int iter = 0; iter < 30; ++iter) {
      fillSine(onIn, 1000.0f);
      fillSine(offIn, 8000.0f);
      onBand.GetInlet(0)->SetBuffer(&onIn, YSE::T_GUI);
      offBand.GetInlet(0)->SetBuffer(&offIn, YSE::T_GUI);
      onBand.Calculate(YSE::T_DSP);
      offBand.Calculate(YSE::T_DSP);
    }

    REQUIRE(sinkOn.received != nullptr);
    REQUIRE(sinkOff.received != nullptr);
    CHECK(TestHelpers::measureRms(*sinkOn.received) > TestHelpers::measureRms(*sinkOff.received));
  }

  TEST_CASE("pBandpass: without a Q it still filters, not a double-level pass (#1020)") {
    // Q defaulted to 0, where DSP::bandPass turns filtering off and applies a
    // gain of 2: `~bp 1000` passed every frequency at +6 dB. With the default Q
    // of 1, a tone three octaves above the center is strongly attenuated.
    YSE::PATCHER::pBandpass bp;
    BufferSink sink;
    bp.ConnectOutlet(sink.GetInlet(0), 0);
    sink.ConnectInlet(bp.GetOutlet(0), 0);

    bp.GetInlet(1)->SetFloat(1000.0f, YSE::T_GUI); // frequency only, no Q

    YSE::DSP::buffer in(128);
    for (int iter = 0; iter < 30; ++iter) {
      fillSine(in, 8000.0f);
      bp.GetInlet(0)->SetBuffer(&in, YSE::T_GUI);
      bp.Calculate(YSE::T_DSP);
    }

    REQUIRE(sink.received != nullptr);
    CHECK(maxAbs(*sink.received) < 0.25f);
  }

  TEST_CASE("pBandpass: `~bp 1000` passes its centre at unity, no +5 dB boost (#1022)") {
    YSE::PATCHER::pBandpass bp;
    BufferSink sink;
    bp.ConnectOutlet(sink.GetInlet(0), 0);
    sink.ConnectInlet(bp.GetOutlet(0), 0);

    bp.GetInlet(1)->SetFloat(1000.0f, YSE::T_GUI); // default Q 1

    const double sr = static_cast<double>(YSE::SAMPLERATE);
    YSE::DSP::buffer in(128);
    unsigned n = 0;
    float peak = 0.0f;
    for (int iter = 0; iter < 60; ++iter) {
      float* p = in.getPtr();
      for (unsigned i = 0; i < in.getLength(); ++i, ++n)
        p[i] = static_cast<float>(std::sin(2.0 * 3.14159265358979 * 1000.0 * n / sr));
      bp.GetInlet(0)->SetBuffer(&in, YSE::T_GUI);
      bp.Calculate(YSE::T_DSP);
      REQUIRE(sink.received != nullptr);
      if (iter >= 50) peak = std::max(peak, maxAbs(*sink.received));
    }
    CHECK(peak == doctest::Approx(1.0f).epsilon(0.03));
  }

  TEST_CASE("pBandpass: ResetDSP drops last block's input (#1036)") {
    YSE::PATCHER::pBandpass bp;
    BufferSink sink;
    bp.ConnectOutlet(sink.GetInlet(0), 0);
    sink.ConnectInlet(bp.GetOutlet(0), 0);

    bp.GetInlet(1)->SetFloat(1000.0f, YSE::T_GUI);
    bp.GetInlet(2)->SetFloat(1.0f, YSE::T_GUI);

    YSE::DSP::buffer in(128);
    fillSine(in, 1000.0f);
    bp.GetInlet(0)->SetBuffer(&in, YSE::T_GUI);
    bp.Calculate(YSE::T_DSP);
    REQUIRE(sink.received != nullptr);

    sink.received = nullptr;
    bp.ResetDSP();
    CHECK(bp.GetInlet(0)->IsConstant());
    bp.Calculate(YSE::T_DSP);
    // The filter still runs, on silence rather than last block's sine.
    CHECK(sink.received != nullptr);
  }

  // ─── pHighpass ────────────────────────────────────────────────────────────────

  TEST_CASE("pHighpass: type name, input/output count, and output type") {
    YSE::patcher p;
    p.create(2);
    YSE::pHandle* h = p.CreateObject(YSE::OBJ::D_HIGHPASS);
    REQUIRE(h != nullptr);
    CHECK(std::string(h->Type()) == "~hp");
    CHECK(h->GetInputs() == 2);
    CHECK(h->GetOutputs() == 1);
    CHECK(h->OutputDataType(0) == YSE::OUT_TYPE::BUFFER);
  }

  TEST_CASE("pHighpass: an unconnected input reads as silence (#1036)") {
    YSE::PATCHER::pHighpass hp;
    BufferSink sink;
    hp.ConnectOutlet(sink.GetInlet(0), 0);
    sink.ConnectInlet(hp.GetOutlet(0), 0);

    hp.Calculate(YSE::T_DSP);
    REQUIRE(sink.received != nullptr);
    CHECK(sink.received->isSilent());
  }

  TEST_CASE("pHighpass: attenuates a DC input after settling") {
    YSE::PATCHER::pHighpass hp;
    BufferSink sink;
    hp.ConnectOutlet(sink.GetInlet(0), 0);
    sink.ConnectInlet(hp.GetOutlet(0), 0);

    hp.GetInlet(1)->SetFloat(500.0f, YSE::T_GUI);

    YSE::DSP::buffer in(128);
    in = 1.0f;
    for (int iter = 0; iter < 20; ++iter) {
      hp.GetInlet(0)->SetBuffer(&in, YSE::T_GUI);
      hp.Calculate(YSE::T_DSP);
    }

    REQUIRE(sink.received != nullptr);
    float last = sink.received->getPtr()[sink.received->getLength() - 1];
    CHECK(std::abs(last) < 0.1f);
  }

  TEST_CASE("pHighpass: passes high-frequency content more than DC") {
    YSE::PATCHER::pHighpass hpDC, hpHi;
    BufferSink sinkDC, sinkHi;
    hpDC.ConnectOutlet(sinkDC.GetInlet(0), 0);
    sinkDC.ConnectInlet(hpDC.GetOutlet(0), 0);
    hpHi.ConnectOutlet(sinkHi.GetInlet(0), 0);
    sinkHi.ConnectInlet(hpHi.GetOutlet(0), 0);

    hpDC.GetInlet(1)->SetFloat(500.0f, YSE::T_GUI);
    hpHi.GetInlet(1)->SetFloat(500.0f, YSE::T_GUI);

    YSE::DSP::buffer bufDC(128), bufHi(128);
    for (int iter = 0; iter < 20; ++iter) {
      bufDC = 1.0f;
      fillSine(bufHi, 5000.0f);
      hpDC.GetInlet(0)->SetBuffer(&bufDC, YSE::T_GUI);
      hpHi.GetInlet(0)->SetBuffer(&bufHi, YSE::T_GUI);
      hpDC.Calculate(YSE::T_DSP);
      hpHi.Calculate(YSE::T_DSP);
    }

    REQUIRE(sinkDC.received != nullptr);
    REQUIRE(sinkHi.received != nullptr);
    CHECK(TestHelpers::measureRms(*sinkHi.received) > TestHelpers::measureRms(*sinkDC.received));
  }

  TEST_CASE("pHighpass: ResetDSP drops last block's input (#1036)") {
    YSE::PATCHER::pHighpass hp;
    BufferSink sink;
    hp.ConnectOutlet(sink.GetInlet(0), 0);
    sink.ConnectInlet(hp.GetOutlet(0), 0);

    hp.GetInlet(1)->SetFloat(500.0f, YSE::T_GUI);
    YSE::DSP::buffer in(128);
    fillSine(in, 1000.0f);
    hp.GetInlet(0)->SetBuffer(&in, YSE::T_GUI);
    hp.Calculate(YSE::T_DSP);
    REQUIRE(sink.received != nullptr);

    sink.received = nullptr;
    hp.ResetDSP();
    CHECK(hp.GetInlet(0)->IsConstant());
    hp.Calculate(YSE::T_DSP);
    // The filter still runs, on silence rather than last block's sine.
    CHECK(sink.received != nullptr);
  }

  // ─── dVcf ─────────────────────────────────────────────────────────────────────

  TEST_CASE("dVcf: type name, input/output count, and output type") {
    YSE::patcher p;
    p.create(2);
    YSE::pHandle* h = p.CreateObject(YSE::OBJ::D_VCF);
    REQUIRE(h != nullptr);
    CHECK(std::string(h->Type()) == "~vcf");
    CHECK(h->GetInputs() == 3);
    CHECK(h->GetOutputs() == 2);
    CHECK(h->OutputDataType(0) == YSE::OUT_TYPE::BUFFER);
    CHECK(h->OutputDataType(1) == YSE::OUT_TYPE::BUFFER);
  }

  TEST_CASE("dVcf: an unconnected input reads as silence (#1036)") {
    YSE::PATCHER::dVcf vcf;
    BufferSink out1, out2;
    vcf.ConnectOutlet(out1.GetInlet(0), 0);
    out1.ConnectInlet(vcf.GetOutlet(0), 0);
    vcf.ConnectOutlet(out2.GetInlet(0), 1);
    out2.ConnectInlet(vcf.GetOutlet(1), 0);

    vcf.Calculate(YSE::T_DSP);

    REQUIRE(out1.received != nullptr);
    REQUIRE(out2.received != nullptr);
    CHECK(out1.received->isSilent());
    CHECK(out2.received->isSilent());
  }

  TEST_CASE("dVcf: an unconnected center reads as its float (#1036)") {
    // Only the audio input wired: the filter runs, and filters exactly as if a
    // constant signal at the center float were connected.
    YSE::PATCHER::dVcf withFloat, withSignal;
    BufferSink outFloat, outSignal;
    withFloat.ConnectOutlet(outFloat.GetInlet(0), 0);
    outFloat.ConnectInlet(withFloat.GetOutlet(0), 0);
    withSignal.ConnectOutlet(outSignal.GetInlet(0), 0);
    outSignal.ConnectInlet(withSignal.GetOutlet(0), 0);

    withFloat.GetInlet(1)->SetFloat(1000.0f, YSE::T_GUI);
    withFloat.GetInlet(2)->SetFloat(5.0f, YSE::T_GUI);
    withSignal.GetInlet(2)->SetFloat(5.0f, YSE::T_GUI);

    YSE::DSP::buffer in(128), center(128);
    fillSine(in, 1000.0f);
    center = 1000.0f;
    withFloat.GetInlet(0)->SetBuffer(&in, YSE::T_GUI);
    withFloat.Calculate(YSE::T_DSP);
    withSignal.GetInlet(0)->SetBuffer(&in, YSE::T_GUI);
    withSignal.GetInlet(1)->SetBuffer(&center, YSE::T_GUI);
    withSignal.Calculate(YSE::T_DSP);

    REQUIRE(outFloat.received != nullptr);
    REQUIRE(outSignal.received != nullptr);
    CHECK_FALSE(outFloat.received->isSilent());
    for (unsigned int i = 0; i < 128; ++i)
      CHECK(outFloat.received->getPtr()[i] == doctest::Approx(outSignal.received->getPtr()[i]));
  }

  TEST_CASE("dVcf: ResetDSP drops both inputs (#1036)") {
    YSE::PATCHER::dVcf vcf;
    YSE::DSP::buffer in(128), center(128);
    fillSine(in, 1000.0f);
    center = 1000.0f;
    vcf.GetInlet(0)->SetBuffer(&in, YSE::T_GUI);
    vcf.GetInlet(1)->SetBuffer(&center, YSE::T_GUI);

    vcf.ResetDSP();
    CHECK(vcf.GetInlet(0)->IsConstant());
    CHECK(vcf.GetInlet(1)->IsConstant());

    BufferSink out1, out2;
    vcf.ConnectOutlet(out1.GetInlet(0), 0);
    out1.ConnectInlet(vcf.GetOutlet(0), 0);
    vcf.ConnectOutlet(out2.GetInlet(0), 1);
    out2.ConnectInlet(vcf.GetOutlet(1), 0);
    vcf.Calculate(YSE::T_DSP);

    // Last block's sine is gone: the input reads as silence.
    REQUIRE(out1.received != nullptr);
    CHECK(out1.received->isSilent());
  }

  TEST_CASE("dVcf: emits non-silent buffers on both outlets when fed valid inputs") {
    // Regression for issue #30: Calculate used to dereference a null DSP::buffer
    // for the imag output and segfault as soon as both inlets were connected.
    YSE::PATCHER::dVcf vcf;
    BufferSink outReal, outImag;
    vcf.ConnectOutlet(outReal.GetInlet(0), 0);
    outReal.ConnectInlet(vcf.GetOutlet(0), 0);
    vcf.ConnectOutlet(outImag.GetInlet(0), 1);
    outImag.ConnectInlet(vcf.GetOutlet(1), 0);

    vcf.GetInlet(2)->SetFloat(2.0f, YSE::T_GUI); // sharpness

    YSE::DSP::buffer in(128), center(128);
    center = 1000.0f;
    for (int iter = 0; iter < 30; ++iter) {
      fillSine(in, 1000.0f);
      vcf.GetInlet(0)->SetBuffer(&in, YSE::T_GUI);
      vcf.GetInlet(1)->SetBuffer(&center, YSE::T_GUI);
      vcf.Calculate(YSE::T_DSP);
    }

    REQUIRE(outReal.received != nullptr);
    REQUIRE(outImag.received != nullptr);
    CHECK_FALSE(outReal.received->isSilent());
    CHECK_FALSE(outImag.received->isSilent());

    // Real and imag outputs share the same complex resonator state but are
    // (close to) 90° apart, so they must not be sample-for-sample identical.
    float* r = outReal.received->getPtr();
    float* i = outImag.received->getPtr();
    bool anyDifferent = false;
    for (unsigned k = 0; k < outReal.received->getLength(); ++k) {
      if (r[k] != i[k]) {
        anyDifferent = true;
        break;
      }
    }
    CHECK(anyDifferent);
  }

  TEST_CASE("dVcf: center-frequency tone is preserved more than far-off tone") {
    YSE::PATCHER::dVcf onBand, offBand;
    BufferSink sinkOn, sinkOff;
    onBand.ConnectOutlet(sinkOn.GetInlet(0), 0);
    sinkOn.ConnectInlet(onBand.GetOutlet(0), 0);
    offBand.ConnectOutlet(sinkOff.GetInlet(0), 0);
    sinkOff.ConnectInlet(offBand.GetOutlet(0), 0);

    onBand.GetInlet(2)->SetFloat(4.0f, YSE::T_GUI);
    offBand.GetInlet(2)->SetFloat(4.0f, YSE::T_GUI);

    YSE::DSP::buffer onIn(128), offIn(128), center(128);
    center = 1000.0f;
    for (int iter = 0; iter < 30; ++iter) {
      fillSine(onIn, 1000.0f);
      fillSine(offIn, 8000.0f);
      onBand.GetInlet(0)->SetBuffer(&onIn, YSE::T_GUI);
      onBand.GetInlet(1)->SetBuffer(&center, YSE::T_GUI);
      offBand.GetInlet(0)->SetBuffer(&offIn, YSE::T_GUI);
      offBand.GetInlet(1)->SetBuffer(&center, YSE::T_GUI);
      onBand.Calculate(YSE::T_DSP);
      offBand.Calculate(YSE::T_DSP);
    }

    REQUIRE(sinkOn.received != nullptr);
    REQUIRE(sinkOff.received != nullptr);
    CHECK(TestHelpers::measureRms(*sinkOn.received) > TestHelpers::measureRms(*sinkOff.received));
  }

  // ─── pDac ─────────────────────────────────────────────────────────────────────

  TEST_CASE("pDac: constructs with N channels and accepts N buffer inputs") {
    YSE::PATCHER::pDac dac(2);
    CHECK(std::string(dac.Type()) == "~dac");
    CHECK(dac.NumInputs() == 2);
    CHECK(dac.NumOutputs() == 0);
  }

  TEST_CASE("pDac: stores per-channel input buffers and returns them via GetBuffer") {
    YSE::PATCHER::pDac dac(2);

    YSE::DSP::buffer ch0(128), ch1(128);
    ch0 = 1.0f;
    ch1 = 2.0f;

    dac.GetInlet(0)->SetBuffer(&ch0, YSE::T_GUI);
    dac.GetInlet(1)->SetBuffer(&ch1, YSE::T_GUI);

    CHECK(dac.GetBuffer(0) == &ch0);
    CHECK(dac.GetBuffer(1) == &ch1);
  }

  TEST_CASE("pDac: GetBuffer returns nullptr for out-of-range channel") {
    YSE::PATCHER::pDac dac(2);
    CHECK(dac.GetBuffer(5) == nullptr);
  }

  TEST_CASE("pDac: ResetDSP clears every stored channel buffer pointer") {
    YSE::PATCHER::pDac dac(2);
    YSE::DSP::buffer ch0(128), ch1(128);
    dac.GetInlet(0)->SetBuffer(&ch0, YSE::T_GUI);
    dac.GetInlet(1)->SetBuffer(&ch1, YSE::T_GUI);
    REQUIRE(dac.GetBuffer(0) != nullptr);
    REQUIRE(dac.GetBuffer(1) != nullptr);

    dac.ResetDSP();

    CHECK(dac.GetBuffer(0) == nullptr);
    CHECK(dac.GetBuffer(1) == nullptr);
  }

} // TEST_SUITE("patcher")
