// Tests for the ~buffer patcher object (patcher/sampling/dBuffer), issue
// #1039. The edits themselves are DSP::sampleBuffer's and are tested in
// Tests/dsp/test_sampleBuffer.cpp. These show that the arguments and the
// messages reach the buffer, that every message runs as a background task in
// the order it was sent, and that a patch and the C++ host share buffers by
// name.

#include <doctest/doctest.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <vector>
#include "dsp/sampling/sampleBuffer.hpp"
#include "headers/constants.hpp"
#include "implementations/logImplementation.h"
#include "internal/rtLogQueue.h"
#include "patcher/io/fileScheduler.h"
#include "patcher/pHandle.hpp"
#include "patcher/pObjectList.hpp"
#include "patcher/pRegistry.h"
#include "patcher/patcher.hpp"
#include "patcher/patcherImplementation.h"
#include "patcher/sampling/dBuffer.h"
#include "support/alloc_probe.hpp"
#include "support/log_sink_mutex.hpp"
#include "support/scoped_cwd.hpp"
#include "support/temp_root.hpp"
#include "support/work_file.hpp"
#include "sinks.hpp"

using YSE::DSP::sampleBuffer;
using YSE::DSP::sampleBufferRegistry;
using YSE::PATCHER::dBuffer;
using YSE::PATCHER::patcherImplementation;

namespace {

  std::string TempFile(const char* name) {
    const std::filesystem::path path = TestHelpers::tempRoot() / name;
    std::error_code ec;
    std::filesystem::remove(path, ec);
    return path.string();
  }

  void Remove(const std::string& path) {
    std::error_code ec;
    std::filesystem::remove(path, ec);
  }

  std::vector<float> Channel(const sampleBuffer& b, UInt c) {
    std::vector<float> out(b.frames());
    out.resize(b.getSamples(c, 0, out.data(), b.frames()));
    return out;
  }

  // A ~buffer in a patcher, with a sink on each outlet. The sinks come first
  // so they outlive the patcher (issue #967).
  struct Rig {
    TestHelpers::BangSink loaded;
    TestHelpers::ListSink info;
    YSE::pHandle loadedHandle{&loaded};
    YSE::pHandle infoHandle{&info};
    patcherImplementation p{1, nullptr};
    YSE::pHandle* handle;
    dBuffer* buffer;

    explicit Rig(const std::string& args, YSE::pathResolver* resolver = nullptr) {
      // Installed before the object exists, as a host does on a fresh patch,
      // so the file argument already goes through it (issue #1255).
      if (resolver != nullptr) p.SetPathResolver(resolver, 0);
      handle = p.CreateObject(YSE::OBJ::D_BUFFER, args);
      REQUIRE(handle != nullptr);
      buffer = static_cast<dBuffer*>(p.GetObjectFromID(handle->GetID()));
      p.Connect(handle, 0, &loadedHandle, 0);
      p.Connect(handle, 1, &infoHandle, 0);
    }

    void Message(const std::string& text, YSE::THREAD thread = YSE::T_GUI) {
      buffer->GetInlet(0)->SetMessage(text, thread);
    }

    // The tasks run on the background pool (WaitIdle joins them); their
    // results are handed out at the top of the next block.
    void Settle() {
      YSE::PATCHER::fileScheduler* io = p.FileIO();
      REQUIRE(io != nullptr);
      io->WaitIdle();
      p.Calculate(YSE::T_DSP);
    }

    // Until nothing is in a slot or waiting in the object (issue #1374): a
    // message that waited is armed by one block and delivered by the next.
    void SettleAll() {
      YSE::PATCHER::fileScheduler* io = p.FileIO();
      REQUIRE(io != nullptr);
      for (int i = 0; i < 100 && (buffer->Waiting() > 0 || io->PendingCount() > 0); ++i)
        Settle();
      REQUIRE(buffer->Waiting() == 0);
      REQUIRE(io->PendingCount() == 0);
    }

    // A query's answer, as sent out of outlet 1.
    std::string Ask(const std::string& query) {
      info.gotList = false;
      Message(query);
      Settle();
      return info.gotList ? info.received : std::string();
    }
  };

  // A host that keeps sound files somewhere else (issue #1255): it records
  // every name it is asked about and answers later with a path of its own.
  struct HostResolver : YSE::pathResolver {
    struct Asked {
      unsigned int id;
      std::string name;
      YSE::PATH_ACCESS access;
    };
    std::mutex mutex;
    std::vector<Asked> asked;
    void Resolve(const YSE::pathRequest& r) override {
      const std::lock_guard<std::mutex> lock(mutex);
      asked.push_back({r.id, r.name, r.access});
    }
    Asked last() {
      const std::lock_guard<std::mutex> lock(mutex);
      REQUIRE_FALSE(asked.empty());
      return asked.back();
    }
  };

  float Peak(const sampleBuffer& b) {
    float peak = 0.f;
    for (float v : Channel(b, 0))
      peak = std::max(peak, std::fabs(v));
    return peak;
  }

  // The engine log, as a host sees it (cf. test_patcher_print).
  struct LogCapture : YSE::logHandler {
    LogCapture() {
      YSE::INTERNAL::RtLog().drain();
      YSE::Log().setHandler(this);
    }
    ~LogCapture() override {
      YSE::Log().setHandler(nullptr);
    }
    LogCapture(const LogCapture&) = delete;
    LogCapture& operator=(const LogCapture&) = delete;
    LogCapture(LogCapture&&) = delete;
    LogCapture& operator=(LogCapture&&) = delete;

    void AddMessage(const std::string& message) override {
      const std::lock_guard<TestHelpers::LogSinkMutex> lock(mutex);
      lines.push_back(message);
    }
    std::size_t Count(const std::string& needle) const {
      const std::lock_guard<TestHelpers::LogSinkMutex> lock(mutex);
      std::size_t found = 0;
      for (const std::string& line : lines) {
        if (line.find(needle) != std::string::npos) found++;
      }
      return found;
    }

    mutable TestHelpers::LogSinkMutex mutex; // not std::mutex: see log_sink_mutex.hpp (#1308)
    std::vector<std::string> lines;
  };

} // namespace

TEST_SUITE("patcher") {

  // ─── shape ────────────────────────────────────────────────────────────────

  TEST_CASE("buffer: registry and shape (#1039)") {
    YSE::patcher p;
    p.create(1);
    YSE::pHandle* h = p.CreateObject(YSE::OBJ::D_BUFFER, "shape_1039");
    REQUIRE(h != nullptr);
    CHECK(h->GetInputs() == 1);
    CHECK(h->GetOutputs() == 2);
    CHECK(h->OutputDataType(0) == YSE::OUT_TYPE::BANG);
    CHECK(h->OutputDataType(1) == YSE::OUT_TYPE::LIST);

    bool listed = false;
    for (const auto& name : YSE::PATCHER::Register().AllNames())
      if (name == YSE::OBJ::D_BUFFER) listed = true;
    CHECK(listed);

    dBuffer standalone;
    CHECK(standalone.GetCategory() == YSE::PATCHER::pCategory::SAMPLING);
    CHECK(standalone.IsDSPObject());
  }

  // ─── arguments ────────────────────────────────────────────────────────────

  TEST_CASE("buffer: the arguments name, size and shape the buffer (#1039)") {
    Rig r("args_1039 500 2");
    const auto& b = r.buffer->Buffer();
    CHECK(b->name() == "args_1039");
    CHECK(sampleBufferRegistry::find("args_1039") == b);
    CHECK(b->channels() == 2);
    CHECK(b->frames() == YSE::SAMPLERATE / 2);
  }

  TEST_CASE("buffer: no name is a private buffer (#1039)") {
    Rig r("");
    REQUIRE(r.buffer->Buffer() != nullptr);
    CHECK(r.buffer->Buffer()->name().empty());
    CHECK(r.buffer->Buffer()->frames() == 0);
  }

  TEST_CASE("buffer: a file argument is loaded when the object is created (#1039)") {
    const std::string path = TempFile("yse_buffer_arg_1039.wav");
    {
      auto source = sampleBuffer::create(2, 64, 22050.f);
      source->fill(0.25f);
      REQUIRE(source->write(path.c_str()));
    }
    SUBCASE("the file's channels") {
      Rig r("filearg_1039 " + path);
      const auto& b = r.buffer->Buffer();
      CHECK(b->channels() == 2);
      CHECK(b->frames() == 64);
      CHECK(b->sampleRate() == doctest::Approx(22050.f));
      CHECK(Channel(*b, 1)[63] == doctest::Approx(0.25f));
    }
    SUBCASE("a channel argument wins") {
      Rig r("filearg_1039 " + path + " 0 1");
      CHECK(r.buffer->Buffer()->channels() == 1);
      CHECK(Channel(*r.buffer->Buffer(), 0)[0] == doctest::Approx(0.5f));
    }
    SUBCASE("a missing file is counted, the buffer stays as it was") {
      Rig r("filearg_1039 no_such_file_1039.wav 100");
      CHECK(r.buffer->FailedTasks() == 1);
      CHECK(r.buffer->Buffer()->frames() == YSE::SAMPLERATE / 10);
    }
    Remove(path);
  }

  // ─── sharing with the host ────────────────────────────────────────────────

  TEST_CASE("buffer: a patch sees what the host put in a buffer, and the reverse (#1039)") {
    auto host = sampleBufferRegistry::acquire("shared_1039");
    host->setSize(300, 2);
    host->fill(0.5f);

    {
      // A ~buffer with only the name adopts the host's contents.
      Rig r("shared_1039");
      CHECK(r.buffer->Buffer() == host);
      CHECK(r.Ask("getsamps") == "samps 300");
      CHECK(r.Ask("getchans") == "chans 2");

      // And what the patch does, the host sees.
      r.Message("sizeinsamps 10 1");
      r.Message("fill 3");
      r.Settle();
      CHECK(host->channels() == 1);
      CHECK(Channel(*host, 0) == std::vector<float>(10, 3.f));
    }

    // The patch is gone; the host still holds the buffer and its contents.
    CHECK(sampleBufferRegistry::find("shared_1039") == host);
    CHECK(host->frames() == 10);
  }

  TEST_CASE("buffer: a buffer the patch created is found by the host (#1039)") {
    Rig r("made_by_patch_1039 250");
    auto found = sampleBufferRegistry::find("made_by_patch_1039");
    REQUIRE(found != nullptr);
    CHECK(found->frames() == YSE::SAMPLERATE / 4);
  }

  // ─── messages ─────────────────────────────────────────────────────────────

  TEST_CASE("buffer: the edit messages reach the buffer (#1039)") {
    Rig r("edits_1039");
    const auto& b = r.buffer->Buffer();
    r.Message("sizeinsamps 4");
    r.Message("fill 2");
    r.Settle();
    CHECK(Channel(*b, 0) == std::vector<float>(4, 2.f));

    r.Message("normalize 0.5");
    r.Message("apply offset 1");
    r.Settle();
    CHECK(Channel(*b, 0) == std::vector<float>(4, 1.5f));

    r.Message("apply gain 2");
    r.Message("clear");
    r.Settle();
    CHECK(Channel(*b, 0) == std::vector<float>(4, 0.f));

    r.Message("sizeinsamps 9");
    r.Message("fill 1");
    r.Message("apply hanning");
    r.Settle();
    auto w = Channel(*b, 0);
    CHECK(w[0] == doctest::Approx(0.f));
    CHECK(w[4] == doctest::Approx(1.f));

    r.Message("fill sin 1");
    r.Message("crop_samples 2 3");
    r.Settle();
    REQUIRE(b->frames() == 1);
    CHECK(Channel(*b, 0)[0] == doctest::Approx(std::sin(2.0 * 3.14159265 * 2 / 9)));

    r.Message("sr 1000");
    r.Message("setsize 5 2");
    r.Settle();
    CHECK(b->sampleRate() == doctest::Approx(1000.f));
    CHECK(b->frames() == 5);
    CHECK(b->channels() == 2);
    CHECK(r.Ask("getsize") == "size 5");
    CHECK(r.Ask("getsr") == "sr 1000");
  }

  TEST_CASE("buffer: messages run in the order they were sent (#1039)") {
    // Four tasks in one burst (the scheduler's capacity), with the query last:
    // it must see all three edits before it.
    Rig r("order_1039 0");
    r.Message("sizeinsamps 100");
    r.Message("fill 1");
    r.Message("crop_samples 10 30");
    r.Message("getsamps");
    r.Settle();
    REQUIRE(r.info.gotList);
    CHECK(r.info.received == "samps 20");
  }

  TEST_CASE("buffer: duplicate copies another buffer by name (#1039)") {
    auto source = sampleBufferRegistry::acquire("dup_source_1039");
    source->setSize(3, 2);
    source->fill(4.f);
    Rig r("dup_target_1039");
    r.Message("duplicate dup_source_1039");
    r.Settle();
    CHECK(r.buffer->Buffer()->channels() == 2);
    CHECK(Channel(*r.buffer->Buffer(), 1) == std::vector<float>(3, 4.f));

    r.Message("duplicate no_such_buffer_1039");
    r.Settle();
    CHECK(r.buffer->FailedTasks() == 1);
  }

  TEST_CASE("buffer: write, read and replace through files, with a bang when loaded (#1039)") {
    // In the working directory: without a resolver, a write is confined there
    // (issue #1321).
    const std::string path = TestHelpers::WorkFile("yse_buffer_msg_1039.wav");
    Rig r("files_1039");
    r.Message("sizeinsamps 32 2");
    r.Message("fill 0.75");
    r.Message("write " + path);
    r.Settle();
    CHECK_FALSE(r.loaded.gotBang); // a write has no outlet
    REQUIRE(std::filesystem::exists(path));

    r.Message("clear");
    r.Message("sizeinsamps 4 1");
    r.Message("read " + path);
    r.Settle();
    CHECK(r.loaded.bangCount == 1);
    // read keeps the buffer's one channel and mixes both file channels in.
    CHECK(r.buffer->Buffer()->channels() == 1);
    CHECK(r.buffer->Buffer()->frames() == 32);
    CHECK(Channel(*r.buffer->Buffer(), 0)[0] == doctest::Approx(1.5f));

    r.Message("replace " + path);
    r.Settle();
    CHECK(r.loaded.bangCount == 2);
    CHECK(r.buffer->Buffer()->channels() == 2);

    r.Message("clear");
    r.Message("readagain");
    r.Settle();
    CHECK(r.loaded.bangCount == 3);
    CHECK(Channel(*r.buffer->Buffer(), 1)[31] == doctest::Approx(0.75f));
    Remove(path);
  }

  TEST_CASE("buffer: a failed read sends no bang and changes nothing (#1039)") {
    Rig r("fail_1039 0");
    r.Message("sizeinsamps 7");
    r.Message("read no_such_file_1039.wav");
    r.Settle();
    CHECK_FALSE(r.loaded.gotBang);
    CHECK(r.buffer->FailedTasks() == 1);
    CHECK(r.buffer->Buffer()->frames() == 7);
  }

  TEST_CASE("buffer: malformed and unknown messages are ignored (#1039)") {
    Rig r("ignored_1039 0");
    const std::uint64_t before = r.buffer->Buffer()->version();
    r.Message("frobnicate");
    r.Message("fill");
    r.Message("fill banana");
    r.Message("apply nonsense");
    r.Message("sizeinsamps -3");
    r.Message("crop 5");
    r.Message("read");
    r.Message("readagain"); // nothing read yet
    r.Settle();
    CHECK(r.buffer->Buffer()->version() == before);
    CHECK(r.p.FileIO()->Dropped() == 0);
  }

  TEST_CASE("buffer: a task in flight survives the object's deletion (#1039)") {
    // The task finds the buffer by id, never through the object.
    auto host = sampleBufferRegistry::acquire("deleted_1039");
    host->setSize(5);
    {
      Rig r("deleted_1039");
      r.Message("fill 9");
      r.p.DeleteObject(r.handle);
      r.Settle();
      r.p.Calculate(YSE::T_DSP);
    }
    CHECK(Channel(*host, 0) == std::vector<float>(5, 9.f));
  }

  TEST_CASE("buffer: without a patcher a message does nothing (#1039)") {
    dBuffer standalone;
    standalone.SetParams("standalone_1039 0");
    standalone.GetInlet(0)->SetMessage("fill 1", YSE::T_GUI);
    CHECK(standalone.Buffer()->version() == 1); // only the size argument
  }

  TEST_CASE("buffer: arguments survive a DumpJSON / ParseJSON round trip (#1039)") {
    std::string dump;
    {
      patcherImplementation src(1, nullptr);
      REQUIRE(src.CreateObject(YSE::OBJ::D_BUFFER, "roundtrip_1039 100 2") != nullptr);
      dump = src.DumpJSON();
    }
    patcherImplementation dst(1, nullptr);
    dst.ParseJSON(dump);
    CHECK(dst.DumpJSON() == dump);
    auto b = sampleBufferRegistry::find("roundtrip_1039");
    REQUIRE(b != nullptr);
    CHECK(b->channels() == 2);
  }

  TEST_CASE("buffer: messages on the audio thread allocate nothing (#1039)") {
    Rig r("rt_1039 10");
    // Built outside the probe: the strings themselves may allocate.
    const std::vector<std::string> messages = {
        "fill 0.5",
        "apply kaiser 4.5 half",
        "normalize",
        "getsamps",
    };
    r.p.Calculate(YSE::T_DSP);
    {
      TestHelpers::ProbeScope probe;
      for (const std::string& m : messages)
        r.Message(m, YSE::T_DSP);
      CHECK(TestHelpers::g_alloc_count.load() == 0);
    }
    r.p.FileIO()->WaitIdle();
    {
      // The completions, including the query's answer.
      TestHelpers::ProbeScope probe;
      r.p.Calculate(YSE::T_DSP);
      CHECK(TestHelpers::g_alloc_count.load() == 0);
    }
    CHECK(r.info.received == "samps " + std::to_string(YSE::SAMPLERATE / 100));
  }

  TEST_CASE("buffer: without a resolver, a write outside the working directory is refused "
            "(#1321)") {
    const TestHelpers::ScopedWorkingDirectory cwd("yse_buffer_confine_1321");
    const std::filesystem::path escape = cwd.path().parent_path() / "yse_buffer_escape_1321.wav";
    Remove(escape.string());
    const std::string absolute = TempFile("yse_buffer_absolute_1321.wav");
    std::filesystem::create_directories("takes");
    Rig r("confine_1321");
    r.Message("sizeinsamps 8 1");
    r.Message("fill 0.5");
    r.Settle();

    std::uint64_t failures = 0;
    for (const std::string& message :
         {"write " + absolute, "writewave " + absolute,
          std::string("write ../yse_buffer_escape_1321.wav"),
          std::string("writeaiff takes/../../yse_buffer_escape_1321.wav")}) {
      CAPTURE(message);
      r.Message(message);
      r.Settle();
      CHECK(r.buffer->FailedTasks() == ++failures);
    }
    CHECK_FALSE(std::filesystem::exists(absolute));
    CHECK_FALSE(std::filesystem::exists(escape));

    // A name inside the working directory, sub-folder included, is written.
    r.Message("write takes/in_1321.wav");
    r.Settle();
    CHECK(r.buffer->FailedTasks() == failures);
    CHECK(std::filesystem::exists(cwd.path() / "takes" / "in_1321.wav"));
  }

  // ─── the host's path resolver (issue #1255) ─────────────────────────────────

  TEST_CASE("buffer: the host places every sound file, the file argument included (#1255)") {
    const std::string stored = TempFile("yse_buffer_resolved_1255.wav");
    {
      auto source = sampleBuffer::create(1, 16, 22050.f);
      source->fill(0.5f);
      REQUIRE(source->write(stored.c_str()));
    }
    const std::string written = TempFile("yse_buffer_resolved_out_1255.wav");

    HostResolver host;
    // A name that exists nowhere but in the host's mind.
    Rig r("resolved_1255 drums/kick_1255.wav", &host);
    YSE::PATCHER::fileScheduler* io = r.p.FileIO();
    REQUIRE(io != nullptr);
    io->WaitIdle();

    // The file argument was not read synchronously: it waits for the host.
    HostResolver::Asked a = host.last();
    CHECK(a.name == "drums/kick_1255.wav");
    CHECK(a.access == YSE::PA_READ);
    CHECK(r.buffer->Buffer()->frames() == 0);
    CHECK(YSE::patcher::ResolveReply(a.id, stored.c_str()));
    r.Settle();
    CHECK(r.loaded.bangCount == 1);
    CHECK(r.buffer->Buffer()->frames() == 16);
    CHECK(r.buffer->FailedTasks() == 0);

    // write and read messages ask too.
    r.Message("write out_1255.wav");
    io->WaitIdle();
    a = host.last();
    CHECK(a.name == "out_1255.wav");
    CHECK(a.access == YSE::PA_WRITE);
    CHECK(YSE::patcher::ResolveReply(a.id, written.c_str()));
    r.Settle();
    CHECK(std::filesystem::exists(written));

    r.Message("clear");
    r.Message("read missing_1255.wav");
    r.Settle();
    a = host.last();
    CHECK(a.name == "missing_1255.wav");
    // A refusal fails the read like a missing file: no bang, counted.
    CHECK(YSE::patcher::ResolveReply(a.id, nullptr));
    r.Settle();
    CHECK(r.loaded.bangCount == 1);
    CHECK(r.buffer->FailedTasks() == 1);

    Remove(stored);
    Remove(written);
  }

  TEST_CASE("buffer: edits sent right after a read the host has not answered wait for it "
            "(#1376)") {
    // `read` then `normalize` and `getsamps`, with the host's resolver
    // installed: the edits used to run while the read waited for the host,
    // on the empty buffer, and the query answered before the file was in.
    const std::string stored = TempFile("yse_buffer_order_1376.wav");
    {
      auto source = sampleBuffer::create(1, 16, 22050.f);
      source->fill(0.25f);
      REQUIRE(source->write(stored.c_str()));
    }
    HostResolver host;
    Rig r("order_1376", &host);
    YSE::PATCHER::fileScheduler* io = r.p.FileIO();
    REQUIRE(io != nullptr);

    r.Message("read tone_1376.wav");
    r.Message("normalize 0.5");
    r.Message("getsamps");
    io->WaitIdle();
    CHECK(host.last().name == "tone_1376.wav");
    // A block while the host thinks: nothing has happened yet.
    r.Settle();
    CHECK_FALSE(r.info.gotList);
    CHECK(r.buffer->Buffer()->frames() == 0);

    CHECK(YSE::patcher::ResolveReply(host.last().id, stored.c_str()));
    r.SettleAll();
    CHECK(r.loaded.bangCount == 1);
    REQUIRE(r.info.gotList);
    CHECK(r.info.received == "samps 16");
    CHECK(Peak(*r.buffer->Buffer()) == doctest::Approx(0.5f));
    CHECK(r.buffer->FailedTasks() == 0);
    Remove(stored);
  }

  TEST_CASE("buffer: a write that waited for a slot keeps the resolver it was sent under "
            "(#1379)") {
    // Four reads the host has not answered take every slot, so `write` waits
    // in the object. The host removes its resolver before the slots free.
    // The write was sent under the resolver: it fails (#1371) rather than
    // taking the engine's rules, which would put it in the working directory.
    const TestHelpers::ScopedWorkingDirectory cwd("yse_buffer_backlog_1379");
    HostResolver host;
    Rig r("backlog_1379 10", &host);
    YSE::PATCHER::fileScheduler* io = r.p.FileIO();
    REQUIRE(io != nullptr);
    r.SettleAll();
    for (std::size_t i = 0; i < YSE::PATCHER::fileScheduler::CAPACITY; ++i)
      r.Message("read in_" + std::to_string(i) + "_1379.wav");
    r.Message("write tone_1379.wav");
    io->WaitIdle();
    CHECK(r.buffer->Waiting() == 1);
    std::vector<unsigned int> parked;
    {
      const std::lock_guard<std::mutex> lock(host.mutex);
      for (const HostResolver::Asked& a : host.asked)
        parked.push_back(a.id);
    }
    REQUIRE(parked.size() == YSE::PATCHER::fileScheduler::CAPACITY);

    r.p.SetPathResolver(nullptr, 0);
    for (unsigned int id : parked)
      CHECK(YSE::patcher::ResolveReply(id, nullptr));
    r.SettleAll();

    CHECK(r.buffer->FailedTasks() == YSE::PATCHER::fileScheduler::CAPACITY + 1);
    CHECK_FALSE(std::filesystem::exists(cwd.path() / "tone_1379.wav"));
    {
      const std::lock_guard<std::mutex> lock(host.mutex);
      CHECK(host.asked.size() == YSE::PATCHER::fileScheduler::CAPACITY);
    }

    // A write sent with no resolver installed still takes the engine's rules.
    r.Message("write tone_1379.wav");
    r.SettleAll();
    CHECK(r.buffer->FailedTasks() == YSE::PATCHER::fileScheduler::CAPACITY + 1);
    CHECK(std::filesystem::exists(cwd.path() / "tone_1379.wav"));
  }

  // ─── more messages than the patcher has file slots (issue #1374) ──────────

  TEST_CASE("buffer: a fifth message in one burst waits for a slot (#1374)") {
    // Phi's buffer-info tutorial: five messages from one message box, no
    // render in between. The fifth used to be refused and lost.
    Rig r("burst_1374 100");
    r.Message("fill sin 220");
    r.Message("apply hanning");
    r.Message("fill sin 220");
    r.Message("apply hanning half");
    r.Message("normalize 0.3");
    CHECK(r.buffer->Waiting() == 1);
    r.SettleAll();
    CHECK(Peak(*r.buffer->Buffer()) == doctest::Approx(0.3f));
    CHECK(r.buffer->Dropped() == 0);
    CHECK(r.p.FileIO()->Dropped() == 0);
  }

  TEST_CASE("buffer: finished jobs that wait for a render do not cost a message (#1374)") {
    // A slot stays taken after its job has run, until a render delivers it.
    // A host that waits without rendering and sends again used to lose the
    // fifth message although every job before it was done.
    Rig r("undelivered_1374 100");
    r.Message("fill sin 220");
    r.Message("apply hanning");
    r.p.FileIO()->WaitIdle();
    r.Message("fill sin 220");
    r.Message("apply hanning half");
    r.p.FileIO()->WaitIdle();
    CHECK(r.p.FileIO()->InFlightCount() == 0);
    CHECK(r.p.FileIO()->PendingCount() == 4);
    r.Message("normalize 0.3");
    CHECK(r.buffer->Waiting() == 1);
    r.SettleAll();
    CHECK(Peak(*r.buffer->Buffer()) == doctest::Approx(0.3f));
    CHECK(r.buffer->Dropped() == 0);
  }

  TEST_CASE("buffer: waiting messages run in the order sent (#1374)") {
    // x -> (x + 1) * 2 ten times from 0 gives 2046 only in this order.
    Rig r("order_1374 0");
    r.Message("sizeinsamps 1");
    r.Message("fill 0");
    for (int i = 0; i < 10; ++i) {
      r.Message("apply offset 1");
      r.Message("apply gain 2");
    }
    CHECK(r.buffer->Waiting() == 18);

    // One block moves what fits; a message sent now goes behind the rest.
    r.Settle();
    CHECK(r.buffer->Waiting() > 0);
    r.Message("apply offset 1");
    r.Message("getsamps");
    r.SettleAll();
    REQUIRE(Channel(*r.buffer->Buffer(), 0).size() == 1);
    CHECK(Channel(*r.buffer->Buffer(), 0)[0] == doctest::Approx(2047.f));
    CHECK(r.info.received == "samps 1");
    CHECK(r.buffer->Dropped() == 0);
  }

  TEST_CASE("buffer: a message past the wait queue is dropped, counted and logged (#1374)") {
    LogCapture log;
    Rig r("overflow_1374 0");
    r.Message("sizeinsamps 1");
    r.Message("fill 0");
    const std::size_t room = YSE::PATCHER::fileScheduler::CAPACITY - 2 + dBuffer::BACKLOG_CAPACITY;
    for (std::size_t i = 0; i < room; ++i)
      r.Message("apply offset 1");
    CHECK(r.buffer->Waiting() == dBuffer::BACKLOG_CAPACITY);
    CHECK(r.buffer->Dropped() == 0);

    r.Message("normalize 0.25");
    r.Message("apply gain 0");
    CHECK(r.buffer->Waiting() == dBuffer::BACKLOG_CAPACITY);
    CHECK(r.buffer->Dropped() == 2);
    CHECK(r.p.FileIO()->Dropped() == 2);

    // One line for the flood, from the control-thread drain.
    YSE::INTERNAL::RtLog().drain();
    CHECK(log.Count("~buffer overflow_1374: message 'normalize 0.25' dropped, 64 messages "
                    "already waiting") == 1);
    CHECK(log.Count("apply gain 0") == 0);

    // A drop after the next drain is logged again.
    r.Message("apply gain 0");
    YSE::INTERNAL::RtLog().drain();
    CHECK(log.Count("message 'apply gain 0' dropped") == 1);

    // Everything that waited runs, and nothing that was dropped.
    r.SettleAll();
    CHECK(Channel(*r.buffer->Buffer(), 0)[0] == doctest::Approx(static_cast<float>(room)));
  }

  TEST_CASE("buffer: waiting and dropping allocate nothing on the audio thread (#1374)") {
    Rig r("rt_1374 10");
    const std::size_t total = YSE::PATCHER::fileScheduler::CAPACITY + dBuffer::BACKLOG_CAPACITY + 1;
    const std::string message = "apply offset 1";
    r.p.Calculate(YSE::T_DSP);
    {
      TestHelpers::ProbeScope probe;
      for (std::size_t i = 0; i < total; ++i)
        r.Message(message, YSE::T_DSP);
      CHECK(TestHelpers::g_alloc_count.load() == 0);
    }
    CHECK(r.buffer->Waiting() == dBuffer::BACKLOG_CAPACITY);
    CHECK(r.buffer->Dropped() == 1);
    r.p.FileIO()->WaitIdle();
    {
      // Delivers four and moves four waiting messages into their slots.
      TestHelpers::ProbeScope probe;
      r.p.Calculate(YSE::T_DSP);
      CHECK(TestHelpers::g_alloc_count.load() == 0);
    }
    CHECK(r.buffer->Waiting() == dBuffer::BACKLOG_CAPACITY - 4);
    YSE::INTERNAL::RtLog().drain();
    r.SettleAll();
  }

} // TEST_SUITE("patcher")
