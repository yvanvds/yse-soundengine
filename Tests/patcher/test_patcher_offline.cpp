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
// not looked the clock up yet. With a device, where nothing waits for the pool, it is
// at most a block or so later (issue #1692).
//
// And what it reads in a .value, .coll, .dict or .array that another patcher of the
// same name writes in the same block (issue #1689): the sounds that use one take turns.
//
// And the order in which the bus has what two patchers sent in the same block (issue
// #1690). Nobody waits for that.
//
// Every value arrives there too, however many render threads there are or have been
// (issue #1696).
//
// And the tempo of a clock that two patchers set in the same block (issue #1694).
//
// And the block in which a ~sfplay plays what another patch changed in its ~sflist
// (issue #1695). It goes by the list as it was when the block began, and waits for
// nobody.
//
// Every case drives System::initOffline()/close(), so they are in the `lifecycle`
// suite, which has a process of its own.

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <sndfile.hh>

#include "yse.hpp"
#include "dsp/dspObject.hpp"
#include "dsp/patcherInsert.hpp"
#include "dsp/sampling/sampleBuffer.hpp"
#include "headers/constants.hpp"
#include "internal/global.h"
#include "internal/namedBus.h"
#include "internal/renderScheduler.h"
#include "patcher/pHandle.hpp"
#include "support/device_block.hpp"
#include "support/pool_blocker.hpp"
#include "support/timer_pacing.hpp"
#include "support/work_file.hpp"
#include "synth/patcherVoice.hpp"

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
    bool ticks = false; // whether a .metro in milliseconds sends the messages
  };

  enum class Pool {
    IN_TIME,
    LATE, // gets to the clock only after both messages
    LATE_DEVICE // as with a device: only after the block that follows them
  };

  // The first block that is heard.
  int FirstCount(const Counts& scene, Pool pool) {
    const std::string clock = "clock1688";
    REQUIRE(YSE::System().createClock(clock, static_cast<float>(BPM)));
    int first = 0;
    {
      std::optional<TestHelpers::DeviceTime> device;
      if (pool == Pool::LATE_DEVICE) device.emplace();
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
          if (pool != Pool::IN_TIME) REQUIRE(blocker.Park());
          if (object == nullptr) {
            patch.PassBang("go");
          } else {
            object->SetListData(0, "clock " + clock);
            object->SetIntData(0, 1);
          }
          if (pool == Pool::LATE_DEVICE) {
            TestHelpers::renderAsDevice();
            continue;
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

  // How many ms the one that writes and the one that reads take to get to it. For two
  // that send: the first and the second.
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

  // ---- Two patches that share a store with a name (issue #1689) ----

  // What `from` sends keeps the thread busy for some ms, and then goes on to `to`. The
  // patch has not had its turn for it (issue #1689), as it has for a SlowHandler.
  void AfterAWhile(YSE::patcher& patch, pHandle* from, int outlet, pHandle* to) {
    pHandle* many = patch.CreateObject(".uzi", "20");
    pHandle* more = patch.CreateObject(".uzi", "4096");
    patch.Connect(from, outlet, many, 0);
    patch.Connect(many, 0, more, 0);
    patch.Connect(more, 2, patch.CreateObject(".+", "1"), 0);
    patch.Connect(many, 1, to, 0);
  }

  // What one of the two sounds plays: the patch gets "go", or "slow" to do the same
  // after a while.
  struct Sharer {
    YSE::patcher patch;
    YSE::sound sound;

    // `act` returns the object that starts it.
    Sharer(pHandle* (*act)(YSE::patcher& patch), const char* name) {
      patch.create(1);
      patch.name(name);
      pHandle* const start = act(patch);
      patch.Connect(patch.CreateObject(".r", "go"), 0, start, 0);
      AfterAWhile(patch, patch.CreateObject(".r", "slow"), 0, start);
    }
    void Play() {
      sound.create(patch);
      sound.relative(true);
      sound.play();
    }
  };

  // Two sounds, and the messages before block ASKED: `ask` sends them.
  template <typename Sounds, typename Ask> std::vector<float> PlayBoth(Sounds& sounds, Ask&& ask) {
    Recorder out;
    YSE::ChannelMaster().setDSP(&out);
    for (auto& sound : sounds)
      sound->Play();
    for (int block = 0; block < SHARED_BLOCKS; ++block) {
      if (block == ASKED) ask();
      YSE::System().update();
      YSE::System().renderOffline(1);
    }
    YSE::ChannelMaster().setDSP(nullptr);
    return std::move(out.heard);
  }

  // So that the next scene starts with the sounds, the patches and the stores gone.
  void LetGo() {
    for (int i = 0; i < 4; ++i) {
      YSE::System().update();
      YSE::System().renderOffline(1);
    }
  }

  struct Stored {
    std::string name;
    pHandle* (*write)(YSE::patcher& patch);
    pHandle* (*read)(YSE::patcher& patch);
  };

  // [.m message] into the first inlet of `target`.
  pHandle* Says(YSE::patcher& patch, const std::string& message, pHandle* target) {
    pHandle* text = patch.CreateObject(".m", message);
    patch.Connect(text, 0, target, 0);
    return text;
  }

  // One message to `store` whose answer comes out of its first outlet, and is heard.
  pHandle* Asks(YSE::patcher& patch, const std::string& message, pHandle* store) {
    Level(patch, store, 0);
    return Says(patch, message, store);
  }

  std::vector<float> PlayStored(const Stored& scene, bool writerFirst, Pace pace) {
    std::vector<float> heard;
    {
      Sharer writer(scene.write, "same1689");
      Sharer reader(scene.read, "same1689");
      std::array<Sharer*, 2> sounds = {&writer, &reader};
      if (!writerFirst) std::swap(sounds[0], sounds[1]);
      heard = PlayBoth(sounds, [&] {
        writer.patch.PassBang(pace.writer > 0 ? "slow" : "go");
        reader.patch.PassBang(pace.reader > 0 ? "slow" : "go");
      });
    }
    LetGo();
    return heard;
  }

  // A synth of `voices` voices that all play one patch.
  struct Instrument {
    YSE::SYNTH::patcherVoice voice;
    YSE::synth synth;
    YSE::sound sound;

    Instrument(YSE::patcher& patch, int voices) : voice(patch) {
      synth.create().addVoices(voice, voices);
    }
    void Play() {
      sound.create(synth);
      sound.relative(true);
      sound.play();
    }
  };

  // Two synths that play the same patch. The note says what a voice does.
  std::vector<float> PlaySynths(bool writerFirst, Pace pace) {
    constexpr int WRITE = 60;
    constexpr int READ = 72;
    std::vector<float> heard;
    {
      YSE::patcher patch;
      patch.create(1);
      pHandle* note = patch.CreateObject(".sel", "60 61 72 73");
      pHandle* value = patch.CreateObject(".f", "0.5");
      pHandle* store = patch.CreateObject(".value", "v");
      pHandle* read = patch.CreateObject(".value", "v");
      patch.Connect(patch.CreateObject(".voice"), 0, note, 0);
      patch.Connect(value, 0, store, 0);
      Level(patch, read, 0);
      patch.Connect(note, 0, value, 0);
      AfterAWhile(patch, note, 1, value);
      patch.Connect(note, 2, read, 0);
      AfterAWhile(patch, note, 3, read);

      Instrument writer(patch, 2);
      Instrument reader(patch, 2);
      std::array<Instrument*, 2> sounds = {&writer, &reader};
      if (!writerFirst) std::swap(sounds[0], sounds[1]);
      heard = PlayBoth(sounds, [&] {
        writer.synth.noteOn(1, WRITE + (pace.writer > 0 ? 1 : 0), 1.f);
        reader.synth.noteOn(1, READ + (pace.reader > 0 ? 1 : 0), 1.f);
      });
    }
    LetGo();
    return heard;
  }

  // An insert of each of two sounds or more, after what they play. In the block that
  // says so, each stays there until the other ones are there too. That takes a thread
  // for each, and no sound that waits for the end of another.
  struct Meeting final : YSE::DSP::dspObject {
    struct Place {
      int all = 2;
      std::atomic<bool> open{false};
      std::atomic<int> there{0};
      std::atomic<int> met{0};
    };
    Place& place;
    explicit Meeting(Place& place) : place(place) {}
    void create() override {}
    void process(MULTICHANNELBUFFER&) override {
      if (!place.open) return;
      ++place.there;
      const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(5);
      // Asleep, for the threads that still have to get here: there can be many more
      // of them than cores.
      while (place.there < place.all && std::chrono::steady_clock::now() < end)
        std::this_thread::sleep_for(std::chrono::microseconds(50));
      if (place.there >= place.all) ++place.met;
    }
  };

  // Writes in two stores called NAME, and reads them.
  template <char NAME> pHandle* Uses(YSE::patcher& patch) {
    const std::string name(1, NAME);
    pHandle* all = patch.CreateObject(".bangbang", "4");
    pHandle* value = patch.CreateObject(".f", "0.5");
    pHandle* stored = patch.CreateObject(".value", name);
    patch.Connect(value, 0, patch.CreateObject(".value", name), 0);
    patch.Connect(all, 3, value, 0);
    patch.Connect(all, 2, Says(patch, "store k 0.5", patch.CreateObject(".coll", name)), 0);
    patch.Connect(all, 1, stored, 0);
    patch.Connect(all, 0, Asks(patch, "k", patch.CreateObject(".coll", name)), 0);
    Level(patch, stored, 0);
    return all;
  }

  // ---- Two patches that send on the bus in one block (issue #1690) ----

  constexpr const char* SENDS_AS = "same1690";

  // Sends NUMBER to "tune" and then to "tone".
  template <int NUMBER> pHandle* Sends(YSE::patcher& patch) {
    pHandle* both = patch.CreateObject(".bangbang");
    pHandle* number = patch.CreateObject(".i", std::to_string(NUMBER));
    pHandle* again = patch.CreateObject(".i", std::to_string(NUMBER));
    patch.Connect(both, 1, number, 0);
    patch.Connect(both, 0, again, 0);
    patch.Connect(number, 0, patch.CreateObject(".s", "tune"), 0);
    patch.Connect(again, 0, patch.CreateObject(".forward", "tone"), 0);
    return both;
  }

  // Sends 1500 numbers from FROM on: two of these are more than one thread can have
  // waiting for the bus.
  template <int FROM> pHandle* SendsMany(YSE::patcher& patch) {
    pHandle* many = patch.CreateObject(".uzi", "1500 " + std::to_string(FROM));
    patch.Connect(many, 2, patch.CreateObject(".s", "tune"), 0);
    return many;
  }

  struct OnBus {
    std::vector<std::string> sent; // what the host has from the bus
    std::vector<float> heard; // and a third patcher
    bool operator==(const OnBus& other) const {
      return sent == other.sent && heard == other.heard;
    }
  };

  OnBus PlaySenders(pHandle* (*first)(YSE::patcher&), pHandle* (*second)(YSE::patcher&),
                    Pace pace) {
    OnBus out;
    const auto tap = YSE::INTERNAL::Bus().subscribeTap(
        std::string("patcher.") + SENDS_AS,
        [&out](const std::string& name, const YSE::INTERNAL::BusValue& value) {
          const int* const number = std::get_if<int>(&value);
          out.sent.push_back(name + " " + (number == nullptr ? "?" : std::to_string(*number)));
        });
    {
      Sharer one(first, SENDS_AS);
      Sharer other(second, SENDS_AS);
      Sharer listener(
          [](YSE::patcher& patch) {
            pHandle* const tune = patch.CreateObject(".r", "tune");
            Level(patch, tune, 0);
            return patch.CreateObject(".b");
          },
          SENDS_AS);
      const std::array<Sharer*, 3> sounds = {&one, &other, &listener};
      out.heard = PlayBoth(sounds, [&] {
        one.patch.PassBang(pace.writer > 0 ? "slow" : "go");
        other.patch.PassBang(pace.reader > 0 ? "slow" : "go");
      });
    }
    LetGo();
    YSE::INTERNAL::Bus().unsubscribeTap(tap);
    return out;
  }

  // ---- Two patches that set the tempo of one clock in a block (issue #1694) ----

  constexpr const char* SHARED_CLOCK = "clock1694";

  // Any object that sets a tempo, made with `args` after the name of the clock.
  pHandle* Tempo(YSE::patcher& patch, const char* type, const std::string& args) {
    return patch.CreateObject(type, std::string(SHARED_CLOCK) + " " + args);
  }

  template <int BPM> pHandle* SetsClock(YSE::patcher& patch) {
    pHandle* const number = patch.CreateObject(".f", std::to_string(BPM));
    patch.Connect(number, 0, Tempo(patch, ".setclock", "100"), 0);
    return number;
  }

  // One tempo, and another after a while: this one counts.
  template <int BPM> pHandle* SetsTwice(YSE::patcher& patch) {
    pHandle* const both = patch.CreateObject(".bangbang");
    patch.Connect(both, 1, SetsClock<BPM + 1>(patch), 0);
    AfterAWhile(patch, both, 0, SetsClock<BPM>(patch));
    return both;
  }

  // The time that it takes comes with the tempo.
  pHandle* Glides(YSE::patcher& patch) {
    return Says(patch, "tempo 200 0.02", Tempo(patch, ".tempo", "120 1 4"));
  }

  pHandle* Transports(YSE::patcher& patch) {
    return Says(patch, "start", Tempo(patch, ".transport", "150"));
  }

  using Act = pHandle* (*)(YSE::patcher&);

  // Tempo and beat of the clock after each block. The host has the last word on a
  // tempo, if `host`: it sets one right after the block with the messages.
  std::vector<double> PlayTempi(Act first, Act second, Pace pace, bool host) {
    std::vector<double> seen;
    YSE::System().createClock(SHARED_CLOCK, 100.f);
    {
      Sharer one(first, "one1694");
      Sharer other(second, "other1694");
      one.Play();
      other.Play();
      for (int block = 0; block < SHARED_BLOCKS; ++block) {
        if (block == ASKED) {
          one.patch.PassBang(pace.writer > 0 ? "slow" : "go");
          other.patch.PassBang(pace.reader > 0 ? "slow" : "go");
        }
        YSE::System().update();
        YSE::System().renderOffline(1);
        if (host && block == ASKED) YSE::System().setTempo(SHARED_CLOCK, 33.f);
        seen.push_back(YSE::System().currentTempo(SHARED_CLOCK));
        seen.push_back(YSE::System().beatPosition(SHARED_CLOCK));
      }
    }
    YSE::System().destroyClock(SHARED_CLOCK);
    LetGo();
    return seen;
  }

  // ---- A ~sfplay that plays the ~sflist of another patch (issue #1695) ----

  constexpr const char* CUES = "cues1695";
  constexpr int CLEARED = 12; // the list loses its cue just before this block
  std::string cueFile1695; // for the patches that name it

  // Gives the list a cue; with "undo", or "slowundo", takes it away again.
  template <bool LIST> pHandle* ChangesCues(YSE::patcher& patch) {
    pHandle* const cues = patch.CreateObject(LIST ? "~sflist" : "~sfplay", CUES);
    pHandle* const clear = Says(patch, "clear 2", cues);
    patch.Connect(patch.CreateObject(".r", "undo"), 0, clear, 0);
    AfterAWhile(patch, patch.CreateObject(".r", "slowundo"), 0, clear);
    return Says(patch, "preload 2 " + cueFile1695, cues);
  }

  pHandle* PlaysCue(YSE::patcher& patch) {
    pHandle* const player = patch.CreateObject("~sfplay", CUES);
    Heard(patch, player);
    AfterAWhile(patch, patch.CreateObject(".r", "wait"), 0, patch.CreateObject(".b"));
    return Says(patch, "2", player);
  }

  // The list gets its cue before block ASKED. The player is told to play it before that
  // block and each one after it, until it does, and falls silent when the cue is gone.
  std::vector<float> PlayCues(Act change, bool playerFirst, Pace pace) {
    Recorder out;
    YSE::ChannelMaster().setDSP(&out);
    {
      Sharer list(change, "list1695");
      Sharer player(PlaysCue, "player1695");
      (playerFirst ? player : list).Play();
      (playerFirst ? list : player).Play();
      for (int block = 0; block < SHARED_BLOCKS; ++block) {
        if (block == ASKED) list.patch.PassBang(pace.writer > 0 ? "slow" : "go");
        if (block == CLEARED) list.patch.PassBang(pace.writer > 0 ? "slowundo" : "undo");
        if (block >= ASKED && First(out.heard) < 0)
          player.patch.PassBang(pace.reader > 0 ? "slow" : "go");
        else if (pace.reader > 0)
          player.patch.PassBang("wait");
        YSE::System().update();
        YSE::System().renderOffline(1);
      }
      YSE::ChannelMaster().setDSP(nullptr);
    }
    LetGo();
    return std::move(out.heard);
  }

  // Keeps what it is asked, for an answer later.
  struct LateResolver final : YSE::pathResolver {
    std::atomic<unsigned int> asked{0};
    void Resolve(const YSE::pathRequest& request) override {
      asked = request.id;
    }
  };

  // The player is told once to play the new cue, in a patch where a file still waits for
  // the host. That holds up the files after it, and with them the cue, until `answered`.
  std::vector<float> PlayHeldCue(int answered) {
    Recorder out;
    YSE::ChannelMaster().setDSP(&out);
    LateResolver resolver;
    {
      Sharer list(ChangesCues<true>, "list1695");
      Sharer player(
          [](YSE::patcher& patch) {
            pHandle* const buffer = patch.CreateObject("~buffer", "held1695 10");
            patch.Connect(patch.CreateObject(".r", "read"), 0, Says(patch, "read late.wav", buffer),
                          0);
            return PlaysCue(patch);
          },
          "player1695");
      player.patch.SetPathResolver(&resolver);
      list.Play();
      player.Play();
      for (int block = 0; block < SHARED_BLOCKS; ++block) {
        if (block == ASKED) {
          player.patch.PassBang("read");
          list.patch.PassBang("go");
        }
        if (block == ASKED + 1) player.patch.PassBang("go");
        if (block == answered) CHECK(YSE::patcher::ResolveReply(resolver.asked, ""));
        YSE::System().update();
        YSE::System().renderOffline(1);
      }
      player.patch.SetPathResolver(nullptr);
      YSE::ChannelMaster().setDSP(nullptr);
    }
    LetGo();
    return std::move(out.heard);
  }

  // How many of the two sounds meet in the block in which both get their message.
  template <typename Sounds, typename Ask> int Meet(Sounds& sounds, Ask&& ask) {
    Meeting::Place place;
    Meeting first(place);
    Meeting second(place);
    for (auto& sound : sounds)
      sound->Play();
    sounds[0]->sound.setDSP(&first);
    sounds[1]->sound.setDSP(&second);
    LetGo();
    ask();
    place.open = true;
    YSE::System().update();
    YSE::System().renderOffline(1);
    place.open = false;
    for (auto& sound : sounds)
      sound->sound.setDSP(nullptr);
    LetGo();
    return place.met;
  }

  // ---- Many threads that send on the bus (issue #1696) ----

  // More threads than the bus used to have a queue for.
  int MoreThanTheCores() {
    return static_cast<int>(std::max(std::thread::hardware_concurrency(), 4u)) + 8;
  }

  // Sounds of a patch that each send a number in the block that has it, and what the
  // bus gives of it. All render at the same time in that block, so with as many
  // threads as sounds each thread sends one.
  struct Crowd {
    static constexpr const char* NAME = "crowd1696";

    Meeting::Place place;
    std::vector<std::unique_ptr<YSE::channel>> channels;
    std::vector<std::unique_ptr<Sharer>> sounds;
    std::vector<std::unique_ptr<Meeting>> inserts;
    std::vector<int> sent;
    YSE::INTERNAL::TapHandle tap;

    explicit Crowd(int size) {
      place.all = size;
      tap = YSE::INTERNAL::Bus().subscribeTap(
          std::string("patcher.") + NAME,
          [this](const std::string&, const YSE::INTERNAL::BusValue& value) {
            const int* const number = std::get_if<int>(&value);
            sent.push_back(number == nullptr ? -1 : *number);
          });
      for (int i = 0; i < size; ++i) {
        if (i % PER_CHANNEL == 0) {
          channels.push_back(std::make_unique<YSE::channel>());
          channels.back()->create(("crowd" + std::to_string(i)).c_str(), YSE::ChannelMaster());
        }
        sounds.push_back(std::make_unique<Sharer>(
            [](YSE::patcher& patch) { return patch.CreateObject(".s", "tune"); }, NAME));
        inserts.push_back(std::make_unique<Meeting>(place));
        sounds.back()->sound.create(sounds.back()->patch, channels.back().get());
        sounds.back()->sound.relative(true);
        sounds.back()->sound.play();
        sounds.back()->sound.setDSP(inserts.back().get());
      }
      LetGo();
    }
    ~Crowd() {
      YSE::INTERNAL::Bus().unsubscribeTap(tap);
      for (const auto& sound : sounds)
        sound->sound.setDSP(nullptr);
      sounds.clear();
      channels.clear();
      LetGo();
    }
    Crowd(const Crowd&) = delete;
    Crowd& operator=(const Crowd&) = delete;
    Crowd(Crowd&&) = delete;
    Crowd& operator=(Crowd&&) = delete;

    // The next block, in which the sounds send FROM, FROM + 1 and so on. With `meet`
    // they are all there at once: false when they were not. With `elsewhere`, a new
    // thread calls renderOffline().
    bool Block(int from, bool meet, bool elsewhere = false) {
      for (std::size_t i = 0; i < sounds.size(); ++i)
        sounds[i]->patch.PassData(from + static_cast<int>(i), "go");
      place.there = 0;
      place.met = 0;
      place.open = meet;
      if (elsewhere)
        std::thread([] { YSE::System().renderOffline(1); }).join();
      else
        YSE::System().renderOffline(1);
      place.open = false;
      return !meet || place.met == place.all;
    }

    // What was sent since the last time.
    std::vector<int> Sent() {
      YSE::System().update();
      return std::exchange(sent, {});
    }

  private:
    static constexpr int PER_CHANNEL = 8; // a channel renders up to 16 at the same time
  };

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
      "lifecycle: an object counts from its start right after 'clock' (issues #1688, #1692)") {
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
         FirstPoint(STARTED + 2, 0.05), true},
    };

    for (const Counts& scene : scenes) {
      CAPTURE(scene.name);
      CHECK(FirstCount(scene, Pool::IN_TIME) == scene.first);
      CHECK(FirstCount(scene, Pool::LATE) == scene.first);
      if (scene.ticks) continue; // with a device that .metro is in real time
      CHECK(FirstCount(scene, Pool::LATE_DEVICE) == scene.first + 1);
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

  TEST_CASE("lifecycle: offline, patches that share a store take turns (issue #1689)") {
    YSE::System().close(); // normalize to a closed engine
    const int threads = YSE::System().renderThreads();
    if (!YSE::System().initOffline()) return; // no offline device on this host
    // Two sounds are too little work to wake a render thread for.
    YSE::INTERNAL::Global().renderer().setSerialGating(false);

    const std::vector<Stored> stores = {
        {".value",
         [](YSE::patcher& patch) {
           pHandle* value = patch.CreateObject(".f", "0.5");
           patch.Connect(value, 0, patch.CreateObject(".value", "v"), 0);
           return value;
         },
         [](YSE::patcher& patch) {
           pHandle* value = patch.CreateObject(".value", "v");
           Level(patch, value, 0);
           return value;
         }},
        {".coll",
         [](YSE::patcher& patch) {
           return Says(patch, "store k 0.5", patch.CreateObject(".coll", "c"));
         },
         [](YSE::patcher& patch) { return Asks(patch, "k", patch.CreateObject(".coll", "c")); }},
        {".dict",
         [](YSE::patcher& patch) {
           return Says(patch, "set k 0.5", patch.CreateObject(".dict", "d"));
         },
         [](YSE::patcher& patch) {
           return Asks(patch, "get k", patch.CreateObject(".dict", "d"));
         }},
        {".array",
         [](YSE::patcher& patch) {
           return Says(patch, "append 0.5", patch.CreateObject(".array", "a"));
         },
         [](YSE::patcher& patch) {
           return Asks(patch, "get 0", patch.CreateObject(".array", "a"));
         }},
        // It has no .dict of its own, and finds that of the other patch by its name.
        {"~stretch",
         [](YSE::patcher& patch) {
           pHandle* dict = patch.CreateObject(".dict", "m");
           pHandle* both = patch.CreateObject(".bangbang");
           patch.Connect(both, 1, Says(patch, "set one::sourcetime 5", dict), 0);
           patch.Connect(both, 0, Says(patch, "set one::desttime 10", dict), 0);
           return both;
         },
         [](YSE::patcher& patch) {
           patch.CreateObject("~buffer", "stretch1689 10");
           pHandle* stretch = patch.CreateObject("~stretch", "stretch1689 dictionary m");
           pHandle* value = patch.CreateObject(".f", "0.5");
           patch.Connect(stretch, 0, value, 0);
           Level(patch, value, 0);
           return stretch;
         }},
    };

    const std::vector<Pace> paces = {{0, 0}, {1, 0}, {0, 1}};
    const auto check = [&](const auto& play) {
      YSE::System().renderThreads(0);
      const std::vector<float> reference = play(Pace{0, 0});
      REQUIRE(reference.size() == static_cast<std::size_t>(SHARED_BLOCKS) * N);
      for (const int workers : {1, 3}) {
        YSE::System().renderThreads(workers);
        for (const Pace pace : paces) {
          CAPTURE(workers);
          CAPTURE(pace.writer);
          CAPTURE(pace.reader);
          const std::vector<float> heard = play(pace);
          CHECK(First(heard) == First(reference));
          const bool same = heard == reference;
          CHECK(same);
        }
      }
      return First(reference) >= 0;
    };
    for (const Stored& scene : stores) {
      CAPTURE(scene.name);
      const auto play = [&](bool writerFirst) {
        CAPTURE(writerFirst);
        return check([&](Pace pace) { return PlayStored(scene, writerFirst, pace); });
      };
      const bool heard = play(true);
      CHECK(play(false) != heard); // who comes first makes the difference
    }
    {
      const auto play = [&](bool writerFirst) {
        CAPTURE(writerFirst);
        return check([&](Pace pace) { return PlaySynths(writerFirst, pace); });
      };
      const bool heard = play(true);
      CHECK(play(false) != heard);
    }

    YSE::INTERNAL::Global().renderer().setSerialGating(true);
    YSE::System().renderThreads(threads);
    YSE::System().close();
  }

  TEST_CASE("lifecycle: offline, patches that share no store do not wait (issue #1689)") {
    YSE::System().close(); // normalize to a closed engine
    const int threads = YSE::System().renderThreads();
    if (!YSE::System().initOffline()) return; // no offline device on this host
    YSE::INTERNAL::Global().renderer().setSerialGating(false);
    YSE::System().renderThreads(3);

    const auto patches = [](pHandle* (*first)(YSE::patcher&), const char* firstName,
                            pHandle* (*second)(YSE::patcher&), const char* secondName) {
      int met = 0;
      {
        Sharer one(first, firstName);
        Sharer other(second, secondName);
        std::array<Sharer*, 2> sounds = {&one, &other};
        met = Meet(sounds, [&] {
          one.patch.PassBang("go");
          other.patch.PassBang("go");
        });
      }
      LetGo();
      return met;
    };
    // Each has the store for itself: the patcher has another name, or the store.
    CHECK(patches(Uses<'a'>, "one1689", Uses<'a'>, "two1689") == 2);
    CHECK(patches(Uses<'a'>, "same1689", Uses<'b'>, "same1689") == 2);

    // The voices of a synth share the stores of its patch, and are one sound.
    {
      std::array<YSE::patcher, 2> sources;
      for (YSE::patcher& patch : sources) {
        patch.create(1);
        patch.Connect(patch.CreateObject(".voice"), 2, Uses<'a'>(patch), 0);
      }
      Instrument one(sources[0], 2);
      Instrument other(sources[1], 2);
      std::array<Instrument*, 2> sounds = {&one, &other};
      const int met = Meet(sounds, [&] {
        for (Instrument* const sound : sounds) {
          sound->synth.noteOn(1, 60, 1.f);
          sound->synth.noteOn(1, 64, 1.f);
        }
      });
      CHECK(met == 2);
    }
    LetGo();

    YSE::INTERNAL::Global().renderer().setSerialGating(true);
    YSE::System().renderThreads(threads);
    YSE::System().close();
  }

  TEST_CASE("lifecycle: offline, what patches send in a block has one order (issue #1690)") {
    YSE::System().close(); // normalize to a closed engine
    const int threads = YSE::System().renderThreads();
    if (!YSE::System().initOffline()) return; // no offline device on this host
    // Two sounds are too little work to wake a render thread for.
    YSE::INTERNAL::Global().renderer().setSerialGating(false);

    const auto check = [](Act first, Act second) {
      YSE::System().renderThreads(0);
      OnBus reference = PlaySenders(first, second, Pace{0, 0});
      CHECK(First(reference.heard) >= 0);
      for (const int workers : {1, 3}) {
        YSE::System().renderThreads(workers);
        for (const Pace pace : {Pace{0, 0}, Pace{1, 0}, Pace{0, 1}}) {
          CAPTURE(workers);
          CAPTURE(pace.writer);
          CAPTURE(pace.reader);
          const OnBus result = PlaySenders(first, second, pace);
          CHECK(result.sent.size() == reference.sent.size());
          const bool same = result == reference;
          CHECK(same);
        }
      }
      return reference;
    };

    const OnBus onward = check(Sends<1>, Sends<2>);
    const OnBus back = check(Sends<2>, Sends<1>);
    CHECK(onward.sent.size() == 4);
    CHECK(back.sent.size() == 4);
    CHECK(onward.sent != back.sent); // who comes first makes the difference
    CHECK(onward.heard != back.heard);

    // More than the bus keeps: the same ones are left out.
    const OnBus many = check(SendsMany<0>, SendsMany<10000>);
    CHECK(many.sent.size() > 1500);
    CHECK(many.sent.size() < 3000);

    // And they render at the same time.
    YSE::System().renderThreads(3);
    {
      Sharer one(Sends<1>, SENDS_AS);
      Sharer other(Sends<2>, SENDS_AS);
      std::array<Sharer*, 2> sounds = {&one, &other};
      const int met = Meet(sounds, [&] {
        one.patch.PassBang("go");
        other.patch.PassBang("go");
      });
      CHECK(met == 2);
    }
    LetGo();

    YSE::INTERNAL::Global().renderer().setSerialGating(true);
    YSE::System().renderThreads(threads);
    YSE::System().close();
  }

  TEST_CASE(
      "lifecycle: what patches send arrives after many changes of the threads (issue #1696)") {
    YSE::System().close(); // normalize to a closed engine
    const int threads = YSE::System().renderThreads();
    if (!YSE::System().initOffline()) return; // no offline device on this host
    // The sounds are too little work to wake a render thread for.
    YSE::INTERNAL::Global().renderer().setSerialGating(false);
    {
      Crowd crowd(3);
      YSE::System().renderThreads(0);
      crowd.Block(0, false);
      const std::vector<int> order = crowd.Sent();
      REQUIRE(order.size() == 3);

      // Each change ends the threads that sent in the one before.
      int complete = 0;
      const int changes = MoreThanTheCores();
      for (int i = 0; i < changes; ++i) {
        YSE::System().renderThreads(i % 2 == 0 ? 2 : 3);
        const bool met = crowd.Block(0, true);
        if (met && crowd.Sent() == order) ++complete;
      }
      CHECK(complete == changes);

      // What is still in the queues when the threads change comes first.
      std::vector<int> expected;
      for (int i = 0; i < 6; ++i) {
        YSE::System().renderThreads(i % 2 == 0 ? 2 : 4);
        CHECK(crowd.Block(i * 10, true));
        for (const int number : order)
          expected.push_back(i * 10 + number);
      }
      CHECK(crowd.Sent() == expected);
    }
    YSE::INTERNAL::Global().renderer().setSerialGating(true);
    YSE::System().renderThreads(threads);
    YSE::System().close();
  }

  TEST_CASE("lifecycle: what patches send arrives with as many threads as can be (issue #1696)") {
    YSE::System().close(); // normalize to a closed engine
    const int threads = YSE::System().renderThreads();
    if (!YSE::System().initOffline()) return; // no offline device on this host
    YSE::INTERNAL::Global().renderer().setSerialGating(false);
    constexpr int MOST = YSE::INTERNAL::renderScheduler::MAX_WORKERS;
    YSE::System().maxSounds(2 * MOST);
    {
      Crowd crowd(MOST + 1); // with the thread that calls renderOffline()
      YSE::System().renderThreads(0);
      crowd.Block(0, false);
      const std::vector<int> order = crowd.Sent();
      REQUIRE(order.size() == static_cast<std::size_t>(MOST) + 1);

      // In a session that has them all of a sudden, and in one that starts with them.
      YSE::System().renderThreads(MOST);
      CHECK(crowd.Block(0, true));
      CHECK(crowd.Sent() == order);
    }
    YSE::System().close();
    REQUIRE(YSE::System().initOffline());
    CHECK(YSE::System().activeRenderThreads() == MOST);
    YSE::System().maxSounds(2 * MOST);
    {
      Crowd crowd(MOST + 1);
      CHECK(crowd.Block(0, true));
      CHECK(crowd.Sent().size() == static_cast<std::size_t>(MOST) + 1);
    }
    YSE::INTERNAL::Global().renderer().setSerialGating(true);
    YSE::System().renderThreads(threads);
    YSE::System().close();
  }

  // A device has a new thread for its callback each time it starts.
  TEST_CASE("lifecycle: what patches send arrives from every thread that renders (issue #1696)") {
    YSE::System().close(); // normalize to a closed engine
    const int threads = YSE::System().renderThreads();
    if (!YSE::System().initOffline()) return; // no offline device on this host
    YSE::INTERNAL::Global().renderer().setSerialGating(false);
    const int changes = MoreThanTheCores();
    {
      YSE::System().renderThreads(1);
      Crowd crowd(2);
      crowd.Block(0, false);
      const std::vector<int> order = crowd.Sent();
      REQUIRE(order.size() == 2);

      int complete = 0;
      for (int i = 0; i < changes; ++i) {
        const bool met = crowd.Block(0, true, true);
        if (met && crowd.Sent() == order) ++complete;
      }
      CHECK(complete == changes);

      // A thread goes on where the one before it was.
      std::vector<int> expected;
      for (int i = 0; i < 4; ++i) {
        CHECK(crowd.Block(i * 10, true, true));
        for (const int number : order)
          expected.push_back(i * 10 + number);
      }
      CHECK(crowd.Sent() == expected);
    }
    {
      // An insert that its sound has just let go gets what was sent to it after the
      // block, when no sound renders.
      YSE::System().renderThreads(0);
      Crowd host(1);
      YSE::patcher patch;
      patch.create(1);
      patch.name(Crowd::NAME);
      patch.Connect(patch.CreateObject(".r", "go"), 0, patch.CreateObject(".s", "tune"), 0);
      YSE::DSP::patcherInsert insert(patch);
      int complete = 0;
      for (int i = 0; i < changes; ++i) {
        host.sounds[0]->sound.setDSP(&insert);
        LetGo();
        host.sounds[0]->sound.setDSP(nullptr);
        YSE::System().update();
        patch.PassData(i, "go");
        CHECK(host.Sent().empty()); // it waits for the block
        std::thread([] { YSE::System().renderOffline(1); }).join();
        if (host.Sent() == std::vector<int>{i}) ++complete;
      }
      CHECK(complete == changes);
    }
    YSE::INTERNAL::Global().renderer().setSerialGating(true);
    YSE::System().renderThreads(threads);
    YSE::System().close();
  }

  TEST_CASE("lifecycle: offline, one patch has the last word on a tempo (issue #1694)") {
    YSE::System().close(); // normalize to a closed engine
    const int threads = YSE::System().renderThreads();
    if (!YSE::System().initOffline()) return; // no offline device on this host
    // Two sounds are too little work to wake a render thread for.
    YSE::INTERNAL::Global().renderer().setSerialGating(false);

    // The tempo in the end.
    const auto check = [](const std::string& name, Act first, Act second, bool host = false) {
      CAPTURE(name);
      YSE::System().renderThreads(0);
      const std::vector<double> reference = PlayTempi(first, second, Pace{0, 0}, host);
      for (const int workers : {1, 3}) {
        YSE::System().renderThreads(workers);
        for (const Pace pace : {Pace{0, 0}, Pace{1, 0}, Pace{0, 1}}) {
          CAPTURE(workers);
          CAPTURE(pace.writer);
          CAPTURE(pace.reader);
          const bool same = PlayTempi(first, second, pace, host) == reference;
          CHECK(same);
        }
      }
      return reference[reference.size() - 2];
    };

    // Who comes first in the render makes the difference.
    const double onward = check(".setclock", SetsClock<60>, SetsClock<240>);
    const double back = check(".setclock, back", SetsClock<240>, SetsClock<60>);
    CHECK(onward != back);
    CHECK(onward + back == 300.);
    const double twice = check("twice", SetsTwice<60>, SetsTwice<240>);
    CHECK(twice == onward);
    CHECK(check("twice, back", SetsTwice<240>, SetsTwice<60>) == back);
    const double glide = check(".tempo and .transport", Glides, Transports);
    const double start = check(".transport and .tempo", Transports, Glides);
    CHECK(glide != start);
    CHECK(glide + start == 350.);
    CHECK(check("the host", SetsClock<60>, SetsClock<240>, true) == 33.);

    // And they render at the same time.
    YSE::System().renderThreads(3);
    YSE::System().createClock(SHARED_CLOCK, 100.f);
    {
      Sharer one(SetsClock<60>, "one1694");
      Sharer other(SetsClock<240>, "other1694");
      std::array<Sharer*, 2> sounds = {&one, &other};
      const int met = Meet(sounds, [&] {
        one.patch.PassBang("go");
        other.patch.PassBang("go");
      });
      CHECK(met == 2);
    }
    YSE::System().destroyClock(SHARED_CLOCK);
    LetGo();

    YSE::INTERNAL::Global().renderer().setSerialGating(true);
    YSE::System().renderThreads(threads);
    YSE::System().close();
  }

  TEST_CASE("lifecycle: offline, a ~sfplay follows the list of another patch (issue #1695)") {
    YSE::System().close(); // normalize to a closed engine
    const int threads = YSE::System().renderThreads();
    if (!YSE::System().initOffline()) return; // no offline device on this host
    // Two sounds are too little work to wake a render thread for.
    YSE::INTERNAL::Global().renderer().setSerialGating(false);

    const TestHelpers::WorkFolder dir("offline_1695");
    cueFile1695 = std::filesystem::path(dir / "cue.wav").generic_string(); // no backslash in a .m
    {
      const std::vector<float> samples(SHARED_BLOCKS * N, 0.5f);
      SndfileHandle file(cueFile1695, SFM_WRITE, SF_FORMAT_WAV | SF_FORMAT_FLOAT, 1,
                         static_cast<int>(YSE::SAMPLERATE));
      REQUIRE(file.writef(samples.data(), SHARED_BLOCKS * N) == SHARED_BLOCKS * N);
    }

    struct Change {
      std::string name;
      Act act;
    };
    std::vector<float> reference; // the first of them, with one thread
    for (const Change& change :
         {Change{"~sflist", ChangesCues<true>}, Change{"~sfplay", ChangesCues<false>}}) {
      CAPTURE(change.name);
      for (const bool playerFirst : {true, false}) {
        CAPTURE(playerFirst);
        for (const int workers : {0, 1, 3}) {
          YSE::System().renderThreads(workers);
          for (const Pace pace : {Pace{0, 0}, Pace{1, 0}, Pace{0, 1}}) {
            CAPTURE(workers);
            CAPTURE(pace.writer);
            CAPTURE(pace.reader);
            const std::vector<float> heard = PlayCues(change.act, playerFirst, pace);
            REQUIRE(heard.size() == static_cast<std::size_t>(SHARED_BLOCKS) * N);
            // Each change is heard from the next block on, whoever comes first.
            const auto last = std::find_if(heard.rbegin(), heard.rend(),
                                           [](float sample) { return sample != 0.f; });
            CHECK(First(heard) == ASKED + 1);
            CHECK(heard.rend() - last == (CLEARED + 1) * N);
            if (reference.empty()) reference = heard;
            const bool same = heard == reference;
            CHECK(same);
          }
        }
      }
    }

    CHECK(First(PlayHeldCue(CLEARED)) == CLEARED);

    // Nobody waits to see whether the list changes: they render at the same time, also in
    // the block in which it does. The sound that is made last renders first.
    const auto meet = [](Act first, Act second) {
      int met = 0;
      {
        Sharer one(first, "one1695");
        Sharer other(second, "other1695");
        std::array<Sharer*, 2> sounds = {&one, &other};
        met = Meet(sounds, [&] {
          one.patch.PassBang("go");
          other.patch.PassBang("go");
        });
      }
      LetGo();
      return met;
    };
    CHECK(meet(PlaysCue, PlaysCue) == 2);
    CHECK(meet(PlaysCue, ChangesCues<true>) == 2);

    YSE::INTERNAL::Global().renderer().setSerialGating(true);
    YSE::System().renderThreads(threads);
    YSE::System().close();
  }

} // TEST_SUITE("lifecycle")
