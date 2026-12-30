// What a patch does in an offline render does not depend on the speed of the machine.
//
// What it asks of the background pool (issue #1684): renderOffline() waits for it, so
// the block that has the result is the same one. Before that, the render went on and
// the result came some blocks later.
//
// And what goes by milliseconds, such as a .metro (issue #1685): a millisecond is one
// of the sound. Before that, it was one of the clock on the wall.
//
// And what it reads from a sample buffer that another sound writes in the same block
// (issue #1686): the sounds that use one take turns. Before that, it depended on which
// render thread got to its sound first.
//
// And when an object that is started right after its `clock <name>` begins to count
// (issue #1688): at the start. Before that, it was an interval later when the pool had
// not looked the clock up yet.
//
// Every case drives System::initOffline()/close(), so they are in the `lifecycle`
// suite, which has a process of its own.

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <sndfile.hh>

#include "yse.hpp"
#include "dsp/dspObject.hpp"
#include "dsp/sampling/sampleBuffer.hpp"
#include "headers/constants.hpp"
#include "internal/global.h"
#include "internal/renderScheduler.h"
#include "patcher/pHandle.hpp"
#include "support/pool_blocker.hpp"
#include "support/timer_pacing.hpp"
#include "support/work_file.hpp"

namespace {

  using YSE::pHandle;

  constexpr int N = static_cast<int>(YSE::STANDARD_BUFFERSIZE);
  constexpr int ASKED = 3; // the messages come just before this block
  constexpr int BLOCKS = 60;

  // Keeps what a channel plays.
  struct Recorder final : YSE::DSP::dspObject {
    std::vector<float> heard;
    void create() override {}
    void process(MULTICHANNELBUFFER& buffer) override {
      const float* const from = buffer[0].getPtr();
      heard.insert(heard.end(), from, from + buffer[0].getLength());
    }
  };

  // The first block that is not silent; -1 for none.
  int First(const std::vector<float>& heard) {
    const auto at = std::find_if(heard.begin(), heard.end(), [](float s) { return s != 0.f; });
    return at == heard.end() ? -1 : static_cast<int>(at - heard.begin()) / N;
  }

  struct Message {
    const char* to;
    std::string text;
  };

  struct Scene {
    std::string name;
    void (*build)(YSE::patcher& patch);
    std::vector<Message> messages; // all before block ASKED, which has the result
  };

  // Play the scene with the pool held up for `slow` ms in every other block.
  std::vector<float> Play(const Scene& scene, int slow) {
    Recorder out;
    YSE::patcher patch;
    patch.create(1);
    patch.name("offline1684"); // so that two objects can share a dictionary
    scene.build(patch);
    YSE::channel channel;
    channel.create("patch1684", YSE::ChannelMaster());
    channel.setDSP(&out);
    YSE::sound sound;
    sound.create(patch, &channel);
    sound.relative(true);
    sound.play();
    std::optional<TestHelpers::PoolDelay> delay;
    for (int b = 0; b < BLOCKS; ++b) {
      if (slow > 0 && b % 2 == 1) delay.emplace(std::chrono::milliseconds(slow));
      if (b == ASKED) {
        for (const Message& message : scene.messages)
          patch.PassData(message.text, message.to);
      }
      YSE::System().update();
      YSE::System().renderOffline(1);
    }
    channel.setDSP(nullptr);
    return std::move(out.heard);
  }

  // [.r name] into the first inlet of `target`.
  void Hears(YSE::patcher& patch, const char* name, pHandle* target) {
    patch.Connect(patch.CreateObject(".r", name), 0, target, 0);
  }

  void Heard(YSE::patcher& patch, pHandle* source) {
    patch.Connect(source, 0, patch.CreateObject("~dac"), 0);
  }

  constexpr int STARTED = 5; // "go" comes just before this block
  constexpr int TIMED = 400;

  // The level of each block of a patch that gets "go" once. With `slow`, the machine
  // is: this thread rests that many ms in every other block, and the pool too.
  std::vector<float> Levels(void (*build)(YSE::patcher& patch), int slow) {
    Recorder out;
    YSE::patcher patch;
    patch.create(1);
    build(patch);
    YSE::channel channel;
    channel.create("patch1685", YSE::ChannelMaster());
    channel.setDSP(&out);
    YSE::sound sound;
    sound.create(patch, &channel);
    sound.relative(true);
    sound.play();
    std::optional<TestHelpers::PoolDelay> delay;
    for (int b = 0; b < TIMED; ++b) {
      if (slow > 0 && b % 2 == 1) {
        delay.emplace(std::chrono::milliseconds(slow));
        TestHelpers::paceWindow(slow);
      }
      if (b == STARTED) patch.PassBang("go");
      YSE::System().update();
      YSE::System().renderOffline(1);
    }
    channel.setDSP(nullptr);
    std::vector<float> levels;
    for (std::size_t end = N; end <= out.heard.size(); end += N)
      levels.push_back(out.heard[end - 1]);
    return levels;
  }

  // How many times 5 ms went by at the start of block `b`, since "go".
  int Fives(int b) {
    if (b < STARTED) return 0;
    const std::uint64_t samples = static_cast<std::uint64_t>(b - STARTED) * N;
    return static_cast<int>(samples * 1000 / (5 * static_cast<std::uint64_t>(YSE::SAMPLERATE)));
  }

  // "go" into inlet `inlet` of `target`, and what `source` has at `outlet` into a ~sig.
  void Go(YSE::patcher& patch, pHandle* target, int inlet = 0) {
    patch.Connect(patch.CreateObject(".r", "go"), 0, target, inlet);
  }
  void Level(YSE::patcher& patch, pHandle* source, int outlet) {
    pHandle* level = patch.CreateObject("~sig");
    patch.Connect(source, outlet, level, 0);
    Heard(patch, level);
  }

  // ---- An object that starts right after its `clock <name>` (issue #1688) ----

  constexpr double BPM = 120.;
  constexpr int COUNTED = 60;

  // The clock goes on before a block renders. So a grid that begins just before block
  // `start` has its first point in this one.
  int FirstPoint(int start, double beats) {
    const double perBlock = N * BPM / (60. * static_cast<double>(YSE::SAMPLERATE));
    return start + static_cast<int>(std::ceil(beats / perBlock)) - 1;
  }

  struct Counts {
    std::string name;
    // Returns the object that gets `clock <name>` and then 1 before block STARTED, or
    // null when the patch does that itself after "go".
    pHandle* (*build)(YSE::patcher& patch, const std::string& clock);
    int first; // the first block that is heard
  };

  // The first block that is heard. With `late`, the pool gets to the clock only after
  // both messages.
  int FirstCount(const Counts& scene, bool late) {
    const std::string clock = "clock1688";
    REQUIRE(YSE::System().createClock(clock, static_cast<float>(BPM)));
    int first = 0;
    {
      Recorder out;
      YSE::patcher patch;
      patch.create(1);
      pHandle* const object = scene.build(patch, "clock " + clock);
      YSE::channel channel;
      channel.create("patch1688", YSE::ChannelMaster());
      channel.setDSP(&out);
      YSE::sound sound;
      sound.create(patch, &channel);
      sound.relative(true);
      sound.play();
      for (int b = 0; b < COUNTED; ++b) {
        if (b == STARTED) {
          TestHelpers::PoolBlocker blocker;
          if (late) REQUIRE(blocker.Park());
          if (object == nullptr) {
            patch.PassBang("go");
          } else {
            object->SetListData(0, "clock " + clock);
            object->SetIntData(0, 1);
          }
        }
        YSE::System().update();
        YSE::System().renderOffline(1);
      }
      channel.setDSP(nullptr);
      first = First(out.heard);
    }
    YSE::System().destroyClock(clock);
    return first;
  }

  // ---- Two sounds that share a sample buffer (issue #1686) ----

  constexpr int READ_AT = 5; // the sample of the buffer that is heard
  constexpr int SHARED_BLOCKS = 20;

  // The thread that calls it rests: a patch whose message it gets waits for it.
  struct SlowHandler final : YSE::oscHandler {
    std::chrono::milliseconds time{0};
    void Send(const std::string&) override {
      std::this_thread::sleep_for(time);
    }
  };

  // What one of the two sounds plays. "wait" and then "go" come before block ASKED.
  struct Player {
    SlowHandler handler;
    YSE::patcher patch;
    YSE::sound sound;

    Player(void (*build)(YSE::patcher& patch), int slow) {
      handler.time = std::chrono::milliseconds(slow);
      patch.create(1);
      patch.SetOscHandler(&handler);
      patch.Connect(patch.CreateObject(".r", "wait"), 0, patch.CreateObject(".s", "host"), 0);
      build(patch);
    }
    void Play(YSE::channel& channel) {
      sound.create(patch, &channel);
      sound.relative(true);
      sound.play();
    }
    void Go() {
      patch.PassBang("wait");
      patch.PassBang("go");
    }
  };

  // The same in C++, on a buffer of the host.
  struct HostPlayer : YSE::DSP::dspSourceObject {
    std::chrono::milliseconds slow{0};
    int block = 0;
    virtual void Use() = 0;
    void process(YSE::SOUND_STATUS& intent) final {
      intent = YSE::SS_PLAYING;
      if (block == ASKED) std::this_thread::sleep_for(slow);
      Use();
      ++block;
    }
    void frequency(Flt) override {}
  };
  struct Writer final : HostPlayer {
    YSE::DSP::sampleBufferWriter target;
    void Use() override {
      samples[0] = 0.f;
      if (block >= ASKED) target.pin().set(0, READ_AT, 0.5f);
    }
  };
  struct Reader final : HostPlayer {
    YSE::DSP::sampleBufferReader source;
    void Use() override {
      samples[0] = source.pin().at(0, READ_AT);
    }
  };

  // How many ms the one that writes and the one that reads take to get to it.
  struct Pace {
    int writer;
    int reader;
  };

  std::vector<float> PlayShared(void (*write)(YSE::patcher& patch), bool writerFirst,
                                bool oneChannel, Pace pace) {
    Recorder out;
    YSE::ChannelMaster().setDSP(&out);
    std::vector<float> heard;
    {
      Player writer(write, pace.writer);
      Player reader(
          [](YSE::patcher& patch) {
            pHandle* index = patch.CreateObject("~index", "shared1686");
            patch.Connect(patch.CreateObject("~sig", std::to_string(READ_AT)), 0, index, 0);
            Heard(patch, index);
          },
          pace.reader);
      YSE::channel a;
      a.create("a1686", YSE::ChannelMaster());
      YSE::channel b;
      b.create("b1686", YSE::ChannelMaster());
      (writerFirst ? writer : reader).Play(a);
      (writerFirst ? reader : writer).Play(oneChannel ? a : b);
      for (int block = 0; block < SHARED_BLOCKS; ++block) {
        if (block == ASKED) {
          writer.Go();
          reader.Go();
        }
        YSE::System().update();
        YSE::System().renderOffline(1);
      }
      YSE::ChannelMaster().setDSP(nullptr);
      heard = std::move(out.heard);
    }
    // So that the next one starts with the sounds, the channels and the buffer gone.
    for (int i = 0; i < 4; ++i) {
      YSE::System().update();
      YSE::System().renderOffline(1);
    }
    return heard;
  }

  std::vector<float> PlaySharedByHost(bool named, bool writerFirst, Pace pace) {
    Recorder out;
    YSE::ChannelMaster().setDSP(&out);
    const auto buffer = named ? YSE::DSP::sampleBufferRegistry::acquire("host1686")
                              : YSE::DSP::sampleBuffer::create();
    buffer->setSize(READ_AT + 1);
    buffer->clear();
    Writer writer;
    writer.target.bind(buffer);
    writer.slow = std::chrono::milliseconds(pace.writer);
    Reader reader;
    reader.source.bind(buffer);
    reader.slow = std::chrono::milliseconds(pace.reader);
    {
      std::array<YSE::sound, 2> sounds;
      sounds[writerFirst ? 0 : 1].create(writer);
      sounds[writerFirst ? 1 : 0].create(reader);
      for (YSE::sound& sound : sounds) {
        sound.relative(true);
        sound.play();
      }
      for (int block = 0; block < SHARED_BLOCKS; ++block) {
        YSE::System().update();
        YSE::System().renderOffline(1);
      }
      YSE::ChannelMaster().setDSP(nullptr);
    }
    for (int i = 0; i < 4; ++i) {
      YSE::System().update();
      YSE::System().renderOffline(1);
    }
    return std::move(out.heard);
  }

} // namespace

TEST_SUITE("lifecycle") {

  TEST_CASE("lifecycle: an offline render waits for what a patch loads (issue #1684)") {
    YSE::System().close(); // normalize to a closed engine
    if (!YSE::System().initOffline()) return; // no offline device on this host

    const TestHelpers::WorkFolder dir("offline_1684");
    const std::string wave = dir / "wave.wav";
    {
      // No two places of the file sound the same, and none is silent.
      constexpr std::uint32_t FRAMES = 20000;
      std::vector<float> samples(FRAMES);
      for (std::uint32_t n = 0; n < FRAMES; ++n)
        samples[n] = 0.25f + static_cast<float>((n * 2654435761u) >> 16) / 131072.f;
      SndfileHandle file(wave, SFM_WRITE, SF_FORMAT_WAV | SF_FORMAT_FLOAT, 1,
                         static_cast<int>(YSE::SAMPLERATE));
      REQUIRE(file.writef(samples.data(), FRAMES) == static_cast<sf_count_t>(FRAMES));
    }
    const std::string sfz = dir / "one.sfz";
    std::ofstream(sfz) << "<region> sample=wave.wav pitch_keycenter=60 amp_veltrack=0\n";
    const std::string coll = dir / "coll.txt";
    std::ofstream(coll) << "1, 0.5;\n";

    const std::vector<Scene> scenes = {
        {"~sfplay",
         [](YSE::patcher& patch) {
           pHandle* player = patch.CreateObject("~sfplay");
           Hears(patch, "a", player);
           Heard(patch, player);
         },
         {{"a", "open " + wave}, {"a", "1"}}},
        {"~playlist",
         [](YSE::patcher& patch) {
           pHandle* list = patch.CreateObject("~playlist");
           Hears(patch, "a", list);
           Heard(patch, list);
         },
         {{"a", "append " + wave}, {"a", "1"}}},
        {"~sfizz",
         [](YSE::patcher& patch) {
           pHandle* sampler = patch.CreateObject("~sfizz");
           Hears(patch, "a", sampler);
           Heard(patch, sampler);
         },
         {{"a", "read " + sfz}, {"a", "60 100"}}},
        // Another object has the file, and one more is told its name.
        {"~buffer and set",
         [](YSE::patcher& patch) {
           pHandle* player = patch.CreateObject("~play");
           Hears(patch, "a", patch.CreateObject("~buffer", "wave1684"));
           Hears(patch, "b", player);
           Heard(patch, player);
         },
         {{"a", "read " + wave}, {"b", "set wave1684"}, {"b", "start"}}},
        // One result asks for the next.
        {"~stretch",
         [](YSE::patcher& patch) {
           pHandle* player = patch.CreateObject("~play", "wave1684");
           pHandle* stretch = patch.CreateObject("~stretch", "wave1684 stretch 1.5");
           pHandle* start = patch.CreateObject(".m", "start");
           Hears(patch, "a", patch.CreateObject("~buffer", "wave1684"));
           Hears(patch, "b", stretch);
           patch.Connect(stretch, 0, start, 0);
           patch.Connect(start, 0, player, 0);
           Heard(patch, player);
         },
         {{"a", "read " + wave}, {"b", "bang"}}},
        {".coll",
         [](YSE::patcher& patch) {
           pHandle* store = patch.CreateObject(".coll");
           pHandle* one = patch.CreateObject(".i", "1");
           pHandle* value = patch.CreateObject("~sig");
           Hears(patch, "a", store);
           patch.Connect(store, 3, one, 0);
           patch.Connect(one, 0, store, 0);
           patch.Connect(store, 0, value, 0);
           Heard(patch, value);
         },
         {{"a", "read " + coll}}},
        {".dict.deserialize",
         [](YSE::patcher& patch) {
           pHandle* parser = patch.CreateObject(".dict.deserialize", "d1684");
           pHandle* get = patch.CreateObject(".m", "get level");
           pHandle* bang = patch.CreateObject(".bangbang");
           pHandle* store = patch.CreateObject(".dict", "d1684");
           pHandle* value = patch.CreateObject("~sig");
           Hears(patch, "a", parser);
           patch.Connect(parser, 0, bang, 0);
           patch.Connect(bang, 0, get, 0);
           patch.Connect(get, 0, store, 0);
           patch.Connect(store, 0, value, 0);
           Heard(patch, value);
         },
         {{"a", R"({"level":0.5})"}}},
    };

    for (const Scene& scene : scenes) {
      CAPTURE(scene.name);
      const std::vector<float> reference = Play(scene, 0);
      REQUIRE(reference.size() == static_cast<std::size_t>(BLOCKS) * N);
      CHECK(First(reference) == ASKED);
      for (const int slow : {1, 5}) {
        CAPTURE(slow);
        const std::vector<float> heard = Play(scene, slow);
        CHECK(First(heard) == ASKED);
        const bool same = heard == reference;
        CHECK(same);
      }
    }
    YSE::System().close();
  }

  TEST_CASE("lifecycle: offline, a millisecond of a patch is one of the sound (issue #1685)") {
    YSE::System().close(); // normalize to a closed engine
    if (!YSE::System().initOffline()) return; // no offline device on this host

    // What a level of 1 is in each block.
    const std::vector<float> one =
        Levels([](YSE::patcher& patch) { Heard(patch, patch.CreateObject("~sig", "1")); }, 0);
    REQUIRE(one.size() == static_cast<std::size_t>(TIMED));
    REQUIRE(one[STARTED] > 0.f);

    struct Timed {
      std::string name;
      void (*build)(YSE::patcher& patch);
      float each; // the level goes up by this every 5 ms
    };
    const std::vector<Timed> patches = {
        {".metro",
         [](YSE::patcher& patch) {
           pHandle* metro = patch.CreateObject(".metro", "5");
           pHandle* counter = patch.CreateObject(".counter", "-1"); // 0 when it starts
           Go(patch, metro);
           patch.Connect(metro, 0, counter, 0);
           Level(patch, counter, 0);
         },
         1.f},
        {".clocker",
         [](YSE::patcher& patch) {
           pHandle* clocker = patch.CreateObject(".clocker", "5");
           Go(patch, clocker);
           Level(patch, clocker, 0);
         },
         5.f},
        {".timer",
         [](YSE::patcher& patch) {
           pHandle* metro = patch.CreateObject(".metro", "5");
           pHandle* timer = patch.CreateObject(".timer");
           Go(patch, timer);
           Go(patch, metro);
           patch.Connect(metro, 0, timer, 1);
           Level(patch, timer, 0);
         },
         5.f},
        {".borax",
         [](YSE::patcher& patch) {
           pHandle* metro = patch.CreateObject(".metro", "5");
           pHandle* note = patch.CreateObject(".m", "60 100");
           pHandle* ask = patch.CreateObject(".m", "delta");
           pHandle* borax = patch.CreateObject(".borax");
           Go(patch, note);
           Go(patch, metro);
           patch.Connect(note, 0, borax, 0);
           patch.Connect(metro, 0, ask, 0);
           patch.Connect(ask, 0, borax, 0);
           Level(patch, borax, 8);
         },
         5.f},
    };

    for (const Timed& patch : patches) {
      CAPTURE(patch.name);
      for (const int slow : {0, 1, 3}) {
        CAPTURE(slow);
        const std::vector<float> levels = Levels(patch.build, slow);
        REQUIRE(levels.size() == one.size());
        for (int b = 0; b < TIMED; ++b) {
          const auto at = static_cast<std::size_t>(b);
          const float expected = one[at] * patch.each * static_cast<float>(Fives(b));
          CAPTURE(b);
          REQUIRE(levels[at] == doctest::Approx(expected).epsilon(1e-4));
        }
      }
    }
    YSE::System().close();
  }

  TEST_CASE(
      "lifecycle: offline, an object counts from its start right after 'clock' (issue #1688)") {
    YSE::System().close(); // normalize to a closed engine
    if (!YSE::System().initOffline()) return; // no offline device on this host

    const std::vector<Counts> scenes = {
        {".metro",
         [](YSE::patcher& patch, const std::string&) {
           pHandle* metro = patch.CreateObject(".metro", "500 0.05");
           pHandle* counter = patch.CreateObject(".counter", "-1"); // 0 when it starts
           patch.Connect(metro, 0, counter, 0);
           Level(patch, counter, 0);
           return metro;
         },
         FirstPoint(STARTED, 0.05)},
        {".clocker",
         [](YSE::patcher& patch, const std::string&) {
           pHandle* clocker = patch.CreateObject(".clocker", "500 0.05");
           Level(patch, clocker, 1);
           return clocker;
         },
         FirstPoint(STARTED, 0.05)},
        {".tempo",
         [](YSE::patcher& patch, const std::string&) {
           pHandle* tempo = patch.CreateObject(".tempo");
           tempo->SetIntData(3, 96); // the division
           Level(patch, tempo, 0);
           return tempo;
         },
         FirstPoint(STARTED, 4. / 96.)},
        // Both messages in one tick of a .metro in milliseconds. It comes 5 ms after
        // "go", in the second block, and is heard from the next one on.
        {".metro in a tick",
         [](YSE::patcher& patch, const std::string& clock) -> pHandle* {
           pHandle* ticks = patch.CreateObject(".metro", "5");
           pHandle* tick = patch.CreateObject(".counter", "-1");
           pHandle* second = patch.CreateObject(".sel", "1");
           pHandle* name = patch.CreateObject(".m", clock);
           pHandle* start = patch.CreateObject(".i", "1");
           pHandle* metro = patch.CreateObject(".metro", "500 0.05");
           pHandle* counter = patch.CreateObject(".counter", "-1");
           Go(patch, ticks);
           patch.Connect(ticks, 0, tick, 0);
           patch.Connect(tick, 0, second, 0);
           patch.Connect(second, 0, name, 0);
           patch.Connect(second, 0, start, 0);
           patch.Connect(name, 0, metro, 0);
           patch.Connect(start, 0, metro, 0);
           patch.Connect(metro, 0, counter, 0);
           Level(patch, counter, 0);
           return nullptr;
         },
         FirstPoint(STARTED + 2, 0.05)},
    };

    for (const Counts& scene : scenes) {
      CAPTURE(scene.name);
      for (const bool late : {false, true}) {
        CAPTURE(late);
        CHECK(FirstCount(scene, late) == scene.first);
      }
    }
    YSE::System().close();
  }

  TEST_CASE("lifecycle: offline, two sounds that share a sample buffer take turns (issue #1686)") {
    YSE::System().close(); // normalize to a closed engine
    const int threads = YSE::System().renderThreads();
    if (!YSE::System().initOffline()) return; // no offline device on this host
    // Two sounds are too little work to wake a render thread for.
    YSE::INTERNAL::Global().renderer().setSerialGating(false);

    const TestHelpers::WorkFolder dir("offline_1686");
    static std::string wave; // for the patch that reads it
    wave = std::filesystem::path(dir / "wave.wav").generic_string(); // no backslash in a .m
    {
      const std::vector<float> samples(100, 0.5f);
      SndfileHandle file(wave, SFM_WRITE, SF_FORMAT_WAV | SF_FORMAT_FLOAT, 1,
                         static_cast<int>(YSE::SAMPLERATE));
      REQUIRE(file.writef(samples.data(), 100) == 100);
    }

    struct Writes {
      std::string name;
      void (*build)(YSE::patcher& patch);
    };
    const std::vector<Writes> writers = {
        {"~buffer",
         [](YSE::patcher& patch) {
           pHandle* read = patch.CreateObject(".m", "read " + wave);
           patch.Connect(patch.CreateObject(".r", "go"), 0, read, 0);
           patch.Connect(read, 0, patch.CreateObject("~buffer", "shared1686 10"), 0);
         }},
        {"~record",
         [](YSE::patcher& patch) {
           patch.CreateObject("~buffer", "shared1686 1000");
           pHandle* record = patch.CreateObject("~record", "shared1686");
           pHandle* on = patch.CreateObject(".i", "1");
           patch.Connect(patch.CreateObject(".r", "go"), 0, on, 0);
           patch.Connect(on, 0, record, 0);
           patch.Connect(patch.CreateObject("~sig", "0.5"), 0, record, 0);
         }},
        {"~poke",
         [](YSE::patcher& patch) {
           patch.CreateObject("~buffer", "shared1686 1000");
           pHandle* values = patch.CreateObject(".m", "0.5 " + std::to_string(READ_AT));
           patch.Connect(patch.CreateObject(".r", "go"), 0, values, 0);
           patch.Connect(values, 0, patch.CreateObject("~poke", "shared1686"), 0);
         }},
    };
    // The reader gets to the buffer first, or the writer does.
    const std::vector<Pace> paces = {{0, 0}, {10, 0}, {0, 10}};

    const auto check = [&](const auto& play) {
      YSE::System().renderThreads(0);
      const std::vector<float> reference = play(Pace{0, 0});
      REQUIRE(reference.size() == static_cast<std::size_t>(SHARED_BLOCKS) * N);
      const int first = First(reference);
      CHECK((first == ASKED || first == ASKED + 1));
      for (const int workers : {1, 3}) {
        YSE::System().renderThreads(workers);
        for (const Pace pace : paces) {
          CAPTURE(workers);
          CAPTURE(pace.writer);
          CAPTURE(pace.reader);
          const std::vector<float> heard = play(pace);
          CHECK(First(heard) == first);
          const bool same = heard == reference;
          CHECK(same);
        }
      }
    };
    for (const bool writerFirst : {true, false}) {
      CAPTURE(writerFirst);
      for (const bool oneChannel : {true, false}) {
        CAPTURE(oneChannel);
        for (const Writes& writer : writers) {
          CAPTURE(writer.name);
          check([&](Pace pace) { return PlayShared(writer.build, writerFirst, oneChannel, pace); });
        }
      }
      for (const bool named : {true, false}) {
        CAPTURE(named);
        check([&](Pace pace) { return PlaySharedByHost(named, writerFirst, pace); });
      }
    }

    YSE::INTERNAL::Global().renderer().setSerialGating(true);
    YSE::System().renderThreads(threads);
    YSE::System().close();
  }

} // TEST_SUITE("lifecycle")
