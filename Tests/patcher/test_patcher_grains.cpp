// Tests for the ~grains patcher object (patcher/sampling/dGrains), issue #1601. The cloud
// itself is DSP::grainPlayer's (Tests/dsp/test_grain_player.cpp). These show that pins,
// messages and arguments reach it, in rendered patches heard through a ~dac, against a
// player with the same random values that gets what the object should pass on.

#include <doctest/doctest.h>
#include <atomic>
#include <cmath>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>
#include "dsp/generators/whiteSource.hpp"
#include "dsp/sampling/grainPlayer.hpp"
#include "dsp/sampling/sampleBuffer.hpp"
#include "headers/constants.hpp"
#include "patcher/io/fileScheduler.h"
#include "patcher/pHandle.hpp"
#include "patcher/pObjectList.hpp"
#include "patcher/pRegistry.h"
#include "patcher/patcher.hpp"
#include "patcher/patcherImplementation.h"
#include "patcher/sampling/dGrains.h"
#include "support/alloc_probe.hpp"
#include "support/audio_helpers.hpp"
#include "support/generator_seed.hpp"

using YSE::STANDARD_BUFFERSIZE;
using YSE::DSP::grainPlayer;
using YSE::DSP::sampleBuffer;
using YSE::DSP::sampleBufferReader;
using YSE::DSP::sampleBufferRegistry;
using YSE::PATCHER::dGrains;
using YSE::PATCHER::patcherImplementation;

namespace {

  constexpr UInt N = STANDARD_BUFFERSIZE;

  // A named buffer of a second of noise, another for each `seed`.
  std::shared_ptr<sampleBuffer> Noise(const std::string& name, std::uint32_t seed,
                                      UInt channels = 2) {
    std::shared_ptr<sampleBuffer> b = sampleBufferRegistry::acquire(name);
    b->setSize(48000, static_cast<Int>(channels));
    b->setSampleRate(48000.f);
    std::vector<float> values(48000);
    for (UInt c = 0; c < channels; ++c) {
      for (float& value : values)
        value = static_cast<float>(YSE::DSP::detail::NextWhite(seed));
      b->setSamples(c, 0, values.data(), 48000);
    }
    return b;
  }

  // [~grains args] -> [~dac], next to the DSP class.
  struct Rig {
    TestHelpers::ScopedSampleRate rate{48000};
    patcherImplementation p{2, nullptr};
    YSE::pHandle* handle = nullptr;
    dGrains* grains = nullptr;
    grainPlayer reference;
    sampleBufferReader reader;

    explicit Rig(const std::string& args, const std::shared_ptr<sampleBuffer>& buffer = nullptr)
      : reader(buffer) {
      const std::uint32_t seed = TestHelpers::nextGeneratorSeed();
      handle = p.CreateObject(YSE::OBJ::D_GRAINS, args);
      REQUIRE(handle != nullptr);
      YSE::pHandle* dac = p.CreateObject(YSE::OBJ::D_DAC, "");
      REQUIRE(dac != nullptr);
      p.Connect(handle, 0, dac, 0);
      p.Connect(handle, 1, dac, 1);
      grains = static_cast<dGrains*>(p.GetObjectFromID(handle->GetID()));
      reference.seed(seed);
    }
    void Send(const std::string& message, YSE::THREAD thread = YSE::T_GUI) {
      grains->GetInlet(0)->SetMessage(message, thread);
    }
    // Renders and compares. Returns whether anything was heard.
    bool Step(int blocks) {
      bool heard = false;
      for (int i = 0; i < blocks; ++i) {
        p.Calculate(YSE::T_DSP);
        reference(reader.pin());
        for (UInt c = 0; c < 2; ++c) {
          CHECK(TestHelpers::buffersNearlyEqual(p.output[c], reference.out(c), 0.f));
          heard = heard || TestHelpers::measureRms(p.output[c]) > 0.f;
        }
      }
      return heard;
    }
    void Settle() {
      REQUIRE(p.FileIO() != nullptr);
      p.FileIO()->WaitIdle();
    }
  };

} // namespace

TEST_SUITE("patcher") {

  TEST_CASE("~grains: registry and shape (#1601)") {
    YSE::patcher p;
    p.create(1);
    YSE::pHandle* h = p.CreateObject(YSE::OBJ::D_GRAINS, "shape_1601");
    REQUIRE(h != nullptr);
    CHECK(std::string(h->Type()) == "~grains");
    CHECK(h->GetInputs() == 3);
    REQUIRE(h->GetOutputs() == 2);
    CHECK(h->OutputDataType(0) == YSE::OUT_TYPE::BUFFER);
    CHECK(h->OutputDataType(1) == YSE::OUT_TYPE::BUFFER);

    dGrains standalone;
    CHECK(standalone.GetCategory() == YSE::PATCHER::pCategory::SAMPLING);
    CHECK(standalone.GetParamCount() == 4);
    CHECK(standalone.Buffer() == nullptr);
    for (int i = 0; i < 3; ++i)
      CHECK(standalone.GetInlet(i)->AcceptsDSP());
    const std::string doc = standalone.GetInlet(0)->GetDocDescription();
    for (const char* const word : {"speed", "size", "spray", "random_pitch", "reverse", "jitter",
                                   "window", "spread", "clear"})
      CHECK(doc.find("'" + std::string(word) + "'") != std::string::npos);
  }

  TEST_CASE("~grains: arguments, numbers and words against the DSP class (#1601)") {
    const auto b = Noise("words_1601", 1);
    Rig r("words_1601 0.25 40 200", b);
    r.reference.position(0.25f).size(40.f).density(200.f);
    CHECK(r.Step(40));

    const auto inlet = [&r](int i) { return r.grains->GetInlet(i); };
    inlet(0)->SetFloat(0.5f, YSE::T_GUI);
    r.reference.position(0.5f);
    CHECK(r.Step(20));
    inlet(1)->SetFloat(-5.5f, YSE::T_GUI);
    r.reference.pitch(-5.5f);
    CHECK(r.Step(20));
    inlet(1)->SetInt(12, YSE::T_GUI);
    r.reference.pitch(12.f);
    inlet(2)->SetInt(90, YSE::T_GUI);
    r.reference.density(90.f);
    CHECK(r.Step(20));
    inlet(2)->SetFloat(450.5f, YSE::T_GUI);
    r.reference.density(450.5f);
    CHECK(r.Step(20));

    struct Word {
      const char* name;
      grainPlayer& (grainPlayer::*set)(Flt);
      Flt value;
    };
    const Word words[] = {
        {"speed", &grainPlayer::speed, -0.7f},    {"size", &grainPlayer::size, 12.5f},
        {"spray", &grainPlayer::spray, 80.f},     {"random_pitch", &grainPlayer::randomPitch, 2.f},
        {"reverse", &grainPlayer::reverse, 0.4f}, {"jitter", &grainPlayer::jitter, 0.2f},
        {"window", &grainPlayer::window, 0.1f},   {"spread", &grainPlayer::spread, 0.9f},
        {"spray", &grainPlayer::spray, -80.f},
    };
    for (const Word& w : words) {
      CAPTURE(w.name);
      r.Send(std::string(w.name) + " " + std::to_string(w.value));
      (r.reference.*w.set)(w.value);
      CHECK(r.Step(20));
    }
    // It moves on from where it is, until the next number, also when that is the same.
    CHECK(r.grains->Player().position() < 0.5f);
    inlet(0)->SetInt(1, YSE::T_GUI);
    r.reference.position(1.f);
    CHECK(r.Step(20));
    inlet(0)->SetInt(1, YSE::T_GUI);
    r.reference.position(1.f);
    CHECK(r.Step(3));

    // Words that say nothing.
    for (const char* const wrong : {"size", "size x", "", "grain 3", "spread 1x"})
      r.Send(wrong);
    CHECK(r.Step(20));
    r.Send("clear");
    r.reference.clear();
    CHECK(r.Step(20));
    inlet(2)->SetFloat(0.f, YSE::T_GUI);
    r.reference.density(0.f);
    r.Step(20);
    CHECK_FALSE(r.Step(1));
  }

  TEST_CASE("~grains: signals set the inlets once per block (#1601)") {
    const auto b = Noise("signals_1601", 2);
    Rig r("signals_1601 0.9", b);
    YSE::pHandle* sources[3] = {};
    const char* const values[] = {"0.3", "-7", "250"};
    for (int i = 0; i < 3; ++i) {
      sources[i] = r.p.CreateObject(YSE::OBJ::D_SIG, values[i]);
      REQUIRE(sources[i] != nullptr);
      r.p.Connect(sources[i], 0, r.handle, i);
    }
    r.reference.position(0.3f).pitch(-7.f).density(250.f);
    CHECK(r.Step(40));
    sources[0]->SetFloatData(0, 0.6f);
    r.reference.position(0.6f);
    CHECK(r.Step(40));
    // Without the cords the numbers of the inlets count again.
    for (int i = 0; i < 3; ++i)
      r.p.Disconnect(sources[i], 0, r.handle, i);
    r.grains->GetInlet(0)->SetFloat(0.1f, YSE::T_GUI);
    r.reference.position(0.1f).pitch(0.f).density(30.f);
    CHECK(r.Step(40));
  }

  TEST_CASE("~grains: no name, a buffer that is filled later, and set (#1601)") {
    {
      Rig r("");
      CHECK_FALSE(r.Step(20));
    }
    const auto later = sampleBufferRegistry::acquire("later_1601");
    Rig r("later_1601 0.5 50 300", later);
    r.reference.position(0.5f).size(50.f).density(300.f);
    CHECK_FALSE(r.Step(5));
    Noise("later_1601", 3);
    CHECK(r.Step(40));

    const auto other = Noise("other_1601", 4, 1);
    r.Send("set other_1601");
    r.Settle();
    r.p.Calculate(YSE::T_DSP);
    CHECK(r.grains->Buffer() == other);
    {
      const sampleBufferReader next(other);
      r.reference(next.pin());
    }
    r.reader.bind(other);
    CHECK(r.Step(40));
    r.Send("set");
    r.Settle();
    for (int i = 0; i < 4; ++i)
      r.p.Calculate(YSE::T_DSP);
    CHECK(r.grains->Buffer() == nullptr);
    CHECK(TestHelpers::measureRms(r.p.output[0]) == 0.f);
  }

  TEST_CASE("~grains: arguments survive a JSON round trip, messages are not saved (#1601)") {
    const auto b = Noise("json_1601", 5);
    std::string dump;
    {
      Rig r("json_1601 0.4 60 150", b);
      dump = r.p.DumpJSON();
      r.Send("size 300");
      r.Send("spread 1");
      r.Send("set json_1601_other");
      r.grains->GetInlet(0)->SetFloat(0.8f, YSE::T_GUI);
      r.grains->GetInlet(1)->SetFloat(3.f, YSE::T_GUI);
      r.grains->GetInlet(2)->SetFloat(5.f, YSE::T_GUI);
      r.Settle();
      r.p.Calculate(YSE::T_DSP);
      CHECK(r.p.DumpJSON() == dump);
    }
    CHECK(dump.find("json_1601 0.4 60 150") != std::string::npos);

    const TestHelpers::ScopedSampleRate rate(48000);
    patcherImplementation copy(2, nullptr);
    const std::uint32_t seed = TestHelpers::nextGeneratorSeed();
    copy.ParseJSON(dump);
    CHECK(copy.DumpJSON() == dump);
    grainPlayer reference;
    reference.seed(seed).position(0.4f).size(60.f).density(150.f);
    const sampleBufferReader reader(b);
    for (int i = 0; i < 40; ++i) {
      copy.Calculate(YSE::T_DSP);
      reference(reader.pin());
      CHECK(TestHelpers::buffersNearlyEqual(copy.output[0], reference.out(0), 0.f));
      CHECK(TestHelpers::buffersNearlyEqual(copy.output[1], reference.out(1), 0.f));
    }
    CHECK(TestHelpers::measureRms(copy.output[1]) > 0.f);
  }

  TEST_CASE("~grains: blocks, numbers and words on the audio thread allocate nothing (#1601)") {
    const auto a = Noise("rt_1601_a", 6);
    const auto b = Noise("rt_1601_b", 7);
    Rig r("rt_1601_a 0.5 50 500");
    r.p.Calculate(YSE::T_DSP);
    // Built before the probe: the strings themselves allocate.
    const std::vector<std::string> words = {
        "speed 1",    "size 300",   "spray 100", "random_pitch 1", "reverse 0.5",
        "jitter 0.5", "window 0.5", "spread 1",  "clear",          "set rt_1601_b"};
    int allocations = -1;
    {
      const TestHelpers::ProbeScope probe;
      for (const std::string& w : words) {
        r.Send(w, YSE::T_DSP);
        r.grains->GetInlet(0)->SetFloat(0.2f, YSE::T_DSP);
        r.grains->GetInlet(1)->SetInt(3, YSE::T_DSP);
        r.grains->GetInlet(2)->SetFloat(400.f, YSE::T_DSP);
        r.p.Calculate(YSE::T_DSP);
      }
      allocations = TestHelpers::g_alloc_count.load();
    }
    CHECK(allocations == 0);
    r.Settle();
    {
      const TestHelpers::ProbeScope probe;
      r.p.Calculate(YSE::T_DSP);
      allocations = TestHelpers::g_alloc_count.load();
    }
    CHECK(allocations == 0);
    CHECK(r.grains->Buffer() == b);
  }

  TEST_CASE("~grains plays while other threads change its buffer and settings (#1601)") {
    const auto a = Noise("threads_1601_a", 8);
    const auto b = Noise("threads_1601_b", 9);
    Rig r("threads_1601_a 0.5 80 300");
    std::atomic<bool> done{false};
    std::thread editor([&] {
      for (UInt i = 0; i < 200; ++i) {
        a->setSize(i % 7 == 0 ? 0 : 1000 + 90 * i);
        a->fill(0.5f);
        r.Send(i % 2 == 0 ? "set threads_1601_b" : "set threads_1601_a");
        r.Send("spray " + std::to_string(i * 10));
        r.grains->GetInlet(0)->SetFloat(static_cast<float>(i) / 200.f, YSE::T_GUI);
        std::this_thread::yield();
      }
      done = true;
    });
    bool finite = true;
    while (!done) {
      r.p.Calculate(YSE::T_DSP);
      for (UInt i = 0; i < N; ++i)
        finite = finite && std::isfinite(r.p.output[0].getPtr()[i]);
    }
    editor.join();
    CHECK(finite);
  }

} // TEST_SUITE("patcher")
