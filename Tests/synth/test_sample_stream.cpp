// Tests for playing SFZ instruments that are larger than their memory budget
// (issue #1477, docs/design/sampler_streaming.md):
//   - what is in memory for a budget, and which files are streamed,
//   - rendered offline, a streamed instrument is the loaded one, bit for bit,
//   - in real time a layer whose data is late fades out, keeps its place and fades
//     in again; the engine counts and logs it,
//   - the audio thread does not allocate, and gives its streams back,
//   - instruments, voices and sessions can go while notes play,
//   - the same through a synth and a sound, rendered offline by the engine.
//
// The last cases drive System::initOffline()/close(), so the suite has a process
// of its own (yse_tests_samplestream).
//
// CI also runs it at a forced 44.1 kHz. What depends on the rate of the engine is
// therefore counted in seconds (blocksIn), or played from a file at that rate. And
// every loop that waits for something has an end, so what never comes is a failed
// check and not a hang (issue #1579).

#include <doctest/doctest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <sndfile.hh>

#include "yse.hpp"
#include "BufferIO.hpp"
#include "dsp/dspObject.hpp"
#include "dsp/sampling/sfzSampler.hpp"
#include "headers/constants.hpp"
#include "support/alloc_probe.hpp"
#include "support/temp_root.hpp"
#include "support/timer_pacing.hpp"
#include "support/wav_loop.hpp"
#include "synth/samplePlan.h"
#include "synth/sampleStream.h"
#include "synth/samplerVoice.hpp"

using YSE::SOUND_STATUS;
using YSE::SYNTH::residentSample;
using YSE::SYNTH::samplerInstrument;
using YSE::SYNTH::samplerVoice;
using YSE::SYNTH::sampleStreamer;
namespace DSP = YSE::DSP;

namespace {

  constexpr UInt BLOCK = YSE::STANDARD_BUFFERSIZE;
  constexpr int WAV16 = SF_FORMAT_WAV | SF_FORMAT_PCM_16;
  constexpr int WAV24 = SF_FORMAT_WAV | SF_FORMAT_PCM_24;

  // The rate that the engine runs at, for a file with one frame per sample.
  int engineRate() {
    return static_cast<int>(YSE::SAMPLERATE);
  }

  // As many blocks as it takes to render this long.
  int blocksIn(double seconds) {
    return static_cast<int>(std::ceil(seconds * engineRate() / static_cast<double>(BLOCK)));
  }

  struct Folder {
    std::filesystem::path path = TestHelpers::tempRoot() / "yse_sample_stream_1477";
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
    // An .sfz file with this text.
    std::string sfz(const std::string& name, const std::string& text) const {
      std::ofstream(path / name) << text;
      return file(name);
    }
  };

  // Noise that is different in every channel, at a quarter of full scale. False
  // when libsndfile can't write the format.
  bool writeNoise(const std::string& path, int format, int channels, int frames, int rate) {
    if (!SndfileHandle::formatCheck(format, channels, rate)) return false;
    SndfileHandle file(path, SFM_WRITE, format, channels, rate);
    if (!file) return false;
    std::vector<float> noise(static_cast<std::size_t>(frames) * static_cast<std::size_t>(channels));
    std::uint32_t state = 1;
    for (float& x : noise) {
      state = state * 1664525u + 1013904223u;
      x = static_cast<float>(static_cast<std::int32_t>(state)) / 8589934592.0f;
    }
    return file.writef(noise.data(), frames) == frames;
  }

  // The same value everywhere, for the shape of a fade.
  void writeConstant(const std::string& path, int frames, int rate, float value) {
    SndfileHandle file(path, SFM_WRITE, SF_FORMAT_WAV | SF_FORMAT_FLOAT, 1, rate);
    REQUIRE(file);
    const std::vector<float> flat(static_cast<std::size_t>(frames), value);
    REQUIRE(file.writef(flat.data(), frames) == frames);
  }

  std::shared_ptr<samplerInstrument> load(const std::string& sfz, std::size_t budget) {
    auto inst = std::make_shared<samplerInstrument>();
    inst->model = DSP::loadSFZ(sfz);
    REQUIRE(inst->load(budget));
    return inst;
  }

  std::unique_ptr<samplerVoice> voiceOf(const std::shared_ptr<samplerInstrument>& inst,
                                        int outputs = 1) {
    auto voice = std::make_unique<samplerVoice>(outputs);
    voice->setInstrument(inst);
    return voice;
  }

  bool sameBits(DSP::buffer& a, DSP::buffer& b) {
    // NOLINTNEXTLINE(bugprone-suspicious-memory-comparison): the bits are the point
    return std::memcmp(a.getPtr(), b.getPtr(), BLOCK * sizeof(float)) == 0;
  }

  bool sameBlock(samplerVoice& a, samplerVoice& b) {
    bool same = true;
    for (std::size_t c = 0; c < a.samples.size(); ++c)
      same = same && sameBits(a.samples[c], b.samples[c]);
    return same;
  }

  // A note, started and ended as a player does.
  struct Note {
    samplerVoice& voice;
    std::unique_ptr<YSE::SYNTH::keyboardState> keyboard;
    SOUND_STATUS intent = YSE::SS_STOPPED;

    explicit Note(samplerVoice& v) : voice(v), keyboard(v.createKeyboardState()) {}
    void on(float key, const YSE::SYNTH::noteLink& link = YSE::SYNTH::noteLink()) {
      const DSP::sfzControllerValues controllers{};
      keyboard->noteOn(static_cast<int>(key), 1.0f, controllers.data(), link);
      voice.noteStarting(*keyboard);
      voice.frequency(key);
      voice.velocity(1.0f);
      voice.keyDown(true);
      intent = YSE::SS_WANTSTOPLAY;
    }
    void off() {
      voice.keyDown(false);
      if (intent != YSE::SS_STOPPED) intent = YSE::SS_WANTSTOSTOP;
    }
    void render() {
      voice.process(intent);
    }
  };

  // Wait for the loader threads, which nothing else tells about.
  bool soon(const std::function<bool()>& done) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (std::chrono::steady_clock::now() < end) {
      if (done()) return true;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return done();
  }

  bool allGivenBack() {
    return soon([] { return sampleStreamer::get().inUse() == 0; });
  }

  // Keeps the loaders from reading.
  struct Hold {
    Hold() {
      sampleStreamer::get().hold(true);
    }
    ~Hold() {
      sampleStreamer::get().hold(false);
    }
    Hold(const Hold&) = delete;
    Hold& operator=(const Hold&) = delete;
  };

  class LogLines : public YSE::logHandler {
  public:
    LogLines() : level(YSE::Log().getLevel()) {
      YSE::Log().setLevel(YSE::EL_DEBUG);
      YSE::Log().setHandler(this);
    }
    ~LogLines() override {
      YSE::Log().setHandler(nullptr);
      YSE::Log().setLevel(level);
    }
    LogLines(const LogLines&) = delete;
    LogLines& operator=(const LogLines&) = delete;
    void AddMessage(const std::string& message) override {
      const std::lock_guard<std::mutex> lock(edit);
      lines.push_back(message);
    }
    int with(const std::string& text) const {
      const std::lock_guard<std::mutex> lock(edit);
      return static_cast<int>(
          std::count_if(lines.begin(), lines.end(), [&](const std::string& line) {
            return line.find(text) != std::string::npos;
          }));
    }

  private:
    YSE::ERROR_LEVEL level;
    mutable std::mutex edit;
    std::vector<std::string> lines;
  };

  // How long the start of sample `i` lasts, in seconds, played at `ratio`.
  double secondsOf(const samplerInstrument& inst, std::size_t i, long from, double ratio) {
    const residentSample& s = inst.samples[i];
    return static_cast<double>(s.resident(from)) / (static_cast<double>(s.fileRate) * ratio);
  }

} // namespace

TEST_SUITE("samplestream") {

  // ---- what is in memory --------------------------------------------------

  TEST_CASE("samplerInstrument: what fits the budget is loaded whole (#1477)") {
    const Folder folder;
    REQUIRE(writeNoise(folder.file("a.wav"), WAV16, 2, 100000, 44100));
    REQUIRE(writeNoise(folder.file("b.wav"), WAV24, 1, 60000, 44100));
    const std::string sfz = folder.sfz("two.sfz", "<region> sample=a.wav key=60\n"
                                                  "<region> sample=b.wav key=61\n");
    const std::size_t whole = 100000 * 4 + 60000 * 3;

    for (std::size_t budget : {whole, whole + 1, YSE::DEFAULT_SAMPLE_BUDGET, SIZE_MAX}) {
      CAPTURE(budget);
      const auto inst = load(sfz, budget);
      CHECK(inst->memory() == whole);
      CHECK(inst->size() == whole);
      for (const residentSample& s : inst->samples) {
        CHECK(s.heads.empty());
        CHECK(s.file == nullptr);
        CHECK(s.resident(0) == s.frames);
        CHECK(s.resident(s.frames - 1) == 1);
        CHECK(s.resident(s.frames) == 0);
        CHECK(s.resident(-1) == 0);
      }
    }
    // One byte less, and it is not.
    const auto streamed = load(sfz, whole - 1);
    CHECK(streamed->memory() < whole);
    CHECK(streamed->size() == whole);

    // The defaults are the documented budget.
    samplerVoice v;
    CHECK(v.loadSFZ(sfz));
    CHECK(v.instrument()->memory() == whole);
    CHECK(v.loadSFZ(sfz, 0));
    CHECK(v.instrument()->memory() < whole);
  }

  TEST_CASE("samplerInstrument: an instrument in memory does not need its files (#1477)") {
    const Folder folder;
    REQUIRE(writeNoise(folder.file("a.wav"), WAV16, 1, 50000, 44100));
    const auto inst =
        load(folder.sfz("one.sfz", "<region> sample=a.wav key=60"), YSE::DEFAULT_SAMPLE_BUDGET);
    std::filesystem::remove(folder.file("a.wav"));
    const unsigned int before = YSE::System().sampleDropouts();
    const auto voice = voiceOf(inst);
    Note note(*voice);
    note.on(60.0f);
    int sounding = 0;
    const int release = blocksIn(0.8); // the recording lasts 1.1 s
    for (int i = 0; i < 2 * release && note.intent != YSE::SS_STOPPED; ++i) {
      if (i == release) note.off();
      note.render();
      if (voice->samples[0].peakMagnitude() > 0.01f) ++sounding;
    }
    CHECK(sounding >= release);
    CHECK(note.intent == YSE::SS_STOPPED);
    CHECK(YSE::System().sampleDropouts() == before);
    CHECK(sampleStreamer::get().inUse() == 0);
  }

  TEST_CASE("samplerInstrument: the budget is for starts of the same playing time (#1477)") {
    const Folder folder;
    // Ten to thirty seconds, at other rates and formats, played at other speeds.
    REQUIRE(writeNoise(folder.file("a.wav"), WAV16, 2, 300000, 22050));
    REQUIRE(writeNoise(folder.file("b.wav"), WAV24, 1, 240000, 8000));
    REQUIRE(writeNoise(folder.file("c.wav"), SF_FORMAT_WAV | SF_FORMAT_FLOAT, 1, 160000, 16000));
    const std::string sfz = folder.sfz(
        "three.sfz", "<global> bend_up=0 bend_down=0\n"
                     "<region> sample=a.wav lokey=48 hikey=60 pitch_keycenter=60\n"
                     "<region> sample=b.wav lokey=61 hikey=72 pitch_keycenter=60\n"
                     "<region> sample=c.wav key=80 pitch_keycenter=80 transpose=6 tune=100\n");
    const double ratios[] = {1.0, 2.0, std::exp2(7.0 / 12.0)};
    const std::size_t whole = 300000 * 4 + 240000 * 3 + 160000 * 4;

    const std::size_t minimum = load(sfz, 0)->memory();
    CHECK(minimum < 220000);
    for (std::size_t budget : {std::size_t{250000}, std::size_t{600000}, std::size_t{1000000}}) {
      CAPTURE(budget);
      const auto inst = load(sfz, budget);
      CHECK(inst->memory() <= budget);
      CHECK(inst->memory() > budget - budget / 50); // and it is used
      CHECK(inst->size() == whole);
      const double seconds = secondsOf(*inst, 0, 0, ratios[0]);
      CHECK(seconds > 0.5);
      for (std::size_t i = 0; i < 3; ++i) {
        CHECK(inst->samples[i].file != nullptr);
        CHECK(secondsOf(*inst, i, 0, ratios[i]) == doctest::Approx(seconds).epsilon(0.002));
      }
    }
    // The shortest is half a second.
    const auto shortest = load(sfz, 0);
    for (std::size_t i = 0; i < 3; ++i)
      CHECK(secondsOf(*shortest, i, 0, ratios[i]) == doctest::Approx(0.5).epsilon(0.002));
    CHECK(shortest->memory() == minimum);
  }

  TEST_CASE("samplerInstrument: below half a second the starts stay, and the log says so (#1477)") {
    const Folder folder;
    REQUIRE(writeNoise(folder.file("a.wav"), WAV16, 2, 600000, 44100));
    const std::string sfz = folder.sfz("small.sfz", "<region> sample=a.wav key=60 bend_up=0");
    const LogLines log;
    const auto inst = load(sfz, 10000);
    CHECK(inst->memory() == doctest::Approx(22050 * 4).epsilon(0.01));
    CHECK(log.with("more than its budget") == 1);
    CHECK(log.with("small.sfz") >= 1);
    load(sfz, 500000);
    CHECK(log.with("more than its budget") == 1);
  }

  TEST_CASE("samplerInstrument: a start wherever a note can jump to (#1477)") {
    const Folder folder;
    const long frames = 400000;
    REQUIRE(writeNoise(folder.file("a.wav"), WAV16, 1, static_cast<int>(frames), 8000));
    const auto headsOf = [&](const std::string& opcodes) {
      const auto inst =
          load(folder.sfz("a.sfz", "<region> sample=a.wav key=60 bend_up=0 " + opcodes), 0);
      return inst->samples[0];
    };
    const long half = 4000; // half a second

    const residentSample plain = headsOf("loop_mode=no_loop");
    CHECK(plain.heads.size() == 1);
    CHECK(plain.resident(0) == half);

    const residentSample offset = headsOf("offset=100000");
    CHECK(offset.resident(0) == 0); // the region does not play it
    CHECK(offset.resident(99999) == half); // the interpolation takes one before

    // Two regions share the sample; their starts are apart.
    const auto two = load(folder.sfz("b.sfz", "<global> bend_up=0\n"
                                              "<region> sample=a.wav key=60 offset=50000\n"
                                              "<region> sample=a.wav key=61 "
                                              "pitch_keycenter=61 offset=200000\n"),
                          0);
    CHECK(two->samples.size() == 1);
    CHECK(two->samples[0].heads.size() == 2);
    CHECK(two->samples[0].resident(50000) >= half - 1);
    CHECK(two->samples[0].resident(200000) >= half - 1);

    // At the release of a loop_sustain loop the voice goes on after its end.
    const residentSample sustain =
        headsOf("loop_mode=loop_sustain loop_start=100000 loop_end=200000");
    CHECK(sustain.resident(0) == half);
    CHECK(sustain.resident(99999) == 1);
    CHECK(sustain.resident(100000) == 0);
    CHECK(sustain.resident(200001) == half);

    // A continuous loop is never left. Its start is only needed if the note is
    // there soon.
    const residentSample loop =
        headsOf("loop_mode=loop_continuous loop_start=100000 loop_end=200000 offset=199000");
    CHECK(loop.resident(198999) == 1002);
    CHECK(loop.resident(100000) >= half - 1003);
    CHECK(loop.resident(200001) == 0);

    // Nothing after the end of the region, and all of what is just longer than the
    // start: the file has a lot more.
    const residentSample ends = headsOf("loop_mode=no_loop end=10000");
    CHECK(ends.resident(0) == 10003);
    CHECK(ends.file == nullptr);
    CHECK(ends.bytes() == 10003 * 2);
    CHECK(ends.size() == static_cast<std::size_t>(frames) * 2);
  }

  TEST_CASE("samplerInstrument: which files are streamed (#1477)") {
    const Folder folder;
    struct Kind {
      const char* name;
      int format;
      bool streamed;
    };
    const Kind kinds[] = {
        {"16.wav", WAV16, true},
        {"24.wav", WAV24, true},
        {"32.wav", SF_FORMAT_WAV | SF_FORMAT_PCM_32, true},
        {"8.wav", SF_FORMAT_WAV | SF_FORMAT_PCM_U8, true},
        {"float.wav", SF_FORMAT_WAV | SF_FORMAT_FLOAT, true},
        {"16.aiff", SF_FORMAT_AIFF | SF_FORMAT_PCM_16, true},
        {"16.flac", SF_FORMAT_FLAC | SF_FORMAT_PCM_16, true},
        {"24.flac", SF_FORMAT_FLAC | SF_FORMAT_PCM_24, true},
        {"vorbis.ogg", SF_FORMAT_OGG | SF_FORMAT_VORBIS, false},
        {"opus.ogg", SF_FORMAT_OGG | 0x0064, false}, // SF_FORMAT_OPUS
        {"layer3.mp3", 0x230000 | 0x0082, false}, // SF_FORMAT_MPEG | _LAYER_III
    };
    int tried = 0;
    for (const Kind& kind : kinds) {
      CAPTURE(kind.name);
      if (!writeNoise(folder.file(kind.name), kind.format, 1, 200000, 48000)) continue;
      ++tried;
      const auto inst =
          load(folder.sfz("kind.sfz", "<region> sample=" + std::string(kind.name) + " key=60"), 0);
      CHECK((inst->samples[0].file != nullptr) == kind.streamed);
      CHECK(inst->samples[0].heads.empty() != kind.streamed);
      CHECK((inst->memory() < inst->size()) == kind.streamed);
    }
    CHECK(tried >= 6); // the compressed ones depend on the build of libsndfile
  }

  TEST_CASE("samplerInstrument: what comes through custom IO stays in memory (#1477)") {
    const Folder folder;
    const std::string path = folder.file("vfs.wav");
    REQUIRE(writeNoise(path, WAV16, 1, 200000, 48000));
    std::ifstream in(path, std::ios::binary);
    std::vector<char> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    samplerInstrument inst;
    inst.model = DSP::loadSFZ(folder.sfz("vfs.sfz", "<region> sample=vfs.wav key=60"));
    REQUIRE(inst.model.samples.size() == 1);
    inst.model.samples[0].path = "sample";

    YSE::BufferIO io;
    io.SetActive(true);
    REQUIRE(io.AddBuffer("sample", bytes.data(), static_cast<int>(bytes.size())));
    CHECK(inst.load(0));
    CHECK(io.RemoveBufferByName("sample"));
    io.SetActive(false);
    CHECK(inst.memory() == 400000);
    CHECK(inst.samples[0].file == nullptr);
  }

  // ---- the sound ------------------------------------------------------------

  // A note with everything that happens to it, for a loaded and a streamed voice.
  struct Take {
    std::string opcodes;
    float key = 60.0f;
    int blocks = 1500;
    int release = -1; // block, -1 = held
    int wheel = -1; // block of a bend up
    float slur = -1.0f; // seconds that it skips; -1 = no slur
    int outputs = 1;
  };

  // The number of blocks that sounded, or -1 at the first that is not the same.
  int compare(const Folder& folder, const std::string& sample, const Take& take) {
    const std::string sfz = folder.sfz("take.sfz", "<global> amp_veltrack=0 ampeg_release=0.3\n"
                                                   "<region> sample=" +
                                                       sample + " " + take.opcodes);
    const auto whole = load(sfz, SIZE_MAX);
    const auto parts = load(sfz, 0);
    CHECK(parts->memory() < whole->memory());
    const auto loaded = voiceOf(whole, take.outputs);
    const auto streamed = voiceOf(parts, take.outputs);
    streamed->offline(true);
    Note a(*loaded), b(*streamed);
    YSE::SYNTH::noteLink link;
    if (take.slur >= 0.0f) {
      link.legato = link.slurred = true;
      link.from = static_cast<int>(take.key) - 3;
      link.offset = take.slur;
      link.crossfade = 0.02f;
      link.glide = 0.05f;
    }
    a.on(take.key, link);
    b.on(take.key, link);
    int sounded = 0;
    for (int i = 0; i < take.blocks && a.intent != YSE::SS_STOPPED; ++i) {
      if (i == take.release) {
        a.off();
        b.off();
      }
      if (i == take.wheel) {
        loaded->pitchWheel(0.8f);
        streamed->pitchWheel(0.8f);
      }
      a.render();
      b.render();
      if (!sameBlock(*loaded, *streamed) || a.intent != b.intent) {
        MESSAGE("not the same in block " << i);
        return -1;
      }
      if (loaded->samples[0].peakMagnitude() > 0.001f) ++sounded;
    }
    return sounded;
  }

  TEST_CASE("samplerVoice: streamed offline, it plays what a loaded one plays (#1477)") {
    const Folder folder;
    struct Kind {
      const char* name;
      int format;
      int channels;
    };
    const Kind kinds[] = {
        {"mono.wav", WAV16, 1},
        {"stereo.wav", WAV24, 2},
        {"stereo.aiff", SF_FORMAT_AIFF | SF_FORMAT_PCM_16, 2},
        {"stereo.flac", SF_FORMAT_FLAC | SF_FORMAT_PCM_24, 2},
    };
    // 25 seconds: three windows. A block is 21 frames at the recorded pitch.
    const std::vector<Take> takes = {
        {"loop_mode=no_loop"},
        {"loop_mode=no_loop", 84.0f, 3000}, // to its end
        {"loop_mode=no_loop offset=70000 end=150000", 72.0f, 3000},
        {"loop_mode=one_shot end=90000", 79.0f, 3000, 10},
        {"loop_mode=no_loop pitch_keycenter=24", 120.0f, 800}, // a ratio of 256
        // more than a window in every block
        {"loop_mode=loop_continuous loop_start=10 loop_end=190000 pitch_keycenter=0", 127.0f, 60},
        {"loop_mode=loop_continuous", 91.0f, 3000, 2800}, // the whole sample
        {"loop_mode=loop_continuous loop_start=30000 loop_end=60000", 84.0f, 3000, 2900},
        {"loop_mode=loop_continuous loop_start=30000 loop_end=160000", 91.0f, 3000}, // > a window
        {"loop_mode=loop_continuous loop_start=20000 loop_end=85535", 91.0f, 3000}, // a window
        {"loop_mode=loop_continuous loop_start=20000 loop_end=85000", 91.0f, 3000}, // just less
        {"loop_mode=loop_continuous loop_start=30000 loop_end=30100", 84.0f, 2500},
        {"loop_mode=loop_continuous loop_start=30000 loop_end=30001", 80.0f, 2500},
        {"loop_mode=loop_continuous loop_start=1000 loop_end=90000 offset=120000", 84.0f, 3000},
        {"loop_mode=loop_continuous loop_start=100 loop_end=30000 offset=29000", 60.0f, 1500},
        {"loop_mode=loop_sustain loop_start=30000 loop_end=60000", 84.0f, 3000, 700},
        {"loop_mode=loop_sustain loop_start=30000 loop_end=60000", 84.0f, 3000, 1100},
        {"loop_mode=loop_sustain loop_start=30000 loop_end=60000", 60.0f, 3000, 200},
        {"loop_mode=loop_sustain loop_start=30000 loop_end=30007", 72.0f, 2500, 1700},
        {"loop_mode=loop_sustain loop_start=1000 loop_end=1500 ampeg_release=9", 84.0f, 3000, 900},
        {"loop_mode=loop_sustain loop_start=100 loop_end=90000 ampeg_release=9", 91.0f, 3000, 1501},
        {"loop_mode=loop_sustain loop_start=100 loop_end=170000 ampeg_release=9", 91.0f, 3000, 900},
        {"loop_mode=loop_sustain loop_start=9000 loop_end=50000 ampeg_release=9 "
         "pitch_keycenter=12",
         127.0f, 200, 40},
        {"loop_mode=no_loop bend_up=1200", 72.0f, 1500, -1, 300},
        {"loop_mode=no_loop", 66.0f, 1500, -1, -1, 0.1f}, // a slur inside the start
        {"loop_mode=no_loop", 66.0f, 1500, -1, -1, 3.0f}, // past it
        {"loop_mode=loop_continuous loop_start=60000 loop_end=80000", 78.0f, 2500, -1, -1, 10.0f},
        {"loop_mode=loop_sustain loop_start=60000 loop_end=80000 cutoff=900 resonance=9 "
         "fileg_depth=2400 fileg_attack=0.5",
         84.0f, 2500, 1800, 500},
        {"loop_mode=no_loop pitchlfo_freq=4 pitchlfo_depth=700 pitcheg_depth=1200 "
         "pitcheg_attack=1 amplfo_freq=3 amplfo_depth=6 pan=-30",
         67.0f, 1500, -1, 700},
    };
    int streams = 0;
    for (const Kind& kind : kinds) {
      if (!writeNoise(folder.file(kind.name), kind.format, kind.channels, 200000, 8000)) continue;
      for (Take take : takes) {
        for (int outputs : {1, 2}) {
          if (outputs > kind.channels) continue;
          take.outputs = outputs;
          CAPTURE(kind.name);
          CAPTURE(take.opcodes);
          CAPTURE(take.key);
          CAPTURE(take.release);
          CAPTURE(take.slur);
          CAPTURE(outputs);
          const std::uint32_t before = sampleStreamer::get().reads();
          CHECK(compare(folder, kind.name, take) > blocksIn(0.08));
          if (sampleStreamer::get().reads() != before) ++streams;
        }
      }
    }
    CHECK(streams > 100); // nearly all of them came from the disk
  }

  TEST_CASE("samplerVoice: streamed release samples and layers (#1477)") {
    const Folder folder;
    REQUIRE(writeNoise(folder.file("a.wav"), WAV24, 2, 150000, 8000));
    REQUIRE(writeNoise(folder.file("b.wav"), WAV16, 1, 100000, 11025));
    const std::string sfz = folder.sfz(
        "layers.sfz", "<global> amp_veltrack=0 ampeg_release=0.2\n"
                      "<region> sample=a.wav pitch_keycenter=48\n"
                      "<region> sample=b.wav offset=9000 pan=60 cutoff=2000\n"
                      "<region> sample=b.wav trigger=release offset=30000 rt_decay=1\n"
                      "<region> sample=a.wav trigger=release_key loop_mode=loop_continuous\n");
    const auto loaded = voiceOf(load(sfz, SIZE_MAX), 2);
    const auto streamed = voiceOf(load(sfz, 0), 2);
    streamed->offline(true);
    Note a(*loaded), b(*streamed);
    for (int turn = 0; turn < 2; ++turn) { // the voice is used again
      a.on(72.0f);
      b.on(72.0f);
      bool same = true;
      int blocks = 0;
      for (; blocks < blocksIn(20.0) && a.intent != YSE::SS_STOPPED; ++blocks) {
        if (blocks == blocksIn(2.4)) {
          a.off();
          b.off();
        }
        a.render();
        b.render();
        same = same && sameBlock(*loaded, *streamed) && a.intent == b.intent;
      }
      CHECK(same);
      CHECK(blocks > blocksIn(5.3)); // the release samples run to their ends
      CHECK(a.intent == YSE::SS_STOPPED);
    }
    CHECK(allGivenBack());
  }

  TEST_CASE("samplerVoice: a note that is choked before its first block (#1477)") {
    // It never went round its loop, although it starts past the end of that.
    const Folder folder;
    REQUIRE(writeNoise(folder.file("a.wav"), WAV16, 1, 200000, 8000));
    const std::string sfz = folder.sfz(
        "choke.sfz", "<region> sample=a.wav key=60 loop_mode=loop_sustain loop_start=1000 "
                     "loop_end=2000 offset=60000 off_by=2 off_mode=normal ampeg_release=8\n"
                     "<region> sample=a.wav key=62 group=2\n");
    bool same = true;
    int blocks = 0;
    std::vector<std::vector<float>> heard(2);
    for (std::size_t i = 0; i < 2; ++i) {
      const auto inst = load(sfz, i == 0 ? SIZE_MAX : 0);
      const auto choked = voiceOf(inst);
      const auto choking = voiceOf(inst);
      choked->offline(true);
      choking->offline(true);
      const auto keyboard = choked->createKeyboardState();
      const DSP::sfzControllerValues controllers{};
      samplerVoice* const voices[] = {choked.get(), choking.get()};
      const int keys[] = {60, 62};
      for (int n = 0; n < 2; ++n) {
        keyboard->noteOn(keys[n], 1.0f, controllers.data(), YSE::SYNTH::noteLink());
        voices[n]->noteStarting(*keyboard);
        voices[n]->frequency(static_cast<float>(keys[n]));
        voices[n]->velocity(1.0f);
      }
      SOUND_STATUS a = YSE::SS_WANTSTOPLAY, b = YSE::SS_WANTSTOPLAY;
      for (blocks = 0; blocks < 1500; ++blocks) {
        choking->process(b); // the later note first
        choked->process(a);
        heard[i].insert(heard[i].end(), choked->samples[0].getPtr(),
                        choked->samples[0].getPtr() + BLOCK);
      }
    }
    CHECK(heard[0] == heard[1]);
    CHECK(same);
  }

  TEST_CASE("sfzSampler: offline(true) waits for the disk (#1477)") {
    const Folder folder;
    REQUIRE(writeNoise(folder.file("a.wav"), WAV16, 2, 300000, 44100));
    const std::string sfz = folder.sfz("keys.sfz", "<region> sample=a.wav lokey=40 hikey=80 "
                                                   "ampeg_release=0.1");
    DSP::sfzSampler loaded(8), streamed(8);
    CHECK_FALSE(streamed.offline());
    streamed.offline(true);
    CHECK(streamed.offline());
    REQUIRE(loaded.load(sfz, SIZE_MAX));
    REQUIRE(streamed.load(sfz, 0));
    REQUIRE(streamed.reload()); // with the same budget
    bool same = true;
    const std::uint32_t before = sampleStreamer::get().reads();
    for (int i = 0; i < 1500; ++i) {
      const int key = 48 + (i / 40) % 24;
      if (i % 40 == 0) {
        loaded.noteOn(key, 0.8f);
        streamed.noteOn(key, 0.8f);
      }
      if (i % 40 == 39 && i % 3 == 0) {
        loaded.noteOff(key);
        streamed.noteOff(key);
      }
      loaded(BLOCK);
      streamed(BLOCK);
      same = same && sameBits(loaded.left(), streamed.left()) &&
             sameBits(loaded.right(), streamed.right());
    }
    CHECK(same);
    CHECK(sampleStreamer::get().reads() > before);
  }

  TEST_CASE("sampleStreamer: offline there are always enough streams (#1477)") {
    const Folder folder;
    writeConstant(folder.file("a.wav"), 200000, 48000, 0.25f);
    const auto inst = load(folder.sfz("a.sfz", "<region> sample=a.wav key=60 loop_mode=no_loop "
                                               "amp_veltrack=0"),
                           0);
    std::vector<std::unique_ptr<samplerVoice>> voices;
    std::vector<Note> notes;
    for (int i = 0; i < 520; ++i) {
      voices.push_back(voiceOf(inst));
      voices.back()->offline(true);
      notes.emplace_back(*voices.back());
      notes.back().on(60.0f);
    }
    bool flat = true;
    for (int block = 0; block < 260; ++block) { // 0.7 s
      for (Note& note : notes) {
        note.render();
        if (block > 0) flat = flat && note.voice.samples[0].getPtr()[64] == doctest::Approx(0.25f);
      }
    }
    CHECK(flat);
    CHECK(sampleStreamer::get().inUse() == 520);
    CHECK(sampleStreamer::get().windowCount() == 520);
    CHECK(sampleStreamer::get().windowBytes() == std::size_t{520} * 65536 * 4);
    for (auto& voice : voices)
      voice->takenAway();
    CHECK(allGivenBack());
  }

  // ---- late data --------------------------------------------------------------

  // Two voices play the same note, one from memory. Goes on until the loader has
  // read all it can, so the streamed one never waits for the machine.
  struct Pair {
    std::unique_ptr<samplerVoice> loaded, streamed;
    Note a, b;
    Pair(const std::string& sfz, float key)
      : loaded(voiceOf(load(sfz, SIZE_MAX))),
        streamed(voiceOf(load(sfz, 0))),
        a(*loaded),
        b(*streamed) {
      a.on(key);
      b.on(key);
    }
    void render() {
      a.render();
      b.render();
    }
    float level(UInt i) const {
      return streamed->samples[0].getPtr()[i] / loaded->samples[0].getPtr()[i];
    }
  };

  // Let the loaders do everything there is to do.
  void settle() {
    std::uint32_t last = sampleStreamer::get().reads();
    int quiet = 0;
    REQUIRE(soon([&] {
      const std::uint32_t now = sampleStreamer::get().reads();
      quiet = now == last ? quiet + 1 : 0;
      last = now;
      return quiet > 20;
    }));
  }

  TEST_CASE("samplerVoice: late data fades out, keeps its place and fades in (#1477)") {
    const Folder folder;
    const int rate = engineRate();
    REQUIRE(writeNoise(folder.file("a.wav"), WAV16, 1, 400000, rate));
    const int half = rate / 2; // frames that are in memory
    const float fade = 0.005f * static_cast<float>(rate); // samples
    const std::string looped =
        "loop_mode=loop_continuous loop_start=" + std::to_string(half + 6000) +
        " loop_end=" + std::to_string(half + 56000);
    for (const std::string& opcodes : {std::string("loop_mode=no_loop"), looped}) {
      CAPTURE(opcodes);
      Pair pair(folder.sfz("late.sfz", "<region> sample=a.wav key=60 bend_up=0 " + opcodes), 60.0f);
      auto hold = std::make_unique<Hold>();
      const unsigned int before = YSE::System().sampleDropouts();

      // The start in memory sounds as it should up to the fade.
      int block = 0;
      for (; YSE::System().sampleDropouts() == before && block < 2 * blocksIn(0.5); ++block)
        pair.render();
      CHECK(block * static_cast<int>(BLOCK) > half - 3 * rate / 100 - 128);
      CHECK(block * static_cast<int>(BLOCK) < half);

      // Down over 5 ms: whole samples, in a straight line, starting in this block.
      const auto steps = static_cast<std::ptrdiff_t>(fade);
      std::vector<float> levels;
      for (int i = 0; i < blocksIn(0.005) + 2; ++i) {
        for (UInt s = 0; s < BLOCK; ++s)
          levels.push_back(pair.level(s));
        pair.render();
      }
      bool straight = true;
      for (std::ptrdiff_t s = 0; s < steps; ++s) {
        const float line = 1.0f - static_cast<float>(s + 1) / static_cast<float>(steps);
        straight = straight && std::fabs(levels[static_cast<std::size_t>(s)] - line) < 0.001f;
      }
      CHECK(straight);
      CHECK(
          std::all_of(levels.begin() + steps + 1, levels.end(), [](float x) { return x == 0.0f; }));

      // Silent, for as long as there is nothing: one drop-out.
      for (int i = 0; i < 300; ++i) {
        pair.render();
        REQUIRE(pair.streamed->samples[0].peakMagnitude() == 0.0f);
      }
      CHECK(YSE::System().sampleDropouts() == before + 1);
      CHECK(pair.streamed->activeLayers() == 1);

      // It comes back where the other voice is.
      hold.reset();
      int waited = 0;
      while (pair.streamed->samples[0].peakMagnitude() == 0.0f && waited < 400) {
        settle();
        pair.render();
        ++waited;
      }
      CHECK(waited < 200); // the loader starts to read a little ahead of the voice
      REQUIRE(pair.streamed->samples[0].peakMagnitude() > 0.0f);
      UInt first = 0;
      while (first + 1 < BLOCK && pair.streamed->samples[0].getPtr()[first] == 0.0f)
        ++first;
      CHECK(pair.level(first) == doctest::Approx(static_cast<float>(first + 1) / fade));
      for (int i = 0; i < blocksIn(0.005); ++i)
        pair.render();
      bool same = true;
      for (int i = 0; i < 1500; ++i) {
        if (i % 100 == 0) settle();
        pair.render();
        same = same && sameBlock(*pair.loaded, *pair.streamed);
      }
      CHECK(same);
      CHECK(YSE::System().sampleDropouts() == before + 1);
    }
  }

  TEST_CASE("samplerVoice: a slur past the start in memory is late by one read (#1477)") {
    const Folder folder;
    REQUIRE(writeNoise(folder.file("a.wav"), WAV16, 1, 400000, 48000));
    const std::string sfz = folder.sfz("slur.sfz", "<region> sample=a.wav key=60 bend_up=0");
    const auto loaded = voiceOf(load(sfz, SIZE_MAX));
    const auto streamed = voiceOf(load(sfz, 0));
    const unsigned int before = YSE::System().sampleDropouts();
    YSE::SYNTH::noteLink link;
    link.legato = link.slurred = true;
    link.from = 60;
    link.offset = 2.0f;
    link.crossfade = 0.001f;
    Note a(*loaded), b(*streamed);
    a.on(60.0f, link);
    b.on(60.0f, link);
    a.render();
    b.render();
    CHECK(loaded->samples[0].peakMagnitude() > 0.1f);
    CHECK(streamed->samples[0].peakMagnitude() == 0.0f);
    CHECK(YSE::System().sampleDropouts() == before + 1);
    int waited = 0;
    for (; streamed->samples[0].peakMagnitude() == 0.0f && waited < 400; ++waited) {
      settle();
      a.render();
      b.render();
    }
    CHECK(waited < 200);
    for (int i = 0; i < blocksIn(0.005) + 1; ++i) {
      a.render();
      b.render();
    }
    CHECK(sameBlock(*loaded, *streamed));
  }

  TEST_CASE("samplerVoice: without a free stream it is silent after its start (#1477)") {
    const Folder folder;
    const int rate = engineRate();
    const int half = rate / 2; // frames that are in memory
    const int end = rate + rate / 4;
    writeConstant(folder.file("a.wav"), 2 * rate, rate, 0.5f);
    const std::string sfz =
        folder.sfz("full.sfz", "<region> sample=a.wav key=60 bend_up=0 amp_veltrack=0 "
                               "loop_mode=one_shot end=" +
                                   std::to_string(end));
    const auto inst = load(sfz, 0);
    sampleStreamer& loaders = sampleStreamer::get();
    std::vector<YSE::SYNTH::sampleStream*> taken;
    REQUIRE(inst->samples[0].file != nullptr);
    while (taken.size() <= 512) {
      auto* stream = loaders.claim(*inst->samples[0].file, false);
      if (stream == nullptr) break;
      taken.push_back(stream);
    }
    REQUIRE(taken.size() == 512);

    const unsigned int before = YSE::System().sampleDropouts();
    const auto voice = voiceOf(inst);
    Note note(*voice);
    note.on(60.0f);
    int blocks = 0, sounding = 0;
    for (; note.intent != YSE::SS_STOPPED && blocks < blocksIn(5.0); ++blocks) {
      if (blocks == blocksIn(0.8)) { // one is free, but the fade has been
        taken.back()->giveBack();
        taken.pop_back();
        REQUIRE(soon([&] { return loaders.inUse() == 511; }));
      }
      note.render();
      if (voice->samples[0].peakMagnitude() > 0.0f) ++sounding;
    }
    CHECK(sounding * static_cast<int>(BLOCK) > half - rate / 40);
    CHECK(sounding * static_cast<int>(BLOCK) < half + 256);
    CHECK(blocks == end / static_cast<int>(BLOCK) + 1); // when it would have ended
    CHECK(YSE::System().sampleDropouts() == before + 1);

    // One that comes free during the start is in time.
    taken.push_back(loaders.claim(*inst->samples[0].file, false));
    REQUIRE(taken.back() != nullptr);
    note.on(60.0f);
    for (int i = 0; i < blocksIn(0.25); ++i)
      note.render();
    taken.back()->giveBack();
    taken.pop_back();
    REQUIRE(soon([&] { return loaders.inUse() == 511; }));
    note.render();
    CHECK(loaders.inUse() == 512);
    settle();
    bool full = true;
    for (int i = 0; i < blocksIn(0.8); ++i) { // well past the start
      note.render();
      full = full && voice->samples[0].getPtr()[0] == 0.5f;
    }
    CHECK(full);
    CHECK(YSE::System().sampleDropouts() == before + 1);
    for (auto* stream : taken)
      stream->giveBack();
    voice->takenAway();
    CHECK(allGivenBack());
  }

  TEST_CASE("samplerVoice: a file that is not there any more is silent after its start (#1477)") {
    const Folder folder;
    const std::string sfz = folder.sfz("gone.sfz", "<region> sample=a.wav key=60 bend_up=0 "
                                                   "loop_mode=one_shot");
    const int rate = engineRate();
    const int half = rate / 2; // frames that are in memory
    // Another length, no sound at all, or gone.
    for (int change : {0, 1, 2}) {
      for (bool offline : {false, true}) {
        CAPTURE(change);
        CAPTURE(offline);
        writeConstant(folder.file("a.wav"), 2 * rate, rate, 0.5f);
        const auto inst = load(sfz, 0);
        if (change == 0) writeConstant(folder.file("a.wav"), 2 * rate - 9000, rate, 0.5f);
        if (change == 1) std::ofstream(folder.file("a.wav")) << "no sound";
        if (change == 2) std::filesystem::remove(folder.file("a.wav"));
        const LogLines log;
        const unsigned int before = YSE::System().sampleDropouts();
        const auto voice = voiceOf(inst);
        voice->offline(offline);
        Note note(*voice);
        note.on(60.0f);
        note.render();
        settle();
        int blocks = 1, sounding = 0;
        float step = 0.0f, last = voice->samples[0].getPtr()[BLOCK - 1];
        for (; note.intent != YSE::SS_STOPPED && blocks < blocksIn(5.0); ++blocks) {
          note.render();
          if (voice->samples[0].peakMagnitude() > 0.0f) ++sounding;
          for (UInt i = 0; i < BLOCK; ++i) {
            step = std::max(step, std::fabs(voice->samples[0].getPtr()[i] - last));
            last = voice->samples[0].getPtr()[i];
          }
        }
        CHECK(sounding * static_cast<int>(BLOCK) > half - rate / 40);
        CHECK(sounding * static_cast<int>(BLOCK) < half + 256);
        CHECK(blocks == (2 * rate - 1) / static_cast<int>(BLOCK) + 1); // when it would have ended
        CHECK(step < 0.01f); // it fades
        CHECK(YSE::System().sampleDropouts() == before + 1);
        CHECK(soon([&] { return log.with("cannot be read any more") == 1; }));
        CHECK(log.with("a.wav") >= 1);
      }
    }
    CHECK(allGivenBack());
  }

  TEST_CASE("sampleStreamer: the log has at most one line per second (#1477)") {
    const Folder folder;
    REQUIRE(writeNoise(folder.file("a.wav"), WAV16, 1, 200000, 48000));
    const auto inst =
        load(folder.sfz("log.sfz", "<region> sample=a.wav key=60 bend_up=0 bend_down=0"), 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(1100)); // the line of another case
    const LogLines log;
    const Hold hold;
    const unsigned int before = YSE::System().sampleDropouts();
    const auto start = std::chrono::steady_clock::now();
    int lines = 0;
    for (int n = 0; n < 20; ++n) {
      const auto voice = voiceOf(inst);
      Note note(*voice);
      note.on(60.0f);
      for (int i = 0; i < blocksIn(0.6); ++i) // past the start in memory
        note.render();
      if (n == 0) CHECK(soon([&] { return log.with("disk is too slow") == 1; }));
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
      lines = log.with("disk is too slow");
    }
    const std::chrono::duration<double> took = std::chrono::steady_clock::now() - start;
    CHECK(YSE::System().sampleDropouts() == before + 20);
    CHECK(log.with("a.wav") == lines);
    CHECK(lines >= 1);
    CHECK(static_cast<double>(lines) <= std::floor(took.count()) + 1.0);
  }

  // ---- the audio thread, and the end of things ------------------------------

  TEST_CASE("samplerVoice: streaming allocates nothing on the audio thread (#1477)") {
    const Folder folder;
    REQUIRE(writeNoise(folder.file("a.wav"), WAV24, 2, 200000, 8000));
    const std::string sfz = folder.sfz(
        "rt.sfz", "<region> sample=a.wav loop_mode=loop_sustain loop_start=20000 loop_end=40000 "
                  "cutoff=3000\n"
                  "<region> sample=a.wav trigger=release offset=60000\n");
    const auto voice = voiceOf(load(sfz, 0), 2);
    Note note(*voice);
    int allocated = 0;
    for (int turn = 0; turn < 3; ++turn) {
      note.on(84.0f);
      TestHelpers::ProbeScope probe;
      for (int i = 0; i < 1200 && note.intent != YSE::SS_STOPPED; ++i) {
        if (i == 700) note.off();
        note.render();
        if (i % 8 == 0) std::this_thread::sleep_for(std::chrono::microseconds(100));
      }
      if (turn == 1) voice->takenAway();
      allocated += TestHelpers::g_alloc_count.load();
    }
    CHECK(allocated == 0);
    CHECK(sampleStreamer::get().windowCount() <= 8); // for the most at once, not for each note
  }

  TEST_CASE("samplerVoice: streams come back however a note ends (#1477)") {
    const Folder folder;
    REQUIRE(writeNoise(folder.file("a.wav"), WAV16, 1, 200000, 8000));
    const std::string sfz =
        folder.sfz("back.sfz", "<region> sample=a.wav ampeg_release=0.01 bend_up=0\n"
                               "<region> sample=a.wav offset=50000 ampeg_release=0.01 bend_up=0\n");
    const auto inst = load(sfz, 0);
    sampleStreamer& loaders = sampleStreamer::get();
    auto voice = voiceOf(inst);
    Note note(*voice);
    const auto play = [&] {
      note.on(60.0f);
      for (int i = 0; i < 10; ++i)
        note.render();
      CHECK(loaders.inUse() == 2);
    };
    SUBCASE("released") {
      play();
      note.off();
      for (int i = 0; i < blocksIn(1.0) && note.intent != YSE::SS_STOPPED; ++i)
        note.render();
      CHECK(note.intent == YSE::SS_STOPPED);
    }
    SUBCASE("cut off by the synth") {
      play();
      voice->takenAway();
      CHECK(voice->activeLayers() == 0);
    }
    SUBCASE("the voice starts another note") {
      play();
      note.on(62.0f);
      note.render();
      CHECK(soon([&] { return loaders.inUse() == 2; }));
      voice->takenAway();
    }
    SUBCASE("the voice gets another instrument") {
      play();
      voice->setInstrument(nullptr);
    }
    SUBCASE("the voice goes") {
      play();
      voice.reset();
    }
    CHECK(allGivenBack());
  }

  TEST_CASE("sfzSampler: streams come back when its notes are cut off (#1477)") {
    const Folder folder;
    REQUIRE(writeNoise(folder.file("a.wav"), WAV16, 1, 200000, 8000));
    const std::string sfz = folder.sfz("cut.sfz", "<region> sample=a.wav");
    DSP::sfzSampler sampler(4);
    REQUIRE(sampler.load(sfz, 0));
    const auto play = [&] {
      for (int key : {60, 64, 67})
        sampler.noteOn(key, 1.0f);
      sampler();
      CHECK(sampleStreamer::get().inUse() == 3);
    };
    play();
    sampler.allSoundOff();
    CHECK(allGivenBack());
    play();
    // Another instrument: the old voices are freed later, by the control side.
    REQUIRE(sampler.load(sfz, 0));
    sampler();
    CHECK(sampler.collectPending());
    CHECK(allGivenBack());
    play();
    sampler.noteOn(70, 1.0f);
    sampler.noteOn(72, 1.0f); // takes a voice
    sampler();
    CHECK(soon([&] { return sampleStreamer::get().inUse() == 4; }));
  }

  TEST_CASE("sampleStreamer: the last instrument takes the windows along (#1477)") {
    const Folder folder;
    REQUIRE(writeNoise(folder.file("a.wav"), WAV24, 2, 300000, 48000));
    const std::string sfz = folder.sfz("a.sfz", "<region> sample=a.wav key=60");
    auto inst = load(sfz, 0);
    {
      const auto voice = voiceOf(inst);
      Note note(*voice);
      note.on(60.0f);
      note.render();
      CHECK(soon([] { return sampleStreamer::get().windowCount() == 1; }));
      settle();
      CHECK(sampleStreamer::get().windowBytes() == 65536 * 6);
    }
    CHECK(allGivenBack());
    CHECK(sampleStreamer::get().windowCount() == 1); // for the next note
    {
      const auto other = load(sfz, 0);
      inst.reset();
      CHECK(sampleStreamer::get().windowCount() == 1);
    }
    CHECK(sampleStreamer::get().windowCount() == 0);
    // And it starts again.
    inst = load(sfz, 0);
    const auto voice = voiceOf(inst);
    Note note(*voice);
    note.on(60.0f);
    note.render();
    CHECK(soon([] { return sampleStreamer::get().windowCount() == 1; }));
  }

  TEST_CASE("sampleStreamer: instruments come and go while others play (#1477)") {
    // For the sanitizers: two threads play, as two audio callbacks would, while a
    // third loads, reads the count and frees.
    const Folder folder;
    REQUIRE(writeNoise(folder.file("a.wav"), WAV16, 2, 200000, 8000));
    REQUIRE(writeNoise(folder.file("b.wav"), WAV24, 1, 200000, 8000));
    const std::string sfz = folder.sfz(
        "busy.sfz", "<region> sample=a.wav loop_mode=loop_sustain loop_start=9000 loop_end=30000\n"
                    "<region> sample=b.wav offset=20000 trigger=release\n");
    const auto shared = load(sfz, 0);
    DSP::sfzSampler samplers[2] = {DSP::sfzSampler(16), DSP::sfzSampler(16)};
    for (DSP::sfzSampler& sampler : samplers)
      REQUIRE(sampler.instrument(shared));
    std::atomic<bool> stop{false};
    std::vector<std::thread> threads;
    threads.reserve(2);
    for (int t = 0; t < 2; ++t) {
      threads.emplace_back([&samplers, &stop, t] {
        DSP::sfzSampler& sampler = samplers[t];
        std::uint32_t random = static_cast<std::uint32_t>(t) + 7;
        while (!stop.load()) {
          for (int i = 0; i < 16; ++i) {
            random = random * 1664525u + 1013904223u;
            const int key = 36 + static_cast<int>((random >> 16) % 70);
            if (random >> 31 != 0)
              sampler.noteOn(key, 0.5f);
            else
              sampler.noteOff(key);
            if ((random >> 20) % 200 == 0) sampler.allSoundOff();
            sampler();
          }
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
      });
    }
    for (int i = 0; i < 40; ++i) {
      const auto other = load(sfz, i % 2 == 0 ? 0 : 200000);
      samplers[i % 2].instrument(i % 3 == 0 ? shared : other);
      const auto voice = voiceOf(other, 2);
      Note note(*voice);
      note.on(90.0f);
      for (int b = 0; b < 100; ++b)
        note.render();
      YSE::System().sampleDropouts();
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    stop = true;
    for (std::thread& thread : threads)
      thread.join();
    for (DSP::sfzSampler& sampler : samplers)
      sampler.allSoundOff();
    CHECK(allGivenBack());
  }

  // ---- in the engine -----------------------------------------------------------

  // Insert on the sound of a synth: keeps what it hears, per output channel.
  class Capture final : public DSP::dspObject {
  public:
    std::vector<std::vector<float>> channels;
    void create() override {}
    void process(MULTICHANNELBUFFER& buffer) override {
      if (channels.size() < buffer.size()) channels.resize(buffer.size());
      for (std::size_t i = 0; i < buffer.size(); i++) {
        const float* p = buffer[i].getPtr();
        channels[i].insert(channels[i].end(), p, p + buffer[i].getLength());
      }
    }
  };

  void Render(int blocks) {
    for (int i = 0; i < blocks; i++) {
      YSE::System().update();
      YSE::System().renderOffline(1);
    }
  }

  struct Session {
    Session() {
      YSE::System().close();
      REQUIRE(YSE::System().initOffline());
    }
    ~Session() {
      YSE::System().close();
    }
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;
  };

  bool BringToReady(YSE::synth & syn, int voices) {
    return TestHelpers::pacedPump(
        2000, [&syn, voices] { return syn.getNumVoices() == voices; }, [] { Render(1); }, 2);
  }

  std::string enginePiece(const Folder& folder) {
    REQUIRE(writeNoise(folder.file("a.wav"), WAV16, 2, 200000, 16000));
    REQUIRE(writeNoise(folder.file("b.wav"), WAV24, 1, 90000, 16000));
    return folder.sfz("piece.sfz",
                      "<global> ampeg_release=0.2\n"
                      "<region> sample=a.wav loop_mode=loop_sustain loop_start=30000 "
                      "loop_end=50000\n"
                      "<region> sample=b.wav pan=50 cutoff=3000\n"
                      "<region> sample=b.wav trigger=release offset=40000 rt_decay=2\n");
  }

  std::vector<std::vector<float>> PlayPiece(const std::string& sfz, std::size_t budget,
                                            unsigned int& dropouts) {
    const Session session;
    Capture capture;
    {
      samplerVoice prototype(2);
      REQUIRE(prototype.loadSFZ(sfz, budget));
      YSE::synth syn;
      syn.create().addVoices(prototype, 6);
      YSE::sound snd;
      snd.create(syn);
      snd.setDSP(&capture);
      REQUIRE(BringToReady(syn, 6));
      snd.play();
      Render(8);
      capture.channels.clear();
      // More notes than voices, so some are stolen.
      for (int i = 0; i < 40; ++i) {
        const int key = 50 + (i * 7) % 30;
        syn.noteOn(1, key, 0.7f);
        Render(30);
        if (i % 3 != 0) syn.noteOff(1, key);
        Render(20);
      }
      Render(600);
      dropouts = YSE::System().sampleDropouts();
      snd.setDSP(nullptr);
      snd.stop();
      Render(4);
    }
    return capture.channels;
  }

  TEST_CASE("synth: a streamed instrument renders offline as a loaded one (#1477)") {
    const Folder folder;
    const std::string sfz = enginePiece(folder);
    unsigned int loadedDropouts = 1, streamedDropouts = 1;
    const auto loaded = PlayPiece(sfz, SIZE_MAX, loadedDropouts);
    const std::uint32_t before = sampleStreamer::get().reads();
    const auto streamed = PlayPiece(sfz, 0, streamedDropouts);
    CHECK(sampleStreamer::get().reads() > before + 50);
    REQUIRE(loaded.size() == 2);
    REQUIRE(loaded[0].size() == 2600u * BLOCK);
    CHECK(loaded == streamed);
    CHECK(*std::max_element(loaded[0].begin(), loaded[0].end()) > 0.05f);
    CHECK(loadedDropouts == 0);
    CHECK(streamedDropouts == 0);
    CHECK(allGivenBack());
  }

  TEST_CASE("synth: a stolen or stopped note gives its streams back (#1477)") {
    const Folder folder;
    const std::string sfz = enginePiece(folder);
    const Session session;
    samplerVoice prototype(2);
    REQUIRE(prototype.loadSFZ(sfz, 0));
    YSE::synth syn;
    syn.create().addVoices(prototype, 2);
    YSE::sound snd;
    snd.create(syn);
    REQUIRE(BringToReady(syn, 2));
    snd.play();
    Render(4);
    for (int key : {60, 62, 64, 65, 67, 69}) {
      syn.noteOn(1, key, 0.7f);
      Render(20);
    }
    CHECK(soon([] { return sampleStreamer::get().inUse() == 4; })); // two voices, two layers
    snd.stop();
    Render(20);
    CHECK(allGivenBack());
  }

  TEST_CASE("system: close() and the end of a synth while streamed notes play (#1477)") {
    const Folder folder;
    const std::string sfz = enginePiece(folder);
    for (int order = 0; order < 3; ++order) {
      CAPTURE(order);
      YSE::System().close();
      REQUIRE(YSE::System().initOffline());
      CHECK(YSE::System().sampleDropouts() == 0); // counted per session
      {
        auto prototype = std::make_unique<samplerVoice>(2);
        REQUIRE(prototype->loadSFZ(sfz, 0));
        auto syn = std::make_unique<YSE::synth>();
        syn->create().addVoices(*prototype, 8);
        auto snd = std::make_unique<YSE::sound>();
        snd->create(*syn);
        REQUIRE(BringToReady(*syn, 8));
        prototype.reset(); // the synth keeps the instrument
        snd->play();
        for (int key : {48, 55, 60, 64, 67, 72})
          syn->noteOn(1, key, 0.7f);
        Render(200);
        CHECK(sampleStreamer::get().inUse() > 0);
        if (order == 0) YSE::System().close();
        if (order == 1) snd.reset();
      }
      // A synth that was there at close() goes in the next session, as always.
      if (order == 0) REQUIRE(YSE::System().initOffline());
      CHECK(TestHelpers::pacedPump(
          2000, [] { return sampleStreamer::get().windowCount() == 0; }, [] { Render(1); }, 2));
      CHECK(sampleStreamer::get().inUse() == 0);
      YSE::System().close();
    }
  }

  TEST_CASE("samplerInstrument: a streamed one plays in the next session too (#1477)") {
    const Folder folder;
    REQUIRE(writeNoise(folder.file("a.wav"), WAV16, 1, 200000, 8000));
    const auto inst = load(folder.sfz("next.sfz", "<region> sample=a.wav key=84 "
                                                  "pitch_keycenter=60"),
                           0);
    for (int session = 0; session < 2; ++session) {
      const Session engine;
      const auto voice = voiceOf(inst);
      voice->offline(true);
      Note note(*voice);
      note.on(84.0f);
      int sounding = 0;
      for (int i = 0; i < 1000; ++i) {
        note.render();
        if (voice->samples[0].peakMagnitude() > 0.001f) ++sounding;
      }
      CHECK(sounding == 1000);
    }
  }

} // TEST_SUITE("samplestream")
