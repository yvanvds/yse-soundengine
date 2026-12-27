// Tests for the patcher ↔ global-bus integration (issue #122).
//
// All tests in this TU need a live engine because the bus is owned by
// `INTERNAL::Global()` between `System::init()` and `System::close()` —
// `gReceive::subscribeFromParent()` and `gSend`'s publish paths short-circuit
// when the global is not active, so the no-engine patcher tests in
// test_generic_objects.cpp keep the legacy in-patcher PassData behaviour.
// To exercise the cross-patcher routing we must initialise the engine first.

#include <doctest/doctest.h>
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <variant>

#include "yse.hpp"
#include "internal/global.h"
#include "internal/namedBus.h"
#include "internal/threadPool.h"
#include "patcher/genericObjects/gColl.h"
#include "patcher/genericObjects/gForward.h"
#include "patcher/namedStore.h"
#include "patcher/patcher.hpp"
#include "patcher/patcherImplementation.h"
#include "patcher/pHandle.hpp"
#include "patcher/pObjectList.hpp"
#include "patcher/sinks.hpp"
#include "support/alloc_probe.hpp"
#include "support/null_device.hpp"
#include "support/timer_pacing.hpp"
#include "utils/json.hpp"

using TestHelpers::MultiSink;

namespace {

  // A dataName .r refuses, and logs, each time one is made with it: also for
  // every copy a ~poly voice gets.
  const std::string kRefusedName(YSE::PATCHER::patcherImplementation::MAX_SLOT_NAME_LENGTH + 1,
                                 'n');
  constexpr const char* kRefusedLine = "characters; ignored";
  constexpr const char* kCreatedLine = "Patcher: .r created";

  // Runs `look` inside a structural edit (issue #1512): at each log line with
  // `marker` in it, on the thread that makes the edit and before the edit has
  // published anything. `look` must not log or call the patcher: the engine
  // holds its log lock, and the edit the patcher's.
  class EditProbe : public YSE::logHandler {
  public:
    EditProbe(std::string marker, std::function<void()> look)
      : marker_(std::move(marker)), look_(std::move(look)), previous_(YSE::Log().getLevel()) {
      YSE::Log().setLevel(YSE::EL_DEBUG);
      YSE::Log().setHandler(this);
    }
    ~EditProbe() override {
      YSE::Log().setHandler(nullptr);
      YSE::Log().setLevel(previous_);
    }
    EditProbe(const EditProbe&) = delete;
    EditProbe& operator=(const EditProbe&) = delete;
    EditProbe(EditProbe&&) = delete;
    EditProbe& operator=(EditProbe&&) = delete;

    void AddMessage(const std::string& message) override {
      if (message.find(marker_) == std::string::npos) return;
      ++looks;
      look_();
    }

    int looks = 0;

  private:
    std::string marker_;
    std::function<void()> look_;
    YSE::ERROR_LEVEL previous_;
  };

} // namespace

TEST_SUITE("patcher") {

  TEST_CASE("patcher: auto-generated name follows the patcher_<N> default") {
    REQUIRE(TestHelpers::engineInit());

    YSE::patcher a;
    YSE::patcher b;
    a.create(2);
    b.create(2);

    // The counter is process-wide and other tests may have created patchers
    // already, so we only assert the shape of the name, not the index.
    CHECK(a.name().rfind("patcher_", 0) == 0);
    CHECK(b.name().rfind("patcher_", 0) == 0);
    CHECK(a.name() != b.name());
  }

  TEST_CASE("patcher: name() setter is chainable, persists, and is reflected before create()") {
    REQUIRE(TestHelpers::engineInit());

    YSE::patcher p;
    auto& ref = p.name("voice.lead");
    CHECK(&ref == &p);
    CHECK(p.name() == "voice.lead");

    // Calling create() should preserve the user-provided name rather than
    // overwrite it with the default.
    p.create(2);
    CHECK(p.name() == "voice.lead");
  }

  TEST_CASE("bus routing: gSend in A reaches gReceive in B when patchers share a name") {
    REQUIRE(TestHelpers::engineInit());

    MultiSink sink;
    YSE::patcher a;
    a.name("synth").create(2);
    YSE::patcher b;
    b.name("synth").create(2);

    YSE::pHandle* send = a.CreateObject(YSE::OBJ::G_SEND, "cutoff");
    YSE::pHandle* recv = b.CreateObject(YSE::OBJ::G_RECEIVE, "cutoff");
    REQUIRE(send != nullptr);
    REQUIRE(recv != nullptr);

    YSE::pHandle sinkHandle(&sink);
    b.Connect(recv, 0, &sinkHandle, 0);

    send->SetIntData(0, 42);
    CHECK(sink.gotInt);
    CHECK(sink.intValue == 42);

    sink.reset();
    send->SetFloatData(0, 0.125f);
    CHECK(sink.gotFloat);
    CHECK(sink.floatValue == doctest::Approx(0.125f));

    sink.reset();
    send->SetListData(0, "open sesame");
    CHECK(sink.gotList);
    CHECK(sink.listValue == "open sesame");
  }

  TEST_CASE("bus routing: patchers with distinct names do not cross-talk on the same dataName") {
    REQUIRE(TestHelpers::engineInit());

    MultiSink sink;
    YSE::patcher a;
    a.name("kick").create(2);
    YSE::patcher b;
    b.name("snare").create(2);

    YSE::pHandle* send = a.CreateObject(YSE::OBJ::G_SEND, "trig");
    YSE::pHandle* recv = b.CreateObject(YSE::OBJ::G_RECEIVE, "trig");
    REQUIRE(send != nullptr);
    REQUIRE(recv != nullptr);

    YSE::pHandle sinkHandle(&sink);
    b.Connect(recv, 0, &sinkHandle, 0);

    send->SetIntData(0, 1);
    CHECK_FALSE(sink.gotInt);
  }

  TEST_CASE("bus routing: destroying a patcher unsubscribes its gReceive nodes") {
    REQUIRE(TestHelpers::engineInit());

    YSE::patcher a;
    a.name("dangle.test").create(2);

    MultiSink sink;
    {
      YSE::patcher b;
      b.name("dangle.test").create(2);
      YSE::pHandle* recv = b.CreateObject(YSE::OBJ::G_RECEIVE, "x");
      REQUIRE(recv != nullptr);

      YSE::pHandle sinkHandle(&sink);
      b.Connect(recv, 0, &sinkHandle, 0);

      // Sanity: while b is alive, sends from a still cross.
      YSE::pHandle* probe = a.CreateObject(YSE::OBJ::G_SEND, "x");
      REQUIRE(probe != nullptr);
      probe->SetIntData(0, 1);
      REQUIRE(sink.gotInt);
      a.DeleteObject(probe);
      sink.reset();
    }
    // b has been destroyed; send another value on a. If b's gReceive were
    // still subscribed the bus would dispatch into the freed outlet's memory.
    YSE::pHandle* send = a.CreateObject(YSE::OBJ::G_SEND, "x");
    REQUIRE(send != nullptr);
    send->SetIntData(0, 99);

    // Sink owned by us (still alive) — no callback should have fired into it.
    CHECK_FALSE(sink.gotInt);
  }

  TEST_CASE("bus routing: renaming the parent patcher re-subscribes existing gReceives") {
    REQUIRE(TestHelpers::engineInit());

    MultiSink sink;
    YSE::patcher a;
    a.name("rename.src").create(2);
    YSE::patcher b;
    b.name("rename.dst.old").create(2);

    YSE::pHandle* send = a.CreateObject(YSE::OBJ::G_SEND, "v");
    YSE::pHandle* recv = b.CreateObject(YSE::OBJ::G_RECEIVE, "v");
    REQUIRE(send != nullptr);
    REQUIRE(recv != nullptr);

    YSE::pHandle sinkHandle(&sink);
    b.Connect(recv, 0, &sinkHandle, 0);

    // Pre-rename: names differ ⇒ no delivery.
    send->SetIntData(0, 1);
    CHECK_FALSE(sink.gotInt);

    // After aligning names, the receiver in b must pick up the next send.
    a.name("rename.shared");
    b.name("rename.shared");
    sink.reset();
    send->SetIntData(0, 7);
    CHECK(sink.gotInt);
    CHECK(sink.intValue == 7);
  }

  TEST_CASE("patcher: ScopedAddress spells patcher.<patcherName>.<name> and follows a rename "
            "(#893, #894)") {
    // The one helper every name-scoped object builds its address with. The
    // prefix is exposed on its own for the objects that append a runtime name
    // on the audio thread, so the two must agree.
    YSE::PATCHER::patcherImplementation p(1, nullptr);
    p.SetName("scoped.before");
    CHECK(p.ScopedAddressPrefix() == "patcher.scoped.before.");
    CHECK(p.ScopedAddress("slot") == "patcher.scoped.before.slot");
    CHECK(p.ScopedAddress("slot") == p.ScopedAddressPrefix() + "slot");

    p.SetName("scoped.after");
    CHECK(p.ScopedAddressPrefix() == "patcher.scoped.after.");
    CHECK(p.ScopedAddress("slot") == "patcher.scoped.after.slot");

    // The anonymous default keeps its own scope under the reserved prefix.
    YSE::PATCHER::patcherImplementation anon(1, nullptr);
    CHECK(anon.ScopedAddressPrefix() == "patcher." + anon.Name() + ".");
    CHECK(anon.Name().rfind("patcher_", 0) == 0);
  }

  // ─── The reserved "patcher." prefix (issue #894) ────────────────────────────
  //
  // These run through the real bus from outside the patcher — a host
  // subscriber / publisher, the way Python and FFI wrappers address it — so
  // they pin the spelled address, not just the in-process agreement between
  // two patchers (which holds for any prefix).

  TEST_CASE("bus routing: .s publishes on patcher.<name>.<slot>, not the freeform <name>.<slot> "
            "(#894)") {
    REQUIRE(TestHelpers::engineInit());

    YSE::patcher a;
    a.name("synth1").create(2);
    YSE::pHandle* send = a.CreateObject(YSE::OBJ::G_SEND, "cutoff");
    REQUIRE(send != nullptr);

    int scoped = 0;
    int scopedValue = -1;
    int freeform = 0;
    const YSE::INTERNAL::SubHandle scopedSub = YSE::INTERNAL::Bus().subscribe(
        "patcher.synth1.cutoff", [&scoped, &scopedValue](const YSE::INTERNAL::BusValue& value) {
          scoped++;
          if (const int* i = std::get_if<int>(&value)) scopedValue = *i;
        });
    const YSE::INTERNAL::SubHandle freeformSub = YSE::INTERNAL::Bus().subscribe(
        "synth1.cutoff", [&freeform](const YSE::INTERNAL::BusValue&) { freeform++; });

    send->SetIntData(0, 42);
    YSE::System().update();

    CHECK(scoped == 1);
    CHECK(scopedValue == 42);
    // The collision #894 removes: a script name "synth1" no longer sees it.
    CHECK(freeform == 0);

    YSE::INTERNAL::Bus().unsubscribe(scopedSub);
    YSE::INTERNAL::Bus().unsubscribe(freeformSub);
  }

  TEST_CASE("bus routing: .r listens on patcher.<name>.<slot>, not the freeform <name>.<slot> "
            "(#894)") {
    REQUIRE(TestHelpers::engineInit());

    MultiSink sink;
    YSE::patcher b;
    b.name("synth2").create(2);
    YSE::pHandle* recv = b.CreateObject(YSE::OBJ::G_RECEIVE, "cutoff");
    REQUIRE(recv != nullptr);

    YSE::pHandle sinkHandle(&sink);
    b.Connect(recv, 0, &sinkHandle, 0);

    // A freeform script publish on the old address no longer reaches it...
    YSE::INTERNAL::Bus().publish("synth2.cutoff", YSE::INTERNAL::BusValue{3}, YSE::T_GUI);
    YSE::System().update();
    CHECK_FALSE(sink.gotInt);

    // ...the reserved one does.
    YSE::INTERNAL::Bus().publish("patcher.synth2.cutoff", YSE::INTERNAL::BusValue{9}, YSE::T_GUI);
    YSE::System().update();
    CHECK(sink.gotInt);
    CHECK(sink.intValue == 9);
  }

  TEST_CASE("shared stores are keyed on patcher.<name>.<slot>, the bus address form (#894)") {
    // namedStore.h: a shared store, a .s and a .r in one patcher speak about
    // one word — so the store key carries the same reserved prefix.
    YSE::patcher p;
    p.name("store894").create(2);
    YSE::pHandle* coll = p.CreateObject(YSE::OBJ::G_COLL, "notes894");
    REQUIRE(coll != nullptr);

    bool created = true;
    auto scoped = YSE::PATCHER::AcquireNamedStore<YSE::PATCHER::collStore>(
        "patcher.store894.notes894", created);
    CHECK_FALSE(created); // the .coll already holds it under the reserved key

    auto freeform =
        YSE::PATCHER::AcquireNamedStore<YSE::PATCHER::collStore>("store894.notes894", created);
    CHECK(created); // nothing lives on the freeform key
    CHECK(freeform != scoped);
  }

  TEST_CASE("bus routing: a rename moves the reserved address along with it (#894)") {
    REQUIRE(TestHelpers::engineInit());

    YSE::patcher a;
    a.name("rn.before").create(2);
    YSE::pHandle* send = a.CreateObject(YSE::OBJ::G_SEND, "v");
    REQUIRE(send != nullptr);

    int before = 0;
    int after = 0;
    const YSE::INTERNAL::SubHandle beforeSub = YSE::INTERNAL::Bus().subscribe(
        "patcher.rn.before.v", [&before](const YSE::INTERNAL::BusValue&) { before++; });
    const YSE::INTERNAL::SubHandle afterSub = YSE::INTERNAL::Bus().subscribe(
        "patcher.rn.after.v", [&after](const YSE::INTERNAL::BusValue&) { after++; });

    a.name("rn.after");
    send->SetIntData(0, 1);
    YSE::System().update();
    CHECK(before == 0);
    CHECK(after == 1);

    YSE::INTERNAL::Bus().unsubscribe(beforeSub);
    YSE::INTERNAL::Bus().unsubscribe(afterSub);
  }

  TEST_CASE("bus routing: gSend globalOnly=1 skips in-patcher PassData") {
    REQUIRE(TestHelpers::engineInit());

    MultiSink localSink;
    MultiSink peerSink;
    YSE::patcher local;
    local.name("globalOnly.local").create(2);
    // gSend with globalOnly=1; the second arg in the params string is the
    // ADD_PARAM(globalOnly) slot.
    YSE::pHandle* send = local.CreateObject(YSE::OBJ::G_SEND, "ping 1");
    YSE::pHandle* recv = local.CreateObject(YSE::OBJ::G_RECEIVE, "ping");
    REQUIRE(send != nullptr);
    REQUIRE(recv != nullptr);

    YSE::pHandle localSinkHandle(&localSink);
    local.Connect(recv, 0, &localSinkHandle, 0);

    // A second patcher with the same name confirms the bus path is still
    // active — globalOnly only suppresses the *in-patcher* PassData path.
    YSE::patcher peer;
    peer.name("globalOnly.local").create(2);
    YSE::pHandle* peerRecv = peer.CreateObject(YSE::OBJ::G_RECEIVE, "ping");
    REQUIRE(peerRecv != nullptr);
    YSE::pHandle peerSinkHandle(&peerSink);
    peer.Connect(peerRecv, 0, &peerSinkHandle, 0);

    send->SetIntData(0, 5);

    // Local delivery comes only via the bus subscription (PassData skipped),
    // so we still see exactly one int on each side and no duplicate fire.
    CHECK(localSink.gotInt);
    CHECK(localSink.intValue == 5);
    CHECK(peerSink.gotInt);
    CHECK(peerSink.intValue == 5);
  }

  // ─── One value in, one message out (issue #943) ─────────────────────────────
  //
  // A default `.s` delivers to its own patcher's `.r` through PassData *and*
  // publishes on the address that same `.r` subscribes to. Before #943 nothing
  // told the two apart, so a same-patcher `.r` fired twice per value once the
  // engine was running. These count deliveries across a whole cycle — block,
  // update, block — so a late second copy on either path is caught.
  //
  // patcherImplementation directly, as for the deferred cases below: the
  // render-thread half needs `Calculate`.

  namespace {
    // Block, bus drain, block: long enough for both paths to have landed.
    void RunCycle(YSE::PATCHER::patcherImplementation& p) {
      p.Calculate(YSE::T_DSP);
      YSE::System().update();
      p.Calculate(YSE::T_DSP);
      YSE::System().update();
    }
  } // namespace

  TEST_CASE("bus routing: a .r in the same patcher as its .s gets each control-thread value "
            "once (#943)") {
    REQUIRE(TestHelpers::engineInit());

    TestHelpers::OrderSink sink;
    YSE::PATCHER::patcherImplementation p(1, nullptr);
    p.SetName("dup943.gui");
    YSE::pHandle* send = p.CreateObject(YSE::OBJ::G_SEND, "x");
    YSE::pHandle* recv = p.CreateObject(YSE::OBJ::G_RECEIVE, "x");
    REQUIRE(send != nullptr);
    REQUIRE(recv != nullptr);
    YSE::pHandle sinkHandle(&sink);
    p.Connect(recv, 0, &sinkHandle, 0);
    p.Calculate(YSE::T_DSP);

    send->SetIntData(0, 5);
    RunCycle(p);
    CHECK(sink.count == 1);
    CHECK(sink.lastKind == TestHelpers::OrderSink::INT);
    CHECK(sink.lastInt == 5);

    send->SetFloatData(0, 0.25f);
    RunCycle(p);
    CHECK(sink.count == 2);
    CHECK(sink.lastFloat == doctest::Approx(0.25f));

    send->SetBang(0);
    RunCycle(p);
    CHECK(sink.count == 3);
    CHECK(sink.lastKind == TestHelpers::OrderSink::BANG);

    send->SetListData(0, "a b");
    RunCycle(p);
    CHECK(sink.count == 4);
    CHECK(sink.lastList == "a b");
  }

  TEST_CASE("bus routing: a .r in the same patcher as its .s gets each render-thread value once "
            "(#943)") {
    REQUIRE(TestHelpers::engineInit());

    TestHelpers::OrderSink sink;
    YSE::PATCHER::patcherImplementation p(1, nullptr);
    p.SetName("dup943.dsp");
    // `.r trig` → `.s x`: the host value is drained at the top of the block, so
    // the `.s` fires on the audio thread.
    YSE::pHandle* trig = p.CreateObject(YSE::OBJ::G_RECEIVE, "trig");
    YSE::pHandle* send = p.CreateObject(YSE::OBJ::G_SEND, "x");
    YSE::pHandle* recv = p.CreateObject(YSE::OBJ::G_RECEIVE, "x");
    REQUIRE(trig != nullptr);
    REQUIRE(send != nullptr);
    REQUIRE(recv != nullptr);
    p.Connect(trig, 0, send, 0);
    YSE::pHandle sinkHandle(&sink);
    p.Connect(recv, 0, &sinkHandle, 0);

    CHECK(p.PassData(7, "trig", YSE::T_GUI));
    p.Calculate(YSE::T_DSP);
    CHECK(sink.count == 1); // same block, through PassData
    YSE::System().update();
    p.Calculate(YSE::T_DSP);
    YSE::System().update();
    CHECK(sink.count == 1); // and the bus copy is not delivered on the drain
    CHECK(sink.lastInt == 7);
  }

  TEST_CASE("bus routing: with a local .r, a same-named patcher's .r still gets each value once "
            "(#943)") {
    REQUIRE(TestHelpers::engineInit());

    TestHelpers::OrderSink local;
    TestHelpers::OrderSink peer;
    YSE::PATCHER::patcherImplementation a(1, nullptr);
    a.SetName("dup943.shared");
    YSE::PATCHER::patcherImplementation b(1, nullptr);
    b.SetName("dup943.shared");

    YSE::pHandle* trig = a.CreateObject(YSE::OBJ::G_RECEIVE, "trig");
    YSE::pHandle* send = a.CreateObject(YSE::OBJ::G_SEND, "x");
    YSE::pHandle* localRecv = a.CreateObject(YSE::OBJ::G_RECEIVE, "x");
    YSE::pHandle* peerRecv = b.CreateObject(YSE::OBJ::G_RECEIVE, "x");
    REQUIRE(trig != nullptr);
    REQUIRE(send != nullptr);
    REQUIRE(localRecv != nullptr);
    REQUIRE(peerRecv != nullptr);
    a.Connect(trig, 0, send, 0);
    YSE::pHandle localHandle(&local);
    a.Connect(localRecv, 0, &localHandle, 0);
    YSE::pHandle peerHandle(&peer);
    b.Connect(peerRecv, 0, &peerHandle, 0);
    a.Calculate(YSE::T_DSP);
    b.Calculate(YSE::T_DSP);

    // From the control thread: the peer takes the bus copy right away.
    send->SetIntData(0, 3);
    RunCycle(a);
    CHECK(local.count == 1);
    CHECK(peer.count == 1);
    CHECK(peer.lastInt == 3);

    // From the render thread: the peer takes it on the drain.
    CHECK(a.PassData(4, "trig", YSE::T_GUI));
    RunCycle(a);
    CHECK(local.count == 2);
    CHECK(local.lastInt == 4);
    CHECK(peer.count == 2);
    CHECK(peer.lastInt == 4);
  }

  TEST_CASE("bus routing: a host bus publish reaches a .r that sits beside a .s once (#943)") {
    REQUIRE(TestHelpers::engineInit());

    TestHelpers::OrderSink sink;
    YSE::PATCHER::patcherImplementation p(1, nullptr);
    p.SetName("dup943.host");
    REQUIRE(p.CreateObject(YSE::OBJ::G_SEND, "x") != nullptr);
    YSE::pHandle* recv = p.CreateObject(YSE::OBJ::G_RECEIVE, "x");
    REQUIRE(recv != nullptr);
    YSE::pHandle sinkHandle(&sink);
    p.Connect(recv, 0, &sinkHandle, 0);

    // Untagged — the host is not the patcher, so the .r must not skip it.
    YSE::INTERNAL::Bus().publish("patcher.dup943.host.x", YSE::INTERNAL::BusValue{9}, YSE::T_GUI);
    RunCycle(p);
    CHECK(sink.count == 1);
    CHECK(sink.lastInt == 9);
  }

  TEST_CASE("bus routing: a .r in the same patcher as its .forward gets each value once (#943)") {
    REQUIRE(TestHelpers::engineInit());

    TestHelpers::OrderSink sink;
    YSE::PATCHER::patcherImplementation p(1, nullptr);
    p.SetName("dup943.fwd");
    YSE::pHandle* fwd = p.CreateObject(YSE::OBJ::G_FORWARD, "x");
    YSE::pHandle* recv = p.CreateObject(YSE::OBJ::G_RECEIVE, "x");
    REQUIRE(fwd != nullptr);
    REQUIRE(recv != nullptr);
    YSE::pHandle sinkHandle(&sink);
    p.Connect(recv, 0, &sinkHandle, 0);
    p.Calculate(YSE::T_DSP);

    fwd->SetIntData(0, 6);
    RunCycle(p);
    CHECK(sink.count == 1);
    CHECK(sink.lastInt == 6);
  }

  // `.bag` and `.table` publish what their `send` hands over in the patcher too,
  // from both threads. `peer` is a .r in a second patcher of the same name: the
  // bus is its only path, so it must keep hearing each value.
  TEST_CASE("bus routing: a .r in the same patcher as a .bag or .table gets each sent value once "
            "(#1571)") {
    REQUIRE(TestHelpers::engineInit());

    const char* type = nullptr;
    const char* store = nullptr;
    std::string message;
    SUBCASE(".bag") {
      type = YSE::OBJ::G_BAG;
      store = "60 1";
      message = "send x";
    }
    SUBCASE(".table") {
      type = YSE::OBJ::G_TABLE;
      store = "0 60";
      message = "send x 0";
    }

    TestHelpers::OrderSink local;
    TestHelpers::OrderSink peer;
    YSE::PATCHER::patcherImplementation a(1, nullptr);
    a.SetName("dup1571");
    YSE::PATCHER::patcherImplementation b(1, nullptr);
    b.SetName("dup1571");

    YSE::pHandle* trig = a.CreateObject(YSE::OBJ::G_RECEIVE, "trig");
    YSE::pHandle* sender = a.CreateObject(type, "");
    YSE::pHandle* localRecv = a.CreateObject(YSE::OBJ::G_RECEIVE, "x");
    YSE::pHandle* peerRecv = b.CreateObject(YSE::OBJ::G_RECEIVE, "x");
    REQUIRE(trig != nullptr);
    REQUIRE(sender != nullptr);
    REQUIRE(localRecv != nullptr);
    REQUIRE(peerRecv != nullptr);
    a.Connect(trig, 0, sender, 0);
    YSE::pHandle localHandle(&local);
    a.Connect(localRecv, 0, &localHandle, 0);
    YSE::pHandle peerHandle(&peer);
    b.Connect(peerRecv, 0, &peerHandle, 0);
    sender->SetListData(0, store);
    a.Calculate(YSE::T_DSP);
    b.Calculate(YSE::T_DSP);

    // From the control thread.
    sender->SetListData(0, message);
    RunCycle(a);
    CHECK(local.count == 1);
    CHECK(local.lastInt == 60);
    CHECK(peer.count == 1);
    CHECK(peer.lastInt == 60);

    // From the render thread.
    CHECK(a.PassData(message, "trig", YSE::T_GUI));
    RunCycle(a);
    CHECK(local.count == 2);
    CHECK(local.lastInt == 60);
    CHECK(peer.count == 2);
    CHECK(peer.lastInt == 60);
  }

  TEST_CASE("bus routing: every .r of a name beside a .s gets each value, from either thread "
            "(#1239)") {
    REQUIRE(TestHelpers::engineInit());

    TestHelpers::OrderSink sinks[3];
    YSE::PATCHER::patcherImplementation p(1, nullptr);
    p.SetName("multi1239");
    YSE::pHandle* trig = p.CreateObject(YSE::OBJ::G_RECEIVE, "trig");
    YSE::pHandle* first = p.CreateObject(YSE::OBJ::G_RECEIVE, "x");
    YSE::pHandle* send = p.CreateObject(YSE::OBJ::G_SEND, "x");
    YSE::pHandle* second = p.CreateObject(YSE::OBJ::G_RECEIVE, "x");
    YSE::pHandle* third = p.CreateObject(YSE::OBJ::G_RECEIVE, "x");
    REQUIRE(trig != nullptr);
    REQUIRE(first != nullptr);
    REQUIRE(send != nullptr);
    REQUIRE(second != nullptr);
    REQUIRE(third != nullptr);
    p.Connect(trig, 0, send, 0);
    YSE::pHandle h0(&sinks[0]);
    YSE::pHandle h1(&sinks[1]);
    YSE::pHandle h2(&sinks[2]);
    p.Connect(first, 0, &h0, 0);
    p.Connect(second, 0, &h1, 0);
    p.Connect(third, 0, &h2, 0);
    p.Calculate(YSE::T_DSP);

    // Control thread: the queued value is drained into every receiver.
    send->SetIntData(0, 5);
    RunCycle(p);
    // Render thread: the synchronous dispatch reaches every receiver too.
    CHECK(p.PassData(7, "trig", YSE::T_GUI));
    RunCycle(p);

    for (const auto& sink : sinks) {
      CHECK(sink.count == 2);
      CHECK(sink.lastInt == 7);
    }
  }

  // ─── .forward (issue #485) ──────────────────────────────────────────────────
  //
  // The object-level suite (test_patcher_forward.cpp) runs without an engine, so
  // it can only reach the in-patcher PassData half. These cases run the real
  // thing end to end: a live engine, the global bus, and receivers in a *second*
  // patcher — which is where the "patcher.<patcherName>.<destination>" address is
  // actually exercised, and the only place the cached prefix can be caught
  // going stale.

  TEST_CASE("bus routing: .forward re-aimed at run time reaches a different receiver (#485)") {
    REQUIRE(TestHelpers::engineInit());

    MultiSink cutoffSink;
    MultiSink resSink;
    YSE::patcher a;
    a.name("fwd.live").create(2);
    YSE::patcher b;
    b.name("fwd.live").create(2);

    YSE::pHandle* fwd = a.CreateObject(YSE::OBJ::G_FORWARD, "cutoff");
    YSE::pHandle* cutoff = b.CreateObject(YSE::OBJ::G_RECEIVE, "cutoff");
    YSE::pHandle* res = b.CreateObject(YSE::OBJ::G_RECEIVE, "res");
    REQUIRE(fwd != nullptr);
    REQUIRE(cutoff != nullptr);
    REQUIRE(res != nullptr);

    YSE::pHandle cutoffHandle(&cutoffSink);
    b.Connect(cutoff, 0, &cutoffHandle, 0);
    YSE::pHandle resHandle(&resSink);
    b.Connect(res, 0, &resHandle, 0);

    fwd->SetIntData(0, 42);
    CHECK(cutoffSink.gotInt);
    CHECK(cutoffSink.intValue == 42);
    CHECK_FALSE(resSink.gotInt);

    // The whole object: one message re-aims it, with no edit to the graph.
    cutoffSink.reset();
    fwd->SetListData(1, "res");
    fwd->SetIntData(0, 7);
    CHECK_FALSE(cutoffSink.gotInt);
    CHECK(resSink.gotInt);
    CHECK(resSink.intValue == 7);

    // And the float / list payloads travel the same address.
    resSink.reset();
    fwd->SetFloatData(0, 0.125f);
    CHECK(resSink.gotFloat);
    CHECK(resSink.floatValue == doctest::Approx(0.125f));

    resSink.reset();
    fwd->SetListData(0, "open sesame");
    CHECK(resSink.gotList);
    CHECK(resSink.listValue == "open sesame");
  }

  TEST_CASE("bus routing: renaming the parent patcher re-anchors a .forward (#485)") {
    // .forward caches the "patcher.<patcherName>." prefix its destination is appended
    // to, exactly as gSend caches the whole address — so patcherImplementation
    // ::SetName has to refresh it or the object keeps publishing under the old
    // patcher name.
    REQUIRE(TestHelpers::engineInit());

    MultiSink sink;
    YSE::patcher a;
    a.name("fwd.rename.src").create(2);
    YSE::patcher b;
    b.name("fwd.rename.dst").create(2);

    YSE::pHandle* fwd = a.CreateObject(YSE::OBJ::G_FORWARD, "v");
    YSE::pHandle* recv = b.CreateObject(YSE::OBJ::G_RECEIVE, "v");
    REQUIRE(fwd != nullptr);
    REQUIRE(recv != nullptr);

    YSE::pHandle sinkHandle(&sink);
    b.Connect(recv, 0, &sinkHandle, 0);

    fwd->SetIntData(0, 1);
    CHECK_FALSE(sink.gotInt);

    a.name("fwd.rename.shared");
    b.name("fwd.rename.shared");
    sink.reset();
    fwd->SetIntData(0, 7);
    CHECK(sink.gotInt);
    CHECK(sink.intValue == 7);
  }

  TEST_CASE("bus routing: renaming the parent patcher re-anchors a .table (#699)") {
    // Same miss as #485, one object later: .table's `send` (#498) caches the
    // "patcher.<patcherName>." prefix through .forward's pre-reserved-string pattern but
    // was left out of patcherImplementation::SetName, so it kept publishing under
    // the old patcher name while every .r around it re-anchored under the new
    // one. The receiver lives in the *other* patcher deliberately: the in-patcher
    // PassData half matches on the bare name and never noticed the stale prefix,
    // which is what made the failure silent and partial.
    REQUIRE(TestHelpers::engineInit());

    MultiSink sink;
    YSE::patcher a;
    a.name("table.rename.src").create(2);
    YSE::patcher b;
    b.name("table.rename.dst").create(2);

    YSE::pHandle* t = a.CreateObject(YSE::OBJ::G_TABLE, "8");
    YSE::pHandle* recv = b.CreateObject(YSE::OBJ::G_RECEIVE, "curve");
    REQUIRE(t != nullptr);
    REQUIRE(recv != nullptr);

    YSE::pHandle sinkHandle(&sink);
    b.Connect(recv, 0, &sinkHandle, 0);

    t->SetListData(0, "set 4 321");

    // Different names, so nothing crosses yet.
    t->SetListData(0, "send curve 4");
    CHECK_FALSE(sink.gotInt);

    // Now the two patchers share a name and the send has to follow.
    a.name("table.rename.shared");
    b.name("table.rename.shared");
    sink.reset();
    t->SetListData(0, "send curve 4");
    CHECK(sink.gotInt);
    CHECK(sink.intValue == 321);
  }

  TEST_CASE("bus routing: a .forward with no destination publishes nothing (#485)") {
    // "patcher.<patcherName>." is a real, reachable bus address — the one an unnamed
    // gReceive subscribes to. An unconfigured .forward that published to it
    // would broadcast into every same-named patcher in the process.
    REQUIRE(TestHelpers::engineInit());

    MultiSink sink;
    MultiSink targetSink;
    YSE::patcher a;
    a.name("fwd.unset").create(2);
    YSE::patcher b;
    b.name("fwd.unset").create(2);

    YSE::pHandle* fwd = a.CreateObject(YSE::OBJ::G_FORWARD);
    YSE::pHandle* recv = b.CreateObject(YSE::OBJ::G_RECEIVE);
    REQUIRE(fwd != nullptr);
    REQUIRE(recv != nullptr);

    YSE::pHandle sinkHandle(&sink);
    b.Connect(recv, 0, &sinkHandle, 0);

    fwd->SetIntData(0, 1);
    fwd->SetBang(0);
    fwd->SetListData(0, "hello");
    CHECK_FALSE(sink.gotInt);
    CHECK_FALSE(sink.gotBang);
    CHECK_FALSE(sink.gotList);

    // Once it is told where to point, the same object reaches that receiver.
    fwd->SetListData(1, "target");
    YSE::pHandle* target = b.CreateObject(YSE::OBJ::G_RECEIVE, "target");
    REQUIRE(target != nullptr);
    YSE::pHandle targetHandle(&targetSink);
    b.Connect(target, 0, &targetHandle, 0);

    fwd->SetIntData(0, 5);
    CHECK(targetSink.gotInt);
    CHECK(targetSink.intValue == 5);
  }

  TEST_CASE("bus routing: .forward globalOnly=1 skips in-patcher PassData (#485)") {
    // Parity with gSend's parameter of the same name: the local fan-out is
    // suppressed, the bus publish is not.
    REQUIRE(TestHelpers::engineInit());

    MultiSink localSink;
    MultiSink peerSink;
    YSE::patcher local;
    local.name("fwd.globalOnly").create(2);
    YSE::pHandle* fwd = local.CreateObject(YSE::OBJ::G_FORWARD, "ping 1");
    YSE::pHandle* recv = local.CreateObject(YSE::OBJ::G_RECEIVE, "ping");
    REQUIRE(fwd != nullptr);
    REQUIRE(recv != nullptr);

    YSE::pHandle localSinkHandle(&localSink);
    local.Connect(recv, 0, &localSinkHandle, 0);

    YSE::patcher peer;
    peer.name("fwd.globalOnly").create(2);
    YSE::pHandle* peerRecv = peer.CreateObject(YSE::OBJ::G_RECEIVE, "ping");
    REQUIRE(peerRecv != nullptr);
    YSE::pHandle peerSinkHandle(&peerSink);
    peer.Connect(peerRecv, 0, &peerSinkHandle, 0);

    fwd->SetIntData(0, 5);
    CHECK(localSink.gotInt);
    CHECK(localSink.intValue == 5);
    CHECK(peerSink.gotInt);
    CHECK(peerSink.intValue == 5);
  }

  // ── Publishing from a deferred delivery (issue #690) ──────────────────────
  //
  // A `.s` reached from the deferred-message drain runs on the audio callback
  // carrying a T_GUI tag. `NamedBus::publish` reads T_GUI off its control
  // thread as "park this for the next drainPending()", which takes
  // `pendingMutex_` and grows a vector of (std::string, BusValue) — a lock and
  // two allocations on the callback, on top of the `BusValue{value}` copy the
  // caller had already made. gSend / gForward / gTable therefore ask
  // `patcherImplementation::CallingThread` which thread they are really on and
  // publish with T_DSP when the answer is the audio thread.
  //
  // That puts a deferred publish under the bus's documented audio-thread
  // contract (namedBus.h): int and float ride the lock-free per-thread queue
  // and arrive on the next drain; bang and list are dropped, as they already
  // were for a `.s` fanning out mid-traversal. The two cases below pin both
  // halves, since the second is a deliberate behaviour change.
  //
  // These drive `patcherImplementation` directly because a deferral is measured
  // in audio blocks and `Calculate` is where a block happens; `YSE::patcher`
  // keeps its impl private for everything but `YSE::sound`.
  TEST_CASE("bus routing: an int from a deferred .s arrives on the next bus drain") {
    REQUIRE(TestHelpers::engineInit());

    YSE::PATCHER::patcherImplementation p(1, nullptr);
    p.SetName("deferred.bus");

    // `.r trigger` → `.bondo 1 5` → `.s out`: a bang releases the stored set,
    // and the 5 ms argument makes that release a deferred one, so the int
    // leaves `.bondo` inside the audio thread's drain.
    YSE::pHandle* trigger = p.CreateObject(YSE::OBJ::G_RECEIVE, "trigger");
    YSE::pHandle* bondo = p.CreateObject(YSE::OBJ::G_BONDO, "1 5");
    YSE::pHandle* send = p.CreateObject(YSE::OBJ::G_SEND, "out");
    REQUIRE(trigger != nullptr);
    REQUIRE(bondo != nullptr);
    REQUIRE(send != nullptr);
    p.Connect(trigger, 0, bondo, 0);
    p.Connect(bondo, 0, send, 0);

    int received = 0;
    int intValue = -1;
    const YSE::INTERNAL::SubHandle sub = YSE::INTERNAL::Bus().subscribe(
        "patcher.deferred.bus.out", [&received, &intValue](const YSE::INTERNAL::BusValue& value) {
          received++;
          if (const int* i = std::get_if<int>(&value)) intValue = *i;
        });

    CHECK(p.PassData(11, "trigger", YSE::T_GUI));
    // Blocks: the first drains the value queue and arms the release, and then
    // as many as the 5 ms deadline needs. Nothing is dispatched inline from any
    // of them — the audio path only ever enqueues.
    for (int block = 0; block < 32; ++block) {
      p.Calculate(YSE::T_DSP);
    }
    CHECK(received == 0);

    // drainPending() runs from update(), on the control thread.
    YSE::System().update();
    CHECK(received == 1);
    CHECK(intValue == 11);

    YSE::INTERNAL::Bus().unsubscribe(sub);
  }

  TEST_CASE("bus routing: a bang from a deferred .s follows the bus audio-thread contract") {
    REQUIRE(TestHelpers::engineInit());

    MultiSink local;
    YSE::PATCHER::patcherImplementation p(1, nullptr);
    p.SetName("deferred.bang");

    // `.r trigger` → `.delay 0` → `.s out`, whose deferred release is a bang.
    YSE::pHandle* trigger = p.CreateObject(YSE::OBJ::G_RECEIVE, "trigger");
    YSE::pHandle* delay = p.CreateObject(YSE::OBJ::G_DELAY, "0");
    YSE::pHandle* send = p.CreateObject(YSE::OBJ::G_SEND, "out");
    REQUIRE(trigger != nullptr);
    REQUIRE(delay != nullptr);
    REQUIRE(send != nullptr);
    p.Connect(trigger, 0, delay, 0);
    p.Connect(delay, 0, send, 0);

    // A `.r out` in the same patcher proves the bang really was released: the
    // in-patcher half of the send is unaffected by any of this.
    YSE::pHandle localHandle(&local);
    YSE::pHandle* localRecv = p.CreateObject(YSE::OBJ::G_RECEIVE, "out");
    REQUIRE(localRecv != nullptr);
    p.Connect(localRecv, 0, &localHandle, 0);

    int received = 0;
    const YSE::INTERNAL::SubHandle sub = YSE::INTERNAL::Bus().subscribe(
        "patcher.deferred.bang.out", [&received](const YSE::INTERNAL::BusValue&) { received++; });

    CHECK(p.PassBang("trigger", YSE::T_GUI));
    for (int block = 0; block < 8; ++block) {
      p.Calculate(YSE::T_DSP);
    }
    YSE::System().update();

    CHECK(local.gotBang); // the release happened
    // ...and the bus did not carry it: a monostate payload has no audio-thread
    // route, exactly as for a `.s` banged mid-traversal on T_DSP.
    CHECK(received == 0);

    YSE::INTERNAL::Bus().unsubscribe(sub);
  }

  // ── The full address fits the bus (issue #921) ────────────────────────────
  //
  // .forward / .bag / .table bound their runtime slot name at 63, but the bus
  // truncates the *whole* "patcher.<name>.<slot>" on the T_DSP path. With a
  // long patcher name a slot that passed the check was cut on the bus and the
  // two delivery paths disagreed again.

  TEST_CASE("bus routing: a deferred .forward with a long patcher name and slot publishes the "
            "full address (#921)") {
    REQUIRE(TestHelpers::engineInit());

    const std::string patcherName(30, 'p');
    const std::string slot(40, 's');
    const std::string full = "patcher." + patcherName + "." + slot; // 79 bytes

    YSE::PATCHER::patcherImplementation p(1, nullptr);
    p.SetName(patcherName);
    REQUIRE(p.Name() == patcherName);

    // `.r trigger` → `.bondo 1 5` → `.forward <slot>`: the release is deferred,
    // so the forward publishes from the audio thread's drain, on T_DSP.
    YSE::pHandle* trigger = p.CreateObject(YSE::OBJ::G_RECEIVE, "trigger");
    YSE::pHandle* bondo = p.CreateObject(YSE::OBJ::G_BONDO, "1 5");
    YSE::pHandle* fwd = p.CreateObject(YSE::OBJ::G_FORWARD, slot);
    REQUIRE(trigger != nullptr);
    REQUIRE(bondo != nullptr);
    REQUIRE(fwd != nullptr);
    p.Connect(trigger, 0, bondo, 0);
    p.Connect(bondo, 0, fwd, 0);

    int received = 0;
    int intValue = -1;
    int truncated = 0;
    const YSE::INTERNAL::SubHandle sub = YSE::INTERNAL::Bus().subscribe(
        full, [&received, &intValue](const YSE::INTERNAL::BusValue& value) {
          received++;
          if (const int* i = std::get_if<int>(&value)) intValue = *i;
        });
    // Where the old 63-byte slot would have cut it.
    const YSE::INTERNAL::SubHandle cutSub = YSE::INTERNAL::Bus().subscribe(
        full.substr(0, 63), [&truncated](const YSE::INTERNAL::BusValue&) { truncated++; });

    CHECK(p.PassData(21, "trigger", YSE::T_GUI));
    for (int block = 0; block < 32; ++block) {
      p.Calculate(YSE::T_DSP);
    }
    YSE::System().update();

    CHECK(received == 1);
    CHECK(intValue == 21);
    CHECK(truncated == 0);

    YSE::INTERNAL::Bus().unsubscribe(sub);
    YSE::INTERNAL::Bus().unsubscribe(cutSub);
  }

  TEST_CASE("bus routing: a .forward on the audio thread publishes the longest address, before "
            "and after a rename, and allocates nothing (#1435)") {
    REQUIRE(TestHelpers::engineInit());
    using YSE::PATCHER::patcherImplementation;

    const std::string slot(patcherImplementation::MAX_SLOT_NAME_LENGTH, 's');
    YSE::PATCHER::gForward forward;
    patcherImplementation p(1, nullptr);
    p.SetName("fwd1435");
    forward.SetParams(slot);
    forward.SetParent(&p);

    const auto expectPublish = [&] {
      int value = 0;
      const YSE::INTERNAL::SubHandle sub = YSE::INTERNAL::Bus().subscribe(
          p.ScopedAddress(slot), [&value](const YSE::INTERNAL::BusValue& v) {
            if (const int* i = std::get_if<int>(&v)) value = *i;
          });
      {
        TestHelpers::ProbeScope probe;
        forward.GetInlet(0)->SetInt(1435, YSE::T_DSP);
        CHECK(TestHelpers::g_alloc_count.load() == 0);
      }
      YSE::INTERNAL::Bus().drainPending();
      CHECK(value == 1435);
      YSE::INTERNAL::Bus().unsubscribe(sub);
    };
    expectPublish();

    p.SetName(std::string(patcherImplementation::MAX_PATCHER_NAME_LENGTH, 'p'));
    forward.OnPatcherRenamed(); // not one of the patcher's own objects
    expectPublish();
    forward.SetParent(nullptr);
  }

  TEST_CASE("patcher: a name past MAX_PATCHER_NAME_LENGTH is refused, the old one kept (#921)") {
    using YSE::PATCHER::patcherImplementation;
    // The budget itself: the longest name plus the longest slot fits the bus.
    CHECK(patcherImplementation::MAX_SCOPED_ADDRESS_LENGTH <=
          YSE::INTERNAL::NamedBus::kNameCapacity);

    patcherImplementation p(1, nullptr);
    p.SetName("keep.me");

    const std::string longest(patcherImplementation::MAX_PATCHER_NAME_LENGTH, 'n');
    p.SetName(longest);
    CHECK(p.Name() == longest);
    // The longest address the budget allows is spelled whole.
    const std::string longestSlot(patcherImplementation::MAX_SLOT_NAME_LENGTH, 's');
    CHECK(p.ScopedAddress(longestSlot).size() == patcherImplementation::MAX_SCOPED_ADDRESS_LENGTH);

    p.SetName(std::string(patcherImplementation::MAX_PATCHER_NAME_LENGTH + 1, 'x'));
    CHECK(p.Name() == longest);

    // The public wrapper refuses the same name before create(), so name()
    // never reports one create() would then drop.
    YSE::patcher pub;
    pub.name("pub.kept");
    pub.name(std::string(patcherImplementation::MAX_PATCHER_NAME_LENGTH + 1, 'y'));
    CHECK(pub.name() == "pub.kept");
    pub.create(1);
    CHECK(pub.name() == "pub.kept");
    pub.name(std::string(patcherImplementation::MAX_PATCHER_NAME_LENGTH + 1, 'z'));
    CHECK(pub.name() == "pub.kept");
  }

  // ── .s / .r bound their dataName to the slot budget (issue #922) ─────────
  //
  // #921 bounded the patcher name and .forward / .bag / .table's slot, but a
  // .s dataName was unbounded: with a long patcher name the T_DSP publish was
  // truncated on the bus while PassData and the .r subscription used the full
  // name — the #485 disagreement again.

  TEST_CASE("bus routing: a deferred .s refuses a dataName past MAX_SLOT_NAME_LENGTH, so "
            "nothing is published truncated (#922)") {
    REQUIRE(TestHelpers::engineInit());
    using YSE::PATCHER::patcherImplementation;

    const std::string patcherName(patcherImplementation::MAX_PATCHER_NAME_LENGTH, 'p');
    const std::string longName(80, 'd');
    const std::string full = "patcher." + patcherName + "." + longName; // 144 bytes
    REQUIRE(full.size() > YSE::INTERNAL::NamedBus::kNameCapacity);

    patcherImplementation p(1, nullptr);
    p.SetName(patcherName);
    REQUIRE(p.Name() == patcherName);

    // `.r trigger` → `.bondo 1 5` → `.s <longName>`: the release is deferred,
    // so the .s publishes from the audio thread's drain, on T_DSP.
    YSE::pHandle* trigger = p.CreateObject(YSE::OBJ::G_RECEIVE, "trigger");
    YSE::pHandle* bondo = p.CreateObject(YSE::OBJ::G_BONDO, "1 5");
    YSE::pHandle* send = p.CreateObject(YSE::OBJ::G_SEND, longName);
    REQUIRE(trigger != nullptr);
    REQUIRE(bondo != nullptr);
    REQUIRE(send != nullptr);
    p.Connect(trigger, 0, bondo, 0);
    p.Connect(bondo, 0, send, 0);

    int received = 0;
    int truncated = 0;
    const YSE::INTERNAL::SubHandle sub = YSE::INTERNAL::Bus().subscribe(
        full, [&received](const YSE::INTERNAL::BusValue&) { received++; });
    // Where the bus would cut the full address.
    const YSE::INTERNAL::SubHandle cutSub = YSE::INTERNAL::Bus().subscribe(
        full.substr(0, YSE::INTERNAL::NamedBus::kNameCapacity),
        [&truncated](const YSE::INTERNAL::BusValue&) { truncated++; });

    CHECK(p.PassData(21, "trigger", YSE::T_GUI));
    for (int block = 0; block < 32; ++block) {
      p.Calculate(YSE::T_DSP);
    }
    YSE::System().update();

    // Refused, not truncated: neither the full nor the cut address is reached.
    CHECK(received == 0);
    CHECK(truncated == 0);

    YSE::INTERNAL::Bus().unsubscribe(sub);
    YSE::INTERNAL::Bus().unsubscribe(cutSub);
  }

  TEST_CASE("bus routing: a deferred .s at MAX_SLOT_NAME_LENGTH under the longest patcher name "
            "publishes the full address (#922)") {
    REQUIRE(TestHelpers::engineInit());
    using YSE::PATCHER::patcherImplementation;

    const std::string patcherName(patcherImplementation::MAX_PATCHER_NAME_LENGTH, 'p');
    const std::string slot(patcherImplementation::MAX_SLOT_NAME_LENGTH, 'd');
    const std::string full = "patcher." + patcherName + "." + slot;
    REQUIRE(full.size() == patcherImplementation::MAX_SCOPED_ADDRESS_LENGTH);

    patcherImplementation p(1, nullptr);
    p.SetName(patcherName);

    YSE::pHandle* trigger = p.CreateObject(YSE::OBJ::G_RECEIVE, "trigger");
    YSE::pHandle* bondo = p.CreateObject(YSE::OBJ::G_BONDO, "1 5");
    YSE::pHandle* send = p.CreateObject(YSE::OBJ::G_SEND, slot);
    REQUIRE(trigger != nullptr);
    REQUIRE(bondo != nullptr);
    REQUIRE(send != nullptr);
    p.Connect(trigger, 0, bondo, 0);
    p.Connect(bondo, 0, send, 0);

    int received = 0;
    int intValue = -1;
    const YSE::INTERNAL::SubHandle sub = YSE::INTERNAL::Bus().subscribe(
        full, [&received, &intValue](const YSE::INTERNAL::BusValue& value) {
          received++;
          if (const int* i = std::get_if<int>(&value)) intValue = *i;
        });

    CHECK(p.PassData(34, "trigger", YSE::T_GUI));
    for (int block = 0; block < 32; ++block) {
      p.Calculate(YSE::T_DSP);
    }
    YSE::System().update();

    CHECK(received == 1);
    CHECK(intValue == 34);

    YSE::INTERNAL::Bus().unsubscribe(sub);
  }

  TEST_CASE("bus routing: .r refuses a dataName past MAX_SLOT_NAME_LENGTH and accepts one at it "
            "(#922)") {
    REQUIRE(TestHelpers::engineInit());
    using YSE::PATCHER::patcherImplementation;

    MultiSink okSink;
    MultiSink longSink;
    YSE::patcher b;
    b.name("r.bound").create(2);

    const std::string atLimit(patcherImplementation::MAX_SLOT_NAME_LENGTH, 'a');
    const std::string overLimit(patcherImplementation::MAX_SLOT_NAME_LENGTH + 1, 'o');

    YSE::pHandle* recvOk = b.CreateObject(YSE::OBJ::G_RECEIVE, atLimit);
    YSE::pHandle* recvLong = b.CreateObject(YSE::OBJ::G_RECEIVE, overLimit);
    REQUIRE(recvOk != nullptr);
    REQUIRE(recvLong != nullptr);

    YSE::pHandle okHandle(&okSink);
    YSE::pHandle longHandle(&longSink);
    b.Connect(recvOk, 0, &okHandle, 0);
    b.Connect(recvLong, 0, &longHandle, 0);

    // A host publish on each full address, on the control thread.
    YSE::INTERNAL::Bus().publish("patcher.r.bound." + atLimit, YSE::INTERNAL::BusValue{7},
                                 YSE::T_GUI);
    YSE::INTERNAL::Bus().publish("patcher.r.bound." + overLimit, YSE::INTERNAL::BusValue{8},
                                 YSE::T_GUI);

    CHECK(okSink.gotInt);
    CHECK(okSink.intValue == 7);
    CHECK_FALSE(longSink.gotInt);
  }

  // ── The name travels with the patch (issue #897) ─────────────────────────
  //
  // DumpJSON writes a chosen name as a top-level "name" key; ParseJSON applies
  // it only onto a patcher still wearing its auto-name, so a host-chosen name
  // wins. The auto-name itself is never written.

  TEST_CASE("patcher json: an auto-named patcher writes no name and round-trips byte-identically "
            "(#897)") {
    REQUIRE(TestHelpers::engineInit());

    YSE::patcher src;
    src.create(2);
    REQUIRE(src.CreateObject(YSE::OBJ::G_INT, "3") != nullptr);
    const std::string dump = src.DumpJSON();
    CHECK(nlohmann::json::parse(dump).count("name") == 0);

    YSE::patcher loaded;
    loaded.create(2);
    const std::string autoName = loaded.name();
    loaded.ParseJSON(dump);
    // The source's auto-name is a process-wide counter, not a property of the
    // patch: the loaded patcher keeps its own.
    CHECK(loaded.name() == autoName);
    CHECK(loaded.DumpJSON() == dump);
  }

  TEST_CASE("patcher json: a chosen name is saved, restored, and round-trips byte-identically "
            "(#897)") {
    REQUIRE(TestHelpers::engineInit());

    YSE::patcher src;
    src.name("n897.saved").create(2);
    REQUIRE(src.CreateObject(YSE::OBJ::G_INT, "3") != nullptr);
    const std::string dump = src.DumpJSON();
    const auto parsed = nlohmann::json::parse(dump);
    REQUIRE(parsed.count("name") == 1);
    CHECK(parsed["name"] == "n897.saved");

    YSE::patcher loaded;
    loaded.create(2);
    loaded.ParseJSON(dump);
    CHECK(loaded.name() == "n897.saved");
    CHECK(loaded.Objects() == 1);
    // dump → parse → dump is a fixed point (#733) with the key present too.
    CHECK(loaded.DumpJSON() == dump);
  }

  TEST_CASE("patcher json: a name the host set before loading wins over the saved one (#897)") {
    REQUIRE(TestHelpers::engineInit());

    YSE::patcher src;
    src.name("n897.file").create(2);
    const std::string dump = src.DumpJSON();

    // Named after create()...
    YSE::patcher after;
    after.create(2);
    after.name("n897.host");
    after.ParseJSON(dump);
    CHECK(after.name() == "n897.host");

    // ...and before it, where the name is stashed until create() applies it.
    YSE::patcher before;
    before.name("n897.host2").create(2);
    before.ParseJSON(dump);
    CHECK(before.name() == "n897.host2");
  }

  TEST_CASE("patcher json: a loaded patch initialising through .s publishes under the saved name "
            "(#897)") {
    // The ordering claim: the rename has to happen before the loadbang pass, or
    // the load-time send goes out under the auto-name and is lost. `.loadmess 5`
    // → `.s init` publishes on the bus from the post-publish pass; a host
    // subscriber on each address tells which name the send was made under.
    REQUIRE(TestHelpers::engineInit());

    YSE::patcher src;
    src.name("n897.init").create(2);
    YSE::pHandle* load = src.CreateObject(YSE::OBJ::G_LOADMESS, "5");
    YSE::pHandle* send = src.CreateObject(YSE::OBJ::G_SEND, "init");
    REQUIRE(load != nullptr);
    REQUIRE(send != nullptr);
    src.Connect(load, 0, send, 0);
    const std::string dump = src.DumpJSON();

    YSE::patcher loaded;
    loaded.create(2);
    const std::string autoName = loaded.name();

    int saved = 0;
    int savedValue = -1;
    int unnamed = 0;
    const YSE::INTERNAL::SubHandle savedSub = YSE::INTERNAL::Bus().subscribe(
        "patcher.n897.init.init", [&saved, &savedValue](const YSE::INTERNAL::BusValue& value) {
          saved++;
          if (const int* i = std::get_if<int>(&value)) savedValue = *i;
        });
    const YSE::INTERNAL::SubHandle unnamedSub = YSE::INTERNAL::Bus().subscribe(
        "patcher." + autoName + ".init", [&unnamed](const YSE::INTERNAL::BusValue&) { unnamed++; });

    loaded.ParseJSON(dump);
    YSE::System().update();

    CHECK(loaded.name() == "n897.init");
    CHECK(saved == 1);
    CHECK(savedValue == 5);
    CHECK(unnamed == 0);

    YSE::INTERNAL::Bus().unsubscribe(savedSub);
    YSE::INTERNAL::Bus().unsubscribe(unnamedSub);
  }

  TEST_CASE("patcher json: the restored name re-anchors objects already in the patcher (#897)") {
    // ParseJSON is additive: a `.r` created before the load was subscribed under
    // the auto-name and must follow the rename, like any other SetName.
    REQUIRE(TestHelpers::engineInit());

    MultiSink sink;
    YSE::patcher src;
    src.name("n897.reanchor").create(2);
    const std::string dump = src.DumpJSON();

    YSE::patcher loaded;
    loaded.create(2);
    YSE::pHandle* recv = loaded.CreateObject(YSE::OBJ::G_RECEIVE, "v");
    REQUIRE(recv != nullptr);
    YSE::pHandle sinkHandle(&sink);
    loaded.Connect(recv, 0, &sinkHandle, 0);

    loaded.ParseJSON(dump);
    REQUIRE(loaded.name() == "n897.reanchor");

    YSE::INTERNAL::Bus().publish("patcher.n897.reanchor.v", YSE::INTERNAL::BusValue{11},
                                 YSE::T_GUI);
    CHECK(sink.gotInt);
    CHECK(sink.intValue == 11);
  }

  TEST_CASE("patcher json: an over-long or non-string saved name is refused, the patch still "
            "loads (#897)") {
    REQUIRE(TestHelpers::engineInit());
    using YSE::PATCHER::patcherImplementation;

    YSE::patcher src;
    src.create(2);
    REQUIRE(src.CreateObject(YSE::OBJ::G_INT, "3") != nullptr);
    auto doc = nlohmann::json::parse(src.DumpJSON());

    // Past the #921 budget: refused exactly like a host SetName.
    doc["name"] = std::string(patcherImplementation::MAX_PATCHER_NAME_LENGTH + 1, 'x');
    YSE::patcher tooLong;
    tooLong.create(2);
    const std::string tooLongAuto = tooLong.name();
    tooLong.ParseJSON(doc.dump());
    CHECK(tooLong.name() == tooLongAuto);
    CHECK(tooLong.Objects() == 1);

    // Not a string: ignored, and not mistaken for an object record.
    doc["name"] = 42;
    YSE::patcher notString;
    notString.create(2);
    const std::string notStringAuto = notString.name();
    notString.ParseJSON(doc.dump());
    CHECK(notString.name() == notStringAuto);
    CHECK(notString.Objects() == 1);
  }

  TEST_CASE("bus routing: a removed .r leaves the bus before the reclaimer gets it (#1491)") {
    REQUIRE(TestHelpers::engineInit());
    using YSE::PATCHER::patcherImplementation;
    auto& bus = YSE::INTERNAL::Bus();
    patcherImplementation p(1, nullptr);
    p.SetName("n1491.leave");
    const std::string x = p.ScopedAddress("x");
    const std::string y = p.ScopedAddress("y");
    {
      // The reclaimer frees nothing while the pin is held, so a .r that left the
      // bus in its destructor would still be counted below.
      const patcherImplementation::objectPin pin(p);

      YSE::pHandle* r = p.CreateObject(YSE::OBJ::G_RECEIVE, "x");
      REQUIRE(r != nullptr);
      CHECK(bus.subscriberCount(x) == 1);

      // A new name is a structural re-parse: another object takes over.
      p.SetObjectParams(r, "y");
      CHECK(bus.subscriberCount(x) == 0);
      CHECK(bus.subscriberCount(y) == 1);

      p.DeleteObject(r);
      CHECK(bus.subscriberCount(y) == 0);

      REQUIRE(p.CreateObject(YSE::OBJ::G_RECEIVE, "x") != nullptr);
      p.Clear();
      CHECK(bus.subscriberCount(x) == 0);

      // The copies in a ~poly's voices, removed with a voice and with the ~poly.
      YSE::pHandle* poly = p.CreateObject(YSE::OBJ::D_POLY, "v 3");
      YSE::pHandle* inner = p.CreateObject(YSE::OBJ::G_RECEIVE, "x");
      REQUIRE(poly != nullptr);
      REQUIRE(inner != nullptr);
      p.SetObjectContainer(inner, poly);
      CHECK(bus.subscriberCount(x) == 4); // the template and a copy per voice
      poly->SetListData(0, "voices 1");
      p.SettleSignalBus();
      CHECK(bus.subscriberCount(x) == 2);
      p.DeleteObject(poly);
      CHECK(bus.subscriberCount(x) == 0);

      CHECK(p.PendingRetired() > 0); // none of them is freed yet
    }
    CHECK(TestHelpers::pacedUntil(2000, [&] { return p.PendingRetired() == 0; }));
  }

  TEST_CASE("bus routing: a delivery that frees the next .r in line does not reach it (#1491)") {
    // The first subscriber of the name deletes the .r after it, and destroys a
    // whole patcher with one, while the dispatch still has both ahead of it. A
    // dispatch that called them anyway would run on freed memory, and one that
    // had pinned every subscriber up front would make ~patcherImplementation
    // wait for its own thread.
    REQUIRE(TestHelpers::engineInit());
    using YSE::PATCHER::patcherImplementation;
    auto& bus = YSE::INTERNAL::Bus();

    patcherImplementation p(1, nullptr);
    p.SetName("n1491.next");
    const std::string x = p.ScopedAddress("x");
    YSE::pHandle* r = nullptr;
    std::unique_ptr<patcherImplementation> other;
    bool freed = false;
    const YSE::INTERNAL::SubHandle first = bus.subscribe(x, [&](const YSE::INTERNAL::BusValue&) {
      if (r == nullptr) return;
      p.DeleteObject(r);
      r = nullptr;
      other.reset();
      freed = TestHelpers::pacedUntil(2000, [&] { return p.PendingRetired() == 0; });
    });

    r = p.CreateObject(YSE::OBJ::G_RECEIVE, "x");
    REQUIRE(r != nullptr);
    other = std::make_unique<patcherImplementation>(1, nullptr);
    other->SetName("n1491.next");
    REQUIRE(other->CreateObject(YSE::OBJ::G_RECEIVE, "x") != nullptr);
    REQUIRE(bus.subscriberCount(x) == 3);

    bus.publish(x, YSE::INTERNAL::BusValue{1.f}, YSE::T_GUI);
    CHECK(freed);
    CHECK(other == nullptr);
    CHECK(bus.subscriberCount(x) == 1);
    bus.unsubscribe(first);
  }

  TEST_CASE("bus routing: a delivery may delete the .r it came through, which outlives it "
            "(#1491)") {
    // The host reacts to a value by removing the .r that passed it on, on the
    // same thread, inside that .r's own delivery. The delete does not wait for
    // the delivery, and the object is freed only once the delivery is done.
    REQUIRE(TestHelpers::engineInit());
    using YSE::PATCHER::patcherImplementation;
    auto& bus = YSE::INTERNAL::Bus();

    patcherImplementation p(1, nullptr);
    p.SetName("n1491.self");
    YSE::pHandle* r = p.CreateObject(YSE::OBJ::G_RECEIVE, "x");
    YSE::pHandle* s = p.CreateObject(YSE::OBJ::G_SEND, "out 1");
    REQUIRE(r != nullptr);
    REQUIRE(s != nullptr);
    REQUIRE(p.Connect(r, 0, s, 0) == YSE::CR_OK);

    int hits = 0;
    std::size_t pendingInside = 0;
    const YSE::INTERNAL::SubHandle out =
        bus.subscribe(p.ScopedAddress("out"), [&](const YSE::INTERNAL::BusValue&) {
          ++hits;
          if (r == nullptr) return;
          p.DeleteObject(r);
          r = nullptr;
          // Published again from inside: the .r has left the bus.
          bus.publish(p.ScopedAddress("x"), YSE::INTERNAL::BusValue{2}, YSE::T_GUI);
          TestHelpers::paceWindow(20); // time for a reclaim pass to run
          pendingInside = p.PendingRetired();
        });

    bus.publish(p.ScopedAddress("x"), YSE::INTERNAL::BusValue{1}, YSE::T_GUI);
    CHECK(hits == 1);
    CHECK(pendingInside > 0);
    CHECK(TestHelpers::pacedUntil(2000, [&] { return p.PendingRetired() == 0; }));
    CHECK(bus.subscriberCount(p.ScopedAddress("x")) == 0);
    bus.unsubscribe(out);
  }

  TEST_CASE("bus routing: a delivery hold keeps a removed .r and its patcher allocated (#1491)") {
    // The hold every .r subscribes with, taken here by hand: what a delivery on
    // the update thread has when another thread removes the .r under it.
    REQUIRE(TestHelpers::engineInit());
    using YSE::PATCHER::patcherImplementation;

    auto p = std::make_unique<patcherImplementation>(1, nullptr);
    YSE::pHandle* r = p->CreateObject(YSE::OBJ::G_RECEIVE, "x");
    REQUIRE(r != nullptr);
    REQUIRE(TestHelpers::pacedUntil(2000, [&] { return p->PendingRetired() == 0; }));

    YSE::INTERNAL::BusDeliveryHold* hold = p->BusHold();
    hold->acquire();
    p->DeleteObject(r); // does not wait for the hold
    TestHelpers::paceWindow(20); // time for a reclaim pass to run
    CHECK(p->PendingRetired() > 0);
    hold->release();
    // The release asks for the pass that frees it: no further edit.
    CHECK(TestHelpers::pacedUntil(2000, [&] { return p->PendingRetired() == 0; }));

    // The destructor waits, on whichever thread runs it.
    hold->acquire();
    std::atomic<bool> destroyed{false};
    std::thread owner([&] {
      p.reset();
      destroyed.store(true, std::memory_order_release);
    });
    TestHelpers::paceWindow(20);
    CHECK_FALSE(destroyed.load(std::memory_order_acquire));
    hold->release();
    owner.join();
    CHECK(destroyed.load(std::memory_order_acquire));
  }

  TEST_CASE("bus routing: a new .r joins the bus once its patcher has published it (#1512)") {
    // Before the publish the object is still being wired, and a bus value would
    // run it on the update thread meanwhile. The probe looks at the bus from
    // inside each edit that makes a .r.
    REQUIRE(TestHelpers::engineInit());
    using YSE::PATCHER::patcherImplementation;
    auto& bus = YSE::INTERNAL::Bus();
    patcherImplementation p(1, nullptr);
    p.SetName("n1512.join");
    const std::string x = p.ScopedAddress("x");
    const std::string y = p.ScopedAddress("y");
    std::size_t early = 0;

    std::string dump;
    {
      EditProbe probe(kCreatedLine, [&] { early = bus.subscriberCount(x); });
      REQUIRE(p.CreateObject(YSE::OBJ::G_RECEIVE, "x") != nullptr);
      CHECK(probe.looks == 1);
      CHECK(early == 0);
      CHECK(bus.subscriberCount(x) == 1);

      dump = p.DumpJSON();
      p.Clear();
      REQUIRE(bus.subscriberCount(x) == 0);
      p.ParseJSON(dump);
      CHECK(probe.looks == 2);
      CHECK(early == 0);
      CHECK(bus.subscriberCount(x) == 1);
    }
    p.Clear();

    // The voices of a ~poly. The second .r in it logs as its copy is made,
    // after the voice's copy of the first.
    YSE::pHandle* poly = p.CreateObject(YSE::OBJ::D_POLY, "v 2");
    YSE::pHandle* inner = p.CreateObject(YSE::OBJ::G_RECEIVE, "x");
    YSE::pHandle* loud = p.CreateObject(YSE::OBJ::G_RECEIVE, kRefusedName);
    REQUIRE(poly != nullptr);
    REQUIRE(inner != nullptr);
    REQUIRE(loud != nullptr);
    p.SetObjectContainer(inner, poly);
    {
      // Only the .r the voices are copied from.
      std::size_t most = 0;
      EditProbe probe(kRefusedLine, [&] { most = std::max(most, bus.subscriberCount(x)); });
      p.SetObjectContainer(loud, poly);
      CHECK(probe.looks == 2);
      CHECK(most == 1);
      CHECK(bus.subscriberCount(x) == 3);
    }
    {
      // The `voices` message: the two voices that stay keep their place.
      std::size_t most = 0;
      EditProbe probe(kRefusedLine, [&] { most = std::max(most, bus.subscriberCount(x)); });
      poly->SetListData(0, "voices 4");
      p.SettleSignalBus();
      CHECK(probe.looks == 2);
      CHECK(most == 3);
      CHECK(bus.subscriberCount(x) == 5);
    }
    {
      // A structural SetParams, which the voices are rebuilt for before the
      // publish: neither the replacement nor its copies are on the bus yet.
      std::size_t most = 0;
      EditProbe probe(kRefusedLine, [&] { most = std::max(most, bus.subscriberCount(y)); });
      p.SetObjectParams(inner, "y");
      CHECK(probe.looks == 4);
      CHECK(most == 0);
      CHECK(bus.subscriberCount(y) == 5);
      CHECK(bus.subscriberCount(x) == 0);
    }
    p.Clear();
    CHECK(bus.subscriberCount(y) == 0);
  }

  TEST_CASE("bus routing: a .r being replaced takes values until its replacement does (#1512)") {
    // The replacement joins the bus after the publish, so the .r it replaces has
    // to stay until then: a value sent during the edit would reach neither.
    REQUIRE(TestHelpers::engineInit());
    using YSE::PATCHER::patcherImplementation;
    auto& bus = YSE::INTERNAL::Bus();
    patcherImplementation p(1, nullptr);
    p.SetName("n1512.replace");
    const std::string x = p.ScopedAddress("x");

    YSE::pHandle* r = p.CreateObject(YSE::OBJ::G_RECEIVE, "x");
    YSE::pHandle* s = p.CreateObject(YSE::OBJ::G_SEND, "out 1");
    YSE::pHandle* poly = p.CreateObject(YSE::OBJ::D_POLY, "v 1");
    YSE::pHandle* loud = p.CreateObject(YSE::OBJ::G_RECEIVE, kRefusedName);
    REQUIRE(r != nullptr);
    REQUIRE(s != nullptr);
    REQUIRE(poly != nullptr);
    REQUIRE(loud != nullptr);
    REQUIRE(p.Connect(r, 0, s, 0) == YSE::CR_OK);
    p.SetObjectContainer(loud, poly);

    int hits = 0;
    const YSE::INTERNAL::SubHandle out =
        bus.subscribe(p.ScopedAddress("out"), [&hits](const YSE::INTERNAL::BusValue&) { ++hits; });

    // The new voice is what gives the probe a line inside the SetObjectParams
    // below. Its own sync waits behind this job, so that edit makes the voice.
    struct gateJob : YSE::INTERNAL::threadPoolJob {
      std::atomic<bool> open{false};
      void run() override {
        while (!open.load(std::memory_order_acquire))
          std::this_thread::yield();
      }
    } gate;
    YSE::INTERNAL::Global().addSlowJob(&gate);
    poly->SetListData(0, "voices 2");
    {
      EditProbe probe(kRefusedLine,
                      [&] { bus.publish(x, YSE::INTERNAL::BusValue{1.f}, YSE::T_GUI); });
      p.SetObjectParams(r, "x 1");
      CHECK(probe.looks == 1);
      CHECK(hits == 1);
    }
    gate.open.store(true, std::memory_order_release);
    gate.join();
    p.SettleSignalBus();

    CHECK(bus.subscriberCount(x) == 1);
    bus.publish(x, YSE::INTERNAL::BusValue{2.f}, YSE::T_GUI);
    CHECK(hits == 2);
    bus.unsubscribe(out);
  }

  TEST_CASE("patcher json: a .loadbang reaches a .r of the same load over the bus (#1512)") {
    // `.s x 1` sends on the bus only, so the .r objects of the load have to be on
    // it by the time the .loadbang fires, the copies in a ~poly's voices too.
    REQUIRE(TestHelpers::engineInit());
    using YSE::PATCHER::patcherImplementation;
    auto& bus = YSE::INTERNAL::Bus();
    std::string dump;
    {
      patcherImplementation src(1, nullptr);
      src.SetName("n1512.load");
      YSE::pHandle* load = src.CreateObject(YSE::OBJ::G_LOADBANG, "");
      YSE::pHandle* send = src.CreateObject(YSE::OBJ::G_SEND, "x 1");
      YSE::pHandle* recv = src.CreateObject(YSE::OBJ::G_RECEIVE, "x");
      YSE::pHandle* top = src.CreateObject(YSE::OBJ::G_SEND, "top 1");
      YSE::pHandle* poly = src.CreateObject(YSE::OBJ::D_POLY, "v 3");
      YSE::pHandle* inner = src.CreateObject(YSE::OBJ::G_RECEIVE, "x");
      YSE::pHandle* voice = src.CreateObject(YSE::OBJ::G_SEND, "voice 1");
      REQUIRE(voice != nullptr);
      REQUIRE(src.Connect(load, 0, send, 0) == YSE::CR_OK);
      REQUIRE(src.Connect(recv, 0, top, 0) == YSE::CR_OK);
      src.SetObjectContainer(inner, poly);
      src.SetObjectContainer(voice, poly);
      REQUIRE(src.Connect(inner, 0, voice, 0) == YSE::CR_OK);
      dump = src.DumpJSON();
    }

    int top = 0;
    int voices = 0;
    const YSE::INTERNAL::SubHandle topSub =
        bus.subscribe("patcher.n1512.load.top", [&top](const YSE::INTERNAL::BusValue&) { ++top; });
    const YSE::INTERNAL::SubHandle voiceSub = bus.subscribe(
        "patcher.n1512.load.voice", [&voices](const YSE::INTERNAL::BusValue&) { ++voices; });

    patcherImplementation p(1, nullptr);
    p.ParseJSON(dump);
    CHECK(top == 1);
    CHECK(voices == 3);

    bus.unsubscribe(topSub);
    bus.unsubscribe(voiceSub);
  }

} // TEST_SUITE("patcher")
