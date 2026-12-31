// Objects that meet in the store they share by name, a .dict, .array, .coll or .value (issue
// #1717). Two that only read are in it next to one another. A change that needs no answer is left
// there for the thread that has it, and any other message comes again at the next block.

#include <doctest/doctest.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "headers/enums.hpp"
#include "internal/rtLogQueue.h"
#include "patcher/genericObjects/gArray.h"
#include "patcher/genericObjects/gArrayEnds.h"
#include "patcher/genericObjects/gColl.h"
#include "patcher/genericObjects/gDict.h"
#include "patcher/genericObjects/gDictJoin.h"
#include "patcher/genericObjects/gDictPack.h"
#include "patcher/genericObjects/gDictPrint.h"
#include "patcher/genericObjects/gDictSerialize.h"
#include "patcher/genericObjects/gDictUnpack.h"
#include "patcher/genericObjects/gValue.h"
#include "patcher/meeting.hpp"
#include "patcher/namedStore.h"
#include "patcher/pHandle.hpp"
#include "patcher/pObjectList.hpp"
#include "patcher/patcherImplementation.h"
#include "patcher/storeLock.h"
#include "patcher/textTurns.h"
#include "patcher/voiceSource.h"
#include "support/alloc_probe.hpp"
#include "support/timer_pacing.hpp"
#include "support/together.hpp"
#include "support/work_file.hpp"

namespace {

  using TestHelpers::meeting::Counter;
  using TestHelpers::meeting::Log;
  using YSE::PATCHER::arrayStore;
  using YSE::PATCHER::collStore;
  using YSE::PATCHER::dictStore;
  using YSE::PATCHER::patcherImplementation;
  using YSE::PATCHER::storeLock;
  using YSE::PATCHER::textMessage;
  using YSE::PATCHER::voiceSource;
  using YSE::PATCHER::waitingText;

  constexpr int OUTLETS = 5;

  // An object, and what it is told. An empty message is a bang.
  struct Asked {
    const char* type;
    const char* args;
    std::string message{};
    int inlet = 0;
  };

  // A patch with stores that have something in them, and objects that use them.
  struct Patch {
    Log out{OUTLETS}; // before the patcher: it outlives it
    Counter counter;
    YSE::pHandle outHandle{&out};
    YSE::pHandle counterHandle{&counter};
    patcherImplementation patcher{1, nullptr};
    std::vector<YSE::pHandle*> owners;
    YSE::pHandle* value = nullptr;

    Patch() {
      for (const char* name : {"d", "e", "t", "r"})
        owners.push_back(Make(YSE::OBJ::G_DICT, name));
      for (const char* name : {"x", "y"})
        owners.push_back(Make(YSE::OBJ::G_ARRAY, name));
      owners.push_back(Make(YSE::OBJ::G_COLL, "c"));
      value = Make(YSE::OBJ::G_VALUE, "v");
      Fill();
    }
    void Fill() {
      const std::vector<std::vector<std::string>> contents = {
          {"clear", "set a 60", "set b 100", "set s::k 5"},
          {"clear", "set a 61"},
          {"clear"},
          {"clear", "set old 1"},
          {"clear", "append 3 1 2 3"},
          {"clear", "append 1 9"},
          {"clear", "store one 60 100", "1 7", "2 8 9", "start"}};
      for (std::size_t i = 0; i < owners.size(); i++) {
        for (const std::string& message : contents[i])
          owners[i]->SetListData(0, message);
      }
      value->SetIntData(0, 12);
    }

    YSE::pHandle* Make(const char* type, const std::string& args) {
      YSE::pHandle* const made = patcher.CreateObject(type, args);
      REQUIRE(made != nullptr);
      return made;
    }
    // With what it sends in the log.
    YSE::pHandle* Heard(const char* type, const std::string& args) {
      YSE::pHandle* const made = Make(type, args);
      for (int i = 0; i < made->GetOutputs() && i < OUTLETS; i++)
        patcher.Connect(made, i, &outHandle, i);
      return made;
    }
    static void Tell(YSE::pHandle* object, const std::string& message, int inlet = 0) {
      if (message.empty()) {
        object->SetBang(inlet);
      } else {
        object->SetListData(inlet, message);
      }
    }
    void Render() {
      patcher.Calculate(YSE::T_DSP);
    }
    // Nothing waits after this.
    void Settled() {
      Render();
      for (int i = 0; i < 100 && patcher.MayHaveResults(false); i++)
        Render();
      CHECK_FALSE(patcher.MayHaveResults(false));
    }
    template <typename Object> Object& In(YSE::pHandle* handle) {
      return *static_cast<Object*>(patcher.GetObjectFromID(handle->GetID()));
    }

    // What is in all of the stores.
    std::string Contents() {
      std::string all;
      for (YSE::pHandle* const owner : owners) {
        std::string one;
        CHECK(owner->GetState(one));
        all += one + "\n";
      }
      return all + std::to_string(static_cast<int>(In<YSE::PATCHER::gValue>(value).Kind()));
    }
    template <typename Store> std::shared_ptr<Store> Shared(const std::string& name) {
      bool created = true;
      std::shared_ptr<Store> store =
          YSE::PATCHER::AcquireNamedStore<Store>(patcher.ScopedAddress(name), created);
      REQUIRE_FALSE(created);
      return store;
    }
    // The guards of all stores, each with something that keeps it.
    std::vector<std::shared_ptr<storeLock>> Locks() {
      std::vector<std::shared_ptr<storeLock>> all;
      for (const char* name : {"d", "e", "t", "r"}) {
        const auto store = Shared<dictStore>(name);
        all.emplace_back(store, &store->lock);
      }
      for (const char* name : {"x", "y"}) {
        const auto store = Shared<arrayStore>(name);
        all.emplace_back(store, &store->lock);
      }
      const auto coll = Shared<collStore>("c");
      all.emplace_back(coll, &coll->lock);
      bool created = true;
      const auto slot = YSE::PATCHER::AcquireValueSlot(patcher.ScopedAddress("v"), created);
      REQUIRE_FALSE(created);
      all.emplace_back(slot, &slot->lock);
      return all;
    }
  };

  // Every kind of object that uses a store with a name.
  std::vector<Asked> Everything() {
    return {
        // .dict
        {YSE::OBJ::G_DICT, "d", "get a"},
        {YSE::OBJ::G_DICT, "d", "getsize"},
        {YSE::OBJ::G_DICT, "d", "getkeys"},
        {YSE::OBJ::G_DICT, "d", "set a 70 71"},
        {YSE::OBJ::G_DICT, "d", "delete a"},
        {YSE::OBJ::G_DICT, "d", "clear"},
        {YSE::OBJ::G_DICT_COMPARE, "d e"},
        {YSE::OBJ::G_DICT_GROUP, "d t s"},
        {YSE::OBJ::G_DICT_ITER, "d"},
        {YSE::OBJ::G_DICT_JOIN, "d e t"},
        {YSE::OBJ::G_DICT_PACK, "d a b", "7"},
        {YSE::OBJ::G_DICT_ROUTE, "d z a"},
        {YSE::OBJ::G_DICT_SERIALIZE, "d"},
        {YSE::OBJ::G_DICT_SLICE, "d t r s"},
        {YSE::OBJ::G_DICT_SLICE,
         "d d r s"}, // the slice takes the place of what the remainder is made from
        {YSE::OBJ::G_DICT_STRIP, "d a"},
        {YSE::OBJ::G_DICT_UNPACK, "d a b"},
        // .array
        {YSE::OBJ::G_ARRAY, "x", "get 1"},
        {YSE::OBJ::G_ARRAY, "x", "getsize"},
        {YSE::OBJ::G_ARRAY, "x", "getvalue"},
        {YSE::OBJ::G_ARRAY, "x", "set 1 5"},
        {YSE::OBJ::G_ARRAY, "x", "append 5 6"},
        {YSE::OBJ::G_ARRAY, "x", "insert 1 5 6"},
        {YSE::OBJ::G_ARRAY, "x", "delete 1"},
        {YSE::OBJ::G_ARRAY, "x", "clear"},
        {YSE::OBJ::G_ARRAY_AT, "x 1"},
        {YSE::OBJ::G_ARRAY_CHANGE, "x"},
        {YSE::OBJ::G_ARRAY_COMPARE, "x y"},
        {YSE::OBJ::G_ARRAY_CONCAT, "x y"},
        {YSE::OBJ::G_ARRAY_EVERY, "x $i1 > 0"},
        {YSE::OBJ::G_ARRAY_EXPR, "x $i1 + 1"},
        {YSE::OBJ::G_ARRAY_FILL, "x 3 8"},
        {YSE::OBJ::G_ARRAY_FILTER, "x $i1 > 1"},
        {YSE::OBJ::G_ARRAY_FLATTEN, "x y"},
        {YSE::OBJ::G_ARRAY_FOREACH, "x $i1 + 1"},
        {YSE::OBJ::G_ARRAY_GROUP, "x"},
        {YSE::OBJ::G_ARRAY_INDEX, "x 2"},
        {YSE::OBJ::G_ARRAY_INDEXMAP, "x 3 0"},
        {YSE::OBJ::G_ARRAY_INDEXMAP, "x", "2 1"},
        {YSE::OBJ::G_ARRAY_INDEXOF, "x", "2"},
        {YSE::OBJ::G_ARRAY_INSERT, "x 1", "5 6"},
        {YSE::OBJ::G_ARRAY_ITER, "x"},
        {YSE::OBJ::G_ARRAY_JOIN, "x -"},
        {YSE::OBJ::G_ARRAY_LENGTH, "x"},
        {YSE::OBJ::G_ARRAY_MAP, "x $i1 + 1"},
        {YSE::OBJ::G_ARRAY_MAX, "x"},
        {YSE::OBJ::G_ARRAY_MEAN, "x"},
        {YSE::OBJ::G_ARRAY_MEDIAN, "x"},
        {YSE::OBJ::G_ARRAY_MIN, "x"},
        {YSE::OBJ::G_ARRAY_MODE, "x"},
        {YSE::OBJ::G_ARRAY_POP, "x"},
        {YSE::OBJ::G_ARRAY_PUSH, "x", "5 6"},
        {YSE::OBJ::G_ARRAY_RANDOM, "x 5"},
        {YSE::OBJ::G_ARRAY_REDUCE, "x $i1 + $i2"},
        {YSE::OBJ::G_ARRAY_REGEXP, "x [12]"},
        {YSE::OBJ::G_ARRAY_REMOVE, "x 1"},
        {YSE::OBJ::G_ARRAY_REPLACE, "x 3 4"},
        {YSE::OBJ::G_ARRAY_REPLACE, "x 1 4", "3"},
        {YSE::OBJ::G_ARRAY_REVERSE, "x"},
        {YSE::OBJ::G_ARRAY_ROTATE, "x 1"},
        {YSE::OBJ::G_ARRAY_ROUTEPASS, "x 3"},
        {YSE::OBJ::G_ARRAY_SCRAMBLE, "x 5"},
        {YSE::OBJ::G_ARRAY_SECT, "x y"},
        {YSE::OBJ::G_ARRAY_SHIFT, "x"},
        {YSE::OBJ::G_ARRAY_SHUFFLE, "x 5"},
        {YSE::OBJ::G_ARRAY_SLICE, "x 1 3"},
        {YSE::OBJ::G_ARRAY_SOME, "x $i1 > 2"},
        {YSE::OBJ::G_ARRAY_SORT, "x"},
        {YSE::OBJ::G_ARRAY_SPLIT, "x 1"},
        {YSE::OBJ::G_ARRAY_STDDEV, "x"},
        {YSE::OBJ::G_ARRAY_STREAM, "x 4", "5"},
        {YSE::OBJ::G_ARRAY_STREAM, "x 2"},
        {YSE::OBJ::G_ARRAY_SUB, "x 1 2"},
        {YSE::OBJ::G_ARRAY_SUBARRAY, "x 1 2"},
        {YSE::OBJ::G_ARRAY_THIN, "x"},
        {YSE::OBJ::G_ARRAY_TOLIST, "x"},
        {YSE::OBJ::G_ARRAY_TOSTRING, "x"},
        {YSE::OBJ::G_ARRAY_TOSYMBOL, "x"},
        {YSE::OBJ::G_ARRAY_TUPLEWISE, "x y"},
        {YSE::OBJ::G_ARRAY_UNION, "x y"},
        {YSE::OBJ::G_ARRAY_UNIQUE, "x"},
        {YSE::OBJ::G_ARRAY_UNSHIFT, "x", "5 6"},
        {YSE::OBJ::G_ARRAY_WRAP, "x 5"},
        // .coll
        {YSE::OBJ::G_COLL, "c", "one"},
        {YSE::OBJ::G_COLL, "c", "2"},
        {YSE::OBJ::G_COLL, "c", ""},
        {YSE::OBJ::G_COLL, "c", "next"},
        {YSE::OBJ::G_COLL, "c", "prev"},
        {YSE::OBJ::G_COLL, "c", "dump"},
        {YSE::OBJ::G_COLL, "c", "length"},
        {YSE::OBJ::G_COLL, "c", "nth one 2"},
        {YSE::OBJ::G_COLL, "c", "min 1"},
        {YSE::OBJ::G_COLL, "c", "max 1"},
        {YSE::OBJ::G_COLL, "c", "sub one 1 5"},
        {YSE::OBJ::G_COLL, "c", "nsub one 1 5"},
        {YSE::OBJ::G_COLL, "c", "store two 5"},
        {YSE::OBJ::G_COLL, "c", "5 6 7"},
        {YSE::OBJ::G_COLL, "c", "remove 1"},
        {YSE::OBJ::G_COLL, "c", "clear"},
        {YSE::OBJ::G_COLL, "c", "sort 1 1"},
        {YSE::OBJ::G_COLL, "c", "swap 1 2"},
        {YSE::OBJ::G_COLL, "c", "merge one 5"},
        {YSE::OBJ::G_COLL, "c", "renumber"},
        {YSE::OBJ::G_COLL, "c", "assoc six 1"},
        // .value
        {YSE::OBJ::G_VALUE, "v"},
        {YSE::OBJ::G_VALUE, "v", "5 6"},
    };
  }

} // namespace

TEST_SUITE("patcher") {

  // ─── who uses a store ─────────────────────────────────────────────────────

  // Keeps every number it gets.
  struct Numbers {
    std::vector<int> all;
    static std::size_t Make(void* store, const textMessage& change) {
      static_cast<Numbers*>(store)->all.push_back(change.number);
      return change.number < 0 ? 1 : 0;
    }
    static textMessage Change(int number) {
      return {nullptr, 0, 0, 0, number};
    }
  };

  TEST_CASE("storeLock: many can read, and one can write (#1717)") {
    storeLock lock;
    CHECK(lock.TryRead());
    CHECK(lock.TryRead());
    CHECK_FALSE(lock.TryWrite());
    lock.DoneReading();
    CHECK_FALSE(lock.TryWrite());
    lock.DoneReading();
    CHECK(lock.Free());
    CHECK(lock.TryWrite());
    CHECK_FALSE(lock.TryWrite());
    CHECK_FALSE(lock.TryRead());
    lock.DoneWriting();
    CHECK(lock.Free());
  }

  TEST_CASE("storeLock: a change that is left is made before anybody else is in (#1717)") {
    using Made = std::vector<int>;
    Numbers numbers;
    storeLock lock(&numbers, &Numbers::Make);
    // By the one that writes.
    REQUIRE(lock.TryWrite());
    CHECK(lock.Leave(Numbers::Change(1)));
    CHECK(lock.Leave(Numbers::Change(2)));
    CHECK(numbers.all.empty());
    lock.DoneWriting();
    CHECK(numbers.all == Made{1, 2});
    CHECK(lock.Free());
    // By the last one that reads. Nobody comes in before that: it would miss the change.
    REQUIRE(lock.TryRead());
    REQUIRE(lock.TryRead());
    CHECK(lock.Leave(Numbers::Change(3)));
    CHECK_FALSE(lock.TryRead());
    CHECK_FALSE(lock.TryWrite());
    CHECK(lock.Leave(Numbers::Change(4)));
    lock.DoneReading();
    CHECK_FALSE(lock.TryRead());
    CHECK(numbers.all == Made{1, 2});
    lock.DoneReading();
    CHECK(numbers.all == Made{1, 2, 3, 4});
    CHECK(lock.Free());
    // By itself when the store is free by then.
    CHECK(lock.Leave(Numbers::Change(-5)));
    CHECK(numbers.all == Made{1, 2, 3, 4, -5});
    CHECK(lock.Refused() == 1);
    CHECK(lock.Free());
  }

  TEST_CASE("storeLock: it has a limit, and gives its places back (#1717)") {
    constexpr int PLACES = static_cast<int>(storeLock::LEFT_MAX);
    Numbers numbers;
    numbers.all.reserve(3 * storeLock::LEFT_MAX);
    {
      storeLock lock(&numbers, &Numbers::Make);
      for (int round = 1; round <= 2; round++) {
        REQUIRE(lock.TryWrite());
        for (int i = 0; i < PLACES; i++)
          CHECK(lock.Leave(Numbers::Change(i)));
        CHECK_FALSE(lock.Leave(Numbers::Change(0)));
        lock.DoneWriting();
        CHECK(numbers.all.size() == static_cast<std::size_t>(round * PLACES));
      }
      // And when it goes with changes in it.
      REQUIRE(lock.TryWrite());
      for (int i = 0; i < PLACES; i++)
        CHECK(lock.Leave(Numbers::Change(i)));
    }
    std::vector<waitingText*> all;
    while (waitingText* const place = waitingText::Keep({}))
      all.push_back(place);
    CHECK(all.size() == waitingText::COUNT);
    for (waitingText* const place : all)
      place->Release();
    // Too long to wait.
    const std::string text(waitingText::CAPACITY + 1, 'x');
    storeLock lock(&numbers, &Numbers::Make);
    REQUIRE(lock.TryRead());
    CHECK_FALSE(lock.Leave({text.data(), text.size()}));
    lock.DoneReading();
    CHECK(lock.Free());
  }

  TEST_CASE("storeLock: no change is lost, and each thread finds its own (#1717)") {
    constexpr int WRITERS = 3;
    constexpr int CHANGES = 20000;
    struct Counts {
      int made[WRITERS] = {};
      static std::size_t Make(void* store, const textMessage& change) {
        // In the order of the thread that left them.
        int& last = static_cast<Counts*>(store)->made[change.inlet];
        const bool next = change.number == last + 1;
        last = change.number;
        return next ? 0 : 1;
      }
    };
    Counts counts;
    storeLock lock(&counts, &Counts::Make);
    std::atomic<int> missed{0};
    std::vector<std::thread> threads;
    threads.reserve(WRITERS);
    for (int writer = 0; writer < WRITERS; writer++) {
      threads.emplace_back([&, writer] {
        for (int i = 1; i <= CHANGES; i++) {
          const textMessage change{nullptr, 0, writer, 0, i};
          if (lock.TryWrite()) {
            Counts::Make(&counts, change);
            lock.DoneWriting();
          } else {
            while (!lock.Leave(change))
              std::this_thread::yield();
          }
          if (!lock.TryRead()) continue;
          if (counts.made[writer] != i) missed++;
          lock.DoneReading();
        }
      });
    }
    for (std::thread& thread : threads)
      thread.join();
    CHECK(missed == 0);
    CHECK(lock.Refused() == 0);
    REQUIRE(lock.TryRead());
    for (const int made : counts.made)
      CHECK(made == CHANGES);
    lock.DoneReading();
    CHECK(lock.Free());
  }

  // ─── a store that is busy ─────────────────────────────────────────────────

  TEST_CASE("shared stores: a message that finds one busy does all it would have done (#1717)") {
    for (const Asked& asked : Everything()) {
      CAPTURE(std::string(asked.type));
      CAPTURE(std::string(asked.args));
      CAPTURE(asked.message);
      std::string sent;
      std::string contents;
      {
        Patch patch;
        YSE::pHandle* const object = patch.Heard(asked.type, asked.args);
        Patch::Tell(object, asked.message, asked.inlet);
        sent = patch.out.Take();
        contents = patch.Contents();
      }
      int uses = 0;
      const std::size_t stores = Patch().Locks().size();
      for (std::size_t i = 0; i < stores; i++) {
        CAPTURE(i);
        // Whether the patch is rendered or not.
        for (const bool renders : {true, false}) {
          CAPTURE(renders);
          Patch patch;
          YSE::pHandle* const object = patch.Heard(asked.type, asked.args);
          const auto next = [&] { renders ? patch.Render() : voiceSource::UpdateAll(); };
          const std::shared_ptr<storeLock> lock = patch.Locks()[i];
          REQUIRE(lock->TryWrite());
          Patch::Tell(object, asked.message, asked.inlet);
          const std::string before = patch.out.Take();
          next();
          CHECK(patch.out.Take().empty());
          const bool waits = patch.patcher.MayHaveResults(false);
          if (waits) uses++;
          lock->DoneWriting();
          next();
          CHECK(before + patch.out.Take() == sent);
          CHECK(before == (waits ? "" : sent));
          CHECK_FALSE(patch.patcher.MayHaveResults(false));
          CHECK(patch.Contents() == contents);
          next();
          CHECK(patch.out.Take().empty());
        }
      }
      // Otherwise this test shows nothing: only these leave a change in the store.
      const std::string word = asked.message.substr(0, asked.message.find(' '));
      const bool leaves = asked.type == std::string(YSE::OBJ::G_DICT_PACK) ||
                          (asked.type == std::string(YSE::OBJ::G_VALUE) && !word.empty()) ||
                          ((asked.type == std::string(YSE::OBJ::G_DICT) ||
                            asked.type == std::string(YSE::OBJ::G_ARRAY)) &&
                           (word == "set" || word == "delete" || word == "clear" ||
                            word == "append" || word == "insert"));
      CHECK((uses > 0) == !leaves);
    }
  }

  TEST_CASE("shared stores: a message that only reads does not mind another one that does "
            "(#1717)") {
    // What it says while somebody writes, it says at once while somebody reads.
    for (const Asked& asked :
         {Asked{YSE::OBJ::G_DICT_UNPACK, "d a b"}, Asked{YSE::OBJ::G_DICT_COMPARE, "d e"},
          Asked{YSE::OBJ::G_DICT, "d", "getkeys"}, Asked{YSE::OBJ::G_ARRAY_GROUP, "x"},
          Asked{YSE::OBJ::G_ARRAY_CONCAT, "x y"}, Asked{YSE::OBJ::G_ARRAY_FOREACH, "x $i1 + 1"},
          Asked{YSE::OBJ::G_COLL, "c", "dump"}, Asked{YSE::OBJ::G_COLL, "c", "next"},
          Asked{YSE::OBJ::G_VALUE, "v"}}) {
      CAPTURE(std::string(asked.type));
      Patch patch;
      YSE::pHandle* const object = patch.Heard(asked.type, asked.args);
      for (const auto& lock : patch.Locks())
        REQUIRE(lock->TryRead());
      Patch::Tell(object, asked.message);
      CHECK_FALSE(patch.out.Take().empty());
      CHECK_FALSE(patch.patcher.MayHaveResults(false));
      for (const auto& lock : patch.Locks())
        lock->DoneReading();
    }
  }

  TEST_CASE("shared stores: what comes to an object that waits comes after it (#1717)") {
    Patch patch;
    YSE::pHandle* const dict = patch.Heard(YSE::OBJ::G_DICT, "d");
    const auto lock = patch.Locks()[0];
    REQUIRE(lock->TryWrite());
    Patch::Tell(dict, "get a");
    Patch::Tell(dict, "set a 1");
    std::thread([&] { Patch::Tell(dict, "get a"); }).join();
    Patch::Tell(dict, "set a 2");
    Patch::Tell(dict, "getsize");
    CHECK(patch.out.Take().empty());
    lock->DoneWriting();
    // The next message has them all carried out: no block is needed.
    Patch::Tell(dict, "get a");
    CHECK(patch.out.Take() == "a60 a1 a3 a2 ");
    patch.Settled();
    CHECK(patch.out.Take().empty());
    CHECK(patch.In<YSE::PATCHER::gDict>(dict).Dropped() == 0);
  }

  TEST_CASE("shared stores: a thread reads what it has just written (#1717)") {
    Patch patch;
    YSE::pHandle* const unpack = patch.Heard(YSE::OBJ::G_DICT_UNPACK, "d a");
    const auto lock = patch.Locks()[0];
    for (const bool writes : {true, false}) {
      const std::string number = writes ? "1" : "2";
      REQUIRE((writes ? lock->TryWrite() : lock->TryRead()));
      Patch::Tell(patch.owners[0], "set a " + number);
      Patch::Tell(unpack, "");
      patch.Render();
      // Not what was there before.
      CHECK(patch.out.Take().empty());
      writes ? lock->DoneWriting() : lock->DoneReading();
      patch.Render();
      CHECK(patch.out.Take() == "a" + number + " ");
    }
  }

  TEST_CASE("shared stores: a message that comes back from the outlet waits in its turn (#1717)") {
    // Each `get` that the outlet brings back is carried out inside the send. When the store is
    // busy by then it waits, and so does what still comes back after it.
    Patch patch;
    YSE::pHandle* const dict = patch.Heard(YSE::OBJ::G_DICT, "d");
    const auto lock = patch.Locks()[0];
    bool first = true;
    patch.out.onAdd = [&] {
      if (!std::exchange(first, false)) return;
      REQUIRE(lock->TryWrite());
      Patch::Tell(dict, "get b");
      Patch::Tell(dict, "set b 1");
      Patch::Tell(dict, "get b");
      lock->DoneWriting();
    };
    Patch::Tell(dict, "get a");
    patch.Render();
    patch.out.onAdd = nullptr;
    CHECK(patch.out.Take() == "a60 a100 a1 ");
  }

  TEST_CASE("shared stores: what finds no place to wait is counted (#1717)") {
    constexpr int PLACES = static_cast<int>(waitingText::PER_OBJECT);
    Patch patch;
    YSE::pHandle* const unpack = patch.Make(YSE::OBJ::G_DICT_UNPACK, "d a");
    patch.patcher.Connect(unpack, 0, &patch.counterHandle, 0);
    auto& dict = patch.In<YSE::PATCHER::gDict>(patch.owners[0]);
    const auto lock = patch.Locks()[0];
    for (int round = 1; round <= 2; round++) {
      REQUIRE(lock->TryWrite());
      for (int i = 0; i < PLACES + 3; i++) {
        Patch::Tell(unpack, "");
        Patch::Tell(patch.owners[0], "set a " + std::to_string(i));
      }
      lock->DoneWriting();
      patch.Settled();
      CHECK(patch.counter.count == round * PLACES);
      CHECK(patch.In<YSE::PATCHER::gDictUnpack>(unpack).Dropped() ==
            static_cast<std::uint64_t>(3 * round));
      CHECK(dict.Lookup("a") == std::to_string(PLACES - 1));
      CHECK(dict.Dropped() == static_cast<std::uint64_t>(3 * round));
    }
  }

  TEST_CASE("shared stores: an object that goes while a message waits gives the place back "
            "(#1717)") {
    {
      Patch patch;
      const auto lock = patch.Locks()[0];
      REQUIRE(lock->TryWrite());
      for (int i = 0; i < 50; i++) {
        YSE::pHandle* const unpack = patch.Heard(YSE::OBJ::G_DICT_UNPACK, "d a");
        for (int j = 0; j < 100; j++)
          Patch::Tell(unpack, "");
        patch.patcher.DeleteObject(unpack);
        patch.Render();
        patch.Render();
        CHECK(TestHelpers::pacedUntil(2000, [&] {
          patch.Render();
          return patch.patcher.PendingRetired() == 0;
        }));
      }
      // And one that goes with the patch.
      Patch::Tell(patch.Heard(YSE::OBJ::G_DICT_UNPACK, "d a"), "");
      lock->DoneWriting();
    }
    std::vector<waitingText*> all;
    while (waitingText* const place = waitingText::Keep({}))
      all.push_back(place);
    CHECK(all.size() == waitingText::COUNT);
    for (waitingText* const place : all)
      place->Release();
  }

  TEST_CASE("coll: a dump that finds the collection busy goes on where it was (#1717)") {
    Patch patch;
    YSE::pHandle* const coll = patch.Heard(YSE::OBJ::G_COLL, "c");
    const auto lock = patch.Locks()[6];
    int came = 0;
    patch.out.onAdd = [&] {
      // The value of the first entry.
      if (++came == 2) CHECK(lock->TryWrite());
    };
    Patch::Tell(coll, "dump");
    CHECK(patch.out.Take() == "b(one) a(60 100) ");
    patch.Render();
    CHECK(patch.out.Take().empty());
    lock->DoneWriting();
    patch.Render();
    patch.out.onAdd = nullptr;
    CHECK(patch.out.Take() == "b1 a7 b2 a(8 9) c! ");
    Patch::Tell(coll, "next");
    CHECK(patch.out.Take() == "b(one) a(60 100) ");
  }

  TEST_CASE("coll: a file that finds the collection busy is still read (#1717)") {
    const std::string path = TestHelpers::WorkFile("yse_shared_stores_1717.txt");
    {
      std::ofstream file(path);
      file << "7, 70;\n8, 80;\n";
    }
    Patch patch;
    YSE::pHandle* const coll = patch.Heard(YSE::OBJ::G_COLL, "c");
    REQUIRE(patch.patcher.FileIO() != nullptr);
    const auto lock = patch.Locks()[6];
    Patch::Tell(coll, "read " + path);
    patch.patcher.FileIO()->WaitIdle();
    REQUIRE(lock->TryRead());
    patch.Render();
    CHECK(patch.out.Take().empty());
    lock->DoneReading();
    patch.patcher.FileIO()->WaitIdle();
    patch.Render();
    CHECK(patch.out.Take() == "d! ");
    Patch::Tell(coll, "8");
    CHECK(patch.out.Take() == "a80 ");
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
  }

  TEST_CASE("dict.serialize, dict.print: a busy dictionary is written and printed later "
            "(#1717)") {
    const std::string path = TestHelpers::WorkFile("yse_shared_stores_1717.json");
    Patch patch;
    YSE::pHandle* const serialize = patch.Make(YSE::OBJ::G_DICT_SERIALIZE, "e");
    YSE::pHandle* const print = patch.Make(YSE::OBJ::G_DICT_PRINT, "e");
    auto& printer = patch.In<YSE::PATCHER::gDictPrint>(print);
    REQUIRE(patch.patcher.FileIO() != nullptr);
    const auto lock = patch.Locks()[1];
    REQUIRE(lock->TryWrite());
    Patch::Tell(serialize, "write " + path);
    Patch::Tell(print, "");
    CHECK(printer.Posted() == 0);
    lock->DoneWriting();
    patch.Render();
    CHECK(printer.Posted() == 3); // {, a, }
    YSE::INTERNAL::RtLog().drain();
    patch.patcher.FileIO()->WaitIdle();
    std::string written;
    {
      std::ifstream file(path);
      CHECK(std::getline(file, written));
    }
    CHECK(written == R"({"a":61})");
    CHECK(patch.In<YSE::PATCHER::gDictSerialize>(serialize).Dropped() == 0);
    CHECK(printer.Dropped() == 0);
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
  }

  TEST_CASE("dict.join: what does not fit is counted once when the target is busy (#1717)") {
    constexpr int MANY = static_cast<int>(dictStore::MAX_ENTRIES);
    Patch patch;
    for (int i = 0; i < MANY; i++) {
      Patch::Tell(patch.owners[0], "set l" + std::to_string(i) + " 1");
      Patch::Tell(patch.owners[1], "set r" + std::to_string(i) + " 1");
    }
    YSE::pHandle* const join = patch.Heard(YSE::OBJ::G_DICT_JOIN, "d e t");
    auto& joins = patch.In<YSE::PATCHER::gDictJoin>(join);
    Patch::Tell(join, "");
    const std::uint64_t refused = joins.Dropped();
    CHECK(refused > 0);
    const auto lock = patch.Locks()[2];
    REQUIRE(lock->TryWrite());
    Patch::Tell(join, "");
    patch.Render();
    lock->DoneWriting();
    patch.Render();
    CHECK(joins.Dropped() == 2 * refused);
    CHECK(patch.out.Take() == "a(dictionary t) a(dictionary t) ");
  }

  TEST_CASE("dict.pack: more than can wait in the dictionary comes again (#1717)") {
    // Six values of 250 characters. The reference is not sent before they are there.
    const std::string text(250, 'x');
    Patch patch;
    YSE::pHandle* const pack = patch.Heard(YSE::OBJ::G_DICT_PACK, "d a b c e f g");
    for (int i = 1; i < 6; i++)
      Patch::Tell(pack, text, i);
    const auto lock = patch.Locks()[0];
    REQUIRE(lock->TryWrite());
    Patch::Tell(pack, text);
    CHECK(patch.out.Take().empty());
    lock->DoneWriting();
    patch.Render();
    CHECK(patch.out.Take() == "a(dictionary d) ");
    auto& packs = patch.In<YSE::PATCHER::gDictPack>(pack);
    CHECK(packs.Lookup("a") == text);
    CHECK(packs.Lookup("g") == text);
    CHECK(packs.Dropped() == 0);
  }

  TEST_CASE("array.push: in a voice a message that waited is still that of its own cause "
            "(#1717)") {
    // What the patch has done and passed on to its voices (pObject::LeavesToSource).
    const YSE::PATCHER::messageCause passedOn{1, 2};
    Patch patch;
    YSE::pHandle* const push = patch.Heard(YSE::OBJ::G_ARRAY_PUSH, "x");
    auto& pushes = patch.In<YSE::PATCHER::gArrayPush>(push);
    pushes.EnterVoiceCopy();
    const auto lock = patch.Locks()[4];
    REQUIRE(lock->TryWrite());
    Patch::Tell(push, "7");
    lock->DoneWriting();
    {
      // It has the one of the note carried out.
      const voiceSource::causing by(passedOn);
      Patch::Tell(push, "8");
    }
    std::string state;
    CHECK(patch.owners[4]->GetState(state));
    CHECK(state.find('7') != std::string::npos);
    CHECK(state.find('8') == std::string::npos);
    CHECK(pushes.Dropped() == 0);
  }

  // ─── two threads ──────────────────────────────────────────────────────────

  TEST_CASE("shared stores: every message has its effect when two objects meet (#1717)") {
    constexpr int ROUNDS = 1000;
    const std::vector<std::pair<Asked, Asked>> pairs = {
        {{YSE::OBJ::G_DICT, "d", "set a 1"}, {YSE::OBJ::G_DICT_UNPACK, "d a b"}},
        {{YSE::OBJ::G_DICT, "d", "set a 1"}, {YSE::OBJ::G_DICT_ITER, "d"}},
        {{YSE::OBJ::G_DICT, "d", "set a 1"}, {YSE::OBJ::G_DICT, "d", "set b 2"}},
        {{YSE::OBJ::G_DICT, "d", "clear"}, {YSE::OBJ::G_DICT_JOIN, "d e t"}},
        {{YSE::OBJ::G_DICT_UNPACK, "d a b"}, {YSE::OBJ::G_DICT_ITER, "d"}},
        {{YSE::OBJ::G_DICT_PACK, "d a b", "7"}, {YSE::OBJ::G_DICT_UNPACK, "d a b"}},
        {{YSE::OBJ::G_DICT_PACK, "d a b", "7"}, {YSE::OBJ::G_DICT_SLICE, "d t r s"}},
        {{YSE::OBJ::G_ARRAY, "x", "set 1 5"}, {YSE::OBJ::G_ARRAY_ITER, "x"}},
        {{YSE::OBJ::G_ARRAY_ITER, "x"}, {YSE::OBJ::G_ARRAY_GROUP, "x"}},
        {{YSE::OBJ::G_ARRAY_PUSH, "x", "5"}, {YSE::OBJ::G_ARRAY_POP, "x"}},
        {{YSE::OBJ::G_ARRAY_SORT, "x"}, {YSE::OBJ::G_ARRAY_CONCAT, "x y"}},
        {{YSE::OBJ::G_COLL, "c", "store one 5"}, {YSE::OBJ::G_COLL, "c", "one"}},
        {{YSE::OBJ::G_COLL, "c", "remove 1"}, {YSE::OBJ::G_COLL, "c", "length"}},
        {{YSE::OBJ::G_VALUE, "v", "5 6"}, {YSE::OBJ::G_VALUE, "v"}},
    };
    for (const auto& [one, two] : pairs) {
      CAPTURE(std::string(one.type));
      CAPTURE(std::string(two.type));
      Log heard{OUTLETS};
      YSE::pHandle heardHandle{&heard};
      Patch patch;
      YSE::pHandle* const first = patch.Heard(one.type, one.args);
      YSE::pHandle* const second = patch.Make(two.type, two.args);
      for (int i = 0; i < second->GetOutputs() && i < OUTLETS; i++)
        patch.patcher.Connect(second, i, &heardHandle, i);
      const auto result = [&] {
        patch.Settled();
        std::string all = patch.out.Take();
        all += "| " + heard.Take();
        return all + patch.Contents();
      };
      std::vector<std::string> right;
      for (const bool turned : {false, true}) {
        patch.Fill();
        result();
        if (!turned) Patch::Tell(first, one.message);
        Patch::Tell(second, two.message);
        if (turned) Patch::Tell(first, one.message);
        right.push_back(result());
      }
      TestHelpers::Together together([&] { Patch::Tell(first, one.message); });
      int wrong = 0;
      std::string example;
      for (int round = 0; round < ROUNDS; round++) {
        patch.Fill();
        together(round % 256, [&] { Patch::Tell(second, two.message); });
        const std::string came = result();
        if (came == right[0] || came == right[1]) continue;
        wrong++;
        example = came;
      }
      CAPTURE(right[0]);
      CAPTURE(right[1]);
      CAPTURE(example);
      CHECK(wrong == 0);
    }
  }

  TEST_CASE("shared stores: nothing is lost between threads that go on and on (#1717)") {
    constexpr int MESSAGES = 20000;
    Counter unpacked;
    Counter walked;
    Counter popped;
    YSE::pHandle unpackedHandle{&unpacked};
    YSE::pHandle walkedHandle{&walked};
    YSE::pHandle poppedHandle{&popped};
    Patch patch;
    YSE::pHandle* const unpack = patch.Make(YSE::OBJ::G_DICT_UNPACK, "d a");
    patch.patcher.Connect(unpack, 0, &unpackedHandle, 0);
    YSE::pHandle* const iter = patch.Make(YSE::OBJ::G_DICT_ITER, "d");
    patch.patcher.Connect(iter, 1, &walkedHandle, 0);
    YSE::pHandle* const push = patch.Make(YSE::OBJ::G_ARRAY_PUSH, "y");
    YSE::pHandle* const pop = patch.Make(YSE::OBJ::G_ARRAY_POP, "y");
    patch.patcher.Connect(pop, 0, &poppedHandle, 0); // an element
    patch.patcher.Connect(pop, 1, &poppedHandle, 0); // there was none
    // No more than this in line, as only so many can wait.
    const auto inLine = [](const Counter& counter, int sent) {
      while (sent - counter.count > 50)
        std::this_thread::yield();
    };
    std::atomic<int> running{3};
    std::vector<std::thread> threads;
    threads.emplace_back([&] {
      for (int i = 1; i <= MESSAGES; i++) {
        Patch::Tell(patch.owners[0], "set a " + std::to_string(i));
        Patch::Tell(unpack, "");
        inLine(unpacked, i);
      }
      running--;
    });
    threads.emplace_back([&] {
      for (int i = 1; i <= MESSAGES; i++) {
        Patch::Tell(iter, "");
        inLine(walked, i);
      }
      running--;
    });
    threads.emplace_back([&] {
      for (int i = 1; i <= MESSAGES; i++) {
        Patch::Tell(push, "5");
        Patch::Tell(pop, "");
        inLine(popped, i);
      }
      running--;
    });
    while (running > 0) {
      Patch::Tell(patch.owners[0], "getsize");
      Patch::Tell(patch.owners[5], "getsize");
      patch.Render();
    }
    for (std::thread& thread : threads)
      thread.join();
    patch.Settled();
    CHECK(unpacked.count == MESSAGES);
    CHECK(walked.count == MESSAGES);
    CHECK(popped.count == MESSAGES);
    CHECK(patch.In<YSE::PATCHER::gDict>(patch.owners[0]).Lookup("a") == std::to_string(MESSAGES));
    for (const auto& lock : patch.Locks())
      CHECK(lock->Free());
  }

  // ─── real-time discipline ─────────────────────────────────────────────────

  TEST_CASE("shared stores: to wait and to come again allocates nothing (#1717)") {
    if (!TestHelpers::probeCountsAllocations()) return;
    REQUIRE(TestHelpers::probeSeesStringAllocations());
    for (const Asked& asked : Everything()) {
      CAPTURE(std::string(asked.type));
      CAPTURE(asked.message);
      Patch patch;
      YSE::pHandle* const object = patch.Make(asked.type, asked.args);
      YSE::PATCHER::inlet* const in = patch.In<YSE::PATCHER::pObject>(object).GetInlet(asked.inlet);
      const auto tell = [&] {
        asked.message.empty() ? in->SetBang(YSE::T_GUI) : in->SetList(asked.message, YSE::T_GUI);
      };
      const auto locks = patch.Locks();
      tell();
      patch.Render();
      int allocated = -1;
      {
        const TestHelpers::ProbeScope probe;
        for (const auto& lock : locks)
          (void)lock->TryWrite();
        tell();
        patch.Render();
        tell();
        for (const auto& lock : locks)
          lock->DoneWriting();
        patch.Render();
        allocated = TestHelpers::g_alloc_count.load();
      }
      CHECK(allocated == 0);
      CHECK_FALSE(patch.patcher.MayHaveResults(false));
    }
  }

} // TEST_SUITE
