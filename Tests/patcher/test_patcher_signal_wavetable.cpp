// Tests for the ~wavetable patcher object (patcher/generatorObjects/dWavetable), issue #1597.
// The sound is DSP::wavetableOscillator's and the files are DSP::wavetableSet's, tested in
// Tests/dsp. These show that the signals, numbers, words, lists and arguments reach them, that
// sets and files are made in the background, how they are saved, and the host's path resolver,
// alone and in a rendered patch after a JSON round trip.

#include <doctest/doctest.h>
#include <algorithm>
#include <cmath>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>
#include <sndfile.hh>
#include "dsp/generators/wavetableOscillator.hpp"
#include "dsp/generators/wavetableSet.hpp"
#include "headers/constants.hpp"
#include "internal/global.h"
#include "internal/threadPool.h"
#include "patcher/generatorObjects/dWavetable.h"
#include "patcher/io/fileScheduler.h"
#include "patcher/pHandle.hpp"
#include "patcher/pObjectList.hpp"
#include "patcher/pRegistry.h"
#include "patcher/patcher.hpp"
#include "patcher/patcherImplementation.h"
#include "support/alloc_probe.hpp"
#include "support/audio_helpers.hpp"
#include "support/spectrum.hpp"
#include "support/temp_root.hpp"
#include "rendered_patcher.hpp"
#include "sinks.hpp"

using TestHelpers::BufferSink;
using YSE::DSP::buffer;
using YSE::DSP::wavetableOscillator;
using YSE::DSP::wavetableSet;
using YSE::PATCHER::dWavetable;
using YSE::PATCHER::patcherImplementation;

namespace {
  constexpr unsigned int N = YSE::STANDARD_BUFFERSIZE;

  // Frames of `length` samples, each a sine: the first of one cycle, the second of two, ...
  std::string WriteSines(const char* name, int frames, int length) {
    std::string path = (TestHelpers::tempRoot() / name).string();
    SndfileHandle file(path, SFM_WRITE, SF_FORMAT_WAV | SF_FORMAT_FLOAT, 1, 48000);
    REQUIRE(file);
    std::vector<float> x;
    for (int frame = 1; frame <= frames; ++frame)
      for (int i = 0; i < length; ++i)
        x.push_back(
            std::sin(6.2831853f * static_cast<float>(frame * i) / static_cast<float>(length)));
    REQUIRE(file.write(x.data(), static_cast<sf_count_t>(x.size())) ==
            static_cast<sf_count_t>(x.size()));
    return path;
  }

  struct emptyJob : YSE::INTERNAL::threadPoolJob {
    void run() override {}
  };

  // Every task asked for so far has landed: the slow pool has one worker.
  void Drain() {
    emptyJob job;
    YSE::INTERNAL::Global().addSlowJob(&job);
    job.join();
  }

  // The object next to a DSP class of its own.
  struct Rig {
    BufferSink out;
    dWavetable obj;
    wavetableOscillator reference{wavetableSet::builtIn(wavetableSet::SINE_TO_SAW)};

    Rig() {
      TestHelpers::Wire(obj, 0, out);
    }
    void Send(int inlet, const std::string& message) {
      obj.GetInlet(inlet)->SetMessage(message, YSE::T_GUI);
    }
    // Some blocks of both, with a signal where there is one.
    void Step(buffer* frequency = nullptr, buffer* position = nullptr, buffer* amount = nullptr,
              buffer* phase = nullptr) {
      buffer* const signals[4] = {frequency, position, amount, phase};
      for (int block = 0; block < 3; ++block) {
        obj.ResetDSP(); // as the patcher does before every block
        for (int inlet = 0; inlet < 4; ++inlet)
          if (signals[inlet] != nullptr) obj.GetInlet(inlet)->SetBuffer(signals[inlet], YSE::T_GUI);
        obj.Calculate(YSE::T_DSP);
        buffer& expected = reference(N, frequency, position, amount, phase);
        REQUIRE(out.received != nullptr);
        CHECK(TestHelpers::buffersNearlyEqual(*out.received, expected, 0.f));
      }
    }
  };

  // [~wavetable args] -> [~dac] in a patch.
  struct Patch {
    TestHelpers::ScopedSampleRate rate{48000};
    patcherImplementation p{1, nullptr};
    YSE::pHandle* handle = nullptr;
    dWavetable* object = nullptr;

    explicit Patch(const std::string& args, YSE::pathResolver* resolver = nullptr) {
      if (resolver != nullptr) p.SetPathResolver(resolver, 0);
      handle = p.CreateObject(YSE::OBJ::D_WAVETABLE, args);
      REQUIRE(handle != nullptr);
      YSE::pHandle* dac = p.CreateObject(YSE::OBJ::D_DAC, "");
      REQUIRE(dac != nullptr);
      p.Connect(handle, 0, dac, 0);
      object = static_cast<dWavetable*>(p.GetObjectFromID(handle->GetID()));
    }
    void Send(const std::string& message) {
      object->GetInlet(0)->SetMessage(message, YSE::T_GUI);
    }
  };

  // Which partial of 500 Hz is the loudest, once a new set is there. 0 for silence.
  int Loudest(patcherImplementation& p) {
    std::vector<float> y;
    for (int block = 0; block < 60; ++block) {
      Drain();
      p.Calculate(YSE::T_DSP);
      y.insert(y.end(), p.output[0].getPtr(), p.output[0].getPtr() + N);
    }
    int found = 0;
    double most = 0.01;
    for (int n = 1; n < 10; ++n) {
      const double level =
          TestHelpers::toneAmplitude(y.data() + y.size() - 4800, 4800, n * 500.0 / 48000.0);
      if (level > most) {
        most = level;
        found = n;
      }
    }
    return found;
  }

  dWavetable* Find(patcherImplementation& p) {
    for (unsigned int i = 0; i < p.Objects(); ++i) {
      YSE::pHandle* h = p.GetHandleFromList(i);
      if (h != nullptr && std::string(h->Type()) == YSE::OBJ::D_WAVETABLE)
        return static_cast<dWavetable*>(p.GetObjectFromID(h->GetID()));
    }
    return nullptr;
  }

  struct HostResolver : YSE::pathResolver {
    std::mutex mutex;
    std::vector<std::pair<unsigned int, std::string>> asked;
    void Resolve(const YSE::pathRequest& r) override {
      const std::lock_guard<std::mutex> lock(mutex);
      asked.emplace_back(r.id, r.name);
    }
    std::pair<unsigned int, std::string> last() {
      const std::lock_guard<std::mutex> lock(mutex);
      REQUIRE_FALSE(asked.empty());
      return asked.back();
    }
  };
} // namespace

TEST_SUITE("patcher") {

  TEST_CASE("~wavetable: registry and shape (#1597)") {
    CHECK(std::string(YSE::OBJ::D_WAVETABLE) == "~wavetable");
    YSE::patcher p;
    p.create(1);
    YSE::pHandle* obj = p.CreateObject(YSE::OBJ::D_WAVETABLE);
    REQUIRE(obj != nullptr);
    CHECK(std::string(obj->Type()) == "~wavetable");
    CHECK(obj->GetInputs() == 4);
    CHECK(obj->GetOutputs() == 1);
    for (unsigned int i = 0; i < 4; ++i)
      CHECK(obj->IsDSPInput(i));
    CHECK(obj->OutputDataType(0) == YSE::OUT_TYPE::BUFFER);

    const std::unique_ptr<YSE::PATCHER::pObject> o(
        YSE::PATCHER::Register().Get(YSE::OBJ::D_WAVETABLE));
    REQUIRE(o != nullptr);
    CHECK(o->GetCategory() == YSE::PATCHER::pCategory::OSC);
    CHECK(o->IsDSPObject());
    CHECK(o->GetParamCount() == 1);
  }

  TEST_CASE("~wavetable: numbers, words, lists and signals against the DSP class (#1597, "
            "#1036)") {
    const TestHelpers::ScopedSampleRate rate(48000);
    Rig rig;
    wavetableOscillator& reference = rig.reference;
    rig.Step(); // the defaults are those of the class

    rig.obj.GetInlet(0)->SetFloat(330.5f, YSE::T_GUI);
    rig.obj.GetInlet(1)->SetFloat(0.6f, YSE::T_GUI);
    rig.obj.GetInlet(2)->SetFloat(0.4f, YSE::T_GUI);
    rig.obj.GetInlet(3)->SetFloat(0.2f, YSE::T_GUI);
    reference.frequency(330.5f).position(0.6f).amount(0.4f).phase(0.2f);
    rig.Step();
    for (int inlet = 0; inlet < 4; ++inlet)
      rig.obj.GetInlet(inlet)->SetInt(1, YSE::T_GUI);
    reference.frequency(1.f).position(1.f).amount(1.f).phase(1.f);
    rig.Step();

    // Every warp, in any inlet and letter case, and more than one word in a message.
    rig.Send(0, "bend 220 0.5 0.7");
    reference.warp(wavetableOscillator::BEND).frequency(220.f).position(0.5f).amount(0.7f);
    rig.Step();
    rig.Send(1, "Sync amount 0.3");
    reference.warp(wavetableOscillator::SYNC).amount(0.3f);
    rig.Step();
    rig.Send(2, "position 0.1 frequency 500 mirror");
    reference.warp(wavetableOscillator::MIRROR).position(0.1f).frequency(500.f);
    rig.Step();
    rig.obj.GetInlet(3)->SetList("phase amount 0.8", YSE::T_GUI);
    reference.warp(wavetableOscillator::PHASE).amount(0.8f);
    rig.Step();
    rig.Send(0, "reset");
    reference.reset();
    rig.Step();
    rig.Send(0, "none");
    reference.warp(wavetableOscillator::NONE);
    rig.Step();

    // Signals win over the numbers and are read for each sample.
    buffer signals[4] = {buffer(N), buffer(N), buffer(N), buffer(N)};
    for (unsigned int i = 0; i < N; ++i) {
      const float part = static_cast<float>(i) / static_cast<float>(N);
      signals[0].getPtr()[i] = 300.f + 100.f * part;
      signals[1].getPtr()[i] = part;
      signals[2].getPtr()[i] = 1.f - part;
      signals[3].getPtr()[i] = 0.3f * std::sin(6.2831853f * part);
    }
    rig.Send(0, "bend");
    reference.warp(wavetableOscillator::BEND);
    rig.Step(&signals[0], &signals[1], &signals[2], &signals[3]);
    rig.Step(nullptr, &signals[1], nullptr, &signals[3]);
    rig.Step(&signals[0], nullptr, &signals[2]);
    rig.Step(); // and back to the numbers

    // What means nothing is ignored, with what comes after it.
    for (const char* message : {"position", "position nan", "amount abc 5", "tone 0.3", "nan 5", "",
                                "500 0.1 0.8 9 bend", "read", "frame 100"})
      rig.Send(0, message);
    for (int inlet = 0; inlet < 4; ++inlet)
      rig.obj.GetInlet(inlet)->SetFloat(std::nanf(""), YSE::T_GUI);
    rig.Step();
    CHECK(rig.obj.FailedTasks() == 0);

    // Another set needs a patcher.
    rig.Send(0, "pulse");
    rig.Send(0, "read some.wav");
    rig.Step();
    CHECK(rig.obj.FailedTasks() == 2);
  }

  TEST_CASE("~wavetable: the arguments are a set, a frequency, a position and an amount "
            "(#1597)") {
    const TestHelpers::ScopedSampleRate rate(48000);
    const auto check = [](const std::string& args, const wavetableOscillator& expected) {
      CAPTURE(args);
      BufferSink out;
      dWavetable obj;
      TestHelpers::Wire(obj, 0, out);
      obj.SetParams(args);
      CHECK(obj.GetParams() == args);
      wavetableOscillator reference(expected);
      CHECK(obj.Oscillator().set() == reference.set());
      for (int block = 0; block < 3; ++block) {
        obj.ResetDSP();
        obj.Calculate(YSE::T_DSP);
        REQUIRE(out.received != nullptr);
        CHECK(TestHelpers::buffersNearlyEqual(*out.received, reference(), 0.f));
      }
    };

    wavetableOscillator expected(wavetableSet::builtIn(wavetableSet::SINE_TO_SAW));
    check("", expected);
    check("saw", expected);
    expected.frequency(110.f);
    check("110", expected);
    check("saw 110 nonsense 0.7", expected);
    expected.position(0.5f).amount(0.25f).warp(wavetableOscillator::SYNC);
    check("saw 110 0.5 0.25 sync", expected);
    check("sync position 0.5 amount 0.25 frequency 110", expected);
    expected.set(wavetableSet::builtIn(wavetableSet::VOWELS));
    check("Vowels 110 0.5 0.25 sync", expected);
    expected.set(wavetableSet::builtIn(wavetableSet::PULSE_WIDTH));
    check("pulse 110 0.5 0.25 sync", expected);
  }

  TEST_CASE("~wavetable: files and sets by argument and by message (#1597)") {
    const std::string two = WriteSines("yse_1597_two.wav", 2, 2048);
    const std::string short3 = WriteSines("yse_1597_short.wav", 3, 600);
    const std::string text = (TestHelpers::tempRoot() / "yse_1597_text.wav").string();
    std::ofstream(text) << "not a sound";

    // Read at once: a patch that has just been loaded has its sound.
    Patch patch(two + " 500 1 frame 2048");
    REQUIRE(patch.object->Oscillator().set() != nullptr);
    CHECK(patch.object->Oscillator().set()->frames() == 2);
    CHECK(Loudest(patch.p) == 2);

    patch.Send("read " + short3 + " frame 600 position 1");
    CHECK(Loudest(patch.p) == 3);
    // The words after a file are for its settings.
    patch.Send("read " + two + " frame 2048 position 0");
    CHECK(Loudest(patch.p) == 1);
    CHECK(patch.object->FailedTasks() == 0);

    // What can't be read leaves what plays.
    patch.Send("read " + text);
    patch.Send("position 1");
    CHECK(Loudest(patch.p) == 2);
    CHECK(patch.object->FailedTasks() == 1);
    patch.Send("read " + short3 + " frame 1");
    CHECK(Loudest(patch.p) == 2);
    CHECK(patch.object->FailedTasks() == 2);

    // The old ones do not stay.
    const std::weak_ptr<const wavetableSet> old = patch.object->Oscillator().set();
    patch.Send("vowels");
    Loudest(patch.p);
    CHECK(patch.object->Oscillator().set() == wavetableSet::builtIn(wavetableSet::VOWELS));
    CHECK(old.expired());

    // Without a file there is silence, not another set.
    Patch none("yse_1597_nowhere.wav 500");
    CHECK(none.object->FailedTasks() == 1);
    CHECK(Loudest(none.p) == 0);
    none.Send("saw");
    CHECK(Loudest(none.p) == 1);
  }

  TEST_CASE("~wavetable: in a rendered patch it takes words and a position from receives, after a "
            "JSON round trip (#1597)") {
    const TestHelpers::ScopedSampleRate rate(48000);
    std::string dump;
    {
      patcherImplementation src(1, nullptr);
      YSE::pHandle* words = src.CreateObject(YSE::OBJ::G_RECEIVE, "words1597");
      YSE::pHandle* place = src.CreateObject(YSE::OBJ::G_RECEIVE, "place1597");
      YSE::pHandle* line = src.CreateObject(YSE::OBJ::D_LINE, "0");
      YSE::pHandle* osc = src.CreateObject(YSE::OBJ::D_WAVETABLE, "saw 1000");
      YSE::pHandle* dac = src.CreateObject(YSE::OBJ::D_DAC, "");
      for (YSE::pHandle* handle : {words, place, line, osc, dac})
        REQUIRE(handle != nullptr);
      src.Connect(words, 0, osc, 0);
      src.Connect(place, 0, line, 0);
      src.Connect(line, 0, osc, 1);
      src.Connect(osc, 0, dac, 0);
      dump = src.DumpJSON();
    }
    CHECK(dump.find("saw 1000") != std::string::npos);
    TestHelpers::RenderedPatcher dst(1);
    dst.ParseJSON(dump);
    CHECK(dst.DumpJSON() == dump);
    std::vector<float> y;
    const auto render = [&] {
      y.clear();
      for (int block = 0; block < 100; ++block) {
        dst.Calculate(YSE::T_DSP);
        Drain();
        y.insert(y.end(), dst.output[0].getPtr(), dst.output[0].getPtr() + N);
      }
    };
    const auto harmonic = [&y](int which) {
      return TestHelpers::toneAmplitude(y.data() + y.size() - 4800, 4800, which * 1000.0 / 48000.0);
    };
    render();
    CHECK(harmonic(1) > 0.4);
    CHECK(harmonic(2) < 1e-3);
    REQUIRE(dst.PassData("1 20", "place1597", YSE::T_GUI));
    render();
    CHECK(harmonic(2) == doctest::Approx(harmonic(1) / 2.0).epsilon(0.01));
    REQUIRE(dst.PassData("pulse", "words1597", YSE::T_GUI));
    REQUIRE(dst.PassData("0 20", "place1597", YSE::T_GUI));
    render();
    CHECK(harmonic(1) > 0.3);
    CHECK(harmonic(2) < 1e-3);
    CHECK(harmonic(3) == doctest::Approx(harmonic(1) / 3.0).epsilon(0.01));
  }

  TEST_CASE("~wavetable: a set from a message is saved, in place of the one of the arguments "
            "(#1597)") {
    const std::string two = WriteSines("yse_1597_saved.wav", 2, 1024);
    const auto reload = [](Patch& patch) {
      Loudest(patch.p); // a message lands
      const std::string dump = patch.p.DumpJSON();
      auto copy = std::make_unique<patcherImplementation>(1, nullptr);
      copy->ParseJSON(dump);
      CHECK(copy->DumpJSON() == dump);
      return std::make_pair(dump, std::move(copy));
    };

    Patch patch("saw 500 1");
    patch.Send("pulse");
    auto loaded = reload(patch);
    CHECK(Find(*loaded.second)->Oscillator().set() ==
          wavetableSet::builtIn(wavetableSet::PULSE_WIDTH));

    patch.Send("read " + two + " frame 1024");
    loaded = reload(patch);
    CHECK(loaded.first.find("\"frame\"") != std::string::npos);
    CHECK(Find(*loaded.second)->Oscillator().set()->frames() == 2);
    CHECK(Loudest(*loaded.second) == 2);

    // The set of the arguments is not written again.
    patch.Send("saw");
    loaded = reload(patch);
    CHECK(loaded.first.find("\"file\"") == std::string::npos);
    CHECK(loaded.first.find("\"set\"") == std::string::npos);
    Patch named(two + " 500 1 frame 1024");
    loaded = reload(named);
    CHECK(loaded.first.find("\"file\"") == std::string::npos);
    CHECK(Loudest(*loaded.second) == 2);
  }

  TEST_CASE("~wavetable: the host places the files it reads (#1597, #1255)") {
    const std::string two = WriteSines("yse_1597_resolved.wav", 2, 2048);
    HostResolver host;
    Patch patch("tables/two.wav 500 1 frame 2048", &host);
    YSE::PATCHER::fileScheduler* io = patch.p.FileIO();
    REQUIRE(io != nullptr);
    io->WaitIdle();
    CHECK(host.last().second == "tables/two.wav");
    CHECK(Loudest(patch.p) == 0);
    CHECK(YSE::patcher::ResolveReply(host.last().first, two.c_str()));
    CHECK(Loudest(patch.p) == 2);
    // It is saved as the patch names it.
    CHECK(patch.p.DumpJSON().find("\"file\"") == std::string::npos);

    patch.Send("read tables/other.wav");
    io->WaitIdle();
    CHECK(host.last().second == "tables/other.wav");
    CHECK(YSE::patcher::ResolveReply(host.last().first, nullptr));
    CHECK(Loudest(patch.p) == 2);
    CHECK(patch.object->FailedTasks() == 1);
  }

  TEST_CASE("~wavetable: a task in flight survives the object's deletion (#1597)") {
    const std::string two = WriteSines("yse_1597_deleted.wav", 2, 2048);
    Patch patch("saw");
    patch.Send("read " + two);
    patch.Send("pulse");
    patch.p.DeleteObject(patch.handle);
    Drain();
    patch.p.Calculate(YSE::T_DSP);
    Drain();
    CHECK(Find(patch.p) == nullptr);
  }

  TEST_CASE("~wavetable: numbers, messages and blocks on the audio thread allocate nothing "
            "(#1597)") {
    const std::string two = WriteSines("yse_1597_probe.wav", 2, 2048);
    Patch patch("saw 220 0.4 0.3 bend");
    patch.p.Calculate(YSE::T_DSP);
    const std::vector<std::string> messages = {"read " + two + " frame 2048",
                                               "vowels sync",
                                               "mirror 300 0.4 0.8",
                                               "phase amount 0.9",
                                               "reset",
                                               "nonsense 3"};
    for (int round = 0; round < 3; ++round) {
      {
        const TestHelpers::ProbeScope probe;
        for (int inlet = 0; inlet < 4; ++inlet) {
          patch.object->GetInlet(inlet)->SetInt(1, YSE::T_DSP);
          patch.object->GetInlet(inlet)->SetFloat(0.5f, YSE::T_DSP);
        }
        for (const std::string& message : messages) {
          patch.object->GetInlet(0)->SetMessage(message, YSE::T_DSP);
          patch.object->GetInlet(2)->SetMessage(message, YSE::T_DSP);
        }
        CHECK(TestHelpers::g_alloc_count.load() == 0);
      }
      Drain();
      {
        // These take the new set, fade to it and ask to let go of the old one.
        const TestHelpers::ProbeScope probe;
        for (int block = 0; block < 8; ++block)
          patch.p.Calculate(YSE::T_DSP);
        CHECK(TestHelpers::g_alloc_count.load() == 0);
      }
      Drain();
    }
  }

} // TEST_SUITE("patcher")
