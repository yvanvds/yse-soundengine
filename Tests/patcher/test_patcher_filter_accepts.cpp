// Tests for issue #1357: a filter object's inlets report the types they
// take. A host gates the cords a user draws on these reports, so an inlet
// that takes lists and words but reports only a signal (the left inlets of
// ~cascade and ~biquad), or reports nothing (~cascade's coefficient inlet),
// cannot be wired in an editor although the engine takes what arrives there.
// The host's view of the same reports is checked in test_c_api_metadata.cpp.
// Issue #1365 found the same mismatch outside FILTER: the left inlets of
// ~comb ~teeth ~delay ~fzero ~spectroscope reported only a signal and those
// of ~buffer ~polybuffer ~sflist nothing at all. Issue #1367: the other
// inlets of ~comb ~teeth ~delay and of thirteen filter objects document the
// left inlet's lists and words but reported only a signal and numbers.
// Issue #1370: ~thresh documents a list on all three inlets but reported
// none, and passed both guards above (its left inlet reports numbers, and
// neither it nor the others reported LIST). The rest of #1370: the inlets
// of a word-message object that document its words ('clear', 'size <n>')
// report LIST too, as a word message arrives as a list from `.pack` or a host.
// Issue #1382: the list handler #1357 added sent a one-number list to the
// object's messages instead of the inlet's number handler, on every inlet
// that also takes numbers (~thresh, ~biquad, ~comb, ...).
// Issue #1386: the number inlets of ~sine ~bp ~lp ~hp ~vcf took a float and
// dropped an int, the kind a message box, `.in`, `.i` or `.route` sends.

#include <doctest/doctest.h>
#include <cctype>
#include <cmath>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>
#include "patcher/pRegistry.h"
#include "patcher/pHandle.hpp"
#include "patcher/patcherImplementation.h"
#include "headers/constants.hpp"
#include "support/audio_helpers.hpp"
#include "rendered_patcher.hpp"
#include "sinks.hpp"

using TestHelpers::BufferSink;
using YSE::DSP::buffer;
using YSE::PATCHER::IT_BANG;
using YSE::PATCHER::IT_BUFFER;
using YSE::PATCHER::IT_FLOAT;
using YSE::PATCHER::IT_INT;
using YSE::PATCHER::IT_LIST;
using YSE::PATCHER::pObject;

namespace {
  constexpr unsigned int N = YSE::STANDARD_BUFFERSIZE;

  std::unique_ptr<pObject> Make(const char* type) {
    return std::unique_ptr<pObject>(YSE::PATCHER::Register().Get(type));
  }

  unsigned int Accepts(const char* type, int inlet) {
    auto obj = Make(type);
    REQUIRE(obj != nullptr);
    REQUIRE(inlet < obj->NumInputs());
    return obj->GetInlet(inlet)->GetAcceptedTypes();
  }

  // Whether an inlet's doc says it takes a list: "a list" or "same list" as
  // whole words, in any case ("A list of two numbers ...", "Takes the same
  // list as the left inlet"). Other uses of the word ("the next lists start
  // at", "sends the list") name a list the inlet does not take.
  bool NamesAList(std::string_view doc) {
    std::string text(doc);
    for (char& c : text)
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    const auto isWordChar = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0; };
    for (const std::string_view phrase :
         {std::string_view("a list"), std::string_view("same list")}) {
      for (std::size_t at = text.find(phrase); at != std::string::npos;
           at = text.find(phrase, at + 1)) {
        const std::size_t end = at + phrase.size();
        if ((at == 0 || !isWordChar(text[at - 1])) &&
            (end == text.size() || !isWordChar(text[end])))
          return true;
      }
    }
    return false;
  }

  // Whether an inlet's doc names a word message it takes: a quoted word
  // ('clear', 'size <n>'), an unquoted word with an argument (threshold <dB>,
  // set <name>), or the words or messages of another inlet ("Takes the same
  // words as the left inlet", "the attribute messages"). A possessive
  // ("~fftin's outlet") is not a quote.
  bool NamesAWord(std::string_view doc) {
    const auto isLower = [](char c) { return std::islower(static_cast<unsigned char>(c)) != 0; };
    const auto isWordChar = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0; };
    for (std::size_t at = 0; at + 1 < doc.size(); ++at) {
      if (doc[at] == '\'' && (at == 0 || !isWordChar(doc[at - 1])) && isLower(doc[at + 1]))
        return true;
      if (doc[at] == ' ' && doc[at + 1] == '<' && at > 0 && isLower(doc[at - 1])) return true;
    }
    for (const std::string_view word : {std::string_view("words"), std::string_view("messages")}) {
      for (std::size_t at = doc.find(word); at != std::string_view::npos;
           at = doc.find(word, at + 1)) {
        const std::size_t end = at + word.size();
        if ((at == 0 || !isWordChar(doc[at - 1])) && (end == doc.size() || !isWordChar(doc[end])))
          return true;
      }
    }
    return false;
  }

  // The first sample outlet 0 of `obj` sends in one block, its inlets
  // unconnected.
  float FirstSample(pObject& obj) {
    BufferSink sink;
    obj.ConnectOutlet(sink.GetInlet(0), 0);
    sink.ConnectInlet(obj.GetOutlet(0), 0);
    obj.ResetDSP();
    obj.Calculate(YSE::T_DSP);
    REQUIRE(sink.received != nullptr);
    return sink.received->getPtr()[0];
  }

  // A test signal: two sines, one low and one high.
  void Fill(buffer& b, unsigned int start) {
    for (unsigned int i = 0; i < b.getLength(); ++i) {
      const auto n = static_cast<float>(start + i);
      b.getPtr()[i] = std::sin(n * 0.01f) + 0.5f * std::sin(n * 2.1f);
    }
  }

  // What outlet 0 of a fresh `type` sends over a few blocks of the test
  // signal, after `value` arrived on `inlet` (none when negative) as a float,
  // or as an int when `asInt`; or, when `list` is set, after that list did.
  std::vector<float> Render(const char* type, int inlet, int value, bool asInt,
                            const char* list = nullptr) {
    auto obj = Make(type);
    REQUIRE(obj != nullptr);
    BufferSink sink;
    obj->ConnectOutlet(sink.GetInlet(0), 0);
    sink.ConnectInlet(obj->GetOutlet(0), 0);
    if (inlet >= 0) {
      if (list != nullptr)
        obj->GetInlet(inlet)->SetList(list, YSE::T_GUI);
      else if (asInt)
        obj->GetInlet(inlet)->SetInt(value, YSE::T_GUI);
      else
        obj->GetInlet(inlet)->SetFloat(static_cast<float>(value), YSE::T_GUI);
    }
    std::vector<float> sent;
    buffer in(N);
    for (unsigned int block = 0; block < 4; ++block) {
      obj->ResetDSP(); // as the patcher does before every block
      Fill(in, block * N);
      obj->GetInlet(0)->SetBuffer(&in, YSE::T_GUI);
      obj->Calculate(YSE::T_DSP);
      REQUIRE(sink.received != nullptr);
      sent.insert(sent.end(), sink.received->getPtr(), sink.received->getPtr() + N);
    }
    return sent;
  }

  // What outlet 0 of a fresh `type` sends over a few blocks of the test
  // signal, after `send` delivered something to `inlet`.
  std::vector<float> RenderAfter(const char* type, int inlet,
                                 const std::function<void(YSE::PATCHER::inlet&)>& send) {
    auto obj = Make(type);
    REQUIRE(obj != nullptr);
    REQUIRE(inlet < obj->NumInputs());
    BufferSink sink;
    obj->ConnectOutlet(sink.GetInlet(0), 0);
    sink.ConnectInlet(obj->GetOutlet(0), 0);
    send(*obj->GetInlet(inlet));
    std::vector<float> sent;
    buffer in(N);
    for (unsigned int block = 0; block < 4; ++block) {
      obj->ResetDSP(); // as the patcher does before every block
      Fill(in, block * N);
      obj->GetInlet(0)->SetBuffer(&in, YSE::T_GUI);
      obj->Calculate(YSE::T_DSP);
      REQUIRE(sink.received != nullptr);
      sent.insert(sent.end(), sink.received->getPtr(), sink.received->getPtr() + N);
    }
    return sent;
  }

  // Bit for bit, so that two renders that both blow up to NaN compare equal.
  bool Same(const std::vector<float>& a, const std::vector<float>& b) {
    return a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size() * sizeof(float)) == 0;
  }

  // The inlets REG_MESSAGE_LIST_IN marks that also take a float and an int
  // (issue #1382): every one #1357, #1365, #1367 and #1370 gave a list.
  struct NumberInlets {
    const char* type;
    std::vector<int> inlets;
  };
  const std::vector<NumberInlets>& MessageListNumberInlets() {
    static const std::vector<NumberInlets> all = {
        {"~thresh", {0, 1, 2}},
        {"~comb", {1, 2, 3, 4}},
        {"~teeth", {1, 2, 3, 4, 5}},
        {"~delay", {0, 1}},
        {"~biquad", {1, 2, 3, 4, 5}},
        {"~allpass", {1, 2}},
        {"~cross", {0, 1}},
        {"~deltaclip", {0, 1, 2}},
        {"~filtercoeff", {0, 1, 2}},
        {"~freqshift", {1}},
        {"~lores", {1, 2}},
        {"~onepole", {1}},
        {"~phaseshift", {0, 1, 2}},
        {"~rampsmooth", {0, 1, 2}},
        {"~reson", {1, 2, 3}},
        {"~slide", {0, 1, 2}},
        {"~svf", {1, 2}},
        {"~vafilter", {1, 2, 3}},
        {"~saturate", {1, 2}},
        {"~wavetable", {0, 1, 2, 3}},
    };
    return all;
  }
} // namespace

TEST_SUITE("patcher") {

  TEST_CASE("filter inlets: ~cascade and ~biquad take lists where they report a list (#1357)") {
    // The coefficient lists from .filterdesign, ~filtergraph and ~zplane go
    // into ~cascade's right inlet; a message box's 'clear' or list into either
    // left inlet.
    CHECK(Accepts("~cascade", 1) == IT_LIST);
    CHECK(Accepts("~cascade", 0) == (IT_BUFFER | IT_LIST));
    CHECK(Accepts("~biquad", 0) == (IT_BUFFER | IT_LIST));
    // The coefficient inlets: a number or a signal, and the left inlet's
    // words and lists (#1367).
    for (int i = 1; i <= 5; ++i) {
      CAPTURE(i);
      CHECK(Accepts("~biquad", i) == (IT_BUFFER | IT_FLOAT | IT_INT | IT_LIST));
    }
  }

  TEST_CASE("filter inlets: every inlet of a filter object that takes messages reports more "
            "than a signal, and the left one a list (#1357)") {
    unsigned int checked = 0;
    for (const auto& name : YSE::PATCHER::Register().AllNames()) {
      auto obj = Make(name.c_str());
      REQUIRE(obj != nullptr);
      if (obj->GetCategory() != YSE::PATCHER::pCategory::FILTER || !obj->HandlesMessages())
        continue;
      CAPTURE(name);
      ++checked;
      REQUIRE(obj->NumInputs() > 0);
      CHECK((obj->GetInlet(0)->GetAcceptedTypes() & IT_LIST) != 0);
      for (int i = 0; i < obj->NumInputs(); ++i) {
        CAPTURE(i);
        CHECK((obj->GetInlet(i)->GetAcceptedTypes() & ~static_cast<unsigned int>(IT_BUFFER)) != 0);
      }
    }
    // ~allpass, ~biquad, ~cascade, ~cross, ... : the walk found them.
    CHECK(checked >= 16);
  }

  TEST_CASE("filter inlets: a number on the left inlet sets what one on inlet 1 sets (#1357)") {
    // Each documents 'a number ... sets the numbers the other inlets read' on
    // its left inlet. A typed number there was dropped: only a message box's
    // text reached the object.
    TestHelpers::ScopedSampleRate rate(48000);
    struct Case {
      const char* type;
      int value;
    };
    const Case cases[] = {
        {"~cross", 300}, // cutoff, 1000 at first
        {"~deltaclip", -1}, // minimum change, 0 at first
        {"~phaseshift", 300}, // center frequency
        {"~rampsmooth", 10}, // ramp-up length, 0 at first
        {"~slide", 10}, // slide-up amount
    };
    for (const auto& c : cases) {
      CAPTURE(c.type);
      CHECK((Accepts(c.type, 0) & (IT_FLOAT | IT_INT)) == (IT_FLOAT | IT_INT));
      const std::vector<float> untouched = Render(c.type, -1, 0, false);
      for (const bool asInt : {false, true}) {
        CAPTURE(asInt);
        const std::vector<float> left = Render(c.type, 0, c.value, asInt);
        const std::vector<float> right = Render(c.type, 1, c.value, asInt);
        CHECK(left == right);
        CHECK(left != untouched);
      }
    }
  }

  TEST_CASE("inlet accepts: the message inlets of ~comb ~teeth ~delay ~fzero ~spectroscope "
            "~buffer ~polybuffer ~sflist report a list (#1365)") {
    // A signal and messages: the signal stays, the list is added.
    for (const char* type : {"~comb", "~teeth", "~fzero", "~spectroscope"}) {
      CAPTURE(type);
      CHECK(Accepts(type, 0) == (IT_BUFFER | IT_LIST));
    }
    // '<n>' on the left inlet sets the delay: a typed number does too.
    CHECK(Accepts("~delay", 0) == (IT_BUFFER | IT_FLOAT | IT_INT | IT_LIST));
    // Messages only: they reported nothing.
    for (const char* type : {"~buffer", "~polybuffer", "~sflist"}) {
      CAPTURE(type);
      CHECK(Accepts(type, 0) == IT_LIST);
    }
    // ~spectroscope's other inlet is a plain signal. Those of ~delay and
    // ~comb take the left inlet's messages too (#1367).
    CHECK(Accepts("~delay", 1) == (IT_BUFFER | IT_FLOAT | IT_INT | IT_LIST));
    CHECK(Accepts("~comb", 1) == (IT_BUFFER | IT_FLOAT | IT_INT | IT_LIST));
    CHECK(Accepts("~spectroscope", 1) == IT_BUFFER);
  }

  TEST_CASE("inlet accepts: in every category, the left inlet of an object that takes messages "
            "reports more than a signal, and no inlet of one reports nothing (#1365)") {
    // A host refuses a message box's cord into an inlet that reports only a
    // signal, or nothing, although the engine routes the message to
    // SetMessage. The left inlet is where an object's messages are
    // documented; the other inlets may be pure signals (the sync inlets of
    // ~rect, ~saw and ~tri, ~gate's and ~selector's signal inlets).
    unsigned int checked = 0;
    for (const auto& name : YSE::PATCHER::Register().AllNames()) {
      auto obj = Make(name.c_str());
      REQUIRE(obj != nullptr);
      if (!obj->HandlesMessages() || obj->NumInputs() == 0) continue;
      CAPTURE(name);
      ++checked;
      CHECK((obj->GetInlet(0)->GetAcceptedTypes() & ~static_cast<unsigned int>(IT_BUFFER)) != 0);
      for (int i = 0; i < obj->NumInputs(); ++i) {
        CAPTURE(i);
        CHECK(obj->GetInlet(i)->GetAcceptedTypes() != 0);
      }
    }
    CHECK(checked > 16);
  }

  TEST_CASE("inlet accepts: a number on ~delay's left inlet sets what one on inlet 1 sets "
            "(#1365)") {
    // Its left inlet documents '<n>' as the delay in samples. A typed number
    // there was dropped: only a message box's text reached the object.
    TestHelpers::ScopedSampleRate rate(48000);
    const std::vector<float> untouched = Render("~delay", -1, 0, false);
    for (const bool asInt : {false, true}) {
      CAPTURE(asInt);
      const std::vector<float> left = Render("~delay", 0, 100, asInt);
      const std::vector<float> right = Render("~delay", 1, 100, asInt);
      CHECK(left == right);
      CHECK(left != untouched);
    }
  }

  TEST_CASE("inlet accepts: an inlet documented to take the left inlet's lists or words reports "
            "a list when the left inlet does (#1367)") {
    // The right inlets of ~comb and ~teeth say "'clear' and a list act as in
    // the left inlet", those of ~delay, ~biquad and most filters "takes the
    // same words as the left inlet". The engine hands a list there to
    // SetMessage, as on the left, but they reported only a signal and
    // numbers, so a host refused a list cord into them.
    unsigned int checked = 0;
    for (const auto& name : YSE::PATCHER::Register().AllNames()) {
      auto obj = Make(name.c_str());
      REQUIRE(obj != nullptr);
      if (obj->NumInputs() < 2) continue;
      const bool leftTakesList = (obj->GetInlet(0)->GetAcceptedTypes() & IT_LIST) != 0;
      for (int i = 1; i < obj->NumInputs(); ++i) {
        const std::string_view doc = obj->GetInlet(i)->GetDocDescription();
        if (doc.find("as in the left inlet") == std::string_view::npos &&
            doc.find("same words as the left inlet") == std::string_view::npos &&
            doc.find("same list as the left inlet") == std::string_view::npos)
          continue;
        CAPTURE(name);
        CAPTURE(i);
        ++checked;
        CHECK(((obj->GetInlet(i)->GetAcceptedTypes() & IT_LIST) != 0) == leftTakesList);
      }
    }
    // ~comb 1-4, ~teeth 1-5, ~delay 1, ~biquad 1-5 and the filters: the walk
    // found them.
    CHECK(checked >= 37);
  }

  TEST_CASE("inlet accepts: a list on a right inlet sets what it sets on the left one (#1367)") {
    // Delivery is unchanged by the list handler: the list still reaches the
    // object's messages, whichever inlet it arrives on.
    TestHelpers::ScopedSampleRate rate(48000);
    struct Case {
      const char* type;
      int inlet;
      const char* list;
    };
    const Case cases[] = {
        {"~biquad", 3, "0.5 0.25 0 -0.5 0"}, // a0 a1 a2 b1 b2
        {"~reson", 3, "1 300 5"}, // gain, center frequency, Q
        {"~allpass", 2, "3 0.6"}, // delay in ms, gain
        {"~delay", 1, "100 samples"}, // the delay
        {"~comb", 4, "2 0.5 0.3 0.4"}, // delay in ms, a, b, c
    };
    for (const auto& c : cases) {
      CAPTURE(c.type);
      const std::vector<float> untouched = Render(c.type, -1, 0, false);
      const std::vector<float> left = Render(c.type, 0, 0, false, c.list);
      const std::vector<float> right = Render(c.type, c.inlet, 0, false, c.list);
      CHECK(left == right);
      CHECK(left != untouched);
    }
  }

  TEST_CASE("inlet accepts: ~thresh's three inlets report a list (#1370)") {
    // 'A list of two numbers (low, high) sets the thresholds' on the left
    // inlet, 'takes the same list as the left inlet' on the others. The
    // signal and numbers stay; the list is added.
    for (int i = 0; i < 3; ++i) {
      CAPTURE(i);
      CHECK(Accepts("~thresh", i) == (IT_BUFFER | IT_FLOAT | IT_INT | IT_LIST));
    }
  }

  TEST_CASE("inlet accepts: an inlet whose doc names a list it takes reports a list (#1370)") {
    // A host refuses a list cord into an inlet that does not report LIST,
    // whatever its doc promises. Unlike the guards above, this one holds for
    // any inlet of any object, whatever its left inlet reports.
    unsigned int checked = 0;
    for (const auto& name : YSE::PATCHER::Register().AllNames()) {
      auto obj = Make(name.c_str());
      REQUIRE(obj != nullptr);
      for (int i = 0; i < obj->NumInputs(); ++i) {
        if (!NamesAList(obj->GetInlet(i)->GetDocDescription())) continue;
        CAPTURE(name);
        CAPTURE(i);
        ++checked;
        CHECK((obj->GetInlet(i)->GetAcceptedTypes() & IT_LIST) != 0);
      }
    }
    // ~thresh 0-2, the ~comb and ~teeth right inlets, .pack, .iter, ... : the
    // walk found them (129 when written).
    CHECK(checked >= 120);
  }

  TEST_CASE("inlet accepts: the word-message inlets of ~vectral ~normalize ~phasor ~play "
            "~groove ~record ~comp ~info report a list (#1370)") {
    // What each took before stays; the list is added. A signal or number
    // inlet that documents no word is left as it was.
    const unsigned int numbers = IT_BUFFER | IT_FLOAT | IT_INT;
    for (int i = 0; i < 3; ++i) {
      CAPTURE(i); // 'rampsmooth <up> [down]', ...; the others "the same words"
      CHECK(Accepts("~vectral", i) == (numbers | IT_LIST));
    }
    CHECK(Accepts("~normalize", 0) == (numbers | IT_LIST)); // 'reset'
    CHECK(Accepts("~normalize", 1) == (numbers | IT_LIST)); // 'reset' as the left
    CHECK(Accepts("~phasor", 0) == (numbers | IT_BANG | IT_LIST));
    CHECK(Accepts("~phasor", 1) == (IT_FLOAT | IT_INT)); // a phase, no word
    for (const char* type : {"~play", "~groove", "~record", "~comp", "~cycle"}) {
      CAPTURE(type);
      CHECK(Accepts(type, 0) == (numbers | IT_LIST));
    }
    CHECK(Accepts("~groove", 1) == numbers); // the loop start
    CHECK(Accepts("~comp", 2) == IT_BUFFER); // the sidechain signal
    CHECK(Accepts("~rect", 2) == IT_BUFFER); // the sync signal
    CHECK(Accepts("~info", 0) == (IT_BANG | IT_LIST)); // set <name>
  }

  TEST_CASE("inlet accepts: an inlet of a word-message object that documents a word reports a "
            "list (#1370)") {
    // A message box's 'clear' or 'size 8' reaches a host's cord as a list,
    // and a host refuses a list cord into an inlet that does not report
    // LIST, although the engine hands the words to the object's messages.
    // Holds for every inlet of every object that takes word messages, so a
    // new one cannot leave its words unreported.
    unsigned int checked = 0;
    for (const auto& name : YSE::PATCHER::Register().AllNames()) {
      auto obj = Make(name.c_str());
      REQUIRE(obj != nullptr);
      if (!obj->HandlesMessages()) continue;
      for (int i = 0; i < obj->NumInputs(); ++i) {
        if (!NamesAWord(obj->GetInlet(i)->GetDocDescription())) continue;
        CAPTURE(name);
        CAPTURE(i);
        ++checked;
        CHECK((obj->GetInlet(i)->GetAcceptedTypes() & IT_LIST) != 0);
      }
    }
    // ~vectral 0-2, ~normalize 0-1, ~phasor, ~buffer, .line, ... : the walk
    // found them (167 when written, 78 of them reporting no list before).
    CHECK(checked >= 160);
  }

  TEST_CASE("inlet accepts: a list into a word-message inlet is delivered as before (#1370)") {
    // The inlet reports LIST without a list handler, so a list reaches the
    // object as a message box's text does: a lone number the number handler,
    // a word the object's messages. ~mtof's left inlet takes both.
    TestHelpers::ScopedSampleRate rate(48000);
    for (const bool asList : {false, true}) {
      CAPTURE(asList);
      auto obj = Make("~mtof");
      REQUIRE(obj != nullptr);
      const auto send = [&](const char* text) {
        if (asList)
          obj->GetInlet(0)->SetList(text, YSE::T_GUI);
        else
          obj->GetInlet(0)->SetMessage(text, YSE::T_GUI);
      };
      send("69"); // A4
      CHECK(FirstSample(*obj) == doctest::Approx(440.f));
      send("base 432");
      CHECK(FirstSample(*obj) == doctest::Approx(432.f));
      send("57"); // an octave down
      CHECK(FirstSample(*obj) == doctest::Approx(216.f));
    }
  }

  TEST_CASE("inlet accepts: a one-number list on an inlet that takes numbers and lists reaches "
            "its number handler (#1382)") {
    // A list of one number, from a `.pack` of one element or a host's
    // SetListData, reaches the object as a message box's text does: the
    // inlet's float handler for "0.4", its int handler for "2". The list
    // handler #1357 registered sent both to the object's messages instead,
    // which ~thresh reads as the low threshold on any inlet.
    TestHelpers::ScopedSampleRate rate(48000);
    unsigned int checked = 0;
    for (const auto& c : MessageListNumberInlets()) {
      for (const int i : c.inlets) {
        const std::string type(c.type);
        CAPTURE(type);
        CAPTURE(i);
        ++checked;
        CHECK(Accepts(c.type, i) == (IT_BUFFER | IT_FLOAT | IT_INT | IT_LIST));
        const auto asFloat =
            RenderAfter(c.type, i, [](YSE::PATCHER::inlet& in) { in.SetFloat(0.4f, YSE::T_GUI); });
        const auto floatList =
            RenderAfter(c.type, i, [](YSE::PATCHER::inlet& in) { in.SetList("0.4", YSE::T_GUI); });
        CHECK(Same(floatList, asFloat));
        const auto asInt =
            RenderAfter(c.type, i, [](YSE::PATCHER::inlet& in) { in.SetInt(2, YSE::T_GUI); });
        const auto intList =
            RenderAfter(c.type, i, [](YSE::PATCHER::inlet& in) { in.SetList("2", YSE::T_GUI); });
        CHECK(Same(intList, asInt));
      }
    }
    CHECK(checked == 56);
  }

  TEST_CASE("inlet accepts: a list of several numbers or a word on those inlets still reaches "
            "the object's messages (#1382)") {
    // Only the lone number changed route: a longer list and a word are the
    // object's messages, as from a message box.
    TestHelpers::ScopedSampleRate rate(48000);
    struct Case {
      const char* type;
      int inlet;
      const char* list;
    };
    const Case cases[] = {
        {"~thresh", 2, "-0.2 0.3"}, // low, high
        {"~biquad", 3, "0.5 0.25 0 -0.5 0"}, // a0 a1 a2 b1 b2
        {"~comb", 4, "2 0.5 0.3 0.4"}, // delay in ms, a, b, c
        {"~delay", 1, "100 samples"}, // the delay
        {"~reson", 3, "1 300 5"}, // gain, center frequency, Q
    };
    for (const auto& c : cases) {
      const std::string type(c.type);
      CAPTURE(type);
      const auto untouched = RenderAfter(c.type, 0, [](YSE::PATCHER::inlet&) {});
      const auto message = RenderAfter(
          c.type, c.inlet, [&](YSE::PATCHER::inlet& in) { in.SetMessage(c.list, YSE::T_GUI); });
      const auto list = RenderAfter(
          c.type, c.inlet, [&](YSE::PATCHER::inlet& in) { in.SetList(c.list, YSE::T_GUI); });
      CHECK(Same(list, message));
      CHECK(!Same(list, untouched));
    }
  }

  TEST_CASE("inlet accepts: in a rendered patch, a one-number list through a receive sets what "
            "the number does (#1382)") {
    // A host's text through a `.r` arrives as a list. "0.9" into ~thresh's
    // high inlet set its low threshold; into ~biquad's a1 inlet and ~comb's
    // gain inlet it set a0 and the delay, the first number of their lists.
    TestHelpers::ScopedSampleRate rate(48000);
    struct Case {
      const char* type;
      const char* args;
      int inlet;
    };
    const Case cases[] = {
        {YSE::OBJ::D_THRESH, "0.25 0.5", 2},
        {"~biquad", "", 2},
        {"~comb", "", 2},
    };
    for (const auto& c : cases) {
      const std::string type(c.type);
      CAPTURE(type);
      // What the patch sends over eight blocks, the value passed at block 3
      // as a number or as the text a host sends.
      const auto render = [&](bool asText) {
        TestHelpers::RenderedPatcher patch(1);
        YSE::pHandle* osc = patch.CreateObject(YSE::OBJ::D_PHASOR, "375");
        YSE::pHandle* obj = patch.CreateObject(c.type, c.args);
        YSE::pHandle* recv = patch.CreateObject(YSE::OBJ::G_RECEIVE, "value1382");
        YSE::pHandle* dac = patch.CreateObject(YSE::OBJ::D_DAC, "");
        REQUIRE(osc != nullptr);
        REQUIRE(obj != nullptr);
        REQUIRE(recv != nullptr);
        REQUIRE(dac != nullptr);
        patch.Connect(osc, 0, obj, 0);
        patch.Connect(recv, 0, obj, c.inlet);
        patch.Connect(obj, 0, dac, 0);
        std::vector<float> sent;
        for (int block = 0; block < 8; ++block) {
          if (block == 3) {
            if (asText)
              REQUIRE(patch.PassData(std::string("0.9"), "value1382", YSE::T_GUI));
            else
              REQUIRE(patch.PassData(0.9f, "value1382", YSE::T_GUI));
          }
          patch.Calculate(YSE::T_DSP);
          sent.insert(sent.end(), patch.output[0].getPtr(), patch.output[0].getPtr() + N);
        }
        return sent;
      };
      const auto number = render(false);
      const auto text = render(true);
      CHECK(Same(text, number));
    }
  }

  TEST_CASE("inlet accepts: every inlet that takes a float takes an int too (#1386)") {
    // Most message sources send a whole number as an int: an inlet that
    // reports a float and not an int drops it without a word.
    unsigned int checked = 0;
    for (const auto& name : YSE::PATCHER::Register().AllNames()) {
      auto obj = Make(name.c_str());
      REQUIRE(obj != nullptr);
      for (int i = 0; i < obj->NumInputs(); ++i) {
        const unsigned int accepts = obj->GetInlet(i)->GetAcceptedTypes();
        if ((accepts & IT_FLOAT) == 0) continue;
        CAPTURE(name);
        CAPTURE(i);
        ++checked;
        CHECK((accepts & IT_INT) != 0);
      }
    }
    CHECK(checked > 100);
  }

  TEST_CASE("inlet accepts: in a rendered patch, an int on the number inlets of ~sine ~bp ~lp "
            "~hp ~vcf sets what the float does (#1386)") {
    // The report: `~saw 110` into `~bp 1000 20`, and 330 sent to the
    // frequency inlet as an int left the band where it was.
    TestHelpers::ScopedSampleRate rate(48000);
    struct Case {
      const char* type;
      const char* args;
      int inlet;
      int value;
    };
    const Case cases[] = {
        {YSE::OBJ::D_SINE, "440", 0, 330},       {YSE::OBJ::D_BANDPASS, "1000 20", 1, 330},
        {YSE::OBJ::D_BANDPASS, "1000 20", 2, 5}, {YSE::OBJ::D_LOWPASS, "1000", 1, 330},
        {YSE::OBJ::D_HIGHPASS, "1000", 1, 330},  {YSE::OBJ::D_VCF, "20 1000", 1, 330},
        {YSE::OBJ::D_VCF, "20 1000", 2, 5},
    };
    enum class Send { Nothing, Float, Int };
    for (const auto& c : cases) {
      const std::string type(c.type);
      CAPTURE(type);
      CAPTURE(c.inlet);
      // What the patch sends over eight blocks, the value passed through a
      // `.r` at block 3. ~sine has no audio input: its left inlet is the
      // number one.
      const auto render = [&](Send send) {
        TestHelpers::RenderedPatcher patch(1);
        YSE::pHandle* osc = patch.CreateObject(YSE::OBJ::D_SAW, "110");
        YSE::pHandle* obj = patch.CreateObject(c.type, c.args);
        YSE::pHandle* recv = patch.CreateObject(YSE::OBJ::G_RECEIVE, "value1386");
        YSE::pHandle* dac = patch.CreateObject(YSE::OBJ::D_DAC, "");
        REQUIRE(osc != nullptr);
        REQUIRE(obj != nullptr);
        REQUIRE(recv != nullptr);
        REQUIRE(dac != nullptr);
        if (c.inlet != 0) patch.Connect(osc, 0, obj, 0);
        patch.Connect(recv, 0, obj, c.inlet);
        patch.Connect(obj, 0, dac, 0);
        std::vector<float> sent;
        for (int block = 0; block < 8; ++block) {
          if (block == 3 && send == Send::Int)
            REQUIRE(patch.PassData(c.value, "value1386", YSE::T_GUI));
          if (block == 3 && send == Send::Float)
            REQUIRE(patch.PassData(static_cast<float>(c.value), "value1386", YSE::T_GUI));
          patch.Calculate(YSE::T_DSP);
          sent.insert(sent.end(), patch.output[0].getPtr(), patch.output[0].getPtr() + N);
        }
        return sent;
      };
      const auto untouched = render(Send::Nothing);
      const auto asFloat = render(Send::Float);
      const auto asInt = render(Send::Int);
      CHECK(!Same(asFloat, untouched));
      CHECK(Same(asInt, asFloat));
    }
  }

} // TEST_SUITE("patcher")
