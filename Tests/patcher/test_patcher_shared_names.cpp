// Tests for patcherImplementation::ReleaseSharedNames and the name holders
// behind it (dsp/sampling/nameHolder), issue #1459.
//
// Sample buffers, buffer sets and cue lists are shared by name across the
// process. A patcher that is being closed can live on (file requests in
// flight, a sound that has not let go), and a patch opened meanwhile adopted
// its samples. These show that a closing patcher gives its names up at once,
// that it keeps what they named, its background tasks included, and that a
// name something else holds stays taken.
//
// The same through the C API, on a mounted patcher and with a write in flight,
// is in test_c_api_patcher.cpp.

#include <doctest/doctest.h>
#include <atomic>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <string>
#include <system_error>
#include <thread>
#include <vector>
#include "dsp/sampling/fileStreamPlayer.hpp"
#include "dsp/sampling/nameHolder.hpp"
#include "dsp/sampling/sampleBuffer.hpp"
#include "dsp/sampling/sampleBufferSet.hpp"
#include "patcher/io/fileScheduler.h"
#include "patcher/pHandle.hpp"
#include "patcher/pObjectList.hpp"
#include "patcher/patcherImplementation.h"
#include "patcher/sampling/dBuffer.h"
#include "patcher/sampling/dPeek.h"
#include "patcher/sampling/dPolybuffer.h"
#include "patcher/sampling/dSflist.h"
#include "patcher/sampling/dSfplay.h"
#include "support/pool_blocker.hpp"
#include "support/work_file.hpp"
#include "sinks.hpp"

using YSE::DSP::fileStreamCues;
using YSE::DSP::nameHolder;
using YSE::DSP::sampleBuffer;
using YSE::DSP::sampleBufferRegistry;
using YSE::DSP::sampleBufferSet;
using YSE::PATCHER::dBuffer;
using YSE::PATCHER::dPeek;
using YSE::PATCHER::dPolybuffer;
using YSE::PATCHER::dSflist;
using YSE::PATCHER::dSfplay;
using YSE::PATCHER::patcherImplementation;

namespace {

  template <class T> T* Object(patcherImplementation& p, YSE::pHandle* h) {
    REQUIRE(h != nullptr);
    return static_cast<T*>(p.GetObjectFromID(h->GetID()));
  }

  // A ~buffer called `name` in `p`.
  std::shared_ptr<sampleBuffer> Buffer(patcherImplementation& p, const std::string& name) {
    return Object<dBuffer>(p, p.CreateObject(YSE::OBJ::D_BUFFER, name))->Buffer();
  }

  // Whether the name is taken, without holding it.
  bool Taken(const std::string& name) {
    return nameHolder::host().findBuffer(name) != nullptr;
  }

  void Message(patcherImplementation& p, YSE::pHandle* h, const std::string& text) {
    p.GetObjectFromID(h->GetID())->GetInlet(0)->SetMessage(text, YSE::T_GUI);
  }

  float First(const sampleBuffer& b) {
    float value = -1.f;
    b.getSamples(0, 0, &value, 1);
    return value;
  }

} // namespace

TEST_SUITE("patcher") {

  // ─── buffers ────────────────────────────────────────────────────────────────

  TEST_CASE("shared names: a new patch gets a fresh ~buffer, the closing one keeps its own "
            "(#1459)") {
    patcherImplementation closing(1, nullptr);
    std::shared_ptr<sampleBuffer> old = Buffer(closing, "names_1459_basic");
    old->setSize(1000);
    old->fill(0.5f);
    const std::size_t count = sampleBufferRegistry::count();

    closing.ReleaseSharedNames();
    CHECK_FALSE(Taken("names_1459_basic"));
    CHECK(sampleBufferRegistry::find("names_1459_basic") == nullptr);
    CHECK(sampleBufferRegistry::count() == count - 1);

    patcherImplementation next(1, nullptr);
    std::shared_ptr<sampleBuffer> fresh = Buffer(next, "names_1459_basic");
    CHECK(fresh != old);
    CHECK(fresh->frames() == 0);
    CHECK(sampleBufferRegistry::find("names_1459_basic") == fresh);

    // The old one is still there, by id, with its samples.
    CHECK(old->frames() == 1000);
    CHECK(sampleBufferRegistry::findById(old->id()) == old);
    // Again: nothing, and the new patch's name is not touched.
    closing.ReleaseSharedNames();
    CHECK(Taken("names_1459_basic"));
  }

  TEST_CASE("shared names: a name another open patch uses stays taken, with its samples (#1459)") {
    auto closing = std::make_unique<patcherImplementation>(1, nullptr);
    auto open = std::make_unique<patcherImplementation>(1, nullptr);
    std::shared_ptr<sampleBuffer> shared = Buffer(*closing, "names_1459_open");
    shared->setSize(1000);
    REQUIRE(Buffer(*open, "names_1459_open") == shared);
    const std::uint64_t id = shared->id();
    shared.reset();

    closing->ReleaseSharedNames();
    {
      patcherImplementation next(1, nullptr);
      std::shared_ptr<sampleBuffer> joined = Buffer(next, "names_1459_open");
      CHECK(joined->id() == id);
      CHECK(joined->frames() == 1000);
    }

    // The open patch goes too, while the closing one still lives. Whether it
    // is closing as well or simply destroyed, nobody holds the name any more:
    // two patchers that gave it up do not keep it taken between them.
    SUBCASE("it closes too") {
      open->ReleaseSharedNames();
    }
    SUBCASE("it is destroyed") {
      open.reset();
    }
    CHECK_FALSE(Taken("names_1459_open"));
    CHECK(nameHolder::bufferById(id) != nullptr);
    patcherImplementation next(1, nullptr);
    CHECK(Buffer(next, "names_1459_open")->frames() == 0);
  }

  TEST_CASE("shared names: a name the host holds stays taken until it lets go (#1459)") {
    patcherImplementation closing(1, nullptr);
    const std::uint64_t id = Buffer(closing, "names_1459_host")->id();
    std::shared_ptr<sampleBuffer> host;
    SUBCASE("by name") {
      host = sampleBufferRegistry::acquire("names_1459_host");
    }
    SUBCASE("by id") {
      host = sampleBufferRegistry::findById(id);
    }
    REQUIRE(host != nullptr);
    REQUIRE(host->id() == id);
    host->setSize(1000);

    closing.ReleaseSharedNames();
    {
      patcherImplementation next(1, nullptr);
      CHECK(Buffer(next, "names_1459_host") == host);
    }
    // Any copy of the host's share counts, whatever holds it.
    YSE::DSP::sampleBufferReader reader(host);
    host.reset();
    CHECK(Taken("names_1459_host"));
    reader.bind(nullptr);
    CHECK_FALSE(Taken("names_1459_host"));

    // The closing patcher still has the buffer. A host that asks for it by id
    // now gets it, but it does not get the name back with it.
    host = sampleBufferRegistry::findById(id);
    REQUIRE(host != nullptr);
    CHECK(host->frames() == 1000);
    CHECK_FALSE(Taken("names_1459_host"));
    CHECK(sampleBufferRegistry::acquire("names_1459_host") != host);
  }

  TEST_CASE("shared names: every object that names a buffer gives the name up (#1459)") {
    // {type, arguments}: the name is NAME.
    const std::vector<std::pair<const char*, std::string>> objects = {
        {YSE::OBJ::D_BUFFER, "NAME"},      {YSE::OBJ::D_PEEK, "NAME"},
        {YSE::OBJ::D_POKE, "NAME"},        {YSE::OBJ::D_INDEX, "NAME"},
        {YSE::OBJ::D_TABLE, "NAME"},       {YSE::OBJ::D_LOOKUP, "NAME"},
        {YSE::OBJ::D_RECORD, "NAME"},      {YSE::OBJ::D_PLAY, "NAME"},
        {YSE::OBJ::D_GROOVE, "NAME"},      {YSE::OBJ::D_PHASEGROOVE, "NAME"},
        {YSE::OBJ::D_WAVE, "NAME"},        {YSE::OBJ::D_WAVE2D, "NAME"},
        {YSE::OBJ::D_BUFFIR, "NAME"},      {YSE::OBJ::D_WAVEFORM, "NAME"},
        {YSE::OBJ::D_CYCLE, "440 NAME 0"}, {YSE::OBJ::D_GRAINS, "NAME"},
    };
    for (const auto& object : objects) {
      CAPTURE(object.first);
      const std::string name = std::string("names_1459_each_") + (object.first + 1);
      std::string args = object.second;
      args.replace(args.find("NAME"), 4, name);

      patcherImplementation p(1, nullptr);
      REQUIRE(p.CreateObject(object.first, args) != nullptr);
      CHECK(Taken(name));
      p.ReleaseSharedNames();
      CHECK_FALSE(Taken(name));
    }
  }

  TEST_CASE("shared names: a name a set bound, and a deleted object's, are given up too (#1459)") {
    patcherImplementation p(1, nullptr);
    YSE::pHandle* peek = p.CreateObject(YSE::OBJ::D_PEEK, "names_1459_set_a");
    Message(p, peek, "set names_1459_set_b");
    p.FileIO()->WaitIdle();
    CHECK(Taken("names_1459_set_a"));
    CHECK(Taken("names_1459_set_b"));
    // Deleted, but with no render never reclaimed: it still holds its buffer.
    p.DeleteObject(peek);
    p.ReleaseSharedNames();
    CHECK_FALSE(Taken("names_1459_set_a"));
    CHECK_FALSE(Taken("names_1459_set_b"));
  }

  TEST_CASE("shared names: the voices of a ~poly give their buffers up too (#1459)") {
    // A voice is a copy of the template, made by the patcher itself.
    patcherImplementation p(1, nullptr);
    YSE::pHandle* poly = p.CreateObject(YSE::OBJ::D_POLY, "v 4");
    YSE::pHandle* play = p.CreateObject(YSE::OBJ::D_PLAY, "names_1459_voice");
    REQUIRE(poly != nullptr);
    REQUIRE(play != nullptr);
    p.SetObjectContainer(play, poly);
    CHECK(Taken("names_1459_voice"));
    p.ReleaseSharedNames();
    CHECK_FALSE(Taken("names_1459_voice"));
  }

  // ─── tasks and edits after the release ──────────────────────────────────────

  TEST_CASE("shared names: a write in flight writes the old samples and does not hold the name "
            "(#1459)") {
    const std::string path = TestHelpers::WorkFile("yse_names_1459_write.wav");
    patcherImplementation closing(1, nullptr);
    YSE::pHandle* handle = closing.CreateObject(YSE::OBJ::D_BUFFER, "names_1459_write");
    Object<dBuffer>(closing, handle)->Buffer()->setSize(1000);
    {
      patcherImplementation next(1, nullptr); // before the blocker: see pool_blocker.hpp
      TestHelpers::PoolBlocker blocker;
      REQUIRE(blocker.Park());
      Message(closing, handle, "write " + path);
      REQUIRE(closing.FileIO()->InFlightCount() == 1);
      closing.ReleaseSharedNames();

      std::shared_ptr<sampleBuffer> fresh = Buffer(next, "names_1459_write");
      CHECK(fresh->frames() == 0);
      fresh->setSize(7);
      blocker.Unpark();
      closing.FileIO()->WaitIdle();
    }
    auto written = sampleBuffer::create();
    REQUIRE(written->read(path.c_str()));
    CHECK(written->frames() == 1000);
    std::error_code ec;
    std::filesystem::remove(path, ec);
  }

  TEST_CASE("shared names: tasks that look a buffer up by name keep finding the old one (#1459)") {
    // Before the patcher, so it outlives the cord to it (issue #967).
    TestHelpers::FloatSink length;
    YSE::pHandle lengthHandle(&length);
    patcherImplementation closing(1, nullptr);
    YSE::pHandle* source = closing.CreateObject(YSE::OBJ::D_BUFFER, "names_1459_task");
    std::shared_ptr<sampleBuffer> old = Object<dBuffer>(closing, source)->Buffer();
    old->setSize(1000);
    old->fill(0.5f);
    YSE::pHandle* target = closing.CreateObject(YSE::OBJ::D_BUFFER, "names_1459_target");
    YSE::pHandle* info = closing.CreateObject(YSE::OBJ::D_INFO, "names_1459_task");
    YSE::pHandle* peek = closing.CreateObject(YSE::OBJ::D_PEEK, "");
    closing.Connect(info, 6, &lengthHandle, 0);

    closing.ReleaseSharedNames();
    patcherImplementation next(1, nullptr);
    std::shared_ptr<sampleBuffer> fresh = Buffer(next, "names_1459_task");
    fresh->setSize(7);
    fresh->fill(-1.f);

    Message(closing, target, "duplicate names_1459_task");
    Message(closing, info, "bang");
    Message(closing, peek, "set names_1459_task");
    closing.FileIO()->WaitIdle();
    closing.Calculate(YSE::T_DSP);
    Object<dPeek>(closing, peek)->GetInlet(0)->SetInt(0, YSE::T_GUI);

    const std::shared_ptr<sampleBuffer> copy = Object<dBuffer>(closing, target)->Buffer();
    CHECK(copy->frames() == 1000);
    CHECK(First(*copy) == 0.5f);
    CHECK(length.received == doctest::Approx(old->lengthMs()));
    CHECK(Object<dPeek>(closing, peek)->Buffer() == old);
    // And the new patch's tasks find the new one.
    YSE::pHandle* nextTarget = next.CreateObject(YSE::OBJ::D_BUFFER, "names_1459_next_target");
    Message(next, nextTarget, "duplicate names_1459_task");
    next.FileIO()->WaitIdle();
    CHECK(Object<dBuffer>(next, nextTarget)->Buffer()->frames() == 7);
  }

  TEST_CASE("shared names: ~stretch of a closing patcher works on the old buffer (#1459)") {
    patcherImplementation closing(1, nullptr);
    std::shared_ptr<sampleBuffer> old = Buffer(closing, "names_1459_stretch");
    old->setSize(4096);
    YSE::pHandle* stretch = closing.CreateObject(YSE::OBJ::D_STRETCH, "names_1459_stretch");
    closing.ReleaseSharedNames();
    std::shared_ptr<sampleBuffer> fresh = sampleBufferRegistry::acquire("names_1459_stretch");
    fresh->setSize(4096);
    const std::uint64_t untouched = fresh->version();
    const std::uint64_t before = old->version();

    stretch->SetFloatData(0, 2.f);
    Message(closing, stretch, "bang");
    closing.FileIO()->WaitIdle();
    CHECK(old->version() > before);
    CHECK(fresh->version() == untouched);
  }

  TEST_CASE("shared names: after the release a patcher names buffers of its own (#1459)") {
    patcherImplementation closing(1, nullptr);
    YSE::pHandle* handle = closing.CreateObject(YSE::OBJ::D_BUFFER, "names_1459_own");
    std::shared_ptr<sampleBuffer> old = Object<dBuffer>(closing, handle)->Buffer();
    old->setSize(1000);
    closing.ReleaseSharedNames();
    std::shared_ptr<sampleBuffer> other = sampleBufferRegistry::acquire("names_1459_later");

    // Known at the release: the same one, also for an object made later or
    // rebuilt by a change of arguments.
    CHECK(Buffer(closing, "names_1459_own") == old);
    handle->SetParams("names_1459_own");
    CHECK(Object<dBuffer>(closing, handle)->Buffer() == old);
    // Not known then: its own, shared inside the patcher only.
    std::shared_ptr<sampleBuffer> mine = Buffer(closing, "names_1459_later");
    CHECK(mine != other);
    CHECK(Buffer(closing, "names_1459_later") == mine);
    CHECK(Buffer(closing, "names_1459_new") != nullptr);
    CHECK_FALSE(Taken("names_1459_new"));
    CHECK_FALSE(Taken("names_1459_own"));
  }

  // ─── buffer sets ────────────────────────────────────────────────────────────

  TEST_CASE("shared names: a ~polybuffer gives up its set and the buffers in it (#1459)") {
    patcherImplementation closing(1, nullptr);
    YSE::pHandle* handle = closing.CreateObject(YSE::OBJ::D_POLYBUFFER, "names_1459_kit");
    std::shared_ptr<sampleBufferSet> old = Object<dPolybuffer>(closing, handle)->Set();
    Message(closing, handle, "appendempty 100");
    Message(closing, handle, "appendempty 200");
    closing.FileIO()->WaitIdle();
    REQUIRE(old->count() == 2);
    CHECK(Taken("names_1459_kit.1"));
    // A player ahead of the set, on the buffer it would fill next.
    YSE::pHandle* peek = closing.CreateObject(YSE::OBJ::D_PEEK, "names_1459_kit.3");

    closing.ReleaseSharedNames();
    CHECK(sampleBufferSet::find("names_1459_kit") == nullptr);
    CHECK_FALSE(Taken("names_1459_kit.1"));
    CHECK_FALSE(Taken("names_1459_kit.2"));
    CHECK_FALSE(Taken("names_1459_kit.3"));

    patcherImplementation next(1, nullptr);
    YSE::pHandle* nextHandle = next.CreateObject(YSE::OBJ::D_POLYBUFFER, "names_1459_kit");
    std::shared_ptr<sampleBufferSet> fresh = Object<dPolybuffer>(next, nextHandle)->Set();
    CHECK(fresh != old);
    CHECK(fresh->count() == 0);
    Message(next, nextHandle, "appendempty 50");
    next.FileIO()->WaitIdle();
    CHECK(fresh->buffer(1) != old->buffer(1));
    CHECK(sampleBufferRegistry::find("names_1459_kit.1") == fresh->buffer(1));

    // The old set goes on: its next buffer is the one the old player names.
    closing.Calculate(YSE::T_DSP);
    Message(closing, handle, "appendempty 300");
    closing.FileIO()->WaitIdle();
    REQUIRE(old->count() == 3);
    CHECK(Object<dPeek>(closing, peek)->Buffer() == old->buffer(3));
    CHECK(old->buffer(3)->frames() > 0);
    CHECK_FALSE(Taken("names_1459_kit.3"));
    CHECK(fresh->count() == 1);
  }

  TEST_CASE("shared names: a set or a buffer of it held elsewhere stays taken (#1459)") {
    patcherImplementation closing(1, nullptr);
    YSE::pHandle* handle = closing.CreateObject(YSE::OBJ::D_POLYBUFFER, "names_1459_held");
    Message(closing, handle, "appendempty 100");
    Message(closing, handle, "appendempty 100");
    closing.FileIO()->WaitIdle();

    SUBCASE("the host holds the set") {
      std::shared_ptr<sampleBufferSet> host = sampleBufferSet::find("names_1459_held");
      REQUIRE(host != nullptr);
      closing.ReleaseSharedNames();
      CHECK(sampleBufferSet::acquire("names_1459_held") == host);
      CHECK(Taken("names_1459_held.1"));
      // It lets go: the set lives on in the closing patcher without its name,
      // and so do its buffers.
      host.reset();
      CHECK(sampleBufferSet::find("names_1459_held") == nullptr);
      CHECK_FALSE(Taken("names_1459_held.1"));
      CHECK_FALSE(Taken("names_1459_held.2"));
    }
    SUBCASE("another open patch holds the set") {
      auto open = std::make_unique<patcherImplementation>(1, nullptr);
      REQUIRE(open->CreateObject(YSE::OBJ::D_POLYBUFFER, "names_1459_held") != nullptr);
      closing.ReleaseSharedNames();
      CHECK(sampleBufferSet::find("names_1459_held") != nullptr);
      CHECK(Taken("names_1459_held.1"));
      open.reset();
      CHECK(sampleBufferSet::find("names_1459_held") == nullptr);
      CHECK_FALSE(Taken("names_1459_held.1"));
    }
    SUBCASE("the host holds one buffer, taken from the set") {
      std::shared_ptr<sampleBuffer> host = sampleBufferSet::find("names_1459_held")->buffer(1);
      REQUIRE(host != nullptr);
      closing.ReleaseSharedNames();
      CHECK(sampleBufferSet::find("names_1459_held") == nullptr);
      CHECK(sampleBufferRegistry::acquire("names_1459_held.1") == host);
      CHECK_FALSE(Taken("names_1459_held.2"));
      host.reset();
      CHECK_FALSE(Taken("names_1459_held.1"));
    }
  }

  // ─── cue lists ──────────────────────────────────────────────────────────────

  TEST_CASE("shared names: ~sflist and ~sfplay give up their cue list (#1459)") {
    const std::string path = TestHelpers::WorkFile("yse_names_1459_cues.wav");
    REQUIRE(sampleBuffer::create(1, 4410, 44100.f)->write(path.c_str()));

    patcherImplementation closing(1, nullptr);
    YSE::pHandle* list = closing.CreateObject(YSE::OBJ::D_SFLIST, "names_1459_cues");
    YSE::pHandle* play = closing.CreateObject(YSE::OBJ::D_SFPLAY, "names_1459_cues");
    std::shared_ptr<fileStreamCues> old = Object<dSflist>(closing, list)->Cues();
    CHECK(Object<dSfplay>(closing, play)->Player().cueList() == old);

    closing.ReleaseSharedNames();
    CHECK(fileStreamCues::find("names_1459_cues") == nullptr);
    std::shared_ptr<fileStreamCues> fresh = fileStreamCues::acquire("names_1459_cues");
    CHECK(fresh != old);

    // The list's tasks find it by name: the old one, also from an ~sfplay that
    // picks it now.
    Message(closing, list, "preload 2 " + path);
    YSE::pHandle* later = closing.CreateObject(YSE::OBJ::D_SFPLAY, "");
    Message(closing, later, "set names_1459_cues");
    closing.FileIO()->WaitIdle();
    CHECK(old->count() == 1);
    CHECK(fresh->count() == 0);
    CHECK(Object<dSfplay>(closing, later)->Player().cueList() == old);
    std::error_code ec;
    std::filesystem::remove(path, ec);
  }

  // ─── threads ────────────────────────────────────────────────────────────────

  TEST_CASE("shared names: releasing races rebinds, sets and other holders safely (#1459)") {
    // A background pool that binds and appends by name, a host that takes and
    // drops the same names on a thread of its own, and patchers that let go in
    // between. What is checked is the locking (a deadlock, a use after free, a
    // race under TSan); the end state only has to be free names.
    std::atomic<bool> stop{false};
    std::thread host([&] {
      while (!stop.load(std::memory_order_acquire)) {
        auto a = sampleBufferRegistry::acquire("names_1459_race");
        auto b = sampleBufferRegistry::findById(a->id());
        a.reset();
        auto set = sampleBufferSet::acquire("names_1459_race_kit");
        auto held = set->buffers();
        set.reset();
        b.reset();
      }
    });
    for (int i = 0; i < 100; ++i) {
      patcherImplementation p(1, nullptr);
      YSE::pHandle* peek = p.CreateObject(YSE::OBJ::D_PEEK, "names_1459_race");
      YSE::pHandle* kit = p.CreateObject(YSE::OBJ::D_POLYBUFFER, "names_1459_race_kit");
      Message(p, kit, "appendempty 1");
      Message(p, peek, "set names_1459_race_kit.1");
      if (i % 2 == 0) p.ReleaseSharedNames();
    }
    stop.store(true, std::memory_order_release);
    host.join();
    CHECK_FALSE(Taken("names_1459_race"));
    CHECK_FALSE(Taken("names_1459_race_kit.1"));
    CHECK(sampleBufferSet::find("names_1459_race_kit") == nullptr);
  }

} // TEST_SUITE("patcher")
