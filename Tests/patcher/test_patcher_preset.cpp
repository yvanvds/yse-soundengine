// Tests for `.preset` — Max's preset, "store and recall the values of the
// control objects in a patcher" (issue #564).
//
// Three claims, and the tests are organised around them:
//
//   - **participation is the settable promise.** Exactly the objects that
//     answer true to GuiValueIsSettable() are captured (issue #551's round
//     trip *is* what a preset needs), checked before the value is read; the
//     remaining pre-protocol objects are left alone (the scalar controls
//     joined the promise in #846 and are captured), `.preset` never captures
//     itself, `.b` stays out — and is never even polled, which matters for a
//     consume-on-read value — and objects nested in subpatchers participate
//     because a preset belongs to the patch, not to one level of it.
//
//   - **recall is the ordinary message path.** Each captured object receives
//     the exact string its GetGuiValue() produced, as a list on inlet 0
//     through pHandle::SetListData — never a poke into its fields — and the
//     announcement on outlet 0 fires only after the patch is in the preset.
//     Entries are guarded against storage-ID reuse across a delete.
//
//   - **it is control-side work, and it persists.** A message that
//     physically arrives on the audio callback (a deferred `.delay` drain, a
//     `.pgmin` program change, a host PassData into a `.r`) is parsed in
//     place and handed to the timer thread, which runs it a tick later
//     (issue #952) — the hand-off costs no allocation — and the slots ride DumpJSON / ParseJSON
//     through DumpState / RestoreState, spelled as live-object ranks so a patch whose IDs went
//     sparse through deletes still recalls correctly after a save and a load, which a raw ID would
//     not survive.
//
// End-to-end cases build a real patcher through the public API — real
// CreateObject, real Connect, driven through pHandle the way a host drives a
// patch, read back through the captured objects' own handles — because that
// composition is what a host actually runs.
//
// No audio device required.

#include <doctest/doctest.h>
#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "headers/defines.hpp"
#if YSE_ENABLE_MIDI_DEVICE
#include "midi/midiInHub.h"
#endif
#include "patcher/guiObjects/gPreset.h"
#include "patcher/inlet.h"
#include "patcher/pEnums.h"
#include "patcher/pHandle.hpp"
#include "patcher/pObjectList.hpp"
#include "patcher/pRegistry.h"
#include "patcher/patcher.hpp"
#include "patcher/patcherImplementation.h"
#include "patcher/sinks.hpp"
#include "support/alloc_probe.hpp"
#include "support/timer_pacing.hpp"
#include "rendered_patcher.hpp"
#include "utils/json.hpp"

using TestHelpers::OrderSink;
using YSE::PATCHER::gPreset;
using YSE::PATCHER::patcherImplementation;
using YSE::PATCHER::Register;

namespace {

  // Poll `done` until it holds or five seconds pass. A message that arrives
  // on the audio callback is handed to the timer thread (issue #952) and
  // lands about a millisecond plus a pool hop later; the deadline is only a
  // bound for a broken build, never the expected wait.
  template <typename F> bool WaitFor(F done) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!done()) {
      if (std::chrono::steady_clock::now() > deadline) return false;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
  }

  // Every occupancy cell of a preset, cells 1..capacity, as a host windowing
  // the read would see them.
  std::string OccupancyCells(YSE::pHandle* preset) {
    std::string out;
    const unsigned int count = preset->GetGuiValueCount();
    for (unsigned int i = 1; i < count; i++)
      out += preset->GetGuiValueAt(i);
    return out;
  }

} // namespace

TEST_SUITE("patcher") {

  // ─── shape ──────────────────────────────────────────────────────────────────

  TEST_CASE("preset: type name, port counts and outlet types (#564)") {
    YSE::patcher p;
    p.create(2);
    YSE::pHandle* h = p.CreateObject(YSE::OBJ::G_PRESET);
    REQUIRE(h != nullptr);
    CHECK(std::string(h->Type()) == ".preset");
    // One hot inlet; two int outlets — Max's recalled/stored pair, in Max's
    // order. His leftmost pattrstorage outlet is the excluded pattr system.
    CHECK(h->GetInputs() == 1);
    CHECK(h->GetOutputs() == 2);
    CHECK(h->OutputDataType(0) == YSE::OUT_TYPE::INT);
    CHECK(h->OutputDataType(1) == YSE::OUT_TYPE::INT);
  }

  TEST_CASE("preset: registry name and validity (#564)") {
    CHECK(YSE::patcher::IsValidObject(".preset"));
    auto names = Register().AllNames();
    bool found = false;
    for (const auto& n : names) {
      if (n == ".preset") found = true;
    }
    CHECK(found);
  }

  // ─── the capacity parameter ─────────────────────────────────────────────────

  TEST_CASE("preset: the slot capacity is a clamped creation parameter (#564)") {
    gPreset preset;
    CHECK(preset.Capacity() == gPreset::DEFAULT_SLOTS);

    preset.SetParams("8");
    CHECK(preset.Capacity() == 8);

    // Clamped, not refused: the object still exists at the nearest honest
    // size, and the clamp is logged at construction time.
    preset.SetParams("0");
    CHECK(preset.Capacity() == gPreset::MIN_SLOTS);
    preset.SetParams("2000");
    CHECK(preset.Capacity() == gPreset::MAX_SLOTS);

    // SetParams("") returns the object to the no-argument shape.
    preset.SetParams("");
    CHECK(preset.Capacity() == gPreset::DEFAULT_SLOTS);
  }

  // ─── store and recall, through the public patcher API ───────────────────────

  TEST_CASE("preset: stores a patch into a slot and recalls it (#564)") {
    // The issue's use case as a host builds it: two settable controls, a
    // preset bank, everything driven through pHandle and read back through
    // the controls' own handles. No internal pokes.
    YSE::patcher p;
    p.create(2);

    YSE::pHandle* preset = p.CreateObject(YSE::OBJ::G_PRESET, "8");
    YSE::pHandle* pad = p.CreateObject(YSE::OBJ::G_XYSLIDER, "0 127 0 127");
    YSE::pHandle* text = p.CreateObject(YSE::OBJ::G_TEXTEDIT);
    REQUIRE(preset != nullptr);
    REQUIRE(pad != nullptr);
    REQUIRE(text != nullptr);

    pad->SetListData(0, "12 34");
    text->SetListData(0, "hello world");
    const std::string padState = pad->GetGuiValue();
    const std::string textState = text->GetGuiValue();
    REQUIRE(textState == "hello world");

    preset->SetListData(0, "store 2");

    // Move everything: the slot must hold the captured state, not track the
    // live one.
    pad->SetListData(0, "99 100");
    text->SetListData(0, "changed");
    REQUIRE(pad->GetGuiValue() != padState);

    // An int recalls — Max's "recalls the preset whose number is received".
    preset->SetIntData(0, 2);
    CHECK(pad->GetGuiValue() == padState);
    CHECK(text->GetGuiValue() == textState);
  }

  TEST_CASE("preset: slots are independent and floats truncate (#564)") {
    YSE::patcher p;
    p.create(2);

    YSE::pHandle* preset = p.CreateObject(YSE::OBJ::G_PRESET, "4");
    YSE::pHandle* pad = p.CreateObject(YSE::OBJ::G_XYSLIDER, "0 127 0 127");
    REQUIRE(preset != nullptr);
    REQUIRE(pad != nullptr);

    pad->SetListData(0, "10 20");
    const std::string first = pad->GetGuiValue();
    preset->SetListData(0, "store 0");

    pad->SetListData(0, "30 40");
    const std::string second = pad->GetGuiValue();
    preset->SetListData(0, "store 1");

    preset->SetIntData(0, 0);
    CHECK(pad->GetGuiValue() == first);

    // A float is truncated the way every numeric control truncates.
    preset->SetFloatData(0, 1.9f);
    CHECK(pad->GetGuiValue() == second);

    // "recall <n>" is the int, spelled out; a bare number as a list is the
    // same recall a `.m 0` sends.
    preset->SetListData(0, "recall 0");
    CHECK(pad->GetGuiValue() == first);
    preset->SetListData(0, "1");
    CHECK(pad->GetGuiValue() == second);
  }

  TEST_CASE("preset: a bang recalls the active slot again (#564)") {
    YSE::patcher p;
    p.create(2);

    YSE::pHandle* preset = p.CreateObject(YSE::OBJ::G_PRESET);
    YSE::pHandle* pad = p.CreateObject(YSE::OBJ::G_XYSLIDER, "0 127 0 127");
    REQUIRE(preset != nullptr);
    REQUIRE(pad != nullptr);

    // A bang with no active slot does nothing.
    preset->SetBang(0);
    CHECK(preset->GetGuiValue() == "-1");

    pad->SetListData(0, "50 60");
    const std::string stored = pad->GetGuiValue();
    preset->SetListData(0, "store 3");

    // The resync: edit by hand, bang back into the preset.
    pad->SetListData(0, "1 2");
    preset->SetBang(0);
    CHECK(pad->GetGuiValue() == stored);
  }

  TEST_CASE("preset: an empty or out-of-range slot recalls nothing (#564)") {
    YSE::patcher p;
    p.create(2);

    YSE::pHandle* preset = p.CreateObject(YSE::OBJ::G_PRESET, "4");
    YSE::pHandle* pad = p.CreateObject(YSE::OBJ::G_XYSLIDER, "0 127 0 127");
    REQUIRE(preset != nullptr);
    REQUIRE(pad != nullptr);

    pad->SetListData(0, "10 20");
    preset->SetListData(0, "store 1");
    pad->SetListData(0, "30 40");
    const std::string moved = pad->GetGuiValue();

    // Recalling an empty slot does nothing — not even the active marker
    // moves, so it keeps naming a slot that holds something.
    preset->SetIntData(0, 2);
    CHECK(pad->GetGuiValue() == moved);
    CHECK(preset->GetGuiValue() == "1");

    // Out of range, in both directions.
    preset->SetIntData(0, 99);
    preset->SetIntData(0, -1);
    CHECK(pad->GetGuiValue() == moved);
    CHECK(preset->GetGuiValue() == "1");

    // And a store past the bank is refused whole: the active marker stays.
    preset->SetListData(0, "store 99");
    CHECK(preset->GetGuiValue() == "1");
  }

  // ─── participation ──────────────────────────────────────────────────────────

  TEST_CASE("preset: only settable objects participate (#564)") {
    // The rule issue #564 asks for, made observable. `.slider` was the
    // original example here until #846 opted the scalar controls in, so the
    // pre-protocol object is now `.message`: its inlet 0 does take a list,
    // but it never claimed the settable promise, and a preset must leave it
    // alone in both directions.
    YSE::patcher p;
    p.create(2);

    YSE::pHandle* preset = p.CreateObject(YSE::OBJ::G_PRESET);
    YSE::pHandle* pad = p.CreateObject(YSE::OBJ::G_XYSLIDER, "0 127 0 127");
    YSE::pHandle* message = p.CreateObject(YSE::OBJ::G_MESSAGE);
    REQUIRE(preset != nullptr);
    REQUIRE(pad != nullptr);
    REQUIRE(message != nullptr);
    REQUIRE_FALSE(message->GuiValueIsSettable());

    pad->SetListData(0, "10 20");
    message->SetListData(0, "captured never");
    const std::string padState = pad->GetGuiValue();
    const std::string messageState = message->GetGuiValue();

    preset->SetListData(0, "store 0");

    pad->SetListData(0, "90 90");
    message->SetListData(0, "moved since");
    const std::string messageMoved = message->GetGuiValue();
    REQUIRE(messageMoved != messageState);

    preset->SetIntData(0, 0);
    // The settable control is restored; the pre-protocol one is untouched.
    CHECK(pad->GetGuiValue() == padState);
    CHECK(message->GetGuiValue() == messageMoved);
  }

  TEST_CASE("preset: captures and recalls the #846 scalar controls") {
    // The use case issue #846 exists for: a patch built from the patcher's
    // plainest controls — sliders and number boxes first and foremost, Max's
    // own priority for `preset` — stores real presets. Every migrated control
    // in one patch, driven through pHandle the way a host drives it.
    YSE::patcher p;
    p.create(2);

    YSE::pHandle* preset = p.CreateObject(YSE::OBJ::G_PRESET);
    YSE::pHandle* slider = p.CreateObject(YSE::OBJ::G_SLIDER, "");
    YSE::pHandle* intBox = p.CreateObject(YSE::OBJ::G_INT);
    YSE::pHandle* floatBox = p.CreateObject(YSE::OBJ::G_FLOAT);
    YSE::pHandle* dial = p.CreateObject(YSE::OBJ::G_DIAL, "20 20000 4");
    YSE::pHandle* stepper = p.CreateObject(YSE::OBJ::G_INCDEC, "1 0 127");
    YSE::pHandle* toggle = p.CreateObject(YSE::OBJ::G_TOGGLE);
    REQUIRE(preset != nullptr);
    REQUIRE(slider != nullptr);
    REQUIRE(intBox != nullptr);
    REQUIRE(floatBox != nullptr);
    REQUIRE(dial != nullptr);
    REQUIRE(stepper != nullptr);
    REQUIRE(toggle != nullptr);

    slider->SetFloatData(0, 0.25f);
    intBox->SetIntData(0, 42);
    floatBox->SetFloatData(0, 1.5f);
    dial->SetFloatData(0, 0.5f);
    stepper->SetIntData(0, 60);
    toggle->SetIntData(0, 1);

    YSE::pHandle* controls[] = {slider, intBox, floatBox, dial, stepper, toggle};
    std::vector<std::string> stored;
    for (YSE::pHandle* h : controls) {
      REQUIRE(h->GuiValueIsSettable());
      stored.push_back(h->GetGuiValue());
    }

    preset->SetListData(0, "store 0");

    // Move every control off its captured value.
    slider->SetFloatData(0, 0.75f);
    intBox->SetIntData(0, 7);
    floatBox->SetFloatData(0, -2.25f);
    dial->SetFloatData(0, 0.9f);
    stepper->SetIntData(0, 100);
    toggle->SetIntData(0, 0);
    for (int i = 0; i < 6; i++) {
      REQUIRE(controls[i]->GetGuiValue() != stored[i]);
    }

    preset->SetIntData(0, 0);
    for (int i = 0; i < 6; i++) {
      CAPTURE(i);
      CHECK(controls[i]->GetGuiValue() == stored[i]);
    }
  }

  TEST_CASE("preset: .b stays out and is never polled (#846)") {
    // `.b`'s written-down exclusion, both halves. It answers false — a press
    // is an event, not a state a recall could restore — and because
    // participation is checked *before* the value is read, a store never
    // polls it: a pending press survives the store instead of being consumed
    // by it.
    YSE::patcher p;
    p.create(2);

    YSE::pHandle* preset = p.CreateObject(YSE::OBJ::G_PRESET);
    YSE::pHandle* button = p.CreateObject(YSE::OBJ::G_BUTTON);
    REQUIRE(preset != nullptr);
    REQUIRE(button != nullptr);
    CHECK_FALSE(button->GuiValueIsSettable());

    button->SetBang(0);
    preset->SetListData(0, "store 0");

    // The press is still pending: the store did not consume it. This read
    // does — that is `.b`'s contract — and the second read confirms it.
    CHECK(button->GetGuiValue() == "on");
    CHECK(button->GetGuiValue() == "off");
  }

  TEST_CASE("preset: an object with an empty value at store time is left out (#564)") {
    // An empty string is not a message an inlet can take back, so the object
    // is not captured and a recall leaves whatever it holds by then alone.
    YSE::patcher p;
    p.create(2);

    YSE::pHandle* preset = p.CreateObject(YSE::OBJ::G_PRESET);
    YSE::pHandle* text = p.CreateObject(YSE::OBJ::G_TEXTEDIT);
    REQUIRE(preset != nullptr);
    REQUIRE(text != nullptr);
    REQUIRE(text->GetGuiValue().empty());

    preset->SetListData(0, "store 0");
    text->SetListData(0, "typed later");
    preset->SetIntData(0, 0);
    CHECK(text->GetGuiValue() == "typed later");
  }

  TEST_CASE("preset: objects inside a subpatcher participate (#564)") {
    // Nesting is addressing, not storage (issue #545): a preset belongs to
    // the patch, not to one level of it.
    YSE::patcher p;
    p.create(2);

    YSE::pHandle* preset = p.CreateObject(YSE::OBJ::G_PRESET);
    YSE::pHandle* sub = p.CreateObject(YSE::OBJ::PATCHER);
    YSE::pHandle* pad = p.CreateObject(YSE::OBJ::G_XYSLIDER, "0 127 0 127");
    REQUIRE(preset != nullptr);
    REQUIRE(sub != nullptr);
    REQUIRE(pad != nullptr);
    p.SetContainer(pad, sub);

    pad->SetListData(0, "44 55");
    const std::string nested = pad->GetGuiValue();
    preset->SetListData(0, "store 0");
    pad->SetListData(0, "1 1");
    preset->SetIntData(0, 0);
    CHECK(pad->GetGuiValue() == nested);
  }

  TEST_CASE("preset: a captured function round-trips, including an empty one (#564)") {
    // `.function` spells an empty store as the word "clear" — the one string
    // that both round-trips and empties. A preset must carry it like any
    // other state, which is exactly what makes "store, then recall" honest
    // for a control the user has since drawn into.
    YSE::patcher p;
    p.create(2);

    YSE::pHandle* preset = p.CreateObject(YSE::OBJ::G_PRESET);
    YSE::pHandle* fn = p.CreateObject(YSE::OBJ::G_FUNCTION);
    REQUIRE(preset != nullptr);
    REQUIRE(fn != nullptr);

    // Slot 0: an empty function (its bulk read is "clear").
    REQUIRE(fn->GetGuiValue() == "clear");
    preset->SetListData(0, "store 0");

    // Slot 1: a drawn envelope.
    fn->SetListData(0, "0 0");
    fn->SetListData(0, "100 1");
    const std::string drawn = fn->GetGuiValue();
    REQUIRE(drawn != "clear");
    preset->SetListData(0, "store 1");

    preset->SetIntData(0, 0);
    CHECK(fn->GetGuiValue() == "clear");
    preset->SetIntData(0, 1);
    CHECK(fn->GetGuiValue() == drawn);
  }

  // ─── the ID-reuse guard ─────────────────────────────────────────────────────

  TEST_CASE("preset: a recalled entry is skipped when its ID was reused (#564)") {
    // Storage IDs are reused after a delete (issue #733): the smallest free
    // number goes to the next object created. Without the type check a
    // recall would write the dead control's state into whatever inherited
    // its number.
    YSE::patcher p;
    p.create(2);

    YSE::pHandle* preset = p.CreateObject(YSE::OBJ::G_PRESET);
    YSE::pHandle* pad = p.CreateObject(YSE::OBJ::G_XYSLIDER, "0 127 0 127");
    REQUIRE(preset != nullptr);
    REQUIRE(pad != nullptr);
    const unsigned int padID = pad->GetID();

    pad->SetListData(0, "12 34");
    preset->SetListData(0, "store 0");

    p.DeleteObject(pad);
    YSE::pHandle* text = p.CreateObject(YSE::OBJ::G_TEXTEDIT);
    REQUIRE(text != nullptr);
    // The whole point of the case: the newcomer inherited the number.
    REQUIRE(text->GetID() == padID);

    text->SetListData(0, "innocent bystander");
    preset->SetIntData(0, 0);
    CHECK(text->GetGuiValue() == "innocent bystander");
  }

  // ─── clearing ───────────────────────────────────────────────────────────────

  TEST_CASE("preset: clear empties one slot, clearall every slot (#564)") {
    YSE::patcher p;
    p.create(2);

    YSE::pHandle* preset = p.CreateObject(YSE::OBJ::G_PRESET, "4");
    YSE::pHandle* pad = p.CreateObject(YSE::OBJ::G_XYSLIDER, "0 127 0 127");
    REQUIRE(preset != nullptr);
    REQUIRE(pad != nullptr);

    pad->SetListData(0, "10 20");
    preset->SetListData(0, "store 0");
    pad->SetListData(0, "30 40");
    preset->SetListData(0, "store 1");
    const std::string moved = pad->GetGuiValue();

    // Clearing the active slot clears the active marker with it — the number
    // no longer names stored contents.
    CHECK(preset->GetGuiValue() == "1");
    preset->SetListData(0, "clear 1");
    CHECK(preset->GetGuiValue() == "-1");
    preset->SetIntData(0, 1);
    CHECK(pad->GetGuiValue() == moved);

    // Slot 0 still holds its capture.
    preset->SetIntData(0, 0);
    CHECK(pad->GetGuiValue() != moved);

    // Bare `clear` empties the active slot — the parallel of the bang.
    preset->SetListData(0, "clear");
    CHECK(preset->GetGuiValue() == "-1");
    pad->SetListData(0, "30 40");
    preset->SetIntData(0, 0);
    CHECK(pad->GetGuiValue() == moved);

    // And clearall leaves nothing at all.
    pad->SetListData(0, "10 20");
    preset->SetListData(0, "store 2");
    preset->SetListData(0, "store 3");
    preset->SetListData(0, "clearall");
    CHECK(preset->GetGuiValue() == "-1");
    pad->SetListData(0, "30 40");
    preset->SetIntData(0, 2);
    preset->SetIntData(0, 3);
    CHECK(pad->GetGuiValue() == moved);
  }

  // ─── the announcements ──────────────────────────────────────────────────────

  TEST_CASE("preset: outlet 1 announces a store, outlet 0 a recall (#564)") {
    YSE::patcher p;
    p.create(2);

    YSE::pHandle* preset = p.CreateObject(YSE::OBJ::G_PRESET, "8");
    YSE::pHandle* pad = p.CreateObject(YSE::OBJ::G_XYSLIDER, "0 127 0 127");
    YSE::pHandle* recalled = p.CreateObject(YSE::OBJ::G_INT, "");
    YSE::pHandle* stored = p.CreateObject(YSE::OBJ::G_INT);
    REQUIRE(preset != nullptr);
    REQUIRE(pad != nullptr);
    REQUIRE(recalled != nullptr);
    REQUIRE(stored != nullptr);
    p.Connect(preset, 0, recalled, 0);
    p.Connect(preset, 1, stored, 0);

    pad->SetListData(0, "10 20");
    preset->SetListData(0, "store 3");
    CHECK(stored->GetGuiValue() == "3");
    CHECK(recalled->GetGuiValue() == "0"); // untouched default

    preset->SetIntData(0, 3);
    CHECK(recalled->GetGuiValue() == "3");

    // The GUI value is the same number, for the host's row of dots.
    CHECK(preset->GetGuiValue() == "3");
  }

  TEST_CASE("preset: the recall announcement fires after the values land (#564)") {
    // "Announced after the pushes, so whatever it triggers sees the patch
    // already in the preset." Observed through the order log: the recalled
    // pad emits its restored position before the preset announces the slot.
    OrderSink padSink, announceSink;
    patcherImplementation p(1, nullptr);
    YSE::pHandle* preset = p.CreateObject(YSE::OBJ::G_PRESET, "");
    YSE::pHandle* pad = p.CreateObject(YSE::OBJ::G_XYSLIDER, "0 127 0 127");
    REQUIRE(preset != nullptr);
    REQUIRE(pad != nullptr);

    std::vector<char> log;
    padSink.log = &log;
    padSink.tag = 'v';
    announceSink.log = &log;
    announceSink.tag = 'r';
    YSE::pHandle padSinkHandle(&padSink);
    YSE::pHandle announceHandle(&announceSink);
    p.Connect(pad, 0, &padSinkHandle, 0);
    p.Connect(preset, 0, &announceHandle, 0);

    pad->SetListData(0, "10 20");
    preset->SetListData(0, "store 0");
    pad->SetListData(0, "30 40");

    log.clear();
    preset->SetIntData(0, 0);
    REQUIRE(log.size() >= 2);
    CHECK(log.front() == 'v');
    CHECK(log.back() == 'r');
  }

  TEST_CASE("preset: an announcement wired back into the inlet cannot recurse (#564)") {
    // Outlet 1 announces the stored slot as an int, and an int on inlet 0 is
    // a recall: wired around, the re-entrant recall is dropped by the
    // loser-drops guard rather than run over the staging buffer mid-store.
    YSE::patcher p;
    p.create(2);

    YSE::pHandle* preset = p.CreateObject(YSE::OBJ::G_PRESET);
    YSE::pHandle* pad = p.CreateObject(YSE::OBJ::G_XYSLIDER, "0 127 0 127");
    REQUIRE(preset != nullptr);
    REQUIRE(pad != nullptr);
    p.Connect(preset, 1, preset, 0);

    pad->SetListData(0, "10 20");
    const std::string state = pad->GetGuiValue();
    preset->SetListData(0, "store 0");

    // Still sane afterwards: the slot holds the capture and recalls it.
    pad->SetListData(0, "90 90");
    preset->SetIntData(0, 0);
    CHECK(pad->GetGuiValue() == state);
  }

  // ─── the GUI value (#551) ───────────────────────────────────────────────────

  TEST_CASE("preset: the GUI value is the active slot, read-only (#564)") {
    gPreset preset;
    CHECK(preset.GetGuiValue() == "-1");
    // Cell 0 is the active slot; one occupancy cell per slot follows (#1229).
    CHECK(preset.GetGuiValueCount() == (unsigned int)gPreset::DEFAULT_SLOTS + 1u);
    CHECK(preset.GetGuiValueAt(0) == "-1");
    CHECK(preset.GetGuiValueAt(1) == "0");
    CHECK(preset.GetGuiValueAt((unsigned int)gPreset::DEFAULT_SLOTS) == "0");
    CHECK(preset.GetGuiValueAt((unsigned int)gPreset::DEFAULT_SLOTS + 1u).empty());
    // Read-only on purpose: recalling is inlet 0's job, and staying
    // unsettable is also what keeps `.preset` out of its own snapshots.
    CHECK_FALSE(preset.GuiValueIsSettable());
  }

  TEST_CASE("preset: the GUI cells report which slots are stored (#1229)") {
    YSE::patcher p;
    p.create(2);
    YSE::pHandle* preset = p.CreateObject(YSE::OBJ::G_PRESET, "4");
    YSE::pHandle* pad = p.CreateObject(YSE::OBJ::G_XYSLIDER, "0 127 0 127");
    REQUIRE(preset != nullptr);
    REQUIRE(pad != nullptr);

    CHECK(preset->GetGuiValueCount() == 5u);
    CHECK(OccupancyCells(preset) == "0000");

    pad->SetListData(0, "10 20");
    preset->SetListData(0, "store 1");
    preset->SetListData(0, "store 3");
    CHECK(OccupancyCells(preset) == "0101");
    // The bulk read is still the active slot alone, and cell 0 matches it.
    CHECK(preset->GetGuiValue() == "3");
    CHECK(preset->GetGuiValueAt(0) == "3");

    // The case the issue names: clearing a slot that is *not* the active one
    // moves no active marker, and only the occupancy cell shows it.
    preset->SetListData(0, "clear 1");
    CHECK(preset->GetGuiValue() == "3");
    CHECK(OccupancyCells(preset) == "0001");

    // Bare `clear` empties the active slot.
    preset->SetListData(0, "clear");
    CHECK(OccupancyCells(preset) == "0000");

    preset->SetListData(0, "store 0");
    preset->SetListData(0, "store 2");
    CHECK(OccupancyCells(preset) == "1010");
    preset->SetListData(0, "clearall");
    CHECK(OccupancyCells(preset) == "0000");

    // Recall changes the active marker, never occupancy.
    preset->SetListData(0, "store 2");
    preset->SetIntData(0, 2);
    CHECK(OccupancyCells(preset) == "0010");
  }

  TEST_CASE("preset: a store with nothing to capture reads as empty (#1229)") {
    // No settable object in the patch: the slot holds nothing, a recall of it
    // does nothing, so its dot must not draw as stored.
    YSE::patcher p;
    p.create(2);
    YSE::pHandle* preset = p.CreateObject(YSE::OBJ::G_PRESET, "2");
    REQUIRE(preset != nullptr);
    preset->SetListData(0, "store 0");
    CHECK(OccupancyCells(preset) == "00");
  }

  TEST_CASE("preset: occupancy cells survive a DumpJSON / ParseJSON round trip (#1229)") {
    YSE::patcher src;
    src.create(2);
    YSE::pHandle* preset = src.CreateObject(YSE::OBJ::G_PRESET, "6");
    YSE::pHandle* pad = src.CreateObject(YSE::OBJ::G_XYSLIDER, "0 127 0 127");
    REQUIRE(preset != nullptr);
    REQUIRE(pad != nullptr);
    pad->SetListData(0, "12 34");
    preset->SetListData(0, "store 4");
    preset->SetListData(0, "store 1");
    REQUIRE(OccupancyCells(preset) == "010010");

    YSE::patcher loaded;
    loaded.create(2);
    loaded.ParseJSON(src.DumpJSON());
    YSE::pHandle* loadedPreset = nullptr;
    for (unsigned int i = 0; i < loaded.Objects(); i++) {
      YSE::pHandle* h = loaded.GetHandleFromList(i);
      if (h != nullptr && std::string(h->Type()) == ".preset") loadedPreset = h;
    }
    if (loadedPreset == nullptr) {
      FAIL("loaded patch is missing the preset");
      return;
    }
    CHECK(loadedPreset->GetGuiValue() == "1");
    CHECK(OccupancyCells(loadedPreset) == "010010");
  }

  TEST_CASE("preset: occupancy polls race stores and clears cleanly (#1229)") {
    // The GUI read is polled from the host thread while the control thread
    // stores and clears; every cell read must answer "0" or "1", never "" —
    // the flags are atomics, not reads under the slot guard.
    YSE::patcher p;
    p.create(2);
    YSE::pHandle* preset = p.CreateObject(YSE::OBJ::G_PRESET, "8");
    YSE::pHandle* pad = p.CreateObject(YSE::OBJ::G_XYSLIDER, "0 127 0 127");
    REQUIRE(preset != nullptr);
    REQUIRE(pad != nullptr);

    std::atomic<bool> stop{false};
    std::atomic<int> bad{0};
    std::thread host([&] {
      while (!stop.load()) {
        for (unsigned int i = 1; i <= 8; i++) {
          const std::string cell = preset->GetGuiValueAt(i);
          if (cell != "0" && cell != "1") bad.fetch_add(1);
        }
      }
    });
    for (int round = 0; round < 300; round++) {
      preset->SetListData(0, "store " + std::to_string(round % 8));
      if (round % 3 == 0) preset->SetListData(0, "clear " + std::to_string((round + 4) % 8));
    }
    stop.store(true);
    host.join();
    CHECK(bad.load() == 0);
  }

  // ─── persistence ────────────────────────────────────────────────────────────

  TEST_CASE("preset: params and slots survive a DumpJSON / ParseJSON round trip (#564)") {
    YSE::patcher src;
    src.create(2);
    YSE::pHandle* preset = src.CreateObject(YSE::OBJ::G_PRESET, "8");
    YSE::pHandle* pad = src.CreateObject(YSE::OBJ::G_XYSLIDER, "0 127 0 127");
    REQUIRE(preset != nullptr);
    REQUIRE(pad != nullptr);

    pad->SetListData(0, "12 34");
    const std::string padState = pad->GetGuiValue();
    preset->SetListData(0, "store 5");

    const std::string json = src.DumpJSON();
    CHECK(json.find(".preset") != std::string::npos);

    YSE::patcher loaded;
    loaded.create(2);
    loaded.ParseJSON(json);
    REQUIRE(loaded.Objects() == 2);

    YSE::pHandle* loadedPreset = nullptr;
    YSE::pHandle* loadedPad = nullptr;
    for (unsigned int i = 0; i < loaded.Objects(); i++) {
      YSE::pHandle* h = loaded.GetHandleFromList(i);
      REQUIRE(h != nullptr);
      if (std::string(h->Type()) == ".preset") loadedPreset = h;
      if (std::string(h->Type()) == ".xyslider") loadedPad = h;
    }
    // Spelled as a guard rather than a bare REQUIRE so the static analyzer
    // can see the null paths end here too.
    if (loadedPreset == nullptr || loadedPad == nullptr) {
      FAIL("loaded patch is missing an object");
      return;
    }

    // The parameter is a parameter.
    CHECK(loadedPreset->GetParams() == "8");
    // The active marker rides along, but loading does *not* recall: the pad
    // comes back at its defaults until something asks. A patch that wants to
    // come up in a slot wires `.loadbang` into the inlet.
    CHECK(loadedPreset->GetGuiValue() == "5");
    REQUIRE(loadedPad->GetGuiValue() != padState);

    loadedPreset->SetIntData(0, 5);
    CHECK(loadedPad->GetGuiValue() == padState);
  }

  TEST_CASE("preset: slots survive the round trip through sparse IDs (#564)") {
    // The regression the rank spelling exists for. A delete leaves the live
    // IDs sparse ({0, 1, 3} here); ParseJSON renumbers loaded objects densely
    // in stored-ID order, so a raw ID in the state would point one object
    // over after the load. An entry names its object by rank instead — the
    // dump's own record order — which is exactly the fresh numbering.
    YSE::patcher src;
    src.create(2);
    YSE::pHandle* preset = src.CreateObject(YSE::OBJ::G_PRESET);
    YSE::pHandle* padA = src.CreateObject(YSE::OBJ::G_XYSLIDER, "0 127 0 127");
    YSE::pHandle* padB = src.CreateObject(YSE::OBJ::G_XYSLIDER, "0 127 0 127");
    YSE::pHandle* padC = src.CreateObject(YSE::OBJ::G_XYSLIDER, "0 127 0 127");
    REQUIRE(preset != nullptr);
    REQUIRE(padA != nullptr);
    REQUIRE(padB != nullptr);
    REQUIRE(padC != nullptr);

    padA->SetListData(0, "1 2");
    padC->SetListData(0, "5 6");
    const std::string stateA = padA->GetGuiValue();
    const std::string stateC = padC->GetGuiValue();

    // Delete the middle pad *before* the store, leaving IDs {0, 1, 3}.
    src.DeleteObject(padB);
    preset->SetListData(0, "store 2");

    const std::string json = src.DumpJSON();

    YSE::patcher loaded;
    loaded.create(2);
    loaded.ParseJSON(json);
    REQUIRE(loaded.Objects() == 3);

    YSE::pHandle* loadedPreset = nullptr;
    std::vector<YSE::pHandle*> loadedPads;
    for (unsigned int i = 0; i < loaded.Objects(); i++) {
      YSE::pHandle* h = loaded.GetHandleFromList(i);
      REQUIRE(h != nullptr);
      if (std::string(h->Type()) == ".preset") loadedPreset = h;
      if (std::string(h->Type()) == ".xyslider") loadedPads.push_back(h);
    }
    REQUIRE(loadedPads.size() == 2);
    // A guard rather than a bare REQUIRE, for the analyzer — see above.
    if (loadedPreset == nullptr) {
      FAIL("loaded patch is missing the preset");
      return;
    }

    loadedPreset->SetIntData(0, 2);
    // Both pads restored to their own state — neither swapped nor skipped.
    // Identify them by the restored values: A was (1,2), C was (5,6).
    bool foundA = false;
    bool foundC = false;
    for (YSE::pHandle* h : loadedPads) {
      if (h->GetGuiValue() == stateA) foundA = true;
      if (h->GetGuiValue() == stateC) foundC = true;
    }
    CHECK(foundA);
    CHECK(foundC);
  }

  TEST_CASE("preset: an untouched object serialises without a state key (#564)") {
    // The DumpState hook is unconditional, but an untouched object writes
    // nothing — its serialised form is byte for byte what it would be
    // without the hook.
    YSE::patcher p;
    p.create(2);
    REQUIRE(p.CreateObject(YSE::OBJ::G_PRESET) != nullptr);
    const std::string json = p.DumpJSON();
    CHECK(json.find("\"state\"") == std::string::npos);
  }

  TEST_CASE("preset: RestoreState clamps what a hand-edited file may hold (#564)") {
    // Driven directly, the way ParseJSON drives it on a freshly built object.
    gPreset preset;
    preset.SetParams("4");

    nlohmann::json state;
    state["active"] = 99; // outside the bank: names nothing
    nlohmann::json slotJson;
    slotJson["slot"] = 2;
    nlohmann::json entry;
    entry["object"] = 0;
    entry["type"] = ".xyslider";
    entry["value"] = "1 2";
    slotJson["objects"].push_back(entry);
    state["slots"].push_back(slotJson);

    nlohmann::json outOfRange;
    outOfRange["slot"] = 7; // outside the bank: dropped per slot
    outOfRange["objects"].push_back(entry);
    state["slots"].push_back(outOfRange);

    preset.RestoreState(state);
    CHECK(preset.ActiveSlot() == -1);
    CHECK(preset.SlotEntryCount(2) == 1);
    CHECK(preset.SlotEntryCount(7) == 0);
  }

  // ─── the thread contract ────────────────────────────────────────────────────

  TEST_CASE("preset: a message on the audio callback is handed off and lands (#952)") {
    // `.delay`'s deferred bang drains at the top of Calculate — T_GUI tag,
    // physically the audio callback (issue #690). Store walks the patch under
    // its mutex and recall runs whole subgraphs, none of which may run there
    // — so the preset hands the bang to the timer thread, which recalls it a
    // tick later. Until #952 this bang was dropped whole, silently.
    patcherImplementation p(1, nullptr);
    YSE::pHandle* preset = p.CreateObject(YSE::OBJ::G_PRESET, "");
    YSE::pHandle* pad = p.CreateObject(YSE::OBJ::G_XYSLIDER, "0 127 0 127");
    YSE::pHandle* delay = p.CreateObject(YSE::OBJ::G_DELAY, "0");
    REQUIRE(preset != nullptr);
    REQUIRE(pad != nullptr);
    REQUIRE(delay != nullptr);
    p.Connect(delay, 0, preset, 0);

    pad->SetListData(0, "5 5");
    const std::string stored = pad->GetGuiValue();
    preset->SetListData(0, "store 0");
    pad->SetListData(0, "9 9");
    REQUIRE(pad->GetGuiValue() != stored);

    // The deferred route: armed on the control thread, delivered inside
    // Calculate. The bang reaches the preset on the callback.
    delay->SetBang(0);
    p.Calculate(YSE::T_DSP);
    p.Calculate(YSE::T_DSP);
    CHECK(WaitFor([&] { return pad->GetGuiValue() == stored; }));
  }

  TEST_CASE("preset: a MIDI program change recalls a preset (#952)") {
#if YSE_ENABLE_MIDI_DEVICE
    // Max's classic "program change recalls a preset": `.pgmin` drains the
    // MIDI input hub inside the render pass, so its program number reaches
    // the preset on the audio callback. Driven end to end — the hub's own
    // Deliver (the RtMidi callback's entry point), a real Calculate block, a
    // real cord.
    patcherImplementation p(1, nullptr);
    YSE::pHandle* preset = p.CreateObject(YSE::OBJ::G_PRESET, "8");
    YSE::pHandle* pgmin = p.CreateObject(YSE::OBJ::M_PGMIN, "7");
    YSE::pHandle* slider = p.CreateObject(YSE::OBJ::G_SLIDER, "");
    YSE::pHandle* recalled = p.CreateObject(YSE::OBJ::G_INT, "");
    REQUIRE(preset != nullptr);
    REQUIRE(pgmin != nullptr);
    REQUIRE(slider != nullptr);
    REQUIRE(recalled != nullptr);
    p.Connect(pgmin, 0, preset, 0);
    p.Connect(preset, 0, recalled, 0);

    slider->SetFloatData(0, 0.25f);
    const std::string stored = slider->GetGuiValue();
    preset->SetListData(0, "store 3");
    slider->SetFloatData(0, 0.75f);
    REQUIRE(slider->GetGuiValue() != stored);

    // Wire program 2 on port 7: `.pgmin` reports it as 3, the numbering the
    // hardware displays.
    const unsigned char programChange[] = {0xC0, 2};
    YSE::MIDI::InHub().Deliver(7, programChange, sizeof(programChange));
    p.Calculate(YSE::T_DSP);

    CHECK(WaitFor([&] { return slider->GetGuiValue() == stored; }));
    // And the announcement came after the values, off the callback.
    CHECK(WaitFor([&] { return recalled->GetGuiValue() == "3"; }));
#else
    MESSAGE("MIDI device layer disabled; .pgmin does not exist in this build");
#endif
  }

  TEST_CASE("preset: host PassData into a .r feeding the preset recalls it (#952)") {
    // The other audio-callback route the issue names: PassData enqueues on the
    // #225 value queue, which drains at the top of Calculate, so the `.r` fans
    // its value into the preset on the callback.
    TestHelpers::RenderedPatcher p(1);
    YSE::pHandle* preset = p.CreateObject(YSE::OBJ::G_PRESET, "8");
    YSE::pHandle* receive = p.CreateObject(YSE::OBJ::G_RECEIVE, "presets");
    YSE::pHandle* pad = p.CreateObject(YSE::OBJ::G_XYSLIDER, "0 127 0 127");
    REQUIRE(preset != nullptr);
    REQUIRE(receive != nullptr);
    REQUIRE(pad != nullptr);
    p.Connect(receive, 0, preset, 0);

    pad->SetListData(0, "12 34");
    const std::string first = pad->GetGuiValue();
    preset->SetListData(0, "store 3");
    pad->SetListData(0, "56 78");
    const std::string second = pad->GetGuiValue();
    preset->SetListData(0, "store 4");

    // An int recalls.
    REQUIRE(p.PassData(3, "presets", YSE::T_GUI));
    p.Calculate(YSE::T_DSP);
    CHECK(WaitFor([&] { return pad->GetGuiValue() == first; }));

    // And the command spelling survives the hand-off, parsed on the callback.
    REQUIRE(p.PassData(std::string("recall 4"), "presets", YSE::T_GUI));
    p.Calculate(YSE::T_DSP);
    CHECK(WaitFor([&] { return pad->GetGuiValue() == second; }));
  }

  TEST_CASE("preset: handed-off operations run in arrival order (#952)") {
    // A store and a bang in one block: the bang reads the active slot when it
    // runs, so it recalls the slot the store just made active rather than
    // whatever was active when the block started. Driven through `.r` so both
    // messages physically arrive on the callback in one drain.
    TestHelpers::RenderedPatcher p(1);
    YSE::pHandle* preset = p.CreateObject(YSE::OBJ::G_PRESET, "8");
    YSE::pHandle* receive = p.CreateObject(YSE::OBJ::G_RECEIVE, "presets");
    YSE::pHandle* pad = p.CreateObject(YSE::OBJ::G_XYSLIDER, "0 127 0 127");
    REQUIRE(preset != nullptr);
    REQUIRE(receive != nullptr);
    REQUIRE(pad != nullptr);
    p.Connect(receive, 0, preset, 0);

    pad->SetListData(0, "1 1");
    preset->SetListData(0, "store 0"); // slot 0 active
    pad->SetListData(0, "20 30");
    const std::string captured = pad->GetGuiValue();

    YSE::pHandle* recalled = p.CreateObject(YSE::OBJ::G_INT, "");
    REQUIRE(recalled != nullptr);
    p.Connect(preset, 0, recalled, 0);

    REQUIRE(p.PassData(std::string("store 5"), "presets", YSE::T_GUI));
    REQUIRE(p.PassBang("presets", YSE::T_GUI));
    p.Calculate(YSE::T_DSP);

    // Read at arrival, the bang would have recalled slot 0 and moved the pad
    // back to "1 1". Read when it runs, it recalls slot 5 — the capture.
    CHECK(WaitFor([&] { return recalled->GetGuiValue() == "5"; }));
    CHECK(preset->GetGuiValue() == "5");
    CHECK(pad->GetGuiValue() == captured);
  }

  TEST_CASE("preset: deleting a preset with a hand-off pending is safe (#952)") {
    // Teardown stops the timer with the blocking handshake and a queued
    // operation is discarded, not run into a patch being taken apart. The
    // observable here is that nothing detonates (the sanitizer build is the
    // real judge) and the patch is still usable afterwards.
    TestHelpers::RenderedPatcher p(1);
    YSE::pHandle* preset = p.CreateObject(YSE::OBJ::G_PRESET, "8");
    YSE::pHandle* receive = p.CreateObject(YSE::OBJ::G_RECEIVE, "presets");
    YSE::pHandle* pad = p.CreateObject(YSE::OBJ::G_XYSLIDER, "0 127 0 127");
    REQUIRE(preset != nullptr);
    REQUIRE(receive != nullptr);
    REQUIRE(pad != nullptr);
    p.Connect(receive, 0, preset, 0);

    pad->SetListData(0, "1 2");
    preset->SetListData(0, "store 0");
    for (int i = 0; i < 8; i++) {
      REQUIRE(p.PassData(0, "presets", YSE::T_GUI));
      p.Calculate(YSE::T_DSP);
    }
    p.DeleteObject(preset);
    // Whatever was still queued at the delete never runs: the pad keeps what
    // it is given afterwards, however long the timer is left to fire.
    pad->SetListData(0, "3 4");
    const std::string after = pad->GetGuiValue();
    p.Calculate(YSE::T_DSP);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(pad->GetGuiValue() == after);
  }

  TEST_CASE("preset: a target deleted mid-recall stays allocated until the recall is done (#961)") {
    // The issue's interleaving, held open deterministically. The recall runs
    // on its own thread and parks inside the push into `pad` — the pad's
    // outlet feeds a GateSink, so the recall is stopped *between* the lookup
    // and the end of the use. The test thread then deletes the pad and runs
    // the audio epoch far past the reclaimer's +2 grace. Before #961 the pad
    // was freed right there, with the recall still inside its handler: the
    // recall resumed into freed memory (a crash natively, a
    // heap-use-after-free under ASan). Now the recall holds an objectPin from
    // before its first lookup, so the pad is parked until the recall returns.
    //
    // A freed object hands its graph ids back to the free-list (issue #364),
    // so FreeIdCount() is the observable: 0 while the pad is still parked,
    // non-zero once it has really been freed. `keep` / `other` stay live, so
    // the id space is never compacted away under the check, and they give the
    // pump an edit to make.
    TestHelpers::GateSink gate; // before the patcher: outlives it
    YSE::pHandle gateHandle(&gate);
    patcherImplementation p(1, nullptr);
    YSE::pHandle* preset = p.CreateObject(YSE::OBJ::G_PRESET, "4");
    YSE::pHandle* pad = p.CreateObject(YSE::OBJ::G_SLIDER, "");
    REQUIRE(preset != nullptr);
    REQUIRE(pad != nullptr);
    pad->SetFloatData(0, 0.5f);
    preset->SetListData(0, "store 0"); // the slot holds the pad alone
    REQUIRE(preset->GetGuiValue() == "0");
    p.Connect(pad, 0, &gateHandle, 0);

    YSE::pHandle* keep = p.CreateObject(YSE::OBJ::G_SLIDER, "");
    YSE::pHandle* other = p.CreateObject(YSE::OBJ::G_SLIDER, "");
    REQUIRE(keep != nullptr);
    REQUIRE(other != nullptr);
    REQUIRE(p.FreeIdCount() == 0);

    // One edit plus three blocks per round: the edit re-arms the reclaimer
    // and retires a graph, the blocks carry the epoch past the +2 grace.
    bool wired = false;
    const auto churn = [&] {
      if (wired) {
        p.Disconnect(keep, 0, other, 0);
      } else {
        p.Connect(keep, 0, other, 0);
      }
      wired = !wired;
      p.Calculate(YSE::T_DSP);
      p.Calculate(YSE::T_DSP);
      p.Calculate(YSE::T_DSP);
    };

    std::thread recaller([&] { preset->SetIntData(0, 0); });
    REQUIRE(gate.WaitEntered());

    p.DeleteObject(pad);
    // The recall is parked inside a send, and a control-thread send's pin
    // holds retired graphs back too (issue #963), so nothing drains while it
    // waits: run the epoch far past the grace for a fixed number of rounds and
    // check the pad is still allocated.
    for (int i = 0; i < 50; i++) {
      churn();
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(p.PendingRetired() >= 1);
    CHECK(p.FreeIdCount() == 0);

    // The recall finishes inside the pad's handler and announces the slot.
    gate.Release();
    recaller.join();
    CHECK(preset->GetGuiValue() == "0");

    // The pin is gone: the next passes free the pad and its ids come back.
    CHECK(TestHelpers::pacedPump(
        2000, [&] { return p.FreeIdCount() > 0 && p.PendingRetired() <= 1; }, churn));
    CHECK(p.FreeIdCount() > 0);
  }

  TEST_CASE("preset: a standalone object trusts the tag and hands T_DSP off (#564, #952)") {
    // A standalone object has no patcher to ask, so the tag is the only
    // answer — and the conservative one, since this object's work must never
    // run on the callback. There is no patch to capture standalone, so the
    // handed-off store and recalls do nothing: the observable here is that
    // nothing detonates and nothing becomes active.
    gPreset preset;
    std::string storeMsg = "store 0";
    preset.GetInlet(0)->SetList(storeMsg, YSE::T_DSP);
    preset.GetInlet(0)->SetInt(0, YSE::T_DSP);
    preset.GetInlet(0)->SetFloat(0.f, YSE::T_DSP);
    preset.GetInlet(0)->SetBang(YSE::T_DSP);
    CHECK(preset.DeferredDropped() == 0u);
    CHECK(preset.ActiveSlot() == -1);
  }

  TEST_CASE("preset: the audio-callback hand-off allocates nothing (#564, #952)") {
    // The hand-off is what makes "entries are allocated at store time"
    // RT-safe: a message that arrives on the audio callback is parsed in
    // place and queued for the timer thread — no allocation, no lock. Probed
    // on the standalone tag route, where the whole dispatch runs on this
    // thread; the timer thread's own work is not on this thread's count.
    gPreset preset;
    std::string storeMsg = "store 0";
    std::string clearMsg = "clearall";
    // Warm the dispatch machinery through the control-tag route first.
    preset.GetInlet(0)->SetBang(YSE::T_GUI);

    int count = -1;
    {
      TestHelpers::ProbeScope probe;
      preset.GetInlet(0)->SetList(storeMsg, YSE::T_DSP);
      preset.GetInlet(0)->SetList(clearMsg, YSE::T_DSP);
      preset.GetInlet(0)->SetInt(3, YSE::T_DSP);
      preset.GetInlet(0)->SetFloat(3.f, YSE::T_DSP);
      preset.GetInlet(0)->SetBang(YSE::T_DSP);
      count = TestHelpers::g_alloc_count.load();
    }
    CHECK(count == 0);
  }

  // ─── documentation ──────────────────────────────────────────────────────────
  // test_doc_coverage.cpp already asserts non-empty docs for every registered
  // object; this pins the category and the parameter, which is what a binding
  // generator and a saved patch both key on.

  TEST_CASE("preset: documents itself as GUI with one slots param (#564)") {
    std::unique_ptr<YSE::PATCHER::pObject> obj(Register().Get(YSE::OBJ::G_PRESET));
    REQUIRE(obj != nullptr);
    CHECK(obj->GetCategory() == YSE::PATCHER::pCategory::GUI);
    CHECK(obj->NumInputs() == 1);
    CHECK(obj->NumOutputs() == 2);

    const auto& docs = obj->GetParamDocs();
    REQUIRE(docs.size() == 1);
    CHECK(docs[0].name == "slots");
    CHECK(docs[0].defaultValue == "32");
  }

} // TEST_SUITE("patcher")
