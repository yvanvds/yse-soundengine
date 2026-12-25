#include "sfzCheck.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <numeric>
#include <memory>
#include <set>
#include <sstream>
#include <system_error>
#include <utility>

#include "dsp/sampling/sfzSampler.hpp"
#include "headers/constants.hpp"
#include "synth/samplerVoice.hpp"

namespace fs = std::filesystem;
using nlohmann::json;
using YSE::DSP::sfzInstrument;
using YSE::DSP::sfzRegion;
using YSE::DSP::sfzSampler;
using YSE::DSP::sfzSkipped;
using YSE::SYNTH::samplerInstrument;

namespace {

  // How often a note is played: once per hit of the round robin, and more often
  // when chance picks the sample.
  constexpr int MAX_HITS = 16;
  constexpr int RANDOM_HITS = 4;

  float blockPeak(sfzSampler& sampler) {
    sampler();
    float peak = 0.0f;
    for (YSE::DSP::buffer* side : {&sampler.left(), &sampler.right()}) {
      const float* out = side->getPtr();
      for (UInt i = 0; i < side->getLength(); ++i) {
        if (!std::isfinite(out[i])) return std::numeric_limits<float>::infinity();
        peak = std::max(peak, std::fabs(out[i]));
      }
    }
    return peak;
  }

  float playNote(sfzSampler& sampler, int key, int velocity, const sfzCheck::options& how) {
    const float blocksPerSecond =
        static_cast<float>(YSE::SAMPLERATE) / static_cast<float>(YSE::STANDARD_BUFFERSIZE);
    float peak = 0.0f;
    sampler.noteOn(key, static_cast<float>(velocity) / 127.0f);
    for (int b = 0; b <= static_cast<int>(how.hold * blocksPerSecond); ++b)
      peak = std::max(peak, blockPeak(sampler));
    sampler.noteOff(key);
    for (int b = 0; b <= static_cast<int>(how.tail * blocksPerSecond); ++b)
      peak = std::max(peak, blockPeak(sampler));
    sampler.allSoundOff();
    return peak;
  }

  using regionList = std::vector<const sfzRegion*>;

  // The regions that a note alone on `key` can start with these key switches.
  regionList regionsOf(const sfzInstrument& model, const YSE::DSP::sfzKeyState& keys, int key) {
    regionList found;
    for (const sfzRegion& r : model.regions) {
      if (r.trigger == YSE::DSP::SFZ_TRIGGER_ATTACK && r.heldNotes != YSE::DSP::SFZ_HELD_SOME &&
          key >= r.lokey && key <= r.hikey && YSE::DSP::switchMatches(r, keys) &&
          YSE::DSP::controllersMatch(r, model.startControllers.data()))
        found.push_back(&r);
    }
    return found;
  }

  // Whether each hit of the round robin, with any random number, starts one of
  // `regions` at `velocity`.
  bool alwaysPlays(const regionList& regions, int velocity) {
    regionList sounding;
    std::copy_if(
        regions.begin(), regions.end(), std::back_inserter(sounding),
        [velocity](const sfzRegion* r) { return velocity >= r->lovel && velocity <= r->hivel; });
    int cycle = 1;
    std::vector<float> numbers{0.0f}; // a gap starts at 0 or where a region ends
    for (const sfzRegion* r : sounding) {
      cycle = std::min(1000, std::lcm(cycle, r->seqLength));
      if (r->hirand < 1.0f) numbers.push_back(std::max(0.0f, r->hirand));
    }
    for (int hit = 0; hit < cycle; ++hit) {
      for (float number : numbers) {
        const bool plays = std::any_of(sounding.begin(), sounding.end(), [&](const sfzRegion* r) {
          return hit % r->seqLength == r->seqPosition - 1 && number >= r->lorand &&
                 (number < r->hirand || r->hirand >= 1.0f);
        });
        if (!plays) return false;
      }
    }
    return true;
  }

  std::vector<sfzCheck::gap> findGaps(const regionList& regions, int keySwitch, int key) {
    std::vector<sfzCheck::gap> found;
    for (int velocity = 1; velocity < 128; ++velocity) {
      if (alwaysPlays(regions, velocity)) continue;
      if (found.empty() || found.back().highVelocity != velocity - 1)
        found.push_back({keySwitch, key, velocity, velocity});
      found.back().highVelocity = velocity;
    }
    return found;
  }

  std::string decibels(float peak) {
    if (!(peak > 0.0f)) return "-";
    char text[16];
    std::snprintf(text, sizeof(text), "%.1f", 20.0 * std::log10(static_cast<double>(peak)));
    return text;
  }

  std::string counted(std::size_t n, const std::string& what) {
    return std::to_string(n) + " " + what + (n == 1 ? "" : "s");
  }

  // "3 notes silent (first: key 60, velocity 32)"
  std::string describe(const std::vector<sfzCheck::note>& notes, const std::string& what) {
    const sfzCheck::note& n = notes.front();
    std::ostringstream text;
    text << counted(notes.size(), "note") << " " << what << " (first: key " << n.key
         << ", velocity " << n.velocity;
    if (n.keySwitch >= 0) text << ", switch " << n.keySwitch;
    text << ")";
    return text.str();
  }

  std::string describe(const std::vector<sfzCheck::gap>& gaps) {
    std::set<std::pair<int, int>> keys;
    for (const sfzCheck::gap& g : gaps)
      keys.insert({g.keySwitch, g.key});
    const sfzCheck::gap& g = gaps.front();
    std::ostringstream text;
    text << counted(keys.size(), "key") << " with gaps (first: key " << g.key << ", velocity "
         << g.lowVelocity << "-" << g.highVelocity;
    if (g.keySwitch >= 0) text << ", switch " << g.keySwitch;
    text << ")";
    return text.str();
  }

  std::string names(const std::vector<sfzSkipped>& list) {
    std::string text;
    for (const sfzSkipped& s : list) {
      if (!text.empty()) text += ", ";
      text += "`" + s.name + "`";
    }
    return text;
  }

  json skippedJson(const std::vector<sfzSkipped>& list) {
    json out = json::array();
    for (const sfzSkipped& s : list)
      out.push_back({{"name", s.name}, {"value", s.value}, {"count", s.count}});
    return out;
  }

  json notesJson(const std::vector<sfzCheck::note>& list) {
    json out = json::array();
    for (const sfzCheck::note& n : list)
      out.push_back({{"switch", n.keySwitch},
                     {"key", n.key},
                     {"velocity", n.velocity},
                     {"peak", n.peak},
                     {"softest", n.softest}});
    return out;
  }

  json gapsJson(const std::vector<sfzCheck::gap>& list) {
    json out = json::array();
    for (const sfzCheck::gap& g : list)
      out.push_back({{"switch", g.keySwitch},
                     {"key", g.key},
                     {"lowVelocity", g.lowVelocity},
                     {"highVelocity", g.highVelocity}});
    return out;
  }

  void printRow(const sfzCheck::report& r, const std::string& name) {
    std::string problems;
    for (const std::string& p : r.problems()) {
      if (!problems.empty()) problems += "; ";
      problems += p;
    }
    const std::string keys =
        r.lowKey < 0 ? "-" : std::to_string(r.lowKey) + "-" + std::to_string(r.highKey);
    std::printf("| %s | %s | %d | %d | %s | %.0f | %s | %s | %s | %s |\n", name.c_str(),
                problems.empty() ? "ok" : "**check**", r.regions, r.droppedRegions,
                names(r.skipped).c_str(), static_cast<double>(r.bytes) / 1e6, keys.c_str(),
                decibels(r.softPeak).c_str(), decibels(r.loudPeak).c_str(), problems.c_str());
    std::fflush(stdout); // a long scan shows how far it is
  }

  const char* const USAGE =
      "usage: check_sfz [--json FILE] [--hold SECONDS] FILE|FOLDER...\n"
      "Loads and plays every .sfz file and prints a Markdown table of what is wrong.\n";

} // namespace

namespace sfzCheck {

  bool harmless(const std::string& opcode) {
    static const std::set<std::string> known{
        "group_label",    "region_label",  "master_label", "global_label",
        "sw_note_offset", // only for the names of the switches
        "ampeg_dynamic", // whether controllers move the envelope during a note
        "hint_ram_based", "hint_stealing",
    };
    return known.count(opcode) != 0;
  }

  std::vector<std::string> report::problems() const {
    std::vector<std::string> found;
    if (!loaded) {
      found.emplace_back("does not load");
      return found;
    }
    if (droppedRegions > 0) {
      found.push_back(counted(static_cast<std::size_t>(droppedRegions), "region") + " dropped, " +
                      counted(missingSamples.size(), "sample") + " not found");
    }
    if (!undecodedSamples.empty())
      found.push_back(counted(undecodedSamples.size(), "sample") + " cannot be read");
    std::vector<sfzSkipped> audible;
    std::copy_if(skipped.begin(), skipped.end(), std::back_inserter(audible),
                 [](const sfzSkipped& s) { return !harmless(s.name); });
    if (!audible.empty()) found.push_back("skips " + names(audible));
    if (!badValues.empty()) found.push_back("bad value for " + names(badValues));
    if (layerOverflow)
      found.push_back("more than " + std::to_string(YSE::DSP::YSE_MAX_REGION_LAYERS) +
                      " layers on a note");
    if (needsSwitch) found.emplace_back("silent until a key switch is pressed");
    if (notes == 0) found.emplace_back("no key plays");
    if (!gaps.empty()) found.push_back(describe(gaps));
    if (!silentNotes.empty()) found.push_back(describe(silentNotes, "silent"));
    if (!clippedNotes.empty()) found.push_back(describe(clippedNotes, "above 0 dBFS"));
    if (!unevenNotes.empty()) found.push_back(describe(unevenNotes, "much louder on some repeats"));
    return found;
  }

  report checkInstrument(const std::string& file, const options& how) {
    report r;
    r.file = file;

    auto instrument = std::make_shared<samplerInstrument>();
    instrument->model = YSE::DSP::loadSFZ(file);
    const sfzInstrument& model = instrument->model;
    r.regions = static_cast<int>(model.regions.size());
    r.droppedRegions = model.droppedRegions;
    r.missingSamples = model.missingSamples;
    r.skipped = model.skipped;
    r.badValues = model.badValues;
    r.layerOverflow = model.layerOverflowWarning;
    r.loaded = instrument->load();
    if (!r.loaded) return r;

    for (std::size_t i = 0; i < instrument->samples.size(); ++i) {
      const YSE::SYNTH::residentSample& s = instrument->samples[i];
      if (!s.loaded) r.undecodedSamples.push_back(model.samples[i].path);
      r.bytes += static_cast<std::uint64_t>(s.frames) * s.channels.size() * sizeof(Flt);
    }

    int hits = 1;
    bool random = false;
    for (const sfzRegion& region : model.regions) {
      hits = std::max(hits, region.seqLength);
      random = random || region.lorand > 0.0f || region.hirand < 1.0f;
    }
    hits = std::min(MAX_HITS, random ? hits * RANDOM_HITS : hits);

    // As loaded, then with every switch that is not selected yet.
    std::vector<int> switches{-1};
    for (const YSE::DSP::sfzKeySwitch& s : model.keySwitches) {
      if (!s.isDefault) switches.push_back(s.key);
    }

    sfzSampler sampler(16);
    sampler.instrument(instrument);
    YSE::DSP::sfzKeyState keys = model.initialKeys;
    for (int keySwitch : switches) {
      if (keySwitch >= 0) {
        YSE::DSP::pressKey(model, keys, keySwitch);
        YSE::DSP::releaseKey(keys, keySwitch);
        sampler.noteOn(keySwitch, 1.0f);
        sampler.noteOff(keySwitch);
        sampler.allSoundOff();
      }
      std::vector<int> played;
      std::vector<gap> gaps; // with these switches
      for (int key = 0; key < 128; ++key) {
        const regionList regions = regionsOf(model, keys, key);
        if (regions.empty()) continue;
        played.push_back(key);
        const std::vector<gap> ofKey = findGaps(regions, keySwitch, key);
        gaps.insert(gaps.end(), ofKey.begin(), ofKey.end());
      }
      r.gaps.insert(r.gaps.end(), gaps.begin(), gaps.end());
      if (played.empty()) {
        if (keySwitch < 0) r.needsSwitch = switches.size() > 1;
        continue;
      }
      if (keySwitch >= 0) ++r.articulations;
      r.lowKey = r.lowKey < 0 ? played.front() : std::min(r.lowKey, played.front());
      r.highKey = std::max(r.highKey, played.back());

      for (int key : played) {
        for (int velocity : {how.soft, how.loud}) {
          float loudest = 0.0f;
          float softest = -1.0f; // of the repeats
          for (int hit = 0; hit < hits; ++hit) {
            const float peak = playNote(sampler, key, velocity, how);
            loudest = std::max(loudest, peak);
            softest = softest < 0.0f ? peak : std::min(softest, peak);
            ++r.notes;
          }
          float& top = velocity == how.loud ? r.loudPeak : r.softPeak;
          top = std::max(top, loudest);
          const note heard{keySwitch, key, velocity, loudest, softest};
          const bool gapHere = std::any_of(gaps.begin(), gaps.end(), [&](const gap& g) {
            return g.key == key && velocity >= g.lowVelocity && velocity <= g.highVelocity;
          });
          if (!gapHere && loudest > how.uneven * softest && softest >= how.silent)
            r.unevenNotes.push_back(heard);
          if (!gapHere && softest < how.silent) r.silentNotes.push_back(heard);
          if (loudest > 1.0f) r.clippedNotes.push_back(heard);
        }
      }
    }
    return r;
  }

  std::vector<std::string> findInstruments(const std::string& path) {
    std::vector<std::string> found;
    if (!fs::is_directory(path)) {
      if (fs::exists(path)) found.push_back(path);
      return found;
    }
    for (const fs::directory_entry& entry : fs::recursive_directory_iterator(path)) {
      std::string extension = entry.path().extension().string();
      std::transform(extension.begin(), extension.end(), extension.begin(),
                     [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
      if (extension == ".sfz" && entry.is_regular_file()) found.push_back(entry.path().string());
    }
    std::sort(found.begin(), found.end());
    return found;
  }

  json toJson(const report& r) {
    return {{"file", r.file},
            {"loaded", r.loaded},
            {"regions", r.regions},
            {"droppedRegions", r.droppedRegions},
            {"missingSamples", r.missingSamples},
            {"undecodedSamples", r.undecodedSamples},
            {"skipped", skippedJson(r.skipped)},
            {"badValues", skippedJson(r.badValues)},
            {"layerOverflow", r.layerOverflow},
            {"bytes", r.bytes},
            {"lowKey", r.lowKey},
            {"highKey", r.highKey},
            {"articulations", r.articulations},
            {"needsSwitch", r.needsSwitch},
            {"notes", r.notes},
            {"softPeak", r.softPeak},
            {"loudPeak", r.loudPeak},
            {"gaps", gapsJson(r.gaps)},
            {"unevenNotes", notesJson(r.unevenNotes)},
            {"silentNotes", notesJson(r.silentNotes)},
            {"clippedNotes", notesJson(r.clippedNotes)},
            {"problems", r.problems()}};
  }

  int run(int argc, const char* const* argv) {
    options how;
    std::string jsonFile;
    std::vector<std::pair<std::string, std::string>> files; // with the name to show
    try {
      for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--json" && i + 1 < argc) {
          jsonFile = argv[++i];
        } else if (arg == "--hold" && i + 1 < argc) {
          how.hold = std::stof(argv[++i]);
        } else if (arg.compare(0, 2, "--") == 0) {
          std::fputs(USAGE, stderr);
          return 2;
        } else {
          const std::vector<std::string> found = findInstruments(arg);
          if (found.empty()) {
            std::fprintf(stderr, "check_sfz: no .sfz file in %s\n", arg.c_str());
            return 1;
          }
          for (const std::string& f : found) {
            const bool inFolder = fs::is_directory(arg);
            files.emplace_back(f, inFolder ? fs::path(f).lexically_relative(arg).generic_string()
                                           : fs::path(f).filename().string());
          }
        }
      }
      if (files.empty()) {
        std::fputs(USAGE, stderr);
        return 2;
      }

      std::printf("| Instrument | Verdict | Regions | Dropped | Skipped opcodes | RAM (MB) | Keys "
                  "| Peak soft (dBFS) | Peak loud (dBFS) | Problems |\n"
                  "|---|---|---|---|---|---|---|---|---|---|\n");
      json all = json::array();
      int good = 0;
      for (const auto& file : files) {
        const report r = checkInstrument(file.first, how);
        printRow(r, file.second);
        if (r.problems().empty()) ++good;
        all.push_back(toJson(r));
      }
      std::printf("\n%d of %d instruments are ok.\n", good, static_cast<int>(files.size()));

      if (!jsonFile.empty()) {
        std::ofstream out(jsonFile);
        out << all.dump(1) << "\n";
        if (!out.good()) {
          std::fprintf(stderr, "check_sfz: cannot write %s\n", jsonFile.c_str());
          return 1;
        }
      }
    } catch (const std::exception& e) {
      std::fprintf(stderr, "check_sfz: %s\n", e.what());
      return 1;
    }
    return 0;
  }

} // namespace sfzCheck
