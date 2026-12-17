// Smoke test for issue #105: the C API metadata surface must let a
// binding enumerate every patcher object type and read its full
// documentation (description, category, inlets, outlets, parameters)
// without including any engine C++ header.
//
// The test asserts:
//   - yse_patcher_get_type_count() matches pRegistry.AllNames().
//   - Every type returned by yse_patcher_get_type_name() round-trips
//     through yse_patcher_is_valid_object().
//   - For each type, the per-field getters agree with the in-memory
//     cache built by the engine (description, category, is_dsp,
//     inlet/outlet/param counts and string fields are non-empty for
//     fields the doc-coverage test already requires to exist).
//   - yse_patcher_get_metadata_json() emits valid JSON whose top-level
//     keys equal the enumerated type set.
//   - Lookups for an unknown type name return the documented empty /
//     UNSET sentinels.

#include <doctest/doctest.h>
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include "yse_c/yse_patcher.h"
#include "yse_c/yse_enums.h"
#include "patcher/pRegistry.h"
#include "utils/json.hpp"

TEST_SUITE("patcher") {

  TEST_CASE("c-api metadata: type enumeration matches the registry") {
    const int n = yse_patcher_get_type_count();
    REQUIRE(n > 0);

    std::set<std::string> registry_names;
    for (const auto& s : YSE::PATCHER::Register().AllNames()) {
      registry_names.insert(s);
    }
    REQUIRE(static_cast<size_t>(n) == registry_names.size());

    std::set<std::string> c_api_names;
    for (int i = 0; i < n; ++i) {
      const char* name = yse_patcher_get_type_name(i);
      REQUIRE(name != nullptr);
      REQUIRE(name[0] != '\0');
      c_api_names.insert(name);
      CHECK(yse_patcher_is_valid_object(name) == 1);
    }
    CHECK(c_api_names == registry_names);
  }

  // Regression test for issue #624. The two audio I/O objects are built by a
  // special case in patcherImplementation::CreateObjectUnlocked rather than
  // through the registry, and ~dac was never registered at all — so a UI
  // building its object palette from this metadata (the documented use) could
  // not offer or resolve the one object every audible patch needs. The
  // enumeration test above compares the C API against the registry, so it stays
  // green either way; only naming the types catches the omission.
  TEST_CASE("c-api metadata: the audio I/O objects ~dac and ~adc are enumerated (#624)") {
    const int n = yse_patcher_get_type_count();
    REQUIRE(n > 0);

    std::set<std::string> names;
    for (int i = 0; i < n; ++i) {
      names.insert(yse_patcher_get_type_name(i));
    }

    for (const char* io : {"~dac", "~adc", "~ezdac", "~ezadc"}) {
      CAPTURE(io);
      CHECK(names.count(io) == 1);
      CHECK(yse_patcher_is_valid_object(io) == 1);
      CHECK(yse_patcher_get_type_category(io) != YSE_PCAT_UNSET);
      CHECK(yse_patcher_get_type_is_dsp(io) == 1);
      const char* desc = yse_patcher_get_type_description(io);
      REQUIRE(desc != nullptr);
      CHECK(std::strlen(desc) > 0);
    }

    // ~dac is the graph's sink — audio channels in, nothing out. ~adc mirrors
    // it, with one message-only inlet for start / stop / set (#1043). Their
    // documented ports must be readable through the palette API too, not just
    // their names.
    CHECK(yse_patcher_get_inlet_count("~dac") > 0);
    CHECK(yse_patcher_get_outlet_count("~dac") == 0);
    CHECK(yse_patcher_get_inlet_count("~adc") == 1);
    CHECK(yse_patcher_get_outlet_count("~adc") > 0);

    const char* label = nullptr;
    const char* doc = nullptr;
    const char* range = nullptr;
    unsigned int accepts = 0;
    yse_patcher_get_inlet_info("~dac", 0, &label, &doc, &range, &accepts);
    REQUIRE(label != nullptr);
    REQUIRE(doc != nullptr);
    CHECK(std::strlen(label) > 0);
    CHECK(std::strlen(doc) > 0);

    // The bulk-JSON route a binding is likelier to use must carry them as well.
    char* json = yse_patcher_get_metadata_json();
    REQUIRE(json != nullptr);
    auto parsed = nlohmann::json::parse(json, nullptr, false);
    yse_free_string(json);
    REQUIRE_FALSE(parsed.is_discarded());
    CHECK(parsed.find("~dac") != parsed.end());
    CHECK(parsed.find("~adc") != parsed.end());
  }

  TEST_CASE("c-api metadata: every type exposes a populated description and category") {
    const int n = yse_patcher_get_type_count();
    for (int i = 0; i < n; ++i) {
      const char* name = yse_patcher_get_type_name(i);
      CAPTURE(name);

      const char* desc = yse_patcher_get_type_description(name);
      REQUIRE(desc != nullptr);
      CHECK(std::strlen(desc) > 0);

      YsePCategory cat = yse_patcher_get_type_category(name);
      CHECK(cat != YSE_PCAT_UNSET);

      // is_dsp returns 0 or 1; smoke-check the API returns a clean bool.
      const int isDsp = yse_patcher_get_type_is_dsp(name);
      CHECK((isDsp == 0 || isDsp == 1));
    }
  }

  TEST_CASE("c-api metadata: inlets / outlets / params reflect the in-code docs") {
    const int n = yse_patcher_get_type_count();
    for (int i = 0; i < n; ++i) {
      const char* name = yse_patcher_get_type_name(i);
      CAPTURE(name);

      const int nIn = yse_patcher_get_inlet_count(name);
      for (int j = 0; j < nIn; ++j) {
        const char* label = nullptr;
        const char* doc = nullptr;
        const char* range = nullptr;
        unsigned int accepts = 0;
        yse_patcher_get_inlet_info(name, j, &label, &doc, &range, &accepts);
        REQUIRE(label != nullptr);
        REQUIRE(doc != nullptr);
        REQUIRE(range != nullptr);
        CHECK(std::strlen(label) > 0);
        CHECK(std::strlen(doc) > 0);
      }

      const int nOut = yse_patcher_get_outlet_count(name);
      for (int j = 0; j < nOut; ++j) {
        const char* label = nullptr;
        const char* doc = nullptr;
        const char* range = nullptr;
        YseOutType type = YSE_OUT_INVALID;
        yse_patcher_get_outlet_info(name, j, &label, &doc, &range, &type);
        REQUIRE(label != nullptr);
        REQUIRE(doc != nullptr);
        REQUIRE(range != nullptr);
        CHECK(std::strlen(label) > 0);
        CHECK(std::strlen(doc) > 0);
        CHECK(type != YSE_OUT_INVALID);
      }

      const int nParam = yse_patcher_get_param_count(name);
      for (int j = 0; j < nParam; ++j) {
        const char* pname = nullptr;
        const char* pdoc = nullptr;
        const char* pdef = nullptr;
        const char* prange = nullptr;
        yse_patcher_get_param_info(name, j, &pname, &pdoc, &pdef, &prange);
        REQUIRE(pname != nullptr);
        REQUIRE(pdoc != nullptr);
        REQUIRE(pdef != nullptr);
        REQUIRE(prange != nullptr);
        CHECK(std::strlen(pname) > 0);
        CHECK(std::strlen(pdoc) > 0);
      }
    }
  }

  TEST_CASE("c-api metadata: link outlets and link inlets are named (#1410)") {
    // ~tapin's outlet reports BUFFER, the cord an editor draws as a signal
    // cord, but it is a link: only ~tapout's left inlet takes it, and a loop
    // through it is legal.
    YseOutType type = YSE_OUT_INVALID;
    yse_patcher_get_outlet_info("~tapin", 0, nullptr, nullptr, nullptr, &type);
    CHECK(type == YSE_OUT_BUFFER);
    CHECK(yse_patcher_get_outlet_is_link("~tapin", 0) == 1);
    CHECK(yse_patcher_get_outlet_is_link("~tapin", 1) == 0);
    CHECK(yse_patcher_get_outlet_is_link("~tapin", -1) == 0);
    CHECK(yse_patcher_get_outlet_is_link("~tapout", 0) == 0);
    CHECK(yse_patcher_get_outlet_is_link("~sine", 0) == 0);
    CHECK(yse_patcher_get_outlet_is_link("no_such_type", 0) == 0);
    CHECK(yse_patcher_get_outlet_is_link(nullptr, 0) == 0);

    unsigned int mask = 0;
    yse_patcher_get_inlet_info("~tapout", 0, nullptr, nullptr, nullptr, &mask);
    CHECK((mask & YSE_IN_ACCEPTS_LINK) != 0);
    CHECK((mask & YSE_IN_ACCEPTS_BUFFER) != 0); // the delay time, as a signal
    yse_patcher_get_inlet_info("~tapin", 0, nullptr, nullptr, nullptr, &mask);
    CHECK((mask & YSE_IN_ACCEPTS_LINK) == 0);

    // Exactly one link outlet and one link inlet in the registry today.
    int linkOutlets = 0;
    int linkInlets = 0;
    for (int t = 0; t < yse_patcher_get_type_count(); ++t) {
      const char* name = yse_patcher_get_type_name(t);
      for (int o = 0; o < yse_patcher_get_outlet_count(name); ++o)
        linkOutlets += yse_patcher_get_outlet_is_link(name, o);
      for (int i = 0; i < yse_patcher_get_inlet_count(name); ++i) {
        yse_patcher_get_inlet_info(name, i, nullptr, nullptr, nullptr, &mask);
        if ((mask & YSE_IN_ACCEPTS_LINK) != 0) ++linkInlets;
      }
    }
    CHECK(linkOutlets == 1);
    CHECK(linkInlets == 1);

    // The bulk JSON says the same.
    char* json = yse_patcher_get_metadata_json();
    REQUIRE(json != nullptr);
    auto parsed = nlohmann::json::parse(json, nullptr, false);
    yse_free_string(json);
    REQUIRE_FALSE(parsed.is_discarded());
    CHECK(parsed["~tapin"]["outlets"][0]["type"] == "BUFFER");
    CHECK(parsed["~tapin"]["outlets"][0]["link"] == true);
    CHECK(parsed["~tapout"]["outlets"][0]["link"] == false);
    const auto& accepts = parsed["~tapout"]["inlets"][0]["accepts"];
    CHECK(std::find(accepts.begin(), accepts.end(), "LINK") != accepts.end());
  }

  TEST_CASE("c-api metadata: ~cascade and ~biquad report the lists their inlets take (#1357)") {
    // A host gates the cords a user draws on these: .filterdesign, ~filtergraph
    // or ~zplane -> ~cascade's right inlet, a message box -> either left inlet.
    const auto accepts = [](const char* type, int inlet) {
      unsigned int mask = 0;
      yse_patcher_get_inlet_info(type, inlet, nullptr, nullptr, nullptr, &mask);
      return mask;
    };
    CHECK(accepts("~cascade", 1) == YSE_IN_ACCEPTS_LIST);
    CHECK(accepts("~cascade", 0) == (YSE_IN_ACCEPTS_BUFFER | YSE_IN_ACCEPTS_LIST));
    CHECK(accepts("~biquad", 0) == (YSE_IN_ACCEPTS_BUFFER | YSE_IN_ACCEPTS_LIST));

    // The bulk JSON says the same.
    char* json = yse_patcher_get_metadata_json();
    REQUIRE(json != nullptr);
    auto parsed = nlohmann::json::parse(json, nullptr, false);
    yse_free_string(json);
    REQUIRE_FALSE(parsed.is_discarded());
    CHECK(parsed["~cascade"]["inlets"][1]["accepts"] == nlohmann::json::array({"LIST"}));
    CHECK(parsed["~biquad"]["inlets"][0]["accepts"] == nlohmann::json::array({"BUFFER", "LIST"}));
  }

  TEST_CASE("c-api metadata: the message inlets of ~comb, ~delay and ~buffer report a list "
            "(#1365)") {
    // A host gates a message box's cord on these.
    const auto accepts = [](const char* type, int inlet) {
      unsigned int mask = 0;
      yse_patcher_get_inlet_info(type, inlet, nullptr, nullptr, nullptr, &mask);
      return mask;
    };
    CHECK(accepts("~comb", 0) == (YSE_IN_ACCEPTS_BUFFER | YSE_IN_ACCEPTS_LIST));
    CHECK(accepts("~delay", 0) == (YSE_IN_ACCEPTS_BUFFER | YSE_IN_ACCEPTS_FLOAT |
                                   YSE_IN_ACCEPTS_INT | YSE_IN_ACCEPTS_LIST));
    CHECK(accepts("~buffer", 0) == YSE_IN_ACCEPTS_LIST);

    char* json = yse_patcher_get_metadata_json();
    REQUIRE(json != nullptr);
    auto parsed = nlohmann::json::parse(json, nullptr, false);
    yse_free_string(json);
    REQUIRE_FALSE(parsed.is_discarded());
    CHECK(parsed["~sflist"]["inlets"][0]["accepts"] == nlohmann::json::array({"LIST"}));
    CHECK(parsed["~fzero"]["inlets"][0]["accepts"] == nlohmann::json::array({"BUFFER", "LIST"}));
  }

  TEST_CASE("c-api metadata: the word-message inlets of ~vectral, ~normalize and ~phasor "
            "report a list (#1370)") {
    // A message box's 'clear' or 'reset' reaches a host's cord as a list; a
    // host gates the cord on these.
    const auto accepts = [](const char* type, int inlet) {
      unsigned int mask = 0;
      yse_patcher_get_inlet_info(type, inlet, nullptr, nullptr, nullptr, &mask);
      return mask;
    };
    const unsigned int numbers = YSE_IN_ACCEPTS_BUFFER | YSE_IN_ACCEPTS_FLOAT | YSE_IN_ACCEPTS_INT;
    CHECK(accepts("~vectral", 0) == (numbers | YSE_IN_ACCEPTS_LIST));
    CHECK(accepts("~normalize", 1) == (numbers | YSE_IN_ACCEPTS_LIST));
    CHECK(accepts("~phasor", 1) == (YSE_IN_ACCEPTS_FLOAT | YSE_IN_ACCEPTS_INT));

    char* json = yse_patcher_get_metadata_json();
    REQUIRE(json != nullptr);
    auto parsed = nlohmann::json::parse(json, nullptr, false);
    yse_free_string(json);
    REQUIRE_FALSE(parsed.is_discarded());
    CHECK(parsed["~phasor"]["inlets"][0]["accepts"] ==
          nlohmann::json::array({"BUFFER", "FLOAT", "INT", "BANG", "LIST"}));
    CHECK(parsed["~info"]["inlets"][0]["accepts"] == nlohmann::json::array({"BANG", "LIST"}));
  }

  TEST_CASE("c-api metadata: the right inlets of ~comb, ~teeth, ~delay and ~biquad report a "
            "list (#1367)") {
    // Each documents the left inlet's lists and words; a host gates a list
    // cord on these.
    const auto accepts = [](const char* type, int inlet) {
      unsigned int mask = 0;
      yse_patcher_get_inlet_info(type, inlet, nullptr, nullptr, nullptr, &mask);
      return mask;
    };
    const unsigned int numbersAndList =
        YSE_IN_ACCEPTS_BUFFER | YSE_IN_ACCEPTS_FLOAT | YSE_IN_ACCEPTS_INT | YSE_IN_ACCEPTS_LIST;
    CHECK(accepts("~comb", 3) == numbersAndList);
    CHECK(accepts("~teeth", 5) == numbersAndList);
    CHECK(accepts("~delay", 1) == numbersAndList);
    CHECK(accepts("~biquad", 1) == numbersAndList);
  }

  TEST_CASE("c-api metadata: the patcher type lists its name argument (#1260)") {
    // A host that checks typed creation arguments against these parameters
    // must accept `patcher gain`: one free-text `name`, empty by default.
    REQUIRE(yse_patcher_get_param_count("patcher") == 1);
    const char* pname = nullptr;
    const char* pdoc = nullptr;
    const char* pdef = nullptr;
    const char* prange = nullptr;
    yse_patcher_get_param_info("patcher", 0, &pname, &pdoc, &pdef, &prange);
    REQUIRE(pname != nullptr);
    REQUIRE(pdoc != nullptr);
    REQUIRE(pdef != nullptr);
    REQUIRE(prange != nullptr);
    CHECK(std::string(pname) == "name");
    CHECK(std::string(pdef).empty());
    CHECK(std::string(prange) == "any text");
    CHECK(std::strlen(pdoc) > 0);
  }

  TEST_CASE("c-api metadata: a parameter that takes the rest of the words is variadic (#1372)") {
    // A host checking typed arguments allows any number of words from a
    // variadic parameter on, and flags words past a fixed last parameter.
    const auto variadic = [](const char* type) {
      const int n = yse_patcher_get_param_count(type);
      REQUIRE(n > 0);
      for (int j = 0; j < n - 1; ++j)
        CHECK(yse_patcher_get_param_variadic(type, j) == 0);
      return yse_patcher_get_param_variadic(type, n - 1);
    };
    CHECK(variadic(".pack") == 1); // one word per inlet
    CHECK(variadic(".prepend") == 1); // the whole message
    CHECK(variadic(".print") == 1); // a name, then a line budget
    CHECK(variadic("~lores") == 1); // a cutoff, then a resonance
    CHECK(variadic("~sine") == 0); // `~sine 440 999` ignores the 999
    CHECK(variadic(".decode") == 0); // a list parameter that reads one word

    // Out of range and unknown types are 0, like the other getters.
    CHECK(yse_patcher_get_param_variadic(".pack", -1) == 0);
    CHECK(yse_patcher_get_param_variadic(".pack", yse_patcher_get_param_count(".pack")) == 0);
    CHECK(yse_patcher_get_param_variadic("no_such_object_for_test", 0) == 0);
    CHECK(yse_patcher_get_param_variadic(nullptr, 0) == 0);

    // The bulk JSON carries the same flag on every parameter.
    char* json = yse_patcher_get_metadata_json();
    REQUIRE(json != nullptr);
    auto parsed = nlohmann::json::parse(json, nullptr, false);
    yse_free_string(json);
    REQUIRE_FALSE(parsed.is_discarded());
    for (auto it = parsed.begin(); it != parsed.end(); ++it) {
      const std::string& name = it.key();
      CAPTURE(name);
      const auto& params = it.value()["params"];
      for (std::size_t j = 0; j < params.size(); ++j) {
        REQUIRE(params[j].find("variadic") != params[j].end());
        CHECK(params[j]["variadic"] ==
              (yse_patcher_get_param_variadic(name.c_str(), static_cast<int>(j)) == 1));
      }
    }
    CHECK(parsed[".unpack"]["params"][0]["variadic"] == true);
    CHECK(parsed["~sine"]["params"][0]["variadic"] == false);
  }

  TEST_CASE("c-api metadata: optional out-pointers may be null") {
    const int n = yse_patcher_get_type_count();
    REQUIRE(n > 0);
    const char* name = yse_patcher_get_type_name(0);

    // All-null out-pointers must not crash even if the type has ports.
    yse_patcher_get_inlet_info(name, 0, nullptr, nullptr, nullptr, nullptr);
    yse_patcher_get_outlet_info(name, 0, nullptr, nullptr, nullptr, nullptr);
    yse_patcher_get_param_info(name, 0, nullptr, nullptr, nullptr, nullptr);
  }

  TEST_CASE("c-api metadata: unknown type names return empty/sentinel values") {
    const char* missing = "no_such_object_for_test";
    CHECK(yse_patcher_get_inlet_count(missing) == 0);
    CHECK(yse_patcher_get_outlet_count(missing) == 0);
    CHECK(yse_patcher_get_param_count(missing) == 0);
    CHECK(yse_patcher_get_type_category(missing) == YSE_PCAT_UNSET);
    CHECK(yse_patcher_get_type_is_dsp(missing) == 0);

    const char* desc = yse_patcher_get_type_description(missing);
    REQUIRE(desc != nullptr);
    CHECK(desc[0] == '\0');

    // NULL type_name is null-safe.
    CHECK(yse_patcher_get_inlet_count(nullptr) == 0);
    CHECK(yse_patcher_get_outlet_count(nullptr) == 0);
    CHECK(yse_patcher_get_param_count(nullptr) == 0);
  }

  TEST_CASE("c-api metadata: get_type_name out-of-range returns empty string") {
    const int n = yse_patcher_get_type_count();
    const char* s = yse_patcher_get_type_name(n);
    REQUIRE(s != nullptr);
    CHECK(s[0] == '\0');

    const char* s2 = yse_patcher_get_type_name(-1);
    REQUIRE(s2 != nullptr);
    CHECK(s2[0] == '\0');
  }

  TEST_CASE("c-api metadata: bulk JSON matches dump_patcher_meta snapshot per-object") {
    // Acceptance criterion #3 on issue #105: the C API's bulk JSON must
    // mirror the committed snapshot produced by
    // tools/dump_patcher_metadata. The snapshot lives next to the
    // Sphinx hook that consumes it.
    //
    // The snapshot is generated on Windows, but pRegistry still omits the
    // MIDI objects that hold a device port (`.midiout`, the input family,
    // `.sysexin`) where YSE_ENABLE_MIDI_DEVICE is off — Android and macOS —
    // so there the live registry is a strict subset of the snapshot. We
    // therefore assert per-object equality for every type the live registry
    // exposes, rather than whole-object equality of the two trees. The
    // carve-out used to be much larger: until issue #746 the whole MIDI
    // sender family was Windows-only, so Linux was a subset too.
    const std::string snapshot_path = std::string(YSE_TEST_FIXTURES_DIR) +
                                      "/../../../documentation/source/_data/patcher_objects.json";
    std::ifstream f(snapshot_path);
    if (!f.is_open()) {
      // Snapshot not shipped in this build (e.g. on Android, where
      // the fixtures path points into the APK's internal data dir).
      MESSAGE("snapshot not found at " << snapshot_path << " - skipping parity check");
      return;
    }
    std::stringstream ss;
    ss << f.rdbuf();
    auto snapshot = nlohmann::json::parse(ss.str(), nullptr, false);
    REQUIRE_FALSE(snapshot.is_discarded());

    char* json = yse_patcher_get_metadata_json();
    REQUIRE(json != nullptr);
    auto live = nlohmann::json::parse(json, nullptr, false);
    yse_free_string(json);
    REQUIRE_FALSE(live.is_discarded());

    for (auto it = live.begin(); it != live.end(); ++it) {
      const std::string& key = it.key();
      CAPTURE(key);
      const auto snap_it = snapshot.find(key);
      REQUIRE(snap_it != snapshot.end());
      CHECK(it.value() == *snap_it);
    }
  }

  TEST_CASE("c-api metadata: categories and the MIDI-device flag agree across the API (#870)") {
    // Editors build palettes from either the per-type getter or the bulk JSON;
    // the two must name the same category. The name table is the one the
    // YsePCategory header documents (value name without the YSE_PCAT_ prefix).
    const std::map<YsePCategory, std::string> names = {
        {YSE_PCAT_OSC, "OSC"},
        {YSE_PCAT_FILTER, "FILTER"},
        {YSE_PCAT_MATH, "MATH"},
        {YSE_PCAT_GENERIC, "GENERIC"},
        {YSE_PCAT_GUI, "GUI"},
        {YSE_PCAT_TIME, "TIME"},
        {YSE_PCAT_MIDI, "MIDI"},
        {YSE_PCAT_ROUTING, "ROUTING"},
        {YSE_PCAT_CONTROL, "CONTROL"},
        {YSE_PCAT_LIST, "LIST"},
        {YSE_PCAT_STRING, "STRING"},
        {YSE_PCAT_COLLECTION, "COLLECTION"},
        {YSE_PCAT_DICT, "DICT"},
        {YSE_PCAT_ARRAY, "ARRAY"},
        {YSE_PCAT_RANDOM, "RANDOM"},
        {YSE_PCAT_IO, "IO"},
        {YSE_PCAT_ENCAPSULATION, "ENCAPSULATION"},
        {YSE_PCAT_SEQUENCE, "SEQUENCE"},
        {YSE_PCAT_ANALYSIS, "ANALYSIS"},
        {YSE_PCAT_DYNAMICS, "DYNAMICS"},
        {YSE_PCAT_SAMPLING, "SAMPLING"},
        {YSE_PCAT_SPECTRAL, "SPECTRAL"},
        {YSE_PCAT_DELAY, "DELAY"},
    };

    char* json = yse_patcher_get_metadata_json();
    REQUIRE(json != nullptr);
    auto parsed = nlohmann::json::parse(json, nullptr, false);
    yse_free_string(json);
    REQUIRE_FALSE(parsed.is_discarded());

    for (auto it = parsed.begin(); it != parsed.end(); ++it) {
      const std::string& name = it.key();
      CAPTURE(name);
      const YsePCategory cat = yse_patcher_get_type_category(name.c_str());
      REQUIRE(names.count(cat) == 1);
      CHECK(it.value()["category"] == names.at(cat));
      REQUIRE(it.value().find("requires_midi_device") != it.value().end());
      CHECK(it.value()["requires_midi_device"].is_boolean());
      CHECK(it.value()["requires_midi_device"] ==
            YSE::PATCHER::Register().RequiresMidiDevice(name));
    }

    // A few anchors per new category, so a mapping slip (two cases returning
    // the same value) cannot pass as a consistent pair.
    CHECK(yse_patcher_get_type_category(".gate") == YSE_PCAT_ROUTING);
    CHECK(yse_patcher_get_type_category(".trigger") == YSE_PCAT_CONTROL);
    CHECK(yse_patcher_get_type_category(".pack") == YSE_PCAT_LIST);
    CHECK(yse_patcher_get_type_category(".sprintf") == YSE_PCAT_STRING);
    CHECK(yse_patcher_get_type_category(".coll") == YSE_PCAT_COLLECTION);
    CHECK(yse_patcher_get_type_category(".dict") == YSE_PCAT_DICT);
    CHECK(yse_patcher_get_type_category(".array") == YSE_PCAT_ARRAY);
    CHECK(yse_patcher_get_type_category(".random") == YSE_PCAT_RANDOM);
    CHECK(yse_patcher_get_type_category("~dac") == YSE_PCAT_IO);
    CHECK(yse_patcher_get_type_category("patcher") == YSE_PCAT_ENCAPSULATION);
    CHECK(yse_patcher_get_type_category(".qlist") == YSE_PCAT_SEQUENCE);
    CHECK(parsed[".noteon"]["requires_midi_device"] == false);
#if YSE_ENABLE_MIDI_DEVICE
    CHECK(parsed[".midiin"]["requires_midi_device"] == true);
#endif
  }

  TEST_CASE("c-api metadata: bulk JSON contains every registered type") {
    char* json = yse_patcher_get_metadata_json();
    REQUIRE(json != nullptr);

    auto parsed = nlohmann::json::parse(json, nullptr, false);
    yse_free_string(json);
    REQUIRE_FALSE(parsed.is_discarded());
    REQUIRE(parsed.is_object());

    const int n = yse_patcher_get_type_count();
    REQUIRE(static_cast<int>(parsed.size()) == n);

    auto hasKey = [](const nlohmann::json& obj, const char* key) {
      return obj.find(key) != obj.end();
    };
    for (int i = 0; i < n; ++i) {
      const char* name = yse_patcher_get_type_name(i);
      CAPTURE(name);
      REQUIRE(hasKey(parsed, name));
      const auto& entry = parsed[name];
      CHECK(hasKey(entry, "category"));
      CHECK(hasKey(entry, "description"));
      CHECK(hasKey(entry, "is_dsp"));
      CHECK(hasKey(entry, "inlets"));
      CHECK(hasKey(entry, "outlets"));
      CHECK(hasKey(entry, "params"));
    }
  }

} // TEST_SUITE
