/*
  ==============================================================================

    sfzModel.cpp
    SFZ v1 opcode-subset parser + region model (issue #173).
    Contract: docs/design/sfz_opcode_subset.md.

  ==============================================================================
*/

#include "sfzModel.hpp"

#include "../implementations/logImplementation.h"
#include "../utils/fileFunctions.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <map>
#include <numeric>
#include <sstream>
#include <utility>

namespace YSE {
  namespace DSP {

    namespace {

      // ---- small string helpers -------------------------------------------

      std::string toLower(std::string s) {
        std::transform(s.begin(), s.end(), s.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return s;
      }

      // Log an SFZ parse note through the engine log facility. All parsing is
      // offline (slow pool), so this never runs on the audio thread.
      void logSFZ(ERROR_CODE code, const std::string& source, const std::string& detail) {
        std::string msg = "[sfz";
        if (!source.empty()) msg += " " + source;
        msg += "] " + detail;
        INTERNAL::LogImpl().emit(code, msg);
      }

      // Normalise backslashes to forward slashes (SFZ files from Windows tools
      // use '\'). Forward slashes work on every platform we target.
      std::string normaliseSeparators(std::string p) {
        std::replace(p.begin(), p.end(), '\\', '/');
        return p;
      }

      // Strip SFZ comments: line comments ("// ... EOL") and C-style block
      // comments ("/* ... */", possibly multi-line). Done before tokenising.
      std::string stripComments(const std::string& in) {
        std::string out;
        out.reserve(in.size());
        bool inBlock = false;
        for (size_t i = 0; i < in.size(); ++i) {
          if (inBlock) {
            if (in[i] == '*' && i + 1 < in.size() && in[i + 1] == '/') {
              inBlock = false;
              ++i;
            }
            continue;
          }
          if (in[i] == '/' && i + 1 < in.size() && in[i + 1] == '*') {
            inBlock = true;
            ++i;
            continue;
          }
          if (in[i] == '/' && i + 1 < in.size() && in[i + 1] == '/') {
            // line comment: skip to end of line (keep the newline)
            while (i < in.size() && in[i] != '\n')
              ++i;
            if (i < in.size()) out += '\n';
            continue;
          }
          out += in[i];
        }
        return out;
      }

      // ---- value parsing --------------------------------------------------

      // Parse an integer, tolerating a leading/trailing sign and stray space.
      bool parseIntValue(const std::string& v, int& out) {
        if (v.empty()) return false;
        char* end = nullptr;
        long n = std::strtol(v.c_str(), &end, 10);
        if (end == v.c_str()) return false;
        while (*end == ' ' || *end == '\t')
          ++end;
        if (*end != '\0') return false;
        out = static_cast<int>(n);
        return true;
      }

      bool parseLongValue(const std::string& v, long& out) {
        if (v.empty()) return false;
        char* end = nullptr;
        long n = std::strtol(v.c_str(), &end, 10);
        if (end == v.c_str()) return false;
        while (*end == ' ' || *end == '\t')
          ++end;
        if (*end != '\0') return false;
        out = n;
        return true;
      }

      bool parseFloatValue(const std::string& v, float& out) {
        if (v.empty()) return false;
        char* end = nullptr;
        double n = std::strtod(v.c_str(), &end);
        if (end == v.c_str()) return false;
        while (*end == ' ' || *end == '\t')
          ++end;
        if (*end != '\0') return false;
        out = static_cast<float>(n);
        return true;
      }

      // Note name -> MIDI number, middle-C convention c4 = 60 (SFZ/sfizz
      // default). Accepts plain integers, or note names like c4, f#3, bb2,
      // c-1. Returns false on anything unrecognised.
      bool parseKeyValue(const std::string& raw, int& out) {
        std::string v = raw;
        // trim
        while (!v.empty() && (v.front() == ' ' || v.front() == '\t'))
          v.erase(v.begin());
        while (!v.empty() && (v.back() == ' ' || v.back() == '\t'))
          v.pop_back();
        if (v.empty()) return false;

        // plain integer?
        int asInt = 0;
        if (parseIntValue(v, asInt)) {
          out = asInt;
          return true;
        }

        std::string low = toLower(v);
        size_t idx = 0;
        int semitone;
        switch (low[idx]) {
        case 'c':
          semitone = 0;
          break;
        case 'd':
          semitone = 2;
          break;
        case 'e':
          semitone = 4;
          break;
        case 'f':
          semitone = 5;
          break;
        case 'g':
          semitone = 7;
          break;
        case 'a':
          semitone = 9;
          break;
        case 'b':
          semitone = 11;
          break;
        default:
          return false;
        }
        ++idx;
        // accidental
        if (idx < low.size() && (low[idx] == '#' || low[idx] == 's')) {
          semitone += 1;
          ++idx;
        } else if (idx < low.size() && low[idx] == 'b') {
          semitone -= 1;
          ++idx;
        }
        if (idx >= low.size()) return false; // needs an octave
        int octave = 0;
        if (!parseIntValue(low.substr(idx), octave)) return false;
        int note = (octave + 1) * 12 + semitone;
        if (note < 0 || note > 127) return false;
        out = note;
        return true;
      }

      // A key-switch key: a key name or number on the keyboard.
      bool parseSwitchKey(const std::string& raw, int& out) {
        int key = 0;
        if (!parseKeyValue(raw, key) || key < 0 || key > 127) return false;
        out = key;
        return true;
      }

      bool parseLoopMode(const std::string& v, int& out) {
        std::string low = toLower(v);
        if (low == "no_loop") {
          out = SFZ_NO_LOOP;
          return true;
        }
        if (low == "one_shot") {
          out = SFZ_ONE_SHOT;
          return true;
        }
        if (low == "loop_continuous") {
          out = SFZ_LOOP_CONTINUOUS;
          return true;
        }
        if (low == "loop_sustain") {
          out = SFZ_LOOP_SUSTAIN;
          return true;
        }
        return false;
      }

      bool parseOffMode(const std::string& v, int& out) {
        std::string low = toLower(v);
        if (low == "fast") {
          out = SFZ_OFF_FAST;
          return true;
        }
        if (low == "normal") {
          out = SFZ_OFF_NORMAL;
          return true;
        }
        return false;
      }

      bool parseTrigger(const std::string& v, int& out, int& heldNotes) {
        std::string low = toLower(v);
        heldNotes = SFZ_HELD_ANY;
        if (low == "attack") {
          out = SFZ_TRIGGER_ATTACK;
          return true;
        }
        if (low == "first" || low == "legato") {
          out = SFZ_TRIGGER_ATTACK;
          heldNotes = low == "first" ? SFZ_HELD_NONE : SFZ_HELD_SOME;
          return true;
        }
        if (low == "release") {
          out = SFZ_TRIGGER_RELEASE;
          return true;
        }
        if (low == "release_key") {
          out = SFZ_TRIGGER_RELEASE_KEY;
          return true;
        }
        return false;
      }

      bool parseCurve(const std::string& v, int& out) {
        std::string low = toLower(v);
        if (low == "gain") {
          out = SFZ_CURVE_GAIN;
          return true;
        }
        if (low == "power") {
          out = SFZ_CURVE_POWER;
          return true;
        }
        return false;
      }

      // Filters past two poles, shelves and the like are not supported: such a
      // region plays unfiltered.
      bool parseFilterType(const std::string& v, int& out) {
        static const std::map<std::string, int> types{
            {"lpf_1p", SFZ_FILTER_LPF_1P}, {"lpf_2p", SFZ_FILTER_LPF_2P},
            {"hpf_1p", SFZ_FILTER_HPF_1P}, {"hpf_2p", SFZ_FILTER_HPF_2P},
            {"bpf_1p", SFZ_FILTER_BPF_1P}, {"bpf_2p", SFZ_FILTER_BPF_2P},
            {"brf_1p", SFZ_FILTER_BRF_2P}, {"brf_2p", SFZ_FILTER_BRF_2P},
        };
        const auto it = types.find(toLower(v));
        out = it != types.end() ? it->second : SFZ_FILTER_OFF;
        return it != types.end();
      }

      // Where a numeric opcode goes, and the values it can have.
      struct numberField {
        float* value = nullptr; // null: no such opcode
        float lo = 0.0f, hi = 0.0f;
        float scale = 1.0f; // from the unit in the file to that of the model
      };

      // The part of an envelope that `name` ("attack") sets: its time, or its
      // sustain in percent. Times lie in lowest..100 s, a sustain in the same
      // range.
      template <typename Envelope>
      numberField envelopeField(Envelope& e, const std::string& name, float lowest) {
        if (name == "delay") return {&e.delay, lowest, 100.0f};
        if (name == "attack") return {&e.attack, lowest, 100.0f};
        if (name == "hold") return {&e.hold, lowest, 100.0f};
        if (name == "decay") return {&e.decay, lowest, 100.0f};
        if (name == "sustain") return {&e.sustain, lowest, 100.0f, 0.01f};
        if (name == "release") return {&e.release, lowest, 100.0f};
        return {};
      }

      numberField lfoField(sfzLfo& lfo, const std::string& name, float depth) {
        if (name == "delay") return {&lfo.delay, 0.0f, 100.0f};
        if (name == "fade") return {&lfo.fade, 0.0f, 100.0f};
        if (name == "freq") return {&lfo.freq, 0.0f, SFZ_MAX_LFO_FREQ};
        if (name == "depth") return {&lfo.depth, -depth, depth};
        return {};
      }

      // The number that a filter, envelope or LFO opcode sets. The opcodes of the
      // amplitude envelope itself are not among them (applyOpcode()).
      numberField shapeField(sfzRegion& r, const std::string& op) {
        if (op == "cutoff") return {&r.cutoff, 0.0f, 20000.0f};
        if (op == "resonance") return {&r.resonance, -60.0f, 60.0f};
        if (op == "fil_keytrack") return {&r.filterKeytrack, -1200.0f, 1200.0f};
        if (op == "fil_veltrack") return {&r.filterVeltrack, -12000.0f, 12000.0f};

        const size_t split = op.find('_');
        if (split == std::string::npos) return {};
        const std::string part = op.substr(0, split);
        const std::string name = op.substr(split + 1);
        if (part == "amplfo") return lfoField(r.ampLfo, name, SFZ_MAX_LFO_DB);
        if (part == "fillfo") return lfoField(r.filterLfo, name, SFZ_MAX_LFO_CENTS);
        if (part == "pitchlfo") return lfoField(r.pitchLfo, name, SFZ_MAX_LFO_CENTS);

        const bool byVelocity = name.compare(0, 4, "vel2") == 0;
        if (part == "ampeg")
          return byVelocity ? envelopeField(r.egVelocity, name.substr(4), -100.0f) : numberField{};
        if (part != "fileg" && part != "pitcheg") return {};
        sfzEnvelope& e = part == "fileg" ? r.filterEg : r.pitchEg;
        if (name == "depth") return {&e.depth, -12000.0f, 12000.0f};
        if (name == "vel2depth") return {&e.depthVelocity, -12000.0f, 12000.0f};
        return byVelocity ? envelopeField(e.velocity, name.substr(4), -100.0f)
                          : envelopeField(e, name, 0.0f);
      }

      // Split the controller off an opcode: "xfin_locc7" is "xfin_locc" and 7.
      // False for an opcode that ends in no controller number.
      bool splitController(const std::string& op, std::string& base, int& number) {
        const size_t last = op.find_last_not_of("0123456789");
        if (last == std::string::npos || last + 1 == op.size() || last < 1) return false;
        if (op.compare(last - 1, 2, "cc") != 0) return false;
        base = op.substr(0, last + 1);
        const std::string digits = op.substr(last + 1);
        number = digits.size() > 4 ? SFZ_CONTROLLERS : std::stoi(digits);
        return true;
      }

      // The region opcodes with a controller that we recognise, by one name each:
      // an opcode with several spellings must merge as one. Empty for others.
      std::string controllerOpcode(const std::string& base) {
        static const char* const known[][2] = {
            {"locc", "locc"},
            {"hicc", "hicc"},
            {"on_locc", "on_locc"},
            {"on_hicc", "on_hicc"},
            {"xfin_locc", "xfin_locc"},
            {"xfin_hicc", "xfin_hicc"},
            {"xfout_locc", "xfout_locc"},
            {"xfout_hicc", "xfout_hicc"},
            {"volume_oncc", "volume_oncc"},
            {"volume_cc", "volume_oncc"},
            {"gain_oncc", "volume_oncc"},
            {"gain_cc", "volume_oncc"},
            {"amplitude_oncc", "amplitude_oncc"},
            {"amplitude_cc", "amplitude_oncc"},
            {"pan_oncc", "pan_oncc"},
            {"pan_cc", "pan_oncc"},
            {"tune_oncc", "tune_oncc"},
            {"tune_cc", "tune_oncc"},
            {"pitch_oncc", "tune_oncc"},
            {"pitch_cc", "tune_oncc"},
            {"cutoff_oncc", "cutoff_oncc"},
            {"cutoff_cc", "cutoff_oncc"},
        };
        for (const auto& k : known) {
          if (base == k[0]) return k[1];
        }
        // pitchlfo_depthccN is the name in SFZ v1, pitchlfo_depth_onccN in ARIA.
        for (const char* lfo : {"amplfo", "fillfo", "pitchlfo"}) {
          for (const char* part : {"_depth", "_freq"}) {
            const std::string name = std::string(lfo) + part;
            for (const char* spelling : {"cc", "_oncc", "_cc"}) {
              if (base == name + spelling) return name + "cc";
            }
          }
        }
        return std::string();
      }

      // Where a controllerOpcode() of an LFO goes, and how far it can reach.
      struct lfoControllerField {
        std::vector<sfzControllerDepth>* list = nullptr; // null: not one of an LFO
        float limit = 0.0f;
      };

      lfoControllerField lfoControllers(sfzRegion& r, const std::string& base) {
        if (base == "amplfo_depthcc") return {&r.ampLfo.depthCC, SFZ_MAX_LFO_DB};
        if (base == "fillfo_depthcc") return {&r.filterLfo.depthCC, SFZ_MAX_LFO_CENTS};
        if (base == "pitchlfo_depthcc") return {&r.pitchLfo.depthCC, SFZ_MAX_LFO_CENTS};
        // SFZ allows more than the frequency itself can be.
        if (base == "amplfo_freqcc") return {&r.ampLfo.freqCC, 200.0f};
        if (base == "fillfo_freqcc") return {&r.filterLfo.freqCC, 200.0f};
        if (base == "pitchlfo_freqcc") return {&r.pitchLfo.freqCC, 200.0f};
        return {};
      }

      // The set of opcodes we recognise (IN, per spec §4). Anything outside
      // this set is skipped-and-logged rather than failing the parse.
      bool isKnownOpcode(const std::string& op) {
        static const char* const known[] = {
            "sample",       "default_path",    "lokey",         "hikey",
            "key",          "pitch_keycenter", "lovel",         "hivel",
            "tune",         "pitch",           "transpose",     "pitch_keytrack",
            "loop_mode",    "loop_start",      "loop_end",      "offset",
            "end",          "volume",          "pan",           "amp_veltrack",
            "xfin_lovel",   "xfin_hivel",      "xfout_lovel",   "xfout_hivel",
            "xfin_lokey",   "xfin_hikey",      "xfout_lokey",   "xfout_hikey",
            "xf_velcurve",  "xf_keycurve",     "ampeg_delay",   "ampeg_attack",
            "ampeg_hold",   "ampeg_decay",     "ampeg_sustain", "ampeg_release",
            "group",        "polyphony_group", "off_by",        "off_mode",
            "seq_position", "seq_length",      "lorand",        "hirand",
            "trigger",      "rt_decay",        "sw_lokey",      "sw_hikey",
            "sw_last",      "sw_down",         "sw_up",         "sw_previous",
            "sw_default",   "sw_label",        "xf_cccurve",    "bend_up",
            "bend_down",    "fil_type",        "fil_keycenter",
        };
        for (const char* k : known) {
          if (op == k) return true;
        }
        sfzRegion r;
        return shapeField(r, op).value != nullptr;
      }

      // ---- opcode dictionaries + merge ------------------------------------

      using OpcodeMap = std::map<std::string, std::string>;

      // The one name under which an opcode with several spellings merges.
      std::string mergedName(const std::string& op) {
        if (op == "pitch") return "tune";
        if (op == "polyphony_group") return "group";
        return op;
      }

      // Innermost wins: global <- master <- group <- region-own. `key` is
      // shorthand for three opcodes, so it replaces those of the outer headers.
      void mergeInto(OpcodeMap& dst, const OpcodeMap& src) {
        const auto key = src.find("key");
        int note = 0;
        if (key != src.end() && parseKeyValue(key->second, note)) {
          for (const char* replaced : {"lokey", "hikey", "pitch_keycenter"})
            dst.erase(replaced);
        }
        for (const auto& kv : src)
          dst[kv.first] = kv.second;
      }

      // The entry of `controller` in one of a region's lists, added if new.
      template <typename Entry> Entry& entryFor(std::vector<Entry>& list, int controller) {
        auto it = std::find_if(list.begin(), list.end(),
                               [controller](const Entry& e) { return e.controller == controller; });
        if (it != list.end()) return *it;
        list.emplace_back();
        list.back().controller = controller;
        return list.back();
      }

      // Switch key `key` was pressed: it takes over in every range that holds
      // it. A key that no sw_last names is an ordinary note and changes nothing,
      // also inside a range (as in sfizz). A sw_last outside its own range still
      // works.
      void selectSwitch(const sfzInstrument& inst, sfzKeyState& keys, int key) {
        const bool isSwitch = std::any_of(inst.regions.begin(), inst.regions.end(),
                                          [key](const sfzRegion& r) { return r.swLast == key; });
        if (!isSwitch) return;
        for (const sfzRegion& r : inst.regions) {
          if (r.swLast == SFZ_NO_KEY) continue;
          if (r.swLast == key || (key >= r.swLokey && key <= r.swHikey))
            keys.last[static_cast<std::size_t>(r.switchRange)] = key;
        }
      }

    } // namespace

    // -----------------------------------------------------------------------
    // Parser
    // -----------------------------------------------------------------------

    // A running builder that flattens the four-level header hierarchy into a
    // region table as regions are encountered.
    namespace {

      struct Parser {
        sfzInstrument inst;
        std::string source;
        std::string sfzDir;

        OpcodeMap globalOps;
        OpcodeMap masterOps;
        OpcodeMap groupOps;
        std::string defaultPath; // running, updated wherever default_path appears

        // De-dup sample table. Keyed by the resolved lookup string.
        std::map<std::string, int> sampleIndexByKey;

        // Key switches: the distinct ranges, the labels and the sw_default keys.
        std::vector<std::pair<int, int>> switchRanges;
        std::map<int, std::string> switchLabels;
        std::vector<int> switchDefaults; // in file order
        bool switchRangesFull = false;

        // <control>: set_ccN and label_ccN.
        std::map<int, float> controllerStarts;
        std::map<int, std::string> controllerLabels;

        // What was not used, by name.
        std::map<std::string, sfzSkipped> skipped;
        std::map<std::string, sfzSkipped> badValues;

        static void note(std::map<std::string, sfzSkipped>& list, const std::string& name,
                         const std::string& value) {
          sfzSkipped& entry = list[name];
          if (entry.count++ == 0) {
            entry.name = name;
            entry.value = value;
          }
        }

        void badValue(const std::string& op, const std::string& value) {
          note(badValues, op, value);
          logSFZ(E_WARNING, source, "malformed value for '" + op + "': '" + value + "'");
        }

        void finaliseSkipped() {
          for (const auto& kv : skipped)
            inst.skipped.push_back(kv.second);
          for (const auto& kv : badValues)
            inst.badValues.push_back(kv.second);
        }

        // Resolve a sample= value to a table index, or -1 to drop the region.
        int resolveSample(const std::string& rawValue) {
          std::string value = rawValue;
          // trim
          while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
            value.erase(value.begin());
          while (!value.empty() && (value.back() == ' ' || value.back() == '\t'))
            value.pop_back();

          if (value.empty()) return -1;

          if (toLower(value) == "*silence") {
            auto it = sampleIndexByKey.find("*silence");
            if (it != sampleIndexByKey.end()) return it->second;
            sfzSample s;
            s.silence = true;
            int idx = static_cast<int>(inst.samples.size());
            inst.samples.push_back(s);
            sampleIndexByKey["*silence"] = idx;
            return idx;
          }

          std::string rel = normaliseSeparators(value);
          std::string resolved;
          if (IsPathAbsolute(rel)) {
            resolved = rel;
          } else {
            std::string prefix = normaliseSeparators(defaultPath);
            std::string base = sfzDir;
            if (!base.empty() && base.back() != '/' && base.back() != '\\') base += '/';
            if (!prefix.empty() && prefix.back() != '/') prefix += '/';
            resolved = base + prefix + rel;
          }

          if (!FileExists(resolved)) {
            logSFZ(E_FILE_NOT_FOUND, source, "sample not found, region dropped: " + resolved);
            auto& missing = inst.missingSamples;
            if (std::find(missing.begin(), missing.end(), resolved) == missing.end())
              missing.push_back(resolved);
            return -1;
          }

          auto it = sampleIndexByKey.find(resolved);
          if (it != sampleIndexByKey.end()) return it->second;
          sfzSample s;
          s.path = resolved;
          int idx = static_cast<int>(inst.samples.size());
          inst.samples.push_back(s);
          sampleIndexByKey[resolved] = idx;
          return idx;
        }

        // Apply one opcode to a region under construction. Malformed known
        // values are logged as warnings and the default is kept.
        void applyOpcode(sfzRegion& r, const std::string& op, const std::string& value) {
          std::string base;
          int controller = 0;
          if (splitController(op, base, controller)) {
            applyControllerOpcode(r, base, controller, value);
            return;
          }

          int i = 0;
          long l = 0;
          float f = 0.0f;

          auto warnBad = [&]() { badValue(op, value); };
          const numberField number = shapeField(r, op);
          if (number.value != nullptr) {
            if (parseFloatValue(value, f) && std::isfinite(f))
              *number.value = std::max(number.lo, std::min(number.hi, f)) * number.scale;
            else
              warnBad();
            return;
          }
          auto setSwitchKey = [&](int& key) {
            if (parseSwitchKey(value, i))
              key = i;
            else
              warnBad();
          };

          if (op == "lokey") {
            if (parseKeyValue(value, i))
              r.lokey = i;
            else
              warnBad();
          } else if (op == "hikey") {
            if (parseKeyValue(value, i))
              r.hikey = i;
            else
              warnBad();
          } else if (op == "key") {
            if (parseKeyValue(value, i)) {
              r.lokey = r.hikey = r.pitchKeycenter = i;
            } else
              warnBad();
          } else if (op == "pitch_keycenter") {
            if (parseKeyValue(value, i))
              r.pitchKeycenter = i;
            else
              warnBad();
          } else if (op == "lovel") {
            if (parseIntValue(value, i))
              r.lovel = i;
            else
              warnBad();
          } else if (op == "hivel") {
            if (parseIntValue(value, i))
              r.hivel = i;
            else
              warnBad();
          } else if (op == "tune") {
            if (parseFloatValue(value, f))
              r.tuneCents = f;
            else
              warnBad();
          } else if (op == "transpose") {
            if (parseIntValue(value, i))
              r.transposeSemis = i;
            else
              warnBad();
          } else if (op == "pitch_keytrack") {
            if (parseFloatValue(value, f))
              r.pitchKeytrack = f;
            else
              warnBad();
          } else if (op == "loop_mode") {
            if (parseLoopMode(value, i))
              r.loopMode = i;
            else
              warnBad();
          } else if (op == "loop_start") {
            if (parseLongValue(value, l))
              r.loopStart = l;
            else
              warnBad();
          } else if (op == "loop_end") {
            if (parseLongValue(value, l))
              r.loopEnd = l;
            else
              warnBad();
          } else if (op == "offset") {
            if (parseLongValue(value, l))
              r.offset = l;
            else
              warnBad();
          } else if (op == "end") {
            if (parseLongValue(value, l))
              r.endFrame = l;
            else
              warnBad();
          } else if (op == "volume") {
            if (parseFloatValue(value, f))
              r.volumeDb = f;
            else
              warnBad();
          } else if (op == "pan") {
            if (parseFloatValue(value, f))
              r.pan = f;
            else
              warnBad();
          } else if (op == "amp_veltrack") {
            if (parseFloatValue(value, f))
              r.ampVeltrack = f;
            else
              warnBad();
          } else if (op == "xfin_lovel") {
            if (parseIntValue(value, i))
              r.xfinLovel = i;
            else
              warnBad();
          } else if (op == "xfin_hivel") {
            if (parseIntValue(value, i))
              r.xfinHivel = i;
            else
              warnBad();
          } else if (op == "xfout_lovel") {
            if (parseIntValue(value, i))
              r.xfoutLovel = i;
            else
              warnBad();
          } else if (op == "xfout_hivel") {
            if (parseIntValue(value, i))
              r.xfoutHivel = i;
            else
              warnBad();
          } else if (op == "xfin_lokey") {
            if (parseKeyValue(value, i))
              r.xfinLokey = i;
            else
              warnBad();
          } else if (op == "xfin_hikey") {
            if (parseKeyValue(value, i))
              r.xfinHikey = i;
            else
              warnBad();
          } else if (op == "xfout_lokey") {
            if (parseKeyValue(value, i))
              r.xfoutLokey = i;
            else
              warnBad();
          } else if (op == "xfout_hikey") {
            if (parseKeyValue(value, i))
              r.xfoutHikey = i;
            else
              warnBad();
          } else if (op == "xf_velcurve") {
            if (parseCurve(value, i))
              r.xfVelcurve = i;
            else
              warnBad();
          } else if (op == "xf_keycurve") {
            if (parseCurve(value, i))
              r.xfKeycurve = i;
            else
              warnBad();
          } else if (op == "ampeg_delay") {
            if (parseFloatValue(value, f))
              r.egDelay = f;
            else
              warnBad();
          } else if (op == "ampeg_attack") {
            if (parseFloatValue(value, f))
              r.egAttack = f;
            else
              warnBad();
          } else if (op == "ampeg_hold") {
            if (parseFloatValue(value, f))
              r.egHold = f;
            else
              warnBad();
          } else if (op == "ampeg_decay") {
            if (parseFloatValue(value, f))
              r.egDecay = f;
            else
              warnBad();
          } else if (op == "ampeg_sustain") {
            if (parseFloatValue(value, f))
              r.egSustain = f / 100.0f;
            else
              warnBad();
          } else if (op == "ampeg_release") {
            if (parseFloatValue(value, f))
              r.egRelease = f;
            else
              warnBad();
          } else if (op == "group") {
            if (parseIntValue(value, i))
              r.chokeGroup = i;
            else
              warnBad();
          } else if (op == "off_by") {
            if (parseIntValue(value, i))
              r.offBy = i;
            else
              warnBad();
          } else if (op == "off_mode") {
            if (parseOffMode(value, i))
              r.offMode = i;
            else
              warnBad();
          } else if (op == "seq_position") {
            if (parseIntValue(value, i))
              r.seqPosition = i;
            else
              warnBad();
          } else if (op == "seq_length") {
            if (parseIntValue(value, i))
              r.seqLength = i;
            else
              warnBad();
          } else if (op == "lorand") {
            if (parseFloatValue(value, f))
              r.lorand = f;
            else
              warnBad();
          } else if (op == "hirand") {
            if (parseFloatValue(value, f))
              r.hirand = f;
            else
              warnBad();
          } else if (op == "trigger") {
            if (parseTrigger(value, i, r.heldNotes)) {
              r.trigger = i;
            } else {
              note(badValues, op, value);
              logSFZ(E_WARNING, source,
                     "unsupported trigger '" + value + "', region plays at note-on");
            }
          } else if (op == "rt_decay") {
            if (parseFloatValue(value, f))
              r.rtDecay = std::max(0.0f, f);
            else
              warnBad();
          } else if (op == "xf_cccurve") {
            if (parseCurve(value, i))
              r.xfCccurve = i;
            else
              warnBad();
          } else if (op == "bend_up") {
            if (parseDepth(value, 12000.0f, f))
              r.bendUp = f;
            else
              warnBad();
          } else if (op == "bend_down") {
            if (parseDepth(value, 12000.0f, f))
              r.bendDown = f;
            else
              warnBad();
          } else if (op == "fil_type") {
            if (!parseFilterType(value, r.filterType)) {
              note(badValues, op, value);
              logSFZ(E_WARNING, source, "unsupported fil_type '" + value + "', no filter");
            }
          } else if (op == "fil_keycenter") {
            if (parseKeyValue(value, i))
              r.filterKeycenter = i;
            else
              warnBad();
          } else if (op == "sw_last") {
            setSwitchKey(r.swLast);
          } else if (op == "sw_down") {
            setSwitchKey(r.swDown);
          } else if (op == "sw_up") {
            setSwitchKey(r.swUp);
          } else if (op == "sw_previous") {
            setSwitchKey(r.swPrevious);
          } else if (op == "sw_lokey") {
            setSwitchKey(r.swLokey);
          } else if (op == "sw_hikey") {
            setSwitchKey(r.swHikey);
          }
          // sample / default_path / sw_label handled by the caller; unknown
          // and sw_default handled at tokenise time.
        }

        // A finite value, held within +-limit.
        static bool parseDepth(const std::string& value, float limit, float& out) {
          float f = 0.0f;
          if (!parseFloatValue(value, f) || !std::isfinite(f)) return false;
          out = std::max(-limit, std::min(limit, f));
          return true;
        }

        // Apply a controllerOpcode() of `controller` (0..127).
        void applyControllerOpcode(sfzRegion& r, const std::string& base, int controller,
                                   const std::string& value) {
          int i = 0;
          float f = 0.0f;
          bool ok = false;
          if (base == "volume_oncc") {
            ok = parseDepth(value, 144.0f, f);
            if (ok) entryFor(r.volumeCC, controller).depth = f;
          } else if (base == "amplitude_oncc") {
            ok = parseDepth(value, 10000.0f, f);
            if (ok) entryFor(r.amplitudeCC, controller).depth = std::max(0.0f, f);
          } else if (base == "pan_oncc") {
            ok = parseDepth(value, 200.0f, f);
            if (ok) entryFor(r.panCC, controller).depth = f;
          } else if (base == "tune_oncc") {
            ok = parseDepth(value, 12000.0f, f);
            if (ok) entryFor(r.tuneCC, controller).depth = f;
          } else if (base == "cutoff_oncc") {
            ok = parseDepth(value, 12000.0f, f);
            if (ok) entryFor(r.cutoffCC, controller).depth = f;
          } else if (const lfoControllerField lfo = lfoControllers(r, base); lfo.list != nullptr) {
            ok = parseDepth(value, lfo.limit, f);
            if (ok) entryFor(*lfo.list, controller).depth = f;
          } else if (parseIntValue(value, i)) {
            ok = true;
            if (base == "locc")
              entryFor(r.ccRanges, controller).lo = i;
            else if (base == "hicc")
              entryFor(r.ccRanges, controller).hi = i;
            else if (base == "on_locc")
              entryFor(r.ccTriggers, controller).lo = i;
            else if (base == "on_hicc")
              entryFor(r.ccTriggers, controller).hi = i;
            else if (base == "xfin_locc")
              entryFor(r.ccFades, controller).inLo = i;
            else if (base == "xfin_hicc")
              entryFor(r.ccFades, controller).inHi = i;
            else if (base == "xfout_locc")
              entryFor(r.ccFades, controller).outLo = i;
            else if (base == "xfout_hicc")
              entryFor(r.ccFades, controller).outHi = i;
          }
          if (!ok) badValue(base + std::to_string(controller), value);
        }

        // set_ccN / label_ccN in <control>.
        void applyControl(const std::string& base, int controller, const std::string& value) {
          if (base == "label_cc") {
            controllerLabels[controller] = value;
            return;
          }
          float f = 0.0f;
          if (parseFloatValue(value, f) && std::isfinite(f))
            controllerStarts[controller] = std::max(0.0f, std::min(1.0f, f / 127.0f));
          else
            badValue(base + std::to_string(controller), value);
        }

        // Once all regions are known: list the controllers with their start.
        void finaliseControllers() {
          std::map<int, sfzController> found; // ascending
          auto collect = [&found](const auto& list) {
            for (const auto& entry : list)
              found[entry.controller].number = entry.controller;
          };
          for (const sfzRegion& r : inst.regions) {
            collect(r.ccRanges);
            collect(r.ccTriggers);
            collect(r.ccFades);
            collect(r.volumeCC);
            collect(r.amplitudeCC);
            collect(r.panCC);
            collect(r.tuneCC);
            collect(r.cutoffCC);
            for (const sfzLfo* lfo : {&r.ampLfo, &r.filterLfo, &r.pitchLfo}) {
              collect(lfo->freqCC);
              collect(lfo->depthCC);
            }
          }
          for (const auto& kv : controllerStarts)
            found[kv.first].number = kv.first;
          for (const auto& kv : controllerLabels)
            found[kv.first] = sfzController{kv.first, kv.second, 0.0f};

          // Volume, pan and expression do not rest at 0 (as in sfizz).
          const std::map<int, float> defaults{{7, 100.0f / 127.0f}, {10, 0.5f}, {11, 1.0f}};
          for (auto& kv : found) {
            sfzController& c = kv.second;
            const auto given = controllerStarts.find(c.number);
            const auto byMidi = defaults.find(c.number);
            if (given != controllerStarts.end())
              c.start = given->second;
            else if (byMidi != defaults.end())
              c.start = byMidi->second;
            inst.startControllers[static_cast<std::size_t>(c.number)] = c.start;
            inst.controllers.push_back(c);
          }
        }

        // sw_default belongs to the instrument, whichever header sets it.
        void addSwitchDefault(const std::string& value) {
          int key = 0;
          if (parseSwitchKey(value, key))
            switchDefaults.push_back(key);
          else
            badValue("sw_default", value);
        }

        // Give a sw_last region the slot of its switch range.
        void assignSwitchRange(sfzRegion& r) {
          const std::pair<int, int> range(r.swLokey, r.swHikey);
          auto it = std::find(switchRanges.begin(), switchRanges.end(), range);
          if (it == switchRanges.end()) {
            if (switchRanges.size() == static_cast<std::size_t>(SFZ_MAX_SWITCH_RANGES)) {
              if (!switchRangesFull)
                logSFZ(E_WARNING, source,
                       "more than " + std::to_string(SFZ_MAX_SWITCH_RANGES) +
                           " key-switch ranges; the rest are switched together");
              switchRangesFull = true;
              r.switchRange = SFZ_MAX_SWITCH_RANGES - 1;
              return;
            }
            it = switchRanges.insert(switchRanges.end(), range);
          }
          r.switchRange = static_cast<int>(it - switchRanges.begin());
        }

        // Once all regions are known: select the defaults and list the switches.
        void finaliseSwitches() {
          for (int key : switchDefaults) {
            selectSwitch(inst, inst.initialKeys, key);
          }
          std::map<int, std::string> found; // ascending by key
          for (const sfzRegion& r : inst.regions) {
            if (r.swLast != SFZ_NO_KEY) found.emplace(r.swLast, switchLabels[r.swLast]);
          }
          const auto& last = inst.initialKeys.last;
          for (const auto& kv : found) {
            sfzKeySwitch s;
            s.key = kv.first;
            s.label = kv.second;
            s.isDefault = std::find(last.begin(), last.end(), kv.first) != last.end();
            inst.keySwitches.push_back(s);
          }
        }

        // Finalise a <region>: merge the hierarchy, resolve the sample, apply
        // opcodes, and append to the table (or drop it).
        void finaliseRegion(const OpcodeMap& regionOps) {
          OpcodeMap eff = globalOps;
          mergeInto(eff, masterOps);
          mergeInto(eff, groupOps);
          mergeInto(eff, regionOps);

          // sample is mandatory for a playable region.
          auto sampleIt = eff.find("sample");
          if (sampleIt == eff.end()) {
            logSFZ(E_WARNING, source, "region with no sample opcode dropped");
            ++inst.droppedRegions;
            return;
          }

          // end = -1 explicitly disables the region (SFZ convention) -> drop
          // it. This is distinct from the endFrame default (SFZ_UNSET = "play
          // to the file end"), which must NOT drop the region.
          auto endIt = eff.find("end");
          if (endIt != eff.end()) {
            long ev = 0;
            if (parseLongValue(endIt->second, ev) && ev == -1) {
              ++inst.droppedRegions;
              return;
            }
          }

          int sampleIdx = resolveSample(sampleIt->second);
          if (sampleIdx < 0) {
            ++inst.droppedRegions;
            return;
          }

          sfzRegion r;
          r.sampleIndex = sampleIdx;
          // `key` first: a lokey, hikey or pitch_keycenter that is left refines it.
          const auto keyIt = eff.find("key");
          if (keyIt != eff.end()) applyOpcode(r, keyIt->first, keyIt->second);
          for (const auto& kv : eff) {
            if (kv.first == "sample" || kv.first == "default_path" || kv.first == "key") continue;
            applyOpcode(r, kv.first, kv.second);
          }

          // Defensive clamps so an inverted/absurd range never breaks the
          // audio-thread matcher; log but keep the region.
          if (r.seqLength < 1) r.seqLength = 1;
          if (r.seqPosition < 1) r.seqPosition = 1;

          if (r.swLast != SFZ_NO_KEY) {
            assignSwitchRange(r);
            auto labelIt = eff.find("sw_label");
            if (labelIt != eff.end()) switchLabels.emplace(r.swLast, labelIt->second);
          }

          inst.regions.push_back(r);
        }
      };

      // Tokenise comment-stripped SFZ into a header/opcode stream and drive the
      // Parser. Handles values containing spaces (sample paths) by consuming
      // continuation tokens up to the next opcode/header.
      void run(Parser& P, const std::string& text) {
        std::string clean = stripComments(text);

        // Split into whitespace-separated tokens (newlines are not significant
        // once comments are gone).
        std::vector<std::string> tokens;
        {
          std::string cur;
          for (char c : clean) {
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
              if (!cur.empty()) {
                tokens.push_back(cur);
                cur.clear();
              }
            } else {
              cur += c;
            }
          }
          if (!cur.empty()) tokens.push_back(cur);
        }

        auto isHeader = [](const std::string& t) {
          return t.size() >= 2 && t.front() == '<' && t.back() == '>';
        };

        enum Scope { S_NONE, S_GLOBAL, S_MASTER, S_GROUP, S_REGION, S_CONTROL, S_SKIP };
        Scope scope = S_NONE;
        OpcodeMap regionOps;
        bool regionOpen = false;

        auto closeRegion = [&]() {
          if (regionOpen) {
            P.finaliseRegion(regionOps);
            regionOps.clear();
            regionOpen = false;
          }
        };

        for (size_t t = 0; t < tokens.size(); ++t) {
          const std::string& tok = tokens[t];

          if (isHeader(tok)) {
            closeRegion();
            std::string name = toLower(tok.substr(1, tok.size() - 2));
            if (name == "global") {
              scope = S_GLOBAL;
              P.globalOps.clear();
              P.masterOps.clear();
              P.groupOps.clear();
            } else if (name == "master") {
              scope = S_MASTER;
              P.masterOps.clear();
              P.groupOps.clear();
            } else if (name == "group") {
              scope = S_GROUP;
              P.groupOps.clear();
            } else if (name == "region") {
              scope = S_REGION;
              regionOpen = true;
            } else if (name == "control") {
              scope = S_CONTROL;
            } else {
              logSFZ(E_DEBUG, P.source, "unsupported header <" + name + "> skipped");
              Parser::note(P.skipped, "<" + name + ">", std::string());
              scope = S_SKIP;
            }
            continue;
          }

          // opcode=value (value may continue across following tokens)
          size_t eq = tok.find('=');
          if (eq == std::string::npos) {
            logSFZ(E_DEBUG, P.source, "stray token skipped: " + tok);
            Parser::note(P.skipped, tok, std::string());
            continue;
          }
          std::string op = toLower(tok.substr(0, eq));
          std::string value = tok.substr(eq + 1);
          // consume continuation tokens (spaces in a value, e.g. sample paths)
          while (t + 1 < tokens.size() && !isHeader(tokens[t + 1]) &&
                 tokens[t + 1].find('=') == std::string::npos) {
            value += " " + tokens[t + 1];
            ++t;
          }

          // default_path is tolerated in any header and updates the running value.
          if (op == "default_path") {
            P.defaultPath = value;
            P.inst.defaultPath = value;
            continue;
          }

          if (scope == S_SKIP) continue;

          if (op == "sw_default") {
            P.addSwitchDefault(value);
            continue;
          }

          std::string base;
          int controller = 0;
          bool known = isKnownOpcode(op);
          if (splitController(op, base, controller) && controller < SFZ_CONTROLLERS) {
            if (scope == S_CONTROL && (base == "set_cc" || base == "label_cc")) {
              P.applyControl(base, controller, value);
              continue;
            }
            base = controllerOpcode(base);
            known = !base.empty();
            if (known) op = base + std::to_string(controller);
          }

          if (!known) {
            logSFZ(E_DEBUG, P.source, "unknown/unsupported opcode skipped: " + op);
            Parser::note(P.skipped, op, value);
            continue;
          }
          op = mergedName(op);

          switch (scope) {
          case S_GLOBAL:
            P.globalOps[op] = value;
            break;
          case S_MASTER:
            P.masterOps[op] = value;
            break;
          case S_GROUP:
            P.groupOps[op] = value;
            break;
          case S_REGION:
            regionOps[op] = value;
            break;
          case S_CONTROL: // default_path, set_ccN and label_ccN are handled above
          case S_NONE:
          default:
            logSFZ(E_DEBUG, P.source, "opcode outside a region context skipped: " + op);
            Parser::note(P.skipped, op, value);
            break;
          }
        }
        closeRegion();
        P.finaliseSwitches();
        P.finaliseControllers();
        P.finaliseSkipped();
      }

      // Round-robin filter: a region sounds only on its slot of the cycle.
      bool sequenceMatches(const sfzRegion& r, int hit) {
        const int L = r.seqLength > 0 ? r.seqLength : 1;
        return (hit % L) == (r.seqPosition - 1);
      }

      // Random filter: half-open, so regions that split the range never sound
      // together; a range that ends at 1 also covers the top.
      bool randomMatches(const sfzRegion& r, float random) {
        return random >= r.lorand && (random < r.hirand || r.hirand >= 1.0f);
      }

      // A keyboard under construction, for the overflow scan: what the key
      // switches of the regions taken so far ask of it, and of the controllers.
      struct keyChoice {
        sfzKeyState keys;
        std::array<std::uint64_t, 2> up{};
        std::vector<sfzControllerRange> controllers; // what is left of each range
        int heldNotes = SFZ_HELD_ANY;

        // Take region `r` too, if one keyboard can satisfy it and the others.
        bool take(const sfzRegion& r) {
          int& last = keys.last[static_cast<std::size_t>(r.switchRange)];
          if (r.swLast != SFZ_NO_KEY && last != SFZ_NO_KEY && last != r.swLast) return false;
          if (r.swPrevious != SFZ_NO_KEY && keys.previous != SFZ_NO_KEY &&
              keys.previous != r.swPrevious)
            return false;
          if (r.swDown != SFZ_NO_KEY && (r.swDown == r.swUp || holds(up, r.swDown))) return false;
          if (r.swUp != SFZ_NO_KEY && holds(keys.down, r.swUp)) return false;
          if (r.heldNotes != SFZ_HELD_ANY && heldNotes != SFZ_HELD_ANY && heldNotes != r.heldNotes)
            return false;
          for (const sfzControllerRange& wanted : r.ccRanges) {
            const sfzControllerRange left = narrowed(wanted);
            if (left.lo > left.hi) return false;
          }

          for (const sfzControllerRange& wanted : r.ccRanges)
            entryFor(controllers, wanted.controller) = narrowed(wanted);
          if (r.heldNotes != SFZ_HELD_ANY) heldNotes = r.heldNotes;
          if (r.swLast != SFZ_NO_KEY) last = r.swLast;
          if (r.swPrevious != SFZ_NO_KEY) keys.previous = r.swPrevious;
          if (r.swDown != SFZ_NO_KEY) add(keys.down, r.swDown);
          if (r.swUp != SFZ_NO_KEY) add(up, r.swUp);
          return true;
        }

        // The values that `wanted` and the regions taken so far have in common.
        sfzControllerRange narrowed(sfzControllerRange wanted) const {
          for (const sfzControllerRange& c : controllers) {
            if (c.controller != wanted.controller) continue;
            wanted.lo = std::max(wanted.lo, c.lo);
            wanted.hi = std::min(wanted.hi, c.hi);
          }
          return wanted;
        }

        static bool holds(const std::array<std::uint64_t, 2>& set, int key) {
          return ((set[static_cast<std::size_t>(key >> 6)] >> (key & 63)) & 1U) != 0;
        }
        static void add(std::array<std::uint64_t, 2>& set, int key) {
          set[static_cast<std::size_t>(key >> 6)] |= std::uint64_t{1} << (key & 63);
        }
      };

      // The most regions of `sounding` that one keyboard lets through: key-switch
      // and controller variants are alternatives. Starts from each region in turn and takes
      // whatever fits, so every count is one that can really occur.
      int mostForOneKeyboard(const std::vector<const sfzRegion*>& sounding) {
        auto countWith = [&](keyChoice choice) {
          return static_cast<int>(
              std::count_if(sounding.begin(), sounding.end(),
                            [&choice](const sfzRegion* r) { return choice.take(*r); }));
        };
        int most = countWith(keyChoice{});
        for (const sfzRegion* first : sounding) {
          if (most == static_cast<int>(sounding.size())) break; // they all fit
          keyChoice choice;
          if (choice.take(*first)) most = std::max(most, countWith(choice));
        }
        return most;
      }

      // The most regions of `matched` that sound together on round-robin hit
      // `hit`, over every random number and keyboard. Random ranges are closed
      // at the bottom, so the count peaks at the start of one of them.
      int maxSimultaneous(const std::vector<const sfzRegion*>& matched, int hit) {
        int most = 0;
        for (const sfzRegion* start : matched) {
          const float random = std::max(0.0f, start->lorand);
          if (random >= 1.0f) continue; // never drawn
          std::vector<const sfzRegion*> sounding;
          std::copy_if(matched.begin(), matched.end(), std::back_inserter(sounding),
                       [&](const sfzRegion* r) {
                         return sequenceMatches(*r, hit) && randomMatches(*r, random);
                       });
          if (static_cast<int>(sounding.size()) > most)
            most = std::max(most, mostForOneKeyboard(sounding));
        }
        return most;
      }

      // Whether `matched`, the regions of one (note, velocity) cell or of one
      // controller value, can exceed the layer bound on some round-robin hit.
      // Round-robin, random, key-switch and controller variants are alternatives,
      // not simultaneous. Walk one full counter cycle (lcm of seq lengths,
      // capped) and take the max simultaneous count.
      bool overflows(const std::vector<const sfzRegion*>& matched) {
        if (matched.size() <= static_cast<size_t>(YSE_MAX_REGION_LAYERS)) return false;
        long cycle = 1;
        for (const sfzRegion* r : matched) {
          long L = r->seqLength > 0 ? r->seqLength : 1;
          cycle = std::lcm(cycle, L);
          if (cycle > 512) {
            cycle = 512;
            break;
          }
        }
        for (long hit = 0; hit < cycle; ++hit) {
          if (maxSimultaneous(matched, static_cast<int>(hit)) > YSE_MAX_REGION_LAYERS) return true;
        }
        return false;
      }

      // Parse-time overflow warning (spec §5): flag when any (note, velocity)
      // cell can exceed the layer bound on some round-robin hit. Offline scan;
      // allocation is fine here (never the audio thread). Each trigger has a
      // layer set of its own, so its regions are counted on their own.
      void computeLayerOverflow(sfzInstrument& inst, int trigger) {
        std::vector<const sfzRegion*> regions;
        for (const auto& r : inst.regions) {
          if (r.trigger == trigger) regions.push_back(&r);
        }
        if (regions.size() <= static_cast<size_t>(YSE_MAX_REGION_LAYERS)) return;

        std::vector<const sfzRegion*> previous; // the set of the last cell counted
        for (int note = 0; note <= 127 && !inst.layerOverflowWarning; ++note) {
          for (int vel = 1; vel <= 127 && !inst.layerOverflowWarning; ++vel) {
            // Collect matching regions for this cell.
            std::vector<const sfzRegion*> matched;
            for (const sfzRegion* r : regions) {
              if (regionMatches(*r, note, vel)) matched.push_back(r);
            }
            if (matched.size() <= static_cast<size_t>(YSE_MAX_REGION_LAYERS)) continue;
            if (matched == previous) continue; // the same set as a neighbouring cell
            previous = matched;
            if (overflows(matched)) inst.layerOverflowWarning = true;
          }
        }
      }

      // The same for the regions that a controller starts.
      void computeControllerOverflow(sfzInstrument& inst) {
        for (const sfzController& c : inst.controllers) {
          for (int value = 0; value < SFZ_CONTROLLERS && !inst.layerOverflowWarning; ++value) {
            std::vector<const sfzRegion*> started;
            for (const sfzRegion& r : inst.regions) {
              if (std::any_of(r.ccTriggers.begin(), r.ccTriggers.end(),
                              [&c, value](const sfzControllerRange& t) {
                                return t.controller == c.number && value >= t.lo && value <= t.hi;
                              }))
                started.push_back(&r);
            }
            if (overflows(started)) inst.layerOverflowWarning = true;
          }
        }
      }

      void computeLayerOverflow(sfzInstrument& inst) {
        for (int trigger = 0; trigger < SFZ_TRIGGER_COUNT; ++trigger)
          computeLayerOverflow(inst, trigger);
        computeControllerOverflow(inst);

        if (inst.layerOverflowWarning) {
          logSFZ(E_WARNING, inst.sourceFile,
                 "a (note,velocity) cell or a controller can start more than " +
                     std::to_string(YSE_MAX_REGION_LAYERS) +
                     " simultaneous layers; extra layers will be truncated by priority");
        }
      }

    } // namespace

    sfzInstrument parseSFZ(const std::string& text, const std::string& sfzDir,
                           const std::string& sourceName) {
      Parser P;
      P.source = sourceName;
      P.sfzDir = sfzDir;
      P.inst.sourceFile = sourceName;

      run(P, text);

      P.inst.valid = !P.inst.regions.empty();
      if (!P.inst.valid) {
        logSFZ(E_FILE_ERROR, sourceName, "no valid regions; instrument failed to load");
      }
      computeLayerOverflow(P.inst);
      return P.inst;
    }

    sfzInstrument loadSFZ(const std::string& filePath) {
      std::ifstream file(filePath, std::ios::in | std::ios::binary);
      if (!file.good()) {
        sfzInstrument inst;
        inst.sourceFile = filePath;
        inst.valid = false;
        logSFZ(E_FILE_ERROR, filePath, "cannot open .sfz file");
        return inst;
      }
      std::stringstream ss;
      ss << file.rdbuf();

      // Derive the .sfz directory for relative sample resolution.
      std::string dir;
      std::string norm = normaliseSeparators(filePath);
      size_t slash = norm.find_last_of('/');
      if (slash != std::string::npos) dir = norm.substr(0, slash);

      return parseSFZ(ss.str(), dir, filePath);
    }

    // -----------------------------------------------------------------------
    // Region resolution (audio-thread callable, allocation-free)
    // -----------------------------------------------------------------------

    bool regionMatches(const sfzRegion& r, int note, int velocity) {
      return note >= r.lokey && note <= r.hikey && velocity >= r.lovel && velocity <= r.hivel;
    }

    bool switchMatches(const sfzRegion& r, const sfzKeyState& keys) {
      if (r.swLast != SFZ_NO_KEY && keys.last[static_cast<std::size_t>(r.switchRange)] != r.swLast)
        return false;
      if (r.swDown != SFZ_NO_KEY && !keys.isDown(r.swDown)) return false;
      if (r.swUp != SFZ_NO_KEY && keys.isDown(r.swUp)) return false;
      return r.swPrevious == SFZ_NO_KEY || r.swPrevious == keys.previous;
    }

    bool heldNotesMatch(const sfzRegion& r, const sfzKeyState& keys) {
      return r.heldNotes == SFZ_HELD_ANY || (r.heldNotes == SFZ_HELD_SOME) == keys.legato;
    }

    bool controllerInRange(const sfzControllerRange& range, float value) {
      // The small push undoes the rounding of n / 127, so n stays in step n.
      const float step = std::max(0.0f, std::min(1.0f, value)) * 127.0f + 0.001f;
      return step >= static_cast<float>(range.lo) && step < static_cast<float>(range.hi) + 1.0f;
    }

    bool controllersMatch(const sfzRegion& r, const float* controllers) {
      if (controllers == nullptr) return true;
      return std::all_of(r.ccRanges.begin(), r.ccRanges.end(),
                         [controllers](const sfzControllerRange& range) {
                           return controllerInRange(range, controllers[range.controller]);
                         });
    }

    bool controllerStarts(const sfzRegion& r, const sfzControllerEvent& event) {
      return std::any_of(
          r.ccTriggers.begin(), r.ccTriggers.end(), [&event](const sfzControllerRange& range) {
            return range.controller == event.number && controllerInRange(range, event.value) &&
                   !controllerInRange(range, event.previous);
          });
    }

    sfzKeyState pressKey(const sfzInstrument& inst, sfzKeyState& keys, int note, bool legato) {
      selectSwitch(inst, keys, note);
      keys.down[static_cast<std::size_t>(note >> 6)] |= std::uint64_t{1} << (note & 63);
      sfzKeyState seen = keys;
      seen.legato = legato;
      keys.previous = note;
      return seen;
    }

    void releaseKey(sfzKeyState& keys, int note) {
      keys.down[static_cast<std::size_t>(note >> 6)] &= ~(std::uint64_t{1} << (note & 63));
    }

    bool needsVoice(const sfzInstrument& inst, const sfzKeyState& keys, const float* controllers,
                    int note, int velocity) {
      bool isSwitch = false;
      for (const sfzRegion& r : inst.regions) {
        // A release region asks the controllers at the release, not now.
        if (regionMatches(r, note, velocity) && switchMatches(r, keys) && heldNotesMatch(r, keys) &&
            (r.trigger != SFZ_TRIGGER_ATTACK || controllersMatch(r, controllers)))
          return true;
        if (r.swLast == note || r.swDown == note || r.swUp == note) isSwitch = true;
      }
      return !isSwitch;
    }

    bool needsVoice(const sfzInstrument& inst, const sfzKeyState& keys, const float* controllers,
                    const sfzControllerEvent& event) {
      return std::any_of(inst.regions.begin(), inst.regions.end(), [&](const sfzRegion& r) {
        return controllerStarts(r, event) && switchMatches(r, keys) &&
               controllersMatch(r, controllers);
      });
    }

    namespace {
      // Priority comparator for layer-limit truncation (spec §5): higher
      // priority = narrowest velocity range, then narrowest key range, then
      // last-in-file (higher index). Returns true if region `a` outranks `b`.
      bool higherPriority(const sfzInstrument& inst, int a, int b) {
        const sfzRegion& ra = inst.regions[a];
        const sfzRegion& rb = inst.regions[b];
        int velA = ra.hivel - ra.lovel;
        int velB = rb.hivel - rb.lovel;
        if (velA != velB) return velA < velB;
        int keyA = ra.hikey - ra.lokey;
        int keyB = rb.hikey - rb.lokey;
        if (keyA != keyB) return keyA < keyB;
        return a > b; // later in file wins
      }

      // The regions for which `matches` holds, truncated to the layer bound, in
      // ascending file order.
      template <typename Matches>
      int resolveWhere(const sfzInstrument& inst, int outIndices[YSE_MAX_REGION_LAYERS],
                       Matches matches) {
        // Fixed-size priority buffer kept sorted best-first; no allocation.
        int best[YSE_MAX_REGION_LAYERS];
        int count = 0;

        const int n = static_cast<int>(inst.regions.size());
        for (int i = 0; i < n; ++i) {
          if (!matches(inst.regions[i])) continue;

          if (count < YSE_MAX_REGION_LAYERS) {
            // insert keeping best[] sorted by descending priority
            int pos = count;
            while (pos > 0 && higherPriority(inst, i, best[pos - 1])) {
              best[pos] = best[pos - 1];
              --pos;
            }
            best[pos] = i;
            ++count;
          } else if (higherPriority(inst, i, best[count - 1])) {
            // replace the weakest, then bubble into place
            int pos = count - 1;
            while (pos > 0 && higherPriority(inst, i, best[pos - 1])) {
              best[pos] = best[pos - 1];
              --pos;
            }
            best[pos] = i;
          }
        }

        // Return in ascending file order for a stable, set-comparable result.
        for (int a = 0; a < count; ++a)
          outIndices[a] = best[a];
        std::sort(outIndices, outIndices + count);
        return count;
      }
    } // namespace

    int resolveLayers(const sfzInstrument& inst, int note, int velocity, int hit, float random,
                      const sfzKeyState& keys, const float* controllers, int trigger,
                      int outIndices[YSE_MAX_REGION_LAYERS]) {
      return resolveWhere(inst, outIndices, [&](const sfzRegion& r) {
        return r.trigger == trigger && regionMatches(r, note, velocity) &&
               sequenceMatches(r, hit) && randomMatches(r, random) && switchMatches(r, keys) &&
               heldNotesMatch(r, keys) && controllersMatch(r, controllers);
      });
    }

    int resolveLayers(const sfzInstrument& inst, const sfzControllerEvent& event, int hit,
                      float random, const sfzKeyState& keys, const float* controllers,
                      int outIndices[YSE_MAX_REGION_LAYERS]) {
      return resolveWhere(inst, outIndices, [&](const sfzRegion& r) {
        return controllerStarts(r, event) && sequenceMatches(r, hit) && randomMatches(r, random) &&
               switchMatches(r, keys) && controllersMatch(r, controllers);
      });
    }

  } // namespace DSP
} // namespace YSE
