// Registry-wide failsafes: properties every patcher object registered in
// pRegistry must have, checked by iterating the registry rather than by
// naming objects one at a time, so a new object cannot be added without
// them.
//
// Issue #102 — documentation metadata: a description, a category,
// label/range strings on every construction-time inlet/outlet, and a
// ParamDoc for every ADD_PARAM. If anyone adds a new object to pRegistry
// without populating ADD_DESCRIPTION / ADD_CATEGORY / INLET_DOC /
// OUTLET_DOC / PARAM_DOC, that test fails by naming the offending type.
//
// Issue #749 — self-identification: the object the registry builds for a
// name must answer that same name from `Type()`. The two come from
// different places (the registry key and the second PATCHER_CLASS
// argument), so a copy-paste can silently disagree — `.polypressure`
// answered `.controlchange` for exactly that reason, which made it save
// and reload as another object.
//
// Both run purely in memory: they just construct each object via the
// registry, never wiring it into a running patcher graph, so no audio
// device or graph state is required.

#include <doctest/doctest.h>
#include <cctype>
#include <cstddef>
#include <memory>
#include <set>
#include <string>
#include "patcher/pObject.h"
#include "patcher/pObjectList.hpp"
#include "patcher/pRegistry.h"
#include "patcher/pEnums.h"
#include "patcher/parameters.h"

using YSE::PATCHER::pCategory;
using YSE::PATCHER::pObject;
using YSE::PATCHER::Register;

namespace {

  // Objects exempt from the summary rule in "descriptions are short summaries
  // and never name Max (#997)" below. The rewrite in #998 (#1002-#1012)
  // brought every object into line, so the list is now empty and must stay
  // empty: new objects follow the rule. The mechanism stays so the test
  // keeps reporting stale entries. Sorted, one per line.
  std::set<std::string> DocRuleExempt() {
    // clang-format off
    return {
    };
    // clang-format on
  }

} // namespace

TEST_SUITE("patcher") {

  TEST_CASE("doc coverage: every registered object documents itself") {
    auto names = Register().AllNames();

    // Sanity check — guards against a registry that silently went empty
    // (e.g. on a platform where the conditionally compiled MIDI block
    // is excluded). Any non-zero count is acceptable; the per-object
    // assertions below carry the real work.
    REQUIRE(names.size() > 0);

    for (const auto& name : names) {
      CAPTURE(name);
      std::unique_ptr<pObject> obj(Register().Get(name));
      REQUIRE(obj != nullptr);

      REQUIRE_FALSE(obj->GetDescription().empty());
      REQUIRE(obj->GetCategory() != pCategory::UNSET);

      for (int i = 0; i < obj->NumInputs(); ++i) {
        CAPTURE(i);
        auto* port = obj->GetInlet(i);
        REQUIRE(port != nullptr);
        REQUIRE_FALSE(port->GetDocLabel().empty());
        REQUIRE_FALSE(port->GetDocDescription().empty());
      }

      for (int i = 0; i < obj->NumOutputs(); ++i) {
        CAPTURE(i);
        auto* port = obj->GetOutlet(i);
        REQUIRE(port != nullptr);
        REQUIRE_FALSE(port->GetDocLabel().empty());
        REQUIRE_FALSE(port->GetDocDescription().empty());
      }

      const auto& paramDocs = obj->GetParamDocs();
      for (const auto& p : paramDocs) {
        CAPTURE(p.name);
        REQUIRE_FALSE(p.name.empty());
        REQUIRE_FALSE(p.doc.empty());
      }
    }
  }

  TEST_CASE("doc coverage: descriptions are short summaries and never name Max (#997)") {
    // ADD_DESCRIPTION is what yse_patcher_get_type_description hands a host
    // for a tooltip and what heads the object's reference entry, so it is a
    // summary of one to three sentences. Long-form notes go in
    // documentation/source/_data/patcher_notes/<category>.rst, where conf.py
    // renders them under the summary. The reference describes YSE on its own
    // terms, so neither the summary nor any pin or parameter doc names Max
    // (case-sensitive whole word: "max" and "Maximum" are fine). conf.py
    // applies the same word check to the notes files.
    //
    // DocRuleExempt() lists objects excused from this rule. It has been empty
    // since the rewrite in #998 (#1002-#1012) and must stay empty; new
    // objects follow the rule. An exempt object that already passes fails
    // this test, so a stale entry cannot linger. An exempt name that
    // is not registered (e.g. a MIDI device object in a build without
    // YSE_ENABLE_MIDI_DEVICE) is skipped.
    constexpr std::size_t kMaxDescriptionLength = 300;
    const auto mentionsMax = [](const std::string& text) {
      const auto isWordChar = [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
      };
      for (std::size_t pos = text.find("Max"); pos != std::string::npos;
           pos = text.find("Max", pos + 1)) {
        const bool startsWord = pos == 0 || !isWordChar(text[pos - 1]);
        const bool endsWord = pos + 3 == text.size() || !isWordChar(text[pos + 3]);
        if (startsWord && endsWord) return true;
      }
      return false;
    };

    const std::set<std::string> exempt = DocRuleExempt();
    auto names = Register().AllNames();
    REQUIRE(names.size() > 0);

    std::string violators;
    std::string stale;
    for (const auto& name : names) {
      std::unique_ptr<pObject> obj(Register().Get(name));
      REQUIRE(obj != nullptr);

      std::string problems;
      const auto flag = [&problems](const std::string& what, const std::string& detail) {
        problems.append(" ").append(what).append(" ").append(detail).append(";");
      };
      const std::size_t length = obj->GetDescription().size();
      if (length > kMaxDescriptionLength) {
        flag("description is", std::to_string(length) + " chars");
      }
      if (mentionsMax(obj->GetDescription())) flag("description", "names Max");
      for (int i = 0; i < obj->NumInputs(); ++i) {
        if (mentionsMax(obj->GetInlet(i)->GetDocDescription())) {
          flag("inlet " + std::to_string(i), "names Max");
        }
      }
      for (int i = 0; i < obj->NumOutputs(); ++i) {
        if (mentionsMax(obj->GetOutlet(i)->GetDocDescription())) {
          flag("outlet " + std::to_string(i), "names Max");
        }
      }
      for (const auto& p : obj->GetParamDocs()) {
        if (mentionsMax(p.doc)) flag("param " + p.name, "names Max");
      }

      const bool isExempt = exempt.count(name) != 0;
      if (!problems.empty() && !isExempt)
        violators.append("\n  ").append(name).append(":").append(problems);
      if (problems.empty() && isExempt) stale.append("\n  ").append(name);
    }
    {
      INFO("objects breaking the summary rule (shorten the description to <= 300 chars, move the "
           "rest to documentation/source/_data/patcher_notes/, drop Max):",
           violators);
      CHECK(violators.empty());
    }
    {
      INFO("objects that now pass but are still in DocRuleExempt() (remove them from the list):",
           stale);
      CHECK(stale.empty());
    }
  }

  TEST_CASE("doc coverage: one PARAM_DOC per ADD_PARAM (#954)") {
    // The loop above checks the docs an object does declare; this one checks
    // it declares all of them. An object that registers two parameters and
    // documents one would otherwise pass, and its second argument would be
    // missing from the metadata snapshot, the C API metadata and the object
    // reference. Collected rather than stopping at the first, so one run names
    // every offender.
    auto names = Register().AllNames();
    REQUIRE(names.size() > 0);

    std::string mismatches;
    for (const auto& name : names) {
      std::unique_ptr<pObject> obj(Register().Get(name));
      REQUIRE(obj != nullptr);
      const std::size_t registered = obj->GetParamCount();
      const std::size_t documented = obj->GetParamDocs().size();
      if (registered != documented) {
        mismatches += name + " (ADD_PARAM " + std::to_string(registered) + ", PARAM_DOC " +
                      std::to_string(documented) + ") ";
      }
    }
    INFO("objects whose PARAM_DOC count differs from their ADD_PARAM count: ", mismatches);
    CHECK(mismatches.empty());
  }

  TEST_CASE("doc coverage: a parameter that takes the rest of the words says so (#1372)") {
    // A host checking typed arguments against the documented parameters reads
    // the variadic flag to tell `.pack 0 0 0` (three elements) from `~sine 440
    // 999` (the 999 is ignored). Parameters::Set gives every surplus word to a
    // last LIST parameter, so an object that registers one either documents it
    // with PARAM_DOC_REST or reads only its first word and is named here.
    // Either way the choice is made once per object, not guessed from the
    // wording of its docs. Sorted.
    // clang-format off
    const std::set<std::string> oneWordLists = {
      ".buddy", ".decode", ".dict.print", ".listfunnel", ".mtr", ".preset", ".seq", ".textfile",
      "~cross",
    };
    // clang-format on

    std::string misplaced;
    std::string undecided;
    std::string stale;
    for (const auto& name : Register().AllNames()) {
      std::unique_ptr<pObject> obj(Register().Get(name));
      REQUIRE(obj != nullptr);
      const auto& docs = obj->GetParamDocs();
      for (std::size_t i = 0; i < docs.size(); ++i) {
        // Only the last parameter can take the rest, and only a list can hold it.
        if (docs[i].variadic && (i + 1 != docs.size() || !obj->LastParamIsList()))
          misplaced.append("\n  ").append(name).append(": ").append(docs[i].name);
      }
      const bool restDocumented = !docs.empty() && docs.back().variadic;
      const bool listed = oneWordLists.count(name) != 0;
      if (obj->LastParamIsList() && !restDocumented && !listed)
        undecided.append("\n  ").append(name);
      if (listed && (restDocumented || !obj->LastParamIsList())) stale.append("\n  ").append(name);
    }
    {
      INFO("PARAM_DOC_REST on a parameter that is not a last ADD_PARAM list:", misplaced);
      CHECK(misplaced.empty());
    }
    {
      INFO("objects whose last ADD_PARAM is a list, documented with PARAM_DOC (use "
           "PARAM_DOC_REST, or name the object in oneWordLists if it reads one word):",
           undecided);
      CHECK(undecided.empty());
    }
    {
      INFO("objects in oneWordLists that no longer belong there:", stale);
      CHECK(stale.empty());
    }
  }

  TEST_CASE("doc coverage: no registered object falls back to GENERIC (#870)") {
    // The category is the page an object lands on in the reference and the
    // palette group an editor shows it in. GENERIC used to hold 133 objects —
    // every array, dict, list, string, routing and I/O object — which made
    // both useless. It is now the fallback for an object that genuinely fits
    // no other category; if a new object really is one, name it here rather
    // than dropping it into GENERIC by default.
    const std::set<std::string> genuinelyGeneric = {};

    for (const auto& name : Register().AllNames()) {
      CAPTURE(name);
      std::unique_ptr<pObject> obj(Register().Get(name));
      REQUIRE(obj != nullptr);
      if (genuinelyGeneric.count(name) != 0) continue;
      CHECK(obj->GetCategory() != pCategory::GENERIC);
    }
  }

  TEST_CASE("doc coverage: every ~ object names the DSP classes it runs (#1174)") {
    // ADD_DSP_CLASS is what the reference links an object to its YSE::DSP
    // class with, and what the DSP classes guide lists the object under. A
    // ~ object that runs no class of its own is a graph object: audio in and
    // out, the subpatch boundary, ~pfft's pins and the like. Name it here;
    // every other ~ object, including a new one, names its class. Sorted.
    // clang-format off
    const std::set<std::string> graphObjects = {
      "~adc", "~begin", "~dac", "~ezadc", "~ezdac", "~fftin", "~fftinfo", "~fftout",
      "~in", "~inlet", "~mute", "~out", "~outlet", "~pass", "~sfinfo", "~sig",
      "~snapshot", "~thispoly", "~typeroute",
    };
    // clang-format on

    const std::string prefix = "YSE::DSP::";
    std::string missing;
    std::string staleGraphObjects;
    for (const auto& name : Register().AllNames()) {
      CAPTURE(name);
      std::unique_ptr<pObject> obj(Register().Get(name));
      REQUIRE(obj != nullptr);
      const auto& classes = obj->GetDspClasses();
      const std::set<std::string> distinct(classes.begin(), classes.end());
      CHECK(distinct.size() == classes.size());
      for (const auto& cls : classes) {
        CAPTURE(cls);
        CHECK(cls.compare(0, prefix.size(), prefix) == 0);
      }
      const bool graph = graphObjects.count(name) != 0;
      if (graph && !classes.empty()) staleGraphObjects += name + " ";
      if (!graph && obj->IsDSPObject() && classes.empty()) missing += name + " ";
    }
    for (const auto& name : graphObjects) {
      CAPTURE(name);
      CHECK(Register().IsValidObject(name.c_str()));
    }
    INFO("~ objects without ADD_DSP_CLASS: ", missing);
    CHECK(missing.empty());
    INFO("graph objects that name a class after all: ", staleGraphObjects);
    CHECK(staleGraphObjects.empty());
  }

  TEST_CASE("registry: device-port MIDI objects are flagged, the rest are not (#870)") {
    // RequiresMidiDevice() is what the metadata JSON's "requires_midi_device"
    // and the docs' platform note are built from. It must name exactly the
    // objects registered inside the YSE_ENABLE_MIDI_DEVICE guard.
    auto& reg = Register();
    CHECK_FALSE(reg.RequiresMidiDevice(YSE::OBJ::M_NOTEON)); // a formatter
    CHECK_FALSE(reg.RequiresMidiDevice(YSE::OBJ::M_PARSE));
    CHECK_FALSE(reg.RequiresMidiDevice(YSE::OBJ::M_SXFORMAT));
    CHECK_FALSE(reg.RequiresMidiDevice("no_such_object_for_test"));
#if YSE_ENABLE_MIDI_DEVICE
    for (const char* type :
         {YSE::OBJ::M_OUT, YSE::OBJ::M_IN, YSE::OBJ::M_NOTEIN, YSE::OBJ::M_SYSEXIN,
          YSE::OBJ::M_XMIDIIN, YSE::OBJ::M_RPNIN, YSE::OBJ::M_MIDIINFO}) {
      CAPTURE(type);
      CHECK(reg.IsValidObject(type));
      CHECK(reg.RequiresMidiDevice(type));
    }
#else
    // Without the backend the flagged objects are not registered at all, so
    // nothing the live registry holds can carry the flag.
    for (const auto& name : reg.AllNames()) {
      CAPTURE(name);
      CHECK_FALSE(reg.RequiresMidiDevice(name));
    }
#endif
  }

  TEST_CASE("registry: every registered object reports its own name (#749)") {
    // `Type()` is what DumpJSON writes and what ParseJSON looks up, so a name
    // that disagrees with the registry key does not merely mislabel the object
    // — it turns it into a different one across a save and a load.
    auto names = Register().AllNames();
    REQUIRE(names.size() > 0);

    for (const auto& name : names) {
      CAPTURE(name);
      std::unique_ptr<pObject> obj(Register().Get(name));
      REQUIRE(obj != nullptr);
      CHECK(std::string(obj->Type()) == name);
    }
  }

  TEST_CASE("registry: the MIDI senders are registered on every platform (#746)") {
    // These eleven format MIDI bytes onto a list outlet and open no device, so
    // there is no platform they cannot run on. They nonetheless sat behind a
    // bare `#if YSE_WINDOWS` until #746, which meant `.noteon` existed on
    // Windows and nowhere else and a patch quietly lost objects when it moved
    // between machines.
    //
    // No `#if` here on purpose: that is the whole assertion. On Windows this
    // passes either way, so it is the Linux and Android runs that hold the
    // line — if the guard comes back, this is what fails there.
    const char* const senders[] = {
        YSE::OBJ::M_CHANPRESS, YSE::OBJ::M_CONTROL,    YSE::OBJ::M_NOTEOFF,  YSE::OBJ::M_NOTEON,
        YSE::OBJ::M_POLYPRESS, YSE::OBJ::M_PROGCHANGE, YSE::OBJ::M_BENDOUT,  YSE::OBJ::M_XBENDOUT,
        YSE::OBJ::M_XBENDOUT2, YSE::OBJ::M_XCTLOUT,    YSE::OBJ::M_XNOTEOUT,
    };

    auto names = Register().AllNames();
    for (const char* type : senders) {
      CAPTURE(type);
      bool registered = false;
      for (const auto& name : names) {
        if (name == std::string(type)) {
          registered = true;
          break;
        }
      }
      CHECK(registered);

      std::unique_ptr<pObject> obj(Register().Get(type));
      REQUIRE(obj != nullptr);
      CHECK(std::string(obj->Type()) == std::string(type));
    }
  }

} // TEST_SUITE
