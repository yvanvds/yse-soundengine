// Tests for the public parameters of a patch, issue #1495: `.param` and
// `~param` declare them, YSE::patcher lists, sets and reads them, and a
// parameter is a receiver of its name.
//
// What is checked, against rendered patches:
//  - the list a host gets: order, range, default, unit, one entry per name;
//  - a value set before anything renders the patch is kept, and only the last
//    one goes out;
//  - every way in (the host, PassData, .s, the named bus, the inlet) clamps,
//    ends up in the value the host reads, and is sent once;
//  - the value goes out after a load, and is not saved;
//  - live edits keep the value, and one not sent yet;
//  - the ramp of ~param, the voices of a ~poly, the bins of a ~pfft;
//  - nothing on the audio thread allocates, and a host can set a parameter
//    while the patch renders and is edited (run under TSan).

#include <doctest/doctest.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <limits>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "yse.hpp"
#include "dsp/patcherInsert.hpp"
#include "internal/global.h"
#include "internal/namedBus.h"
#include "patcher/genericObjects/gParam.h"
#include "patcher/pHandle.hpp"
#include "patcher/pObjectList.hpp"
#include "patcher/patcher.hpp"
#include "patcher/patcherImplementation.h"
#include "rendered_patcher.hpp"
#include "sinks.hpp"
#include "support/alloc_probe.hpp"
#include "support/null_device.hpp"
#include "support/timer_pacing.hpp"

using YSE::patcherParameter;
using YSE::STANDARD_BUFFERSIZE;
using YSE::INTERNAL::Bus;
using YSE::INTERNAL::BusValue;
using YSE::PATCHER::patcherImplementation;

namespace {

  // Every float that arrives, in order. Room for more than any case sends, so
  // that a probed one does not grow it.
  struct FloatLog : TestHelpers::SinkBase {
    FloatLog() {
      got.reserve(1024);
      inputs.emplace_back(this, true, 0);
      inputs.back().RegisterFloat([this](float v, int, YSE::THREAD) { got.push_back(v); });
    }
    const char* Type() const override {
      return "float_log";
    }
    void Calculate(YSE::THREAD) override {}
    void SetMessage(const std::string&, float) override {}

    // What arrived since the last call.
    std::vector<float> Take() {
      std::vector<float> taken(got);
      got.clear();
      return taken;
    }

    std::vector<float> got;
  };

  using floats = std::vector<float>;

  YSE::pHandle* Make(patcherImplementation& p, const char* type, const std::string& args) {
    YSE::pHandle* h = p.CreateObject(type, args);
    REQUIRE(h != nullptr);
    return h;
  }

  float ValueOf(patcherImplementation& p, const std::string& name) {
    float value = std::numeric_limits<float>::quiet_NaN();
    CHECK(p.GetParameter(name, value));
    return value;
  }

  patcherParameter InfoOf(patcherImplementation& p, unsigned int index) {
    patcherParameter info;
    REQUIRE(p.GetParameterInfo(index, info));
    return info;
  }

  // The first and last sample of the block channel 0 rendered.
  std::pair<float, float> Ends(patcherImplementation& p) {
    const float* s = p.output[0].getPtr();
    return {s[0], s[STANDARD_BUFFERSIZE - 1]};
  }

  void Render(patcherImplementation& p, int blocks = 1) {
    for (int i = 0; i < blocks; ++i)
      p.Calculate(YSE::T_DSP);
  }

} // namespace

TEST_SUITE("patcher") {

  // ─── what the host lists ────────────────────────────────────────────────────

  TEST_CASE("param: the host lists what the patch declares, in the order it is saved (#1495)") {
    patcherImplementation p(1, nullptr);
    CHECK(p.Parameters() == 0);
    Make(p, YSE::OBJ::G_PARAM, "cutoff 800 20 20000 Hz");
    Make(p, YSE::OBJ::D_PARAM, "gain 0.5 0 1");
    Make(p, YSE::OBJ::D_PARAM, "cutoff"); // follows
    Make(p, YSE::OBJ::G_PARAM, "nowhere"); // follows nothing
    Make(p, YSE::OBJ::G_PARAM, ""); // no name

    REQUIRE(p.Parameters() == 2);
    const patcherParameter cutoff = InfoOf(p, 0);
    CHECK(cutoff.name == "cutoff");
    CHECK(cutoff.defaultValue == 800.f);
    CHECK(cutoff.minimum == 20.f);
    CHECK(cutoff.maximum == 20000.f);
    CHECK(cutoff.unit == "Hz");
    const patcherParameter gain = InfoOf(p, 1);
    CHECK(gain.name == "gain");
    CHECK(gain.defaultValue == 0.5f);
    CHECK(gain.unit.empty());

    patcherParameter untouched;
    untouched.name = "before";
    CHECK_FALSE(p.GetParameterInfo(2, untouched));
    CHECK(untouched.name == "before");

    // The same list, and the same order, from the saved patch: past ten
    // objects as well, where the order of the keys in the file differs.
    for (int i = 0; i < 12; ++i)
      Make(p, YSE::OBJ::G_PARAM, "p" + std::to_string(i) + " 0 0 1");
    patcherImplementation q(1, nullptr);
    CHECK(q.ParseJSON(p.DumpJSON()) == 0);
    REQUIRE(q.Parameters() == 14);
    for (unsigned int i = 0; i < 14; ++i)
      CHECK(InfoOf(q, i).name == InfoOf(p, i).name);
    CHECK(InfoOf(q, 0).unit == "Hz");
  }

  TEST_CASE("param: the unit and the ramp can each be left out (#1495)") {
    struct form {
      const char* args;
      const char* unit;
      float ramp;
    };
    const form forms[] = {{"a 0 0 1", "", 20.f},           {"a 0 0 1 dB", "dB", 20.f},
                          {"a 0 0 1 dB 250", "dB", 250.f}, {"a 0 0 1 250", "", 250.f},
                          {"a 0 0 1 0", "", 0.f},          {"a 0 0 1 dB -5", "dB", 0.f}};
    for (const form& f : forms) {
      CAPTURE(f.args);
      patcherImplementation p(1, nullptr);
      Make(p, YSE::OBJ::D_PARAM, f.args);
      REQUIRE(p.Parameters() == 1);
      CHECK(InfoOf(p, 0).unit == f.unit);
      CHECK(p.ParameterCell("a")->RampMs() == f.ramp);
    }
    // A .param has no ramp, and a number is no unit.
    patcherImplementation p(1, nullptr);
    Make(p, YSE::OBJ::G_PARAM, "a 0 0 1 250");
    CHECK(InfoOf(p, 0).unit.empty());
    CHECK(p.ParameterCell("a")->RampMs() == 20.f);
  }

  TEST_CASE("param: a declaration that makes no sense is put right or refused (#1495)") {
    patcherImplementation p(1, nullptr);
    Make(p, YSE::OBJ::G_PARAM, "swapped 5 10 0");
    Make(p, YSE::OBJ::G_PARAM, "outside 50 0 10");
    REQUIRE(p.Parameters() == 2);
    CHECK(InfoOf(p, 0).minimum == 0.f);
    CHECK(InfoOf(p, 0).maximum == 10.f);
    CHECK(InfoOf(p, 1).defaultValue == 10.f);
    CHECK(ValueOf(p, "outside") == 10.f);

    // Too few numbers, or no numbers, declare nothing; nor does a name the bus
    // would cut short.
    Make(p, YSE::OBJ::G_PARAM, "short 5 0");
    Make(p, YSE::OBJ::G_PARAM, "words a b c");
    Make(p, YSE::OBJ::G_PARAM,
         std::string(patcherImplementation::MAX_SLOT_NAME_LENGTH + 1, 'n') + " 0 0 1");
    CHECK(p.Parameters() == 2);
    CHECK_FALSE(p.SetParameter("short", 1.f));
  }

  TEST_CASE("param: of two declarations of one name the first saved counts (#1495)") {
    patcherImplementation p(1, nullptr);
    YSE::pHandle* first = Make(p, YSE::OBJ::G_PARAM, "x 1 0 10");
    Make(p, YSE::OBJ::D_PARAM, "x 50 40 60");
    REQUIRE(p.Parameters() == 1);
    CHECK(InfoOf(p, 0).maximum == 10.f);
    CHECK(p.SetParameter("x", 55.f));
    CHECK(ValueOf(p, "x") == 10.f);
    // Without the first the second takes over, range and all.
    p.DeleteObject(first);
    REQUIRE(p.Parameters() == 1);
    CHECK(InfoOf(p, 0).minimum == 40.f);
    CHECK(ValueOf(p, "x") == 40.f);
  }

  // ─── setting it ─────────────────────────────────────────────────────────────

  TEST_CASE("param: the host sets and reads by name, clamped to the range (#1495)") {
    patcherImplementation p(1, nullptr);
    Make(p, YSE::OBJ::G_PARAM, "x 5 0 10");
    CHECK(ValueOf(p, "x") == 5.f);
    CHECK(p.SetParameter("x", 7.f));
    CHECK(ValueOf(p, "x") == 7.f);
    CHECK(p.SetParameter("x", 70.f));
    CHECK(ValueOf(p, "x") == 10.f);
    CHECK(p.SetParameter("x", -70.f));
    CHECK(ValueOf(p, "x") == 0.f);
    CHECK_FALSE(p.SetParameter("x", std::numeric_limits<float>::quiet_NaN()));
    CHECK_FALSE(p.SetParameter("x", std::numeric_limits<float>::infinity()));
    CHECK(ValueOf(p, "x") == 0.f);
    CHECK_FALSE(p.SetParameter("y", 1.f));
    float untouched = 42.f;
    CHECK_FALSE(p.GetParameter("y", untouched));
    CHECK(untouched == 42.f);
  }

  TEST_CASE("param: a value set before anything renders waits, and only the last goes out "
            "(#1495)") {
    // Far more than the value queue holds, whose last entries would be lost.
    FloatLog log;
    YSE::pHandle sink(&log);
    patcherImplementation p(1, nullptr);
    YSE::pHandle* param = Make(p, YSE::OBJ::G_PARAM, "x 0 0 5000");
    p.Connect(param, 0, &sink, 0);
    for (int i = 0; i < 1000; ++i)
      CHECK(p.SetParameter("x", static_cast<float>(i)));
    for (int i = 0; i < 1000; ++i)
      CHECK(p.PassData(1000 + i, "x", YSE::T_GUI));
    CHECK(ValueOf(p, "x") == 1999.f);
    CHECK(log.Take().empty());
    Render(p);
    CHECK(log.Take() == floats{1999.f});
    Render(p, 3);
    CHECK(log.Take().empty());
    // The same value again is a write too, as it is for a .r.
    CHECK(p.SetParameter("x", 1999.f));
    Render(p, 2);
    CHECK(log.Take() == floats{1999.f});
  }

  TEST_CASE("param: PassData, PassBang and the inlet reach it like a .r (#1495)") {
    FloatLog log;
    FloatLog other;
    YSE::pHandle sink(&log);
    YSE::pHandle otherSink(&other);
    TestHelpers::RenderedPatcher p(1);
    YSE::pHandle* param = Make(p, YSE::OBJ::G_PARAM, "x 0 0 10");
    YSE::pHandle* follower = Make(p, YSE::OBJ::G_PARAM, "x");
    p.Connect(param, 0, &sink, 0);
    p.Connect(follower, 0, &otherSink, 0);

    CHECK(p.PassData(3, "x", YSE::T_GUI));
    Render(p);
    CHECK(p.PassData(20.5f, "x", YSE::T_GUI));
    Render(p);
    CHECK(p.PassData(std::string("4.5"), "x", YSE::T_GUI));
    Render(p);
    CHECK(p.PassData(std::string("1 2"), "x", YSE::T_GUI)); // taken, and ignored
    Render(p);
    CHECK(p.PassBang("x", YSE::T_GUI));
    Render(p);
    const floats expected{3.f, 10.f, 4.5f, 4.5f};
    CHECK(log.Take() == expected);
    CHECK(other.Take() == expected);

    // Into the inlet: out of this object at once, of the others next block.
    param->SetFloatData(0, 6.f);
    CHECK(ValueOf(p, "x") == 6.f);
    CHECK(log.Take() == floats{6.f});
    CHECK(other.Take().empty());
    Render(p, 2);
    CHECK(log.Take().empty());
    CHECK(other.Take() == floats{6.f});
    param->SetIntData(0, 99);
    param->SetListData(0, "2");
    param->SetListData(0, "2 3");
    param->SetBang(0);
    CHECK(log.Take() == floats{10.f, 2.f, 2.f});

    // Beside a .r of the same name, both get it.
    FloatLog plain;
    YSE::pHandle plainSink(&plain);
    YSE::pHandle* r = Make(p, YSE::OBJ::G_RECEIVE, "x");
    p.Connect(r, 0, &plainSink, 0);
    CHECK(p.PassData(8.f, "x", YSE::T_GUI));
    Render(p);
    CHECK(plain.Take() == floats{8.f});
    CHECK(ValueOf(p, "x") == 8.f);
    p.Disconnect(r, 0, &plainSink, 0);

    // A name nothing declares is no receiver.
    Make(p, YSE::OBJ::G_PARAM, "undeclared");
    CHECK_FALSE(p.PassData(1.f, "undeclared", YSE::T_GUI));
  }

  TEST_CASE("param: a .s in the patch sets it in the same block, once per object (#1495)") {
    FloatLog log;
    FloatLog other;
    YSE::pHandle sink(&log);
    YSE::pHandle otherSink(&other);
    TestHelpers::RenderedPatcher p(1);
    YSE::pHandle* in = Make(p, YSE::OBJ::G_RECEIVE, "in");
    YSE::pHandle* send = Make(p, YSE::OBJ::G_SEND, "x");
    YSE::pHandle* param = Make(p, YSE::OBJ::G_PARAM, "x 0 0 10");
    YSE::pHandle* follower = Make(p, YSE::OBJ::G_PARAM, "x");
    p.Connect(in, 0, send, 0);
    p.Connect(param, 0, &sink, 0);
    p.Connect(follower, 0, &otherSink, 0);
    // Two in one block: both go out, unlike two from the host.
    CHECK(p.PassData(3.f, "in", YSE::T_GUI));
    CHECK(p.PassData(30.f, "in", YSE::T_GUI));
    Render(p);
    CHECK(log.Take() == floats{3.f, 10.f});
    CHECK(other.Take() == floats{3.f, 10.f});
    CHECK(ValueOf(p, "x") == 10.f);
    // A bang to the name, and a cord into one of the two while rendering.
    CHECK(p.PassBang("in", YSE::T_GUI));
    Render(p);
    CHECK(log.Take() == floats{10.f});
    CHECK(other.Take() == floats{10.f});
    p.Disconnect(in, 0, send, 0);
    p.Connect(in, 0, follower, 0);
    CHECK(p.PassData(7.f, "in", YSE::T_GUI));
    Render(p, 2);
    CHECK(log.Take() == floats{7.f});
    CHECK(other.Take() == floats{7.f});
    // Fed back into itself it ends, like any message loop.
    p.Connect(param, 0, send, 0);
    CHECK(p.SetParameter("x", 5.f));
    Render(p);
    CHECK_FALSE(log.Take().empty());
    CHECK(ValueOf(p, "x") == 5.f);
  }

  TEST_CASE("param: set before a queued value, it is there when the value arrives (#1495)") {
    FloatLog log;
    YSE::pHandle sink(&log);
    TestHelpers::RenderedPatcher p(1);
    YSE::pHandle* go = Make(p, YSE::OBJ::G_RECEIVE, "go");
    YSE::pHandle* param = Make(p, YSE::OBJ::G_PARAM, "factor 1 0 100");
    YSE::pHandle* times = Make(p, YSE::OBJ::G_MULTIPLY, "1");
    p.Connect(go, 0, times, 0);
    p.Connect(param, 0, times, 1);
    p.Connect(times, 0, &sink, 0);
    CHECK(p.SetParameter("factor", 10.f));
    CHECK(p.PassData(2.f, "go", YSE::T_GUI));
    Render(p);
    CHECK(log.Take() == floats{20.f});
  }

  // ─── the named bus ──────────────────────────────────────────────────────────

  TEST_CASE("param: the named bus reaches it at the patcher's name (#1495)") {
    REQUIRE(TestHelpers::engineInit());
    FloatLog log;
    YSE::pHandle sink(&log);
    patcherImplementation p(1, nullptr);
    p.SetName("n1495.bus");
    const std::string address = p.ScopedAddress("x");
    YSE::pHandle* param = Make(p, YSE::OBJ::G_PARAM, "x 0 0 10");
    YSE::pHandle* follower = Make(p, YSE::OBJ::D_PARAM, "x");
    p.Connect(param, 0, &sink, 0);
    // One place for the name, however many objects have it.
    CHECK(Bus().subscriberCount(address) == 1);
    Bus().publish(address, BusValue{4.f}, YSE::T_GUI);
    CHECK(ValueOf(p, "x") == 4.f);
    Bus().publish(address, BusValue{99}, YSE::T_GUI);
    CHECK(ValueOf(p, "x") == 10.f);
    Bus().publish(address, BusValue{std::string("2.5")}, YSE::T_GUI);
    Bus().publish(address, BusValue{std::string("a b")}, YSE::T_GUI);
    CHECK(ValueOf(p, "x") == 2.5f);
    Render(p);
    Bus().publish(address, BusValue{}, YSE::T_GUI);
    Render(p);
    CHECK(log.Take() == floats{2.5f, 2.5f});

    // From a patcher with the same name, whose own parameter is its own.
    patcherImplementation q(1, nullptr);
    q.SetName("n1495.bus");
    Make(q, YSE::OBJ::G_PARAM, "x 1 0 10");
    YSE::pHandle* send = Make(q, YSE::OBJ::G_SEND, "x");
    CHECK(q.SetParameter("x", 6.f));
    CHECK(ValueOf(p, "x") == 2.5f);
    send->SetFloatData(0, 7.f);
    CHECK(ValueOf(p, "x") == 7.f);
    CHECK(ValueOf(q, "x") == 7.f);
    Render(p);
    CHECK(log.Take() == floats{7.f});

    // A rename moves it.
    p.SetName("n1495.moved");
    CHECK(Bus().subscriberCount(address) == 1); // q's
    Bus().publish(p.ScopedAddress("x"), BusValue{1.f}, YSE::T_GUI);
    CHECK(ValueOf(p, "x") == 1.f);

    // It leaves with the last object that has the name.
    p.DeleteObject(param);
    CHECK(Bus().subscriberCount(p.ScopedAddress("x")) == 1);
    p.DeleteObject(follower);
    CHECK(Bus().subscriberCount(p.ScopedAddress("x")) == 0);
    // A new name has a new place, and the old one none.
    YSE::pHandle* renamed = Make(p, YSE::OBJ::G_PARAM, "y 0 0 1");
    p.SetObjectParams(renamed, "z 0 0 1");
    CHECK(Bus().subscriberCount(p.ScopedAddress("y")) == 0);
    CHECK(Bus().subscriberCount(p.ScopedAddress("z")) == 1);
    p.Clear();
    CHECK(Bus().subscriberCount(p.ScopedAddress("z")) == 0);
  }

  TEST_CASE("param: its own .s does not set it a second time over the bus (#1495)") {
    REQUIRE(TestHelpers::engineInit());
    FloatLog log;
    YSE::pHandle sink(&log);
    TestHelpers::RenderedPatcher p(1);
    p.SetName("n1495.echo");
    YSE::pHandle* in = Make(p, YSE::OBJ::G_RECEIVE, "in");
    YSE::pHandle* send = Make(p, YSE::OBJ::G_SEND, "x");
    YSE::pHandle* param = Make(p, YSE::OBJ::G_PARAM, "x 0 0 10");
    p.Connect(in, 0, send, 0);
    p.Connect(param, 0, &sink, 0);
    CHECK(p.PassData(3.f, "in", YSE::T_GUI));
    Render(p);
    Bus().drainPending();
    Render(p, 2);
    CHECK(log.Take() == floats{3.f});
  }

  TEST_CASE("param: a new name joins the bus after the publish, an aborted load never (#1495)") {
    REQUIRE(TestHelpers::engineInit());
    // Looks at the bus while the object is being made, which is before the
    // publish: from the log line the edit writes.
    struct Probe : YSE::logHandler {
      std::string address;
      std::size_t early = 99;
      void AddMessage(const std::string& message) override {
        if (message.find(".param created") != std::string::npos)
          early = Bus().subscriberCount(address);
      }
    } probe;
    patcherImplementation p(1, nullptr);
    p.SetName("n1495.join");
    probe.address = p.ScopedAddress("x");
    const YSE::ERROR_LEVEL level = YSE::Log().getLevel();
    YSE::Log().setLevel(YSE::EL_DEBUG);
    YSE::Log().setHandler(&probe);
    Make(p, YSE::OBJ::G_PARAM, "x 0 0 1");
    YSE::Log().setHandler(nullptr);
    YSE::Log().setLevel(level);
    CHECK(probe.early == 0);
    CHECK(Bus().subscriberCount(probe.address) == 1);
    p.Clear();

    // The second record has no parameters string, so the load throws.
    CHECK_THROWS(p.ParseJSON(R"({"object 0":{"ID":0,"type":".param","parms":"x 0 0 1"},)"
                             R"("object 1":{"ID":1,"type":".r"}})"));
    CHECK(Bus().subscriberCount(probe.address) == 0);
    CHECK(p.Parameters() == 0);
    CHECK_FALSE(p.SetParameter("x", 1.f));
  }

  // ─── loading and editing ────────────────────────────────────────────────────

  TEST_CASE("param: the value goes out once when the patch has loaded, and is not saved "
            "(#1495)") {
    std::string saved;
    {
      patcherImplementation p(1, nullptr);
      YSE::pHandle* param = Make(p, YSE::OBJ::G_PARAM, "x 5 0 10");
      YSE::pHandle* box = Make(p, YSE::OBJ::G_FLOAT, "");
      YSE::pHandle* follower = Make(p, YSE::OBJ::G_PARAM, "x");
      YSE::pHandle* otherBox = Make(p, YSE::OBJ::G_FLOAT, "");
      p.Connect(param, 0, box, 0);
      p.Connect(follower, 0, otherBox, 0);
      saved = p.DumpJSON();
      CHECK(p.SetParameter("x", 8.f));
      CHECK(p.DumpJSON() == saved);
    }
    patcherImplementation p(1, nullptr);
    CHECK(p.ParseJSON(saved) == 0);
    // Before any block, both of them, as from a .loadbang.
    CHECK(p.GetHandleFromID(1)->GetGuiValue() == p.GetHandleFromID(3)->GetGuiValue());
    CHECK(std::stof(p.GetHandleFromID(1)->GetGuiValue()) == 5.f);
    CHECK(ValueOf(p, "x") == 5.f);

    // And not again in the first block.
    p.GetHandleFromID(1)->SetFloatData(0, 1.f);
    Render(p);
    CHECK(std::stof(p.GetHandleFromID(1)->GetGuiValue()) == 1.f);

    // A fresh load starts at the default again.
    CHECK(p.SetParameter("x", 8.f));
    p.Clear();
    CHECK(p.Parameters() == 0);
    p.ParseJSON(saved);
    CHECK(ValueOf(p, "x") == 5.f);

    // One made by hand sends nothing by itself; a bang has it send.
    FloatLog log;
    YSE::pHandle sink(&log);
    patcherImplementation live(1, nullptr);
    YSE::pHandle* param = Make(live, YSE::OBJ::G_PARAM, "x 5 0 10");
    live.Connect(param, 0, &sink, 0);
    Render(live, 2);
    CHECK(log.Take().empty());
    param->SetBang(0);
    CHECK(log.Take() == floats{5.f});
  }

  TEST_CASE("param: an edit keeps the value, and one not sent yet still goes out (#1495)") {
    FloatLog log;
    YSE::pHandle sink(&log);
    patcherImplementation p(1, nullptr);
    YSE::pHandle* param = Make(p, YSE::OBJ::G_PARAM, "x 5 0 10");
    p.Connect(param, 0, &sink, 0);
    Render(p);

    // Set, and replaced before a block could send it.
    CHECK(p.SetParameter("x", 8.f));
    p.SetObjectParams(param, "x 5 0 20");
    Render(p);
    CHECK(log.Take() == floats{8.f});
    // Already sent: nothing to send again.
    p.SetObjectParams(param, "x 5 0 30");
    Render(p);
    CHECK(log.Take().empty());
    // A range the value is outside of.
    p.SetObjectParams(param, "x 5 0 6");
    CHECK(ValueOf(p, "x") == 6.f);
    Render(p);
    CHECK(log.Take() == floats{6.f});

    // While it is the default it follows the default.
    CHECK(p.SetParameter("x", 5.f));
    Render(p);
    p.SetObjectParams(param, "x 2 0 6");
    CHECK(ValueOf(p, "x") == 2.f);
    Render(p);
    CHECK(log.Take() == floats{5.f, 2.f});

    // Another name is another parameter, whose value the cords do not have.
    p.SetObjectParams(param, "y 3 0 6");
    CHECK_FALSE(p.SetParameter("x", 1.f));
    Render(p);
    CHECK(log.Take() == floats{3.f});
    // From only a name to a declaration.
    p.SetObjectParams(param, "z");
    Render(p);
    CHECK(log.Take().empty());
    p.SetObjectParams(param, "z 4 0 6");
    Render(p);
    CHECK(log.Take() == floats{4.f});

    // The one that declares goes, a follower stays and comes back to it.
    Make(p, YSE::OBJ::D_PARAM, "z");
    CHECK(p.SetParameter("z", 6.f));
    Render(p);
    p.Disconnect(param, 0, &sink, 0);
    p.DeleteObject(param);
    CHECK(p.Parameters() == 0);
    CHECK_FALSE(p.SetParameter("z", 1.f));
    Make(p, YSE::OBJ::G_PARAM, "z 4 0 10");
    CHECK(ValueOf(p, "z") == 6.f);
  }

  // ─── ~param ─────────────────────────────────────────────────────────────────

  TEST_CASE("param: ~param starts at the value and ramps to each new one (#1495)") {
    patcherImplementation p(1, nullptr);
    YSE::pHandle* param = Make(p, YSE::OBJ::D_PARAM, "x 0.5 0 1 100");
    YSE::pHandle* dac = Make(p, YSE::OBJ::D_DAC, "");
    p.Connect(param, 0, dac, 0);
    // Set before the first block: it starts there.
    CHECK(p.SetParameter("x", 1.f));
    Render(p);
    CHECK(Ends(p) == std::pair<float, float>{1.f, 1.f});

    CHECK(p.SetParameter("x", 0.f));
    const int blocks = static_cast<int>(0.1 * YSE::SAMPLERATE / STANDARD_BUFFERSIZE);
    float last = 1.f;
    float step = 0.f;
    for (int b = 0; b < blocks; ++b) {
      Render(p);
      const float* s = p.output[0].getPtr();
      for (unsigned int i = 0; i < STANDARD_BUFFERSIZE; ++i) {
        step = std::max(step, std::fabs(s[i] - last));
        last = s[i];
      }
      if (b == blocks / 2) CHECK(last == doctest::Approx(0.5f).epsilon(0.1));
    }
    // No step larger than the slope, and there in time.
    CHECK(step < 1.5f / static_cast<float>(blocks * STANDARD_BUFFERSIZE));
    CHECK(last < 0.01f);
    Render(p);
    CHECK(Ends(p) == std::pair<float, float>{0.f, 0.f});
  }

  TEST_CASE("param: a ramp of 0 steps, and a ~param with only a name takes the declared ramp "
            "(#1495)") {
    patcherImplementation p(1, nullptr);
    YSE::pHandle* param = Make(p, YSE::OBJ::D_PARAM, "x 0 0 1 dB 0");
    YSE::pHandle* follower = Make(p, YSE::OBJ::D_PARAM, "x");
    YSE::pHandle* dac = Make(p, YSE::OBJ::D_DAC, "");
    p.Connect(follower, 0, dac, 0);
    Render(p);
    CHECK(p.SetParameter("x", 1.f));
    Render(p);
    CHECK(Ends(p) == std::pair<float, float>{1.f, 1.f});
    // 20 ms when a .param declares it.
    p.DeleteObject(param);
    Make(p, YSE::OBJ::G_PARAM, "x 0 0 1");
    CHECK(p.SetParameter("x", 0.f));
    Render(p);
    CHECK(Ends(p).first == 1.f);
    CHECK(Ends(p).second > 0.5f);
    Render(p, static_cast<int>(0.02 * YSE::SAMPLERATE / STANDARD_BUFFERSIZE) + 1);
    CHECK(Ends(p) == std::pair<float, float>{0.f, 0.f});
  }

  TEST_CASE("param: ~param is constant over the bins of a ~pfft (#1495)") {
    // [~adc] -> [~pfft: the spectrum times x] -> [~dac]. A ramp of ten seconds
    // would hardly have moved after the few frames rendered here.
    patcherImplementation p(1, nullptr);
    YSE::pHandle* adc = Make(p, YSE::OBJ::D_ADC, "");
    YSE::pHandle* pfft = Make(p, YSE::OBJ::D_PFFT, "fx 256 4");
    YSE::pHandle* dac = Make(p, YSE::OBJ::D_DAC, "");
    YSE::pHandle* in = Make(p, YSE::OBJ::D_FFTIN, "0");
    YSE::pHandle* out = Make(p, YSE::OBJ::D_FFTOUT, "0");
    YSE::pHandle* param = Make(p, YSE::OBJ::D_PARAM, "x 1 0 1 10000");
    YSE::pHandle* real = Make(p, YSE::OBJ::D_MULTIPLY, "");
    YSE::pHandle* imaginary = Make(p, YSE::OBJ::D_MULTIPLY, "");
    for (YSE::pHandle* h : {in, out, param, real, imaginary})
      p.SetObjectContainer(h, pfft);
    p.Connect(adc, 0, pfft, 0);
    p.Connect(in, 0, real, 0);
    p.Connect(in, 1, imaginary, 0);
    p.Connect(param, 0, real, 1);
    p.Connect(param, 0, imaginary, 1);
    p.Connect(real, 0, out, 0);
    p.Connect(imaginary, 0, out, 1);
    p.Connect(pfft, 0, dac, 0);
    MULTICHANNELBUFFER io(1);
    io[0].resize(STANDARD_BUFFERSIZE);
    const auto block = [&] {
      io[0] = 0.5f;
      p.ProcessAsInsert(io);
      return io[0].getPtr()[STANDARD_BUFFERSIZE - 1];
    };
    float heard = 0.f;
    for (int i = 0; i < 12; ++i)
      heard = block();
    CHECK(heard == doctest::Approx(0.5f).epsilon(1e-3));
    CHECK(p.SetParameter("x", 0.f));
    for (int i = 0; i < 12; ++i)
      heard = block();
    CHECK(std::fabs(heard) < 1e-5f);
  }

  // ─── ~poly ──────────────────────────────────────────────────────────────────

  TEST_CASE("param: every voice of a ~poly gets the value, one made later too (#1495)") {
    // Two voices of [.param x] -> [~sig] -> [~out 0] and [~param x] -> [~out 0]
    // add up to four times x.
    patcherImplementation p(1, nullptr);
    YSE::pHandle* poly = Make(p, YSE::OBJ::D_POLY, "v 2");
    YSE::pHandle* dac = Make(p, YSE::OBJ::D_DAC, "");
    YSE::pHandle* number = Make(p, YSE::OBJ::G_PARAM, "x 0.25 0 1");
    YSE::pHandle* sig = Make(p, YSE::OBJ::D_SIG, "");
    YSE::pHandle* signal = Make(p, YSE::OBJ::D_PARAM, "x");
    YSE::pHandle* out = Make(p, YSE::OBJ::D_VOICE_OUT, "0");
    for (YSE::pHandle* h : {number, sig, signal, out})
      p.SetObjectContainer(h, poly);
    p.Connect(number, 0, sig, 0);
    p.Connect(sig, 0, out, 0);
    p.Connect(signal, 0, out, 0);
    REQUIRE(p.Connect(poly, 0, dac, 0) == YSE::CR_OK);
    CHECK(p.Parameters() == 1);

    // Voices an edit made have no load to wait for: the value is theirs from
    // the first block.
    Render(p);
    CHECK(Ends(p).second == doctest::Approx(1.f));
    CHECK(p.SetParameter("x", 0.5f));
    Render(p, 40);
    CHECK(Ends(p).second == doctest::Approx(2.f));
    poly->SetListData(0, "voices 4");
    p.SettleSignalBus();
    Render(p, 2);
    CHECK(Ends(p).second == doctest::Approx(4.f));

    // From a load, before any set.
    patcherImplementation q(1, nullptr);
    q.ParseJSON(p.DumpJSON());
    Render(q, 2);
    CHECK(Ends(q).second == doctest::Approx(1.f));
  }

  // ─── in a sound, in an insert, before either ────────────────────────────────

  TEST_CASE("param: works in an insert, and before there is one (#1495)") {
    YSE::patcher patch;
    float value = 0.f;
    patcherParameter info;
    CHECK(patch.Parameters() == 0); // before create()
    CHECK_FALSE(patch.SetParameter("gain", 1.f));
    CHECK_FALSE(patch.GetParameter("gain", value));
    CHECK_FALSE(patch.GetParameterInfo(0, info));
    patch.create(1);
    YSE::pHandle* adc = patch.CreateObject(YSE::OBJ::D_ADC);
    YSE::pHandle* gain = patch.CreateObject(YSE::OBJ::D_PARAM, "gain 1 0 1 0");
    YSE::pHandle* times = patch.CreateObject(YSE::OBJ::D_MULTIPLY);
    YSE::pHandle* dac = patch.CreateObject(YSE::OBJ::D_DAC);
    patch.Connect(adc, 0, times, 0);
    patch.Connect(gain, 0, times, 1);
    patch.Connect(times, 0, dac, 0);
    REQUIRE(patch.Parameters() == 1);
    REQUIRE(patch.GetParameterInfo(0, info));
    CHECK(info.name == "gain");
    CHECK(patch.SetParameter("gain", 0.25f));

    YSE::DSP::patcherInsert insert(patch);
    MULTICHANNELBUFFER io(1);
    io[0].resize(STANDARD_BUFFERSIZE);
    io[0] = 1.f;
    insert.process(io);
    CHECK(io[0].getPtr()[0] == 0.25f);
    CHECK(patch.SetParameter("gain", 0.75f));
    REQUIRE(patch.GetParameter("gain", value));
    CHECK(value == 0.75f);
    io[0] = 1.f;
    insert.process(io);
    CHECK(io[0].getPtr()[0] == 0.75f);
  }

  // ─── the audio thread ───────────────────────────────────────────────────────

  TEST_CASE("param: nothing on the audio thread allocates (#1495)") {
    FloatLog log;
    YSE::pHandle sink(&log);
    TestHelpers::RenderedPatcher p(1);
    YSE::pHandle* in = Make(p, YSE::OBJ::G_RECEIVE, "in");
    YSE::pHandle* send = Make(p, YSE::OBJ::G_SEND, "a_name_too_long_for_the_small_string");
    YSE::pHandle* param = Make(p, YSE::OBJ::G_PARAM, "a_name_too_long_for_the_small_string 0 0 10");
    YSE::pHandle* signal = Make(p, YSE::OBJ::D_PARAM, "a_name_too_long_for_the_small_string");
    YSE::pHandle* dac = Make(p, YSE::OBJ::D_DAC, "");
    p.Connect(in, 0, send, 0);
    p.Connect(param, 0, &sink, 0);
    p.Connect(signal, 0, dac, 0);
    Render(p, 2);
    int allocations = 0;
    for (int i = 0; i < 50; ++i) {
      CHECK(p.SetParameter("a_name_too_long_for_the_small_string", static_cast<float>(i % 7)));
      CHECK(p.PassData(static_cast<float>(i % 5), "in", YSE::T_GUI));
      CHECK(p.PassData(std::string("3.5"), "in", YSE::T_GUI));
      CHECK(p.PassBang("in", YSE::T_GUI));
      const TestHelpers::ProbeScope probe;
      Render(p);
      allocations += TestHelpers::detail::probeCount();
    }
    CHECK(allocations == 0);
    CHECK(log.got.size() == 200);
  }

  // The host turns a knob while the patch renders, another thread edits the
  // patch around it and a .s in the patch writes the same parameter. Once
  // everything has settled, what the cords have is what the host reads.
  TEST_CASE("concurrency: a parameter set while the patch renders and is edited (#1495)") {
    REQUIRE(TestHelpers::engineInit());
    const YSE::ERROR_LEVEL level = YSE::Log().getLevel();
    YSE::Log().setLevel(YSE::EL_NONE);
    patcherImplementation p(1, nullptr);
    p.SetName("t1495");
    YSE::pHandle* param = Make(p, YSE::OBJ::G_PARAM, "x 0 0 1000");
    YSE::pHandle* box = Make(p, YSE::OBJ::G_FLOAT, "");
    YSE::pHandle* signal = Make(p, YSE::OBJ::D_PARAM, "x");
    YSE::pHandle* dac = Make(p, YSE::OBJ::D_DAC, "");
    YSE::pHandle* in = Make(p, YSE::OBJ::G_RECEIVE, "in");
    YSE::pHandle* send = Make(p, YSE::OBJ::G_SEND, "x");
    YSE::pHandle* poly = Make(p, YSE::OBJ::D_POLY, "v 2");
    YSE::pHandle* inner = Make(p, YSE::OBJ::G_PARAM, "x");
    p.SetObjectContainer(inner, poly);
    p.Connect(param, 0, box, 0);
    p.Connect(signal, 0, dac, 0);
    p.Connect(in, 0, send, 0);

    REQUIRE(p.Mount());
    std::atomic<bool> stop{false};
    std::atomic<int> blocks{0};
    std::atomic<bool> outside{false};
    std::thread render([&] {
      while (!stop.load(std::memory_order_acquire)) {
        p.Calculate(YSE::T_DSP);
        blocks.fetch_add(1, std::memory_order_relaxed);
      }
    });
    std::thread host([&] {
      float value = 0.f;
      patcherParameter info;
      for (int i = 0; !stop.load(std::memory_order_acquire); ++i) {
        p.SetParameter("x", static_cast<float>(i % 3000));
        p.PassData(static_cast<float>(i % 700), i % 2 == 0 ? "x" : "in", YSE::T_GUI);
        if (p.GetParameter("x", value) && (value < 0.f || value > 1000.f)) outside = true;
        for (unsigned int n = 0; n < p.Parameters(); ++n)
          p.GetParameterInfo(n, info);
      }
    });
    while (blocks.load(std::memory_order_relaxed) == 0)
      std::this_thread::yield();
    // This thread is the bus's too.
    for (int i = 0; i < 300; ++i) {
      p.SetObjectParams(param, i % 2 == 0 ? "x 1 0 500" : "x 0 0 1000");
      YSE::pHandle* extra = p.CreateObject(YSE::OBJ::D_PARAM, "x");
      YSE::pHandle* other = p.CreateObject(YSE::OBJ::G_PARAM, i % 2 == 0 ? "y 0 0 1" : "z 0 0 1");
      Bus().publish(p.ScopedAddress("x"), BusValue{static_cast<float>(i)}, YSE::T_GUI);
      Bus().publish(p.ScopedAddress("y"), BusValue{1.f}, YSE::T_GUI);
      Bus().drainPending();
      poly->SetListData(0, i % 2 == 0 ? "voices 3" : "voices 2");
      if (i % 50 == 0) p.SetName(i % 100 == 0 ? "t1495.b" : "t1495");
      p.DeleteObject(extra);
      p.DeleteObject(other);
    }
    stop.store(true, std::memory_order_release);
    host.join();
    render.join();
    YSE::Log().setLevel(level);

    CHECK_FALSE(outside.load());
    Render(p, 3);
    CHECK(std::stof(box->GetGuiValue()) == ValueOf(p, "x"));
    CHECK(p.SetParameter("x", 123.f));
    Render(p, 40);
    CHECK(std::stof(box->GetGuiValue()) == 123.f);
    CHECK(Ends(p).second == 123.f);
    p.Clear();
    CHECK(Bus().subscriberCount(p.ScopedAddress("x")) == 0);
    CHECK(Bus().subscriberCount(p.ScopedAddress("y")) == 0);
  }

  // A delivery from the bus while another thread edits the name away and frees
  // the patcher: it writes the cell, which the subscription keeps.
  TEST_CASE("concurrency: a parameter set over the bus while its patcher goes away (#1495)") {
    REQUIRE(TestHelpers::engineInit());
    const YSE::ERROR_LEVEL level = YSE::Log().getLevel();
    YSE::Log().setLevel(YSE::EL_NONE);
    std::atomic<bool> done{false};
    std::thread owner([&] {
      for (int i = 0; i < 300; ++i) {
        patcherImplementation p(1, nullptr);
        p.SetName("t1495.gone");
        YSE::pHandle* param = p.CreateObject(YSE::OBJ::G_PARAM, "x 0 0 1");
        p.CreateObject(YSE::OBJ::D_PARAM, "x");
        if (i % 2 == 0) p.DeleteObject(param);
      }
      done.store(true, std::memory_order_release);
    });
    while (!done.load(std::memory_order_acquire)) {
      Bus().publish("patcher.t1495.gone.x", BusValue{0.5f}, YSE::T_GUI);
      Bus().publish("patcher.t1495.gone.x", BusValue{}, YSE::T_GUI);
    }
    owner.join();
    YSE::Log().setLevel(level);
    CHECK(Bus().subscriberCount("patcher.t1495.gone.x") == 0);
  }

  // A patch loaded while it renders: the value of the load and a set by
  // another thread cannot leave the cords with the older one.
  TEST_CASE("concurrency: a parameter set while the patch loads (#1495)") {
    std::string saved;
    {
      patcherImplementation p(1, nullptr);
      YSE::pHandle* param = Make(p, YSE::OBJ::G_PARAM, "x 5 0 10");
      YSE::pHandle* box = Make(p, YSE::OBJ::G_FLOAT, "");
      p.Connect(param, 0, box, 0);
      saved = p.DumpJSON();
    }
    const YSE::ERROR_LEVEL level = YSE::Log().getLevel();
    YSE::Log().setLevel(YSE::EL_NONE);
    int stale = 0;
    {
      patcherImplementation p(1, nullptr);
      REQUIRE(p.Mount());
      std::atomic<bool> stop{false};
      std::atomic<std::uint64_t> blocks{0};
      std::thread render([&] {
        while (!stop.load(std::memory_order_acquire)) {
          p.Calculate(YSE::T_DSP);
          blocks.fetch_add(1, std::memory_order_release);
        }
      });
      for (int i = 0; i < 200; ++i) {
        std::atomic<bool> set{false};
        std::thread host([&] {
          while (!p.SetParameter("x", 8.f))
            std::this_thread::yield();
          set.store(true, std::memory_order_release);
        });
        p.ParseJSON(saved);
        host.join();
        const std::uint64_t from = blocks.load(std::memory_order_acquire);
        while (blocks.load(std::memory_order_acquire) < from + 3)
          std::this_thread::yield();
        if (std::stof(p.GetHandleFromID(1)->GetGuiValue()) != 8.f) ++stale;
        p.Clear();
      }
      stop.store(true, std::memory_order_release);
      render.join();
    }
    YSE::Log().setLevel(level);
    CHECK(stale == 0);
  }

} // TEST_SUITE("patcher")

// The engine's own render: in the rendergolden process, whose test thread is
// the only one that drives the mix (see test_render_golden.cpp).
TEST_SUITE("rendergolden") {

  TEST_CASE("rendergolden: a host sets a parameter of a patch a sound plays (#1495)") {
    if (!TestHelpers::engineInit()) return;
    if (YSE::System().getActiveSampleRate() != 0.0) {
      MESSAGE("skipped: an audio stream is live in this process, so the test thread is not the "
              "only renderer.");
      return;
    }
    // [~param x] -> [~number]: what the patch itself hears, read by the host.
    YSE::patcher patch;
    patch.create(1);
    YSE::pHandle* param = patch.CreateObject(YSE::OBJ::D_PARAM, "x 1 0 10 0");
    YSE::pHandle* number = patch.CreateObject(YSE::OBJ::D_NUMBER);
    REQUIRE(patch.Connect(param, 0, number, 0) == YSE::CR_OK);
    // Before the sound, before it plays, while it plays and after a stop.
    CHECK(patch.SetParameter("x", 2.f));
    YSE::sound s;
    s.create(patch, nullptr, 0.f);
    float value = 0.f;
    REQUIRE(patch.GetParameter("x", value));
    CHECK(value == 2.f);
    CHECK(patch.SetParameter("x", 3.f));
    s.play();
    const auto heard = [&](float wanted) {
      return TestHelpers::pacedPump(
          3000,
          [&] {
            return number->GetGuiValue() == std::to_string(wanted) ||
                   std::strtof(number->GetGuiValue().c_str(), nullptr) == wanted;
          },
          [] {
            YSE::System().update();
            YSE::System().renderOffline(20);
          },
          2);
    };
    CHECK(heard(3.f));
    CHECK(patch.SetParameter("x", 4.f));
    CHECK(heard(4.f));
    s.stop();
    TestHelpers::pacedPump(
        3000, [&] { return s.isStopped(); },
        [] {
          YSE::System().update();
          YSE::System().renderOffline(1);
        },
        2);
    for (int i = 0; i < 1000; ++i)
      CHECK(patch.SetParameter("x", static_cast<float>(i % 10)));
    CHECK(patch.SetParameter("x", 6.f));
    s.play();
    CHECK(heard(6.f));
    s.stop();
    YSE::System().update();
    YSE::System().renderOffline(1);
  }

} // TEST_SUITE("rendergolden")
