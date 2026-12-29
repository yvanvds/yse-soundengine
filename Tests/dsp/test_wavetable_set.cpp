// Tests for YSE::DSP::wavetableSet (YseEngine/dsp/generators/wavetableSet.hpp, issue #1597):
// the partials of each version, the level, frames of any length, what is refused, the
// built-in sets, and files: a clm chunk, FLAC, stereo, the virtual file system, and files
// that are cut off, empty, too long or not audio. Every file is made here.

#include <doctest/doctest.h>
#include <algorithm>
#include <cmath>
#include <complex>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <string>
#include <vector>
#include <sndfile.hh>
#include "BufferIO.hpp"
#include "dsp/generators/wavetableSet.hpp"
#include "support/sample_fixtures.hpp"
#include "support/temp_root.hpp"

using YSE::DSP::wavetableSet;

namespace {
  constexpr double PI = 3.14159265358979323846;
  constexpr int WAV = SF_FORMAT_WAV | SF_FORMAT_FLOAT;

  struct Partial {
    int number;
    double amplitude;
    double phase; // of a sine, in cycles
  };

  // One frame with these partials, on top of `offset`.
  std::vector<float> Frame(std::size_t length, const std::vector<Partial>& partials,
                           double offset = 0.0) {
    std::vector<float> x(length);
    for (std::size_t i = 0; i < length; ++i) {
      double sum = offset;
      for (const Partial& p : partials)
        sum +=
            p.amplitude *
            std::sin(2.0 * PI *
                     (p.number * static_cast<double>(i) / static_cast<double>(length) + p.phase));
      x[i] = static_cast<float>(sum);
    }
    return x;
  }

  void Append(std::vector<float>& to, const std::vector<float>& frame) {
    to.insert(to.end(), frame.begin(), frame.end());
  }

  // Partial `number` of a frame: its amplitude, with the phase of a sine as the angle.
  std::complex<double> Find(const wavetableSet& set, UInt frame, UInt version, int number) {
    constexpr int POINTS = 4096;
    std::complex<double> sum;
    for (int i = 0; i < POINTS; ++i) {
      const double at = static_cast<double>(i) / POINTS;
      sum += static_cast<double>(set.value(frame, version, at)) *
             std::polar(2.0 / POINTS, -2.0 * PI * std::fmod(number * at, 1.0));
    }
    return sum * std::complex<double>(0.0, 1.0);
  }

  std::string TempFile(const char* name) {
    return (TestHelpers::tempRoot() / name).string();
  }

  // Interleaved samples. With `clm` as the text of a clm chunk, if it is not empty.
  void Write(const std::string& path, const std::vector<float>& samples, int channels = 1,
             int format = WAV, std::string clm = std::string()) {
    SndfileHandle file(path, SFM_WRITE, format, channels, 44100);
    REQUIRE(file);
    if (!clm.empty()) {
      SF_CHUNK_INFO chunk{};
      std::copy_n("clm ", 4, chunk.id);
      chunk.id_size = 4;
      chunk.data = clm.data();
      chunk.datalen = static_cast<unsigned>(clm.size());
      REQUIRE(sf_set_chunk(file.rawHandle(), &chunk) == SF_ERR_NO_ERROR);
    }
    const auto count = static_cast<sf_count_t>(samples.size());
    REQUIRE(file.write(samples.data(), count) == count);
  }

  // No set, and a reason.
  void CheckRefused(const std::string& path, const std::string& reason, UInt length = 0) {
    CAPTURE(path);
    std::string error;
    CHECK(wavetableSet::load(path.c_str(), length, &error) == nullptr);
    CAPTURE(error);
    CHECK(error.find(reason) != std::string::npos);
    CHECK(wavetableSet::load(path.c_str(), length) == nullptr);
  }
} // namespace

TEST_SUITE("dsp") {

  TEST_CASE("wavetableSet: each version has the partials that fit, at their level and phase, "
            "without the offset (#1597)") {
    // Two frames, the second at half the level.
    std::vector<Partial> partials;
    for (const int number : {1, 2, 3, 4, 7, 8, 9, 16, 17, 100, 256, 257, 512, 513, 1000})
      partials.push_back({number, 0.05, 0.013 * number});
    std::vector<float> samples = Frame(2048, partials, 0.4);
    for (Partial& p : partials)
      p.amplitude *= 0.5;
    Append(samples, Frame(2048, partials));
    const wavetableSet::pointer set = wavetableSet::create(samples.data(), samples.size(), 2048);
    REQUIRE(set != nullptr);
    CHECK(set->frames() == 2);

    // One gain for all of it: the highest peak is 1.
    float peak = 0.f;
    for (UInt version = 0; version < wavetableSet::VERSIONS; ++version)
      for (int i = 0; i < 4096; ++i)
        peak = std::max(peak, std::fabs(set->value(0, version, i / 4096.0)));
    CHECK(peak == doctest::Approx(1.0).epsilon(1e-5));
    const double gain = std::abs(Find(*set, 0, 0, 1)) / 0.05;
    CHECK(gain > 1.0);

    for (UInt version = 0; version < wavetableSet::VERSIONS; ++version) {
      CAPTURE(version);
      const int highest = static_cast<int>(wavetableSet::partials(version));
      CHECK(highest == (version == 0 ? 1023 : 1024 >> version));
      for (UInt frame = 0; frame < 2; ++frame) {
        CHECK(std::abs(Find(*set, frame, version, 0)) < 1e-5);
        for (const Partial& p : partials) {
          CAPTURE(p.number);
          const std::complex<double> found = Find(*set, frame, version, p.number);
          if (p.number > highest) {
            // What the interpolation makes: nothing that matters below a table's end.
            if (p.number < 200) CHECK(std::abs(found) < 1e-3);
            continue;
          }
          const double level = gain * (frame == 0 ? 0.05 : 0.025);
          CHECK(std::abs(found) == doctest::Approx(level).epsilon(0.13));
          CHECK(std::abs(found - std::polar(std::abs(found), 2.0 * PI * p.phase)) < 1e-3);
        }
      }
    }
    CHECK(wavetableSet::partials(wavetableSet::VERSIONS) == 0);
    CHECK(set->value(0, wavetableSet::VERSIONS, 0.3) == 0.f);
  }

  TEST_CASE("wavetableSet: a frame of any length gives the same waveform (#1597)") {
    const std::vector<Partial> partials = {{1, 0.5, 0.1}, {2, 0.3, 0.7}, {5, 0.2, 0.0}};
    const std::vector<float> plain = Frame(2048, partials);
    const wavetableSet::pointer expected = wavetableSet::create(plain.data(), plain.size());
    REQUIRE(expected != nullptr);
    for (const std::size_t length : {std::size_t{12}, std::size_t{16}, std::size_t{601},
                                     std::size_t{600}, std::size_t{4096}, std::size_t{8191}}) {
      CAPTURE(length);
      const std::vector<float> x = Frame(length, partials);
      const wavetableSet::pointer set =
          wavetableSet::create(x.data(), x.size(), static_cast<UInt>(length));
      REQUIRE(set != nullptr);
      CHECK(set->frames() == 1);
      double worst = 0.0;
      for (int i = 0; i < 1000; ++i)
        worst = std::max(worst, std::fabs(static_cast<double>(set->value(0, 0, i / 1000.0)) -
                                          expected->value(0, 0, i / 1000.0)));
      CHECK(worst < 1e-4);
    }
  }

  TEST_CASE("wavetableSet: how samples are cut in frames, and what is refused (#1597)") {
    const std::vector<float> x(static_cast<std::size_t>(2048) * 257, 0.5f);
    const auto frames = [&x](std::size_t count, UInt length) {
      std::string error;
      const wavetableSet::pointer set = wavetableSet::create(x.data(), count, length, &error);
      CHECK((set == nullptr) != error.empty());
      return set == nullptr ? 0U : set->frames();
    };
    CHECK(frames(100, 0) == 1);
    CHECK(frames(4096, 0) == 1);
    CHECK(frames(4097, 0) == 2); // of 2048, and one sample that is left out
    CHECK(frames(6143, 0) == 2);
    CHECK(frames(6144, 0) == 3);
    CHECK(frames(4096, 2048) == 2);
    CHECK(frames(1024, 4) == 256);
    CHECK(frames(static_cast<std::size_t>(2048) * 256, 0) == 256);
    CHECK(frames(static_cast<std::size_t>(2048) * 257, 0) == 0);
    CHECK(frames(1028, 4) == 0);
    CHECK(frames(0, 0) == 0);
    CHECK(frames(3, 0) == 0);
    CHECK(frames(100, 3) == 0);
    CHECK(frames(100, 101) == 0);
    CHECK(frames(20000, 8193) == 0);
    CHECK(wavetableSet::create(nullptr, 100) == nullptr);
    std::vector<float> bad(2048, 0.1f);
    for (const float value : {std::nanf(""), std::numeric_limits<float>::infinity()}) {
      bad[77] = value;
      CHECK(wavetableSet::create(bad.data(), bad.size()) == nullptr);
    }
    // A constant is silence.
    const wavetableSet::pointer flat = wavetableSet::create(x.data(), 2048);
    REQUIRE(flat != nullptr);
    CHECK(flat->value(0, 0, 0.4) == 0.f);
  }

  TEST_CASE("wavetableSet: the built-in sets (#1597)") {
    const wavetableSet::pointer saw = wavetableSet::builtIn(wavetableSet::SINE_TO_SAW);
    REQUIRE(saw != nullptr);
    CHECK(wavetableSet::builtIn(wavetableSet::SINE_TO_SAW) == saw);
    const double first = std::abs(Find(*saw, 0, 0, 1));
    const UInt last = saw->frames() - 1;
    for (int n = 2; n < 20; ++n) {
      CAPTURE(n);
      CHECK(std::abs(Find(*saw, 0, 0, n)) < 1e-5);
      CHECK(std::abs(Find(*saw, last, 0, n)) == doctest::Approx(first / n).epsilon(0.001));
      // The frames in between get brighter.
      CHECK(std::abs(Find(*saw, last / 4, 0, n)) < std::abs(Find(*saw, last / 2, 0, n)));
    }

    const wavetableSet::pointer pulse = wavetableSet::builtIn(wavetableSet::PULSE_WIDTH);
    const double square = std::abs(Find(*pulse, 0, 0, 1));
    CHECK(pulse->value(0, 0, 0.25) > 0.f); // up in the first half
    for (int n = 2; n < 20; ++n) {
      CAPTURE(n);
      CHECK(std::abs(Find(*pulse, 0, 0, n)) ==
            doctest::Approx(n % 2 == 0 ? 0.0 : square / n).epsilon(0.001).scale(0.01));
      CHECK(std::abs(Find(*pulse, pulse->frames() - 1, 0, n)) ==
            doctest::Approx(square * std::fabs(std::sin(PI * n * 0.05)) / n)
                .epsilon(0.001)
                .scale(0.01));
    }

    // The first formant is the loudest partial above the ground tone: at 110 Hz the 7th for
    // the a, the 5th for the e and the o. The vowels are equally loud.
    const wavetableSet::pointer vowels = wavetableSet::builtIn(wavetableSet::VOWELS);
    REQUIRE(vowels->frames() == 33);
    const int formant[5] = {7, 5, 0, 5, 0};
    double power[5] = {};
    for (UInt vowel = 0; vowel < 5; ++vowel) {
      CAPTURE(vowel);
      int loudest = 3;
      for (int n = 1; n < 60; ++n) {
        const double size = std::abs(Find(*vowels, vowel * 8, 0, n));
        power[vowel] += size * size;
        if (n > 3 && size > std::abs(Find(*vowels, vowel * 8, 0, loudest))) loudest = n;
      }
      if (formant[vowel] != 0) CHECK(loudest == formant[vowel]);
      CHECK(power[vowel] == doctest::Approx(power[0]).epsilon(0.01));
    }
  }

  TEST_CASE("wavetableSet: files with a clm chunk, of 600 samples, in stereo and FLAC (#1597)") {
    // A sine and its second partial.
    const auto check = [](const wavetableSet::pointer& set, UInt frame, int partial) {
      REQUIRE(set != nullptr);
      CHECK(std::abs(Find(*set, frame, 0, partial)) > 0.9);
      CHECK(std::abs(Find(*set, frame, 0, 3 - partial)) < 1e-3);
    };
    std::vector<float> two = Frame(1024, {{1, 0.8, 0.0}});
    Append(two, Frame(1024, {{2, 0.8, 0.0}}));

    const std::string clm = TempFile("yse_1597_clm.wav");
    Write(clm, two, 1, WAV, "<!>1024 10000000 wavetable (test)");
    std::string error = "none";
    wavetableSet::pointer set = wavetableSet::load(clm.c_str(), 0, &error);
    CHECK(error == "none");
    CHECK(set->frames() == 2);
    check(set, 0, 1);
    check(set, 1, 2);
    // The file knows better than the caller.
    CHECK(wavetableSet::load(clm.c_str(), 512)->frames() == 2);
    // One that says nothing useful counts for nothing.
    for (const char* text : {"<!>0 1000", "<!>99999999999", "2048 1000", "<!>", "<!>abcd"}) {
      CAPTURE(text);
      Write(clm, two, 1, SF_FORMAT_WAV | SF_FORMAT_PCM_16, text);
      set = wavetableSet::load(clm.c_str(), 1024);
      check(set, 0, 1);
      check(set, 1, 2);
      CHECK(wavetableSet::load(clm.c_str())->frames() == 1);
    }

    const std::string small = TempFile("yse_1597_600.wav");
    Write(small, Frame(600, {{1, 0.8, 0.0}}));
    set = wavetableSet::load(small.c_str());
    CHECK(set->frames() == 1);
    check(set, 0, 1);

    // The left channel only, in both formats.
    std::vector<float> stereo;
    for (std::size_t i = 0; i < two.size(); ++i) {
      stereo.push_back(two[i]);
      stereo.push_back(i % 2 == 0 ? 0.9f : -0.9f);
    }
    const std::string flac = TempFile("yse_1597.flac");
    Write(flac, stereo, 2, SF_FORMAT_FLAC | SF_FORMAT_PCM_24);
    const std::string both = TempFile("yse_1597_stereo.wav");
    Write(both, stereo, 2);
    for (const std::string& path : {flac, both}) {
      CAPTURE(path);
      set = wavetableSet::load(path.c_str(), 1024);
      check(set, 0, 1);
      check(set, 1, 2);
    }

    // Through the virtual file system of the host.
    std::ifstream in(both, std::ios::binary);
    std::vector<char> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    YSE::BufferIO io;
    io.SetActive(true);
    REQUIRE(io.AddBuffer("bells", bytes.data(), static_cast<int>(bytes.size())));
    set = wavetableSet::load("bells", 1024);
    CHECK(wavetableSet::load(both.c_str()) == nullptr);
    CHECK(io.RemoveBufferByName("bells"));
    io.SetActive(false);
    check(set, 1, 2);
  }

  TEST_CASE("wavetableSet: a file that is cut off, empty, too long or not audio is refused, with "
            "a reason (#1597)") {
    const std::string path = TempFile("yse_1597_bad.wav");
    CheckRefused(TempFile("yse_1597_missing.wav"), "not a sound file");
    CheckRefused("", "no file name");
    CHECK(wavetableSet::load(nullptr) == nullptr);

    std::ofstream(path, std::ios::binary) << "";
    CheckRefused(path, "not a sound file");
    std::ofstream(path, std::ios::binary) << "This is a text, and not a sound at all.";
    CheckRefused(path, "not a sound file");
    Write(path, {});
    CheckRefused(path, "no audio");

    // Half of the samples, or half of the header.
    for (const int format :
         {WAV, SF_FORMAT_WAV | SF_FORMAT_PCM_16, SF_FORMAT_WAV | SF_FORMAT_PCM_24,
          SF_FORMAT_WAVEX | SF_FORMAT_PCM_16}) {
      CAPTURE(format);
      Write(path, std::vector<float>(8192, 0.1f), 2, format);
      CHECK(wavetableSet::load(path.c_str()) != nullptr);
      std::filesystem::resize_file(path, std::filesystem::file_size(path) / 2);
      CheckRefused(path, "cut off");
    }
    std::filesystem::resize_file(path, 20);
    CHECK(wavetableSet::load(path.c_str()) == nullptr);
    const std::string flac = TempFile("yse_1597_cut.flac");
    if (TestHelpers::TruncatedFlac(flac, 1, 100000, 44100) == TestHelpers::ShortFile::MADE)
      CheckRefused(flac, "cut off");

    Write(path, std::vector<float>(static_cast<std::size_t>(2048) * 257, 0.1f));
    CheckRefused(path, "257 frames");
    Write(path, std::vector<float>(static_cast<std::size_t>(8192) * 257, 0.1f), 1,
          SF_FORMAT_WAV | SF_FORMAT_PCM_U8);
    CheckRefused(path, "too long", 8192);
    Write(path, std::vector<float>(100, 0.1f));
    CheckRefused(path, "less than a frame", 2048);
    Write(path, std::vector<float>(100, std::nanf("")));
    CheckRefused(path, "not finite");
  }

} // TEST_SUITE("dsp")
