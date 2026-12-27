// Tests for how the SFZ sampler keeps its samples and reads them (issue #1570):
//   - a loaded sample stays in the format of its file and gives the same floats
//     as DSP::fileBuffer, through the virtual file system too,
//   - a voice plays, bit for bit, what the kernel makes of each sample when every
//     one of its four points is looked up by itself, the way it was before,
//   - a sample in any format sounds the same as one built from buffers, also with
//     a filter, modulation and a slur,
//   - no allocation while it plays, however high.

#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <sndfile.hh>

#include "BufferIO.hpp"
#include "dsp/fileBuffer.hpp"
#include "headers/constants.hpp"
#include "support/alloc_probe.hpp"
#include "support/sample_fixtures.hpp"
#include "support/temp_root.hpp"
#include "support/wav_loop.hpp"
#include "synth/samplerVoice.hpp"

using YSE::SOUND_STATUS;
using YSE::SYNTH::residentSample;
using YSE::SYNTH::samplerInstrument;
using YSE::SYNTH::samplerVoice;
namespace DSP = YSE::DSP;

namespace {

  struct FileKind {
    const char* name;
    int format;
    YSE::SYNTH::sampleFormat kept;
    std::size_t valueBytes;
  };

  const FileKind KINDS[] = {
      {"16.wav", SF_FORMAT_WAV | SF_FORMAT_PCM_16, YSE::SYNTH::SAMPLE_INT16, 2},
      {"24.wav", SF_FORMAT_WAV | SF_FORMAT_PCM_24, YSE::SYNTH::SAMPLE_INT24, 3},
      {"float.wav", SF_FORMAT_WAV | SF_FORMAT_FLOAT, YSE::SYNTH::SAMPLE_FLOAT, 4},
      {"16.flac", SF_FORMAT_FLAC | SF_FORMAT_PCM_16, YSE::SYNTH::SAMPLE_INT16, 2},
      {"24.flac", SF_FORMAT_FLAC | SF_FORMAT_PCM_24, YSE::SYNTH::SAMPLE_INT24, 3},
      {"8.wav", SF_FORMAT_WAV | SF_FORMAT_PCM_U8, YSE::SYNTH::SAMPLE_FLOAT, 4},
      {"32.wav", SF_FORMAT_WAV | SF_FORMAT_PCM_32, YSE::SYNTH::SAMPLE_FLOAT, 4},
      {"24.aiff", SF_FORMAT_AIFF | SF_FORMAT_PCM_24, YSE::SYNTH::SAMPLE_INT24, 3},
  };

  // Noise that is different in every channel, full scale included. False when
  // libsndfile can't write the format.
  bool writeNoise(const std::string& path, int format, int channels, int frames, int rate) {
    if (!SndfileHandle::formatCheck(format, channels, rate)) return false;
    SndfileHandle file(path, SFM_WRITE, format, channels, rate);
    if (!file) return false;
    std::vector<float> noise(static_cast<std::size_t>(frames) * static_cast<std::size_t>(channels));
    std::uint32_t state = 1;
    for (float& x : noise) {
      state = state * 1664525u + 1013904223u;
      x = static_cast<float>(static_cast<std::int32_t>(state)) / 2147483648.0f;
    }
    noise[0] = -1.0f;
    return file.writef(noise.data(), frames) == frames;
  }

  // The bits, so that -0 and a NaN count too.
  bool sameBits(const float* a, const float* b, std::size_t count) {
    return std::memcmp(a, b, count * sizeof(float)) == 0;
  }

  // The sample of `path` as a host builds one: a buffer per channel.
  residentSample fromBuffers(const std::string& path, int channels) {
    residentSample rs;
    for (int c = 0; c < std::min(2, channels); ++c) {
      DSP::fileBuffer buffer(1);
      REQUIRE(buffer.load(path.c_str(), static_cast<UInt>(c)));
      rs.frames = static_cast<long>(buffer.getLength());
      rs.fileRate = buffer.getFileSampleRate();
      rs.channels.push_back(buffer);
    }
    rs.loaded = true;
    return rs;
  }

  residentSample fromFile(const std::string& path) {
    residentSample rs;
    REQUIRE(rs.load(path));
    return rs;
  }

  // One region that plays `sample`, with `opcodes`, at full level.
  std::shared_ptr<samplerInstrument> instrumentOf(residentSample sample,
                                                  const std::string& opcodes) {
    auto inst = std::make_shared<samplerInstrument>();
    inst->model = DSP::parseSFZ("<region> sample=*silence amp_veltrack=0 " + opcodes, "");
    REQUIRE(inst->model.regions.size() == 1);
    inst->model.regions[0].sampleIndex = 0;
    inst->samples.clear();
    inst->samples.push_back(std::move(sample));
    return inst;
  }

  void start(samplerVoice& v, float key) {
    v.frequency(key);
    v.velocity(1.0f);
  }

  // What a note of one region without a filter has to sound like: each of the
  // four points of every sample looked up by itself, as the voice once did.
  class Reference {
  public:
    Reference(const residentSample& s, const DSP::sfzRegion& r, float key)
      : length(s.frames), last(s.frames - 1), channels(s.channelCount()) {
      for (int c = 0; c < 2; ++c)
        data[c].resize(static_cast<std::size_t>(length));
      s.read(0, static_cast<int>(length), data[0].data(), data[1].data());
      const double semis = static_cast<double>(key) - r.pitchKeycenter;
      speed = std::pow(2.0, semis / 12.0) *
              static_cast<double>(s.fileRate / static_cast<float>(YSE::SAMPLERATE));
      end = r.endFrame == DSP::SFZ_UNSET ? last : std::min(r.endFrame, last);
      pos = static_cast<double>(std::min(r.offset, last));
      loopStart = std::min(std::max(r.loopStart, 0L), last);
      loopEnd = r.loopEnd == DSP::SFZ_UNSET ? end : std::min(r.loopEnd, last);
      sustain = r.loopMode == DSP::SFZ_LOOP_SUSTAIN;
      looping = (sustain || r.loopMode == DSP::SFZ_LOOP_CONTINUOUS) && loopStart < loopEnd;
      oneShot = r.loopMode == DSP::SFZ_ONE_SHOT;
      env.configure(0.0f, 0.0f, 0.0f, 0.0f, 1.0f, r.egRelease, static_cast<float>(YSE::SAMPLERATE));
      env.gateOn();
    }

    void release() {
      if (oneShot) return;
      env.gateOff();
      if (sustain) looping = false;
    }

    void next(float& left, float& right, bool summed) {
      const float level = env.tick();
      left = right = 0.0f;
      if (done) return;
      left = at(0);
      right = channels > 1 ? at(1) : left;
      if (summed && channels > 1) left = 0.5f * (left + right);
      left *= level;
      right *= level;
      pos += speed;
      if (looping) {
        while (pos >= static_cast<double>(loopEnd) + 1.0)
          pos -= static_cast<double>(loopEnd - loopStart) + 1.0;
      } else if (pos > static_cast<double>(end)) {
        done = true;
      }
    }

  private:
    float tap(int c, long t) const {
      if (looping && t > loopEnd) t = loopStart + (t - loopStart) % (loopEnd - loopStart + 1);
      return data[c][static_cast<std::size_t>(std::min(std::max(t, 0L), last))];
    }

    float at(int c) const {
      const long i = static_cast<long>(std::floor(pos));
      const float frac = static_cast<float>(pos - static_cast<double>(i));
      const float a = tap(c, i - 1), b = tap(c, i), cc = tap(c, i + 1), d = tap(c, i + 2);
      const float cmb = cc - b;
      return b + frac * (cmb - 0.1666667f * (1.0f - frac) *
                                   ((d - a - 3.0f * cmb) * frac + (d + 2.0f * a - 3.0f * b)));
    }

    std::vector<float> data[2];
    long length, last;
    int channels;
    double speed = 1.0, pos = 0.0;
    long end = 0, loopStart = 0, loopEnd = 0;
    bool looping = false, sustain = false, oneShot = false, done = false;
    YSE::SYNTH::sfzADSR env;
  };

  struct Folder {
    std::filesystem::path path = TestHelpers::tempRoot() / "yse_resident_sample_1570";
    Folder() {
      std::filesystem::create_directories(path);
    }
    ~Folder() {
      std::error_code ec;
      std::filesystem::remove_all(path, ec); // best effort
    }
    Folder(const Folder&) = delete;
    Folder& operator=(const Folder&) = delete;
    std::string file(const std::string& name) const {
      return (path / name).string();
    }
  };

} // namespace

TEST_SUITE("dsp") {

  TEST_CASE("residentSample: a loaded sample keeps the format of its file (#1570)") {
    const Folder folder;
    const int frames = 20000; // more than one read
    int tried = 0;
    for (const FileKind& kind : KINDS) {
      for (int channels : {1, 2, 3}) {
        CAPTURE(kind.name);
        CAPTURE(channels);
        const std::string path = folder.file(kind.name);
        if (!writeNoise(path, kind.format, channels, frames, 44100)) continue; // no FLAC support
        ++tried;
        const residentSample rs = fromFile(path);
        const int kept = std::min(2, channels);
        CHECK(rs.loaded);
        CHECK(rs.format == kind.kept);
        CHECK(rs.frames == frames);
        CHECK(rs.fileRate == 44100.0f);
        CHECK(rs.sampleRateAdjustment == 44100.0f / static_cast<float>(YSE::SAMPLERATE));
        CHECK(rs.loopEnd == DSP::SFZ_UNSET);
        CHECK(rs.channels.empty());
        CHECK(rs.channelCount() == kept);
        CHECK(rs.bytes() ==
              static_cast<std::size_t>(frames) * static_cast<std::size_t>(kept) * kind.valueBytes);

        // The floats that libsndfile makes of the file, from any frame on.
        std::vector<float> read[2] = {std::vector<float>(frames), std::vector<float>(frames)};
        rs.read(0, 777, read[0].data(), read[1].data());
        rs.read(777, frames - 777, read[0].data() + 777, read[1].data() + 777);
        for (int c = 0; c < kept; ++c) {
          DSP::fileBuffer expected(1);
          REQUIRE(expected.load(path.c_str(), static_cast<UInt>(c)));
          CHECK(sameBits(read[c].data(), expected.getPtr(), frames));
        }
      }
    }
    CHECK(tried >= 18); // everything but FLAC is always there
  }

  TEST_CASE("residentSample: the loop of the file, and a file that does not load (#1570)") {
    const Folder folder;
    const std::string path = folder.file("loop.wav");
    REQUIRE(writeNoise(path, SF_FORMAT_WAV | SF_FORMAT_PCM_16, 1, 1000, 48000));
    REQUIRE(TestHelpers::markWavLoop(path, 300, 499));
    residentSample rs = fromFile(path);
    CHECK(rs.loopStart == 300);
    CHECK(rs.loopEnd == 499);

    // What does not load leaves the sample as it was.
    CHECK_FALSE(rs.load(folder.file("none.wav")));
    std::ofstream(folder.file("text.wav")) << "no sound";
    CHECK_FALSE(rs.load(folder.file("text.wav")));
    const std::string cut = folder.file("cut.flac");
    if (TestHelpers::TruncatedFlac(cut, 2, 100000, 22050) == TestHelpers::ShortFile::MADE)
      CHECK_FALSE(rs.load(cut));
    CHECK(rs.loaded);
    CHECK(rs.bytes() == 2000);
    CHECK(rs.loopStart == 300);

    // Of an MP3 that does not state its length the rest is silence.
    const std::string estimated = folder.file("estimated.mp3");
    if (TestHelpers::Mp3WithoutLength(estimated, 50000) == TestHelpers::ShortFile::MADE) {
      REQUIRE(rs.load(estimated));
      CHECK(rs.format == YSE::SYNTH::SAMPLE_FLOAT);
      REQUIRE(rs.frames > 50000);
      float end[2] = {1.0f, 1.0f};
      rs.read(rs.frames - 1, 1, &end[0], &end[1]);
      CHECK(end[0] == 0.0f);
    }
  }

  TEST_CASE("residentSample: loads through the virtual file system (#1570)") {
    const Folder folder;
    const std::string path = folder.file("vfs.wav");
    REQUIRE(writeNoise(path, SF_FORMAT_WAV | SF_FORMAT_PCM_24, 2, 1000, 44100));
    const residentSample direct = fromFile(path);
    std::ifstream in(path, std::ios::binary);
    std::vector<char> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();

    YSE::BufferIO io;
    io.SetActive(true);
    REQUIRE(io.AddBuffer("sample", bytes.data(), static_cast<int>(bytes.size())));
    residentSample rs;
    CHECK(rs.load("sample"));
    CHECK_FALSE(rs.load("another"));
    CHECK(rs.format == YSE::SYNTH::SAMPLE_INT24);
    CHECK(rs.data == direct.data);
    CHECK(io.RemoveBufferByName("sample"));
    io.SetActive(false);
  }

  TEST_CASE("samplerVoice: every loop, offset, end and pitch plays each frame it should (#1570)") {
    const Folder folder;
    const char* const opcodes[] = {
        "loop_mode=no_loop",
        "loop_mode=no_loop offset=700 end=2100",
        "loop_mode=one_shot end=1500",
        "loop_mode=loop_continuous", // the whole sample, from its first frame
        "loop_mode=loop_continuous loop_start=500 loop_end=1700 offset=100",
        "loop_mode=loop_continuous loop_start=500 loop_end=501", // shorter than one read
        "loop_mode=loop_continuous loop_start=1000 loop_end=1006 offset=990",
        "loop_mode=loop_continuous loop_start=200 loop_end=900 offset=2500", // past the loop
        "loop_mode=loop_sustain loop_start=300 loop_end=1100",
        "loop_mode=loop_sustain loop_start=2990 loop_end=2999", // at the end
    };
    // From 1/4 to far above 4, where a step skips more frames than a run holds.
    const float keys[] = {36.0f, 53.0f, 60.0f, 67.0f, 84.0f, 97.0f, 117.0f, 127.0f};
    const int blocks = 40, released = 25;
    int tried = 0;
    for (int channels : {1, 2}) {
      for (const FileKind& kind : KINDS) {
        const std::string path = folder.file(kind.name);
        if (!writeNoise(path, kind.format, channels, 3000, 44100)) continue; // no FLAC support
        const residentSample sample = fromFile(path);
        for (const char* text : opcodes) {
          for (float key : keys) {
            for (int keycenter : {60, 12}) {
              const auto inst =
                  instrumentOf(sample, std::string(text) + " ampeg_release=0.02 pitch_keycenter=" +
                                           std::to_string(keycenter));
              for (int outputs : {1, 2}) {
                CAPTURE(channels);
                CAPTURE(kind.name);
                CAPTURE(std::string(text));
                CAPTURE(key);
                CAPTURE(keycenter);
                CAPTURE(outputs);
                samplerVoice v(outputs);
                v.setInstrument(inst);
                start(v, key);
                Reference expected(sample, inst->model.regions[0], key);
                SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
                bool same = true;
                for (int b = 0; b < blocks && intent != YSE::SS_STOPPED; ++b) {
                  if (b == released) {
                    intent = YSE::SS_WANTSTOSTOP;
                    expected.release();
                  }
                  v.process(intent);
                  for (UInt i = 0; i < YSE::STANDARD_BUFFERSIZE; ++i) {
                    float left = 0.0f, right = 0.0f;
                    expected.next(left, right, outputs == 1);
                    same = same && v.samples[0].getPtr()[i] == left;
                    if (outputs == 2) same = same && v.samples[1].getPtr()[i] == right;
                  }
                }
                CHECK(same);
                ++tried;
              }
            }
          }
        }
      }
    }
    CHECK(tried > 0);
  }

  TEST_CASE("samplerVoice: a file sounds as the same sample in buffers does (#1570)") {
    // Everything that moves the pitch or shapes the sound, with a slur into the
    // note and a release out of the loop.
    const Folder folder;
    const std::string loop = "loop_mode=loop_sustain loop_start=2000 loop_end=2600 ";
    const std::string opcodes[] = {
        loop + "bend_up=1200 pan=-40",
        loop + "cutoff=1500 resonance=6 fileg_depth=2400 fileg_attack=0.02 bend_up=700",
        loop + "pitchlfo_freq=7 pitchlfo_depth=900 pitcheg_depth=1200 pitcheg_attack=0.03",
        "offset=300 end=5000 amplfo_freq=5 amplfo_depth=6 cutoff=4000",
    };
    for (const FileKind& kind : KINDS) {
      for (int channels : {1, 2}) {
        const std::string path = folder.file(kind.name);
        if (!writeNoise(path, kind.format, channels, 6000, 44100)) continue; // no FLAC support
        for (const std::string& text : opcodes) {
          for (int outputs : {1, 2}) {
            for (bool slurred : {false, true}) {
              CAPTURE(kind.name);
              CAPTURE(channels);
              CAPTURE(text);
              CAPTURE(outputs);
              CAPTURE(slurred);
              samplerVoice loaded(outputs), built(outputs);
              loaded.setInstrument(instrumentOf(fromFile(path), text));
              built.setInstrument(instrumentOf(fromBuffers(path, channels), text));
              const auto keysOfLoaded = loaded.createKeyboardState();
              const auto keysOfBuilt = built.createKeyboardState();
              const DSP::sfzControllerValues cc{};
              YSE::SYNTH::noteLink link;
              link.legato = link.slurred = slurred;
              link.from = 55;
              link.offset = 0.02f;
              link.crossfade = 0.02f;
              link.glide = 0.03f;
              keysOfLoaded->noteOn(67, 1.0f, cc.data(), link);
              keysOfBuilt->noteOn(67, 1.0f, cc.data(), link);
              loaded.noteStarting(*keysOfLoaded);
              built.noteStarting(*keysOfBuilt);
              start(loaded, 67.0f);
              start(built, 67.0f);
              SOUND_STATUS a = YSE::SS_WANTSTOPLAY, b = YSE::SS_WANTSTOPLAY;
              bool same = true;
              float most = 0.0f;
              for (int block = 0; block < 60; ++block) {
                if (block == 10) {
                  loaded.pitchWheel(0.6f);
                  built.pitchWheel(0.6f);
                }
                if (block == 40) a = b = YSE::SS_WANTSTOSTOP;
                loaded.process(a);
                built.process(b);
                for (int c = 0; c < outputs; ++c) {
                  const auto side = static_cast<std::size_t>(c);
                  same = same && sameBits(loaded.samples[side].getPtr(),
                                          built.samples[side].getPtr(), YSE::STANDARD_BUFFERSIZE);
                  most = std::max(most, built.samples[side].peakMagnitude());
                }
                if (a == YSE::SS_STOPPED) break;
              }
              CHECK(a == b);
              CHECK(same);
              CHECK(most > 0.01f);
            }
          }
        }
      }
    }
  }

  TEST_CASE("samplerVoice: reading a file's format allocates nothing, however high (#1570)") {
    const Folder folder;
    for (const FileKind& kind : KINDS) {
      const std::string path = folder.file(kind.name);
      if (!writeNoise(path, kind.format, 2, 3000, 96000)) continue; // no FLAC support
      for (const char* opcodes : {"loop_mode=loop_continuous loop_start=50 loop_end=2000",
                                  "loop_mode=loop_continuous cutoff=2000 pitchlfo_freq=5 "
                                  "pitchlfo_depth=1200"}) {
        CAPTURE(kind.name);
        CAPTURE(std::string(opcodes));
        samplerVoice v(2);
        v.setInstrument(instrumentOf(fromFile(path), std::string(opcodes) + " pitch_keycenter=0"));
        SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
        TestHelpers::ProbeScope probe;
        for (float key : {0.0f, 24.0f, 60.0f, 127.0f}) {
          start(v, key);
          intent = YSE::SS_WANTSTOPLAY;
          for (int b = 0; b < 10; ++b)
            v.process(intent);
        }
        CHECK(TestHelpers::g_alloc_count.load() == 0);
      }
    }
  }

  TEST_CASE("samplerVoice: a pitch wheel that is not a number ends the sound (#1570)") {
    residentSample rs;
    DSP::fileBuffer buffer(1000);
    buffer = 0.5f;
    rs.channels.push_back(buffer);
    rs.frames = 1000;
    rs.loaded = true;
    for (const char* opcodes : {"loop_mode=no_loop", "loop_mode=loop_continuous"}) {
      CAPTURE(std::string(opcodes));
      samplerVoice v;
      v.setInstrument(instrumentOf(rs, opcodes));
      start(v, 60.0f);
      SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
      v.process(intent);
      CHECK(v.samples[0].peakMagnitude() == doctest::Approx(0.5f));
      v.pitchWheel(std::numeric_limits<float>::quiet_NaN());
      v.process(intent);
      v.process(intent);
      CHECK(v.samples[0].peakMagnitude() == 0.0f);
    }
  }

} // TEST_SUITE("dsp")
