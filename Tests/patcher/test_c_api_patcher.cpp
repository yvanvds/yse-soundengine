// C-API boundary tests for YseEngine/c_api/yse_patcher.cpp (issue #568, the
// follow-up half of #417 / epic #420).
//
// The registry-metadata half of this TU already has a suite
// (Tests/patcher/test_c_api_metadata.cpp, issue #105) and is not repeated here.
// What had no C-level coverage was the graph half: object create / delete /
// connect / disconnect, the JSON dump + parse round-trip, the PassBang /
// PassData value path, and the whole pHandle accessor surface — that is what
// this file adds.
//
// Two contracts get the most attention because they are what a binding breaks
// on silently:
//
//   * The snprintf-style string convention shared by every yse_phandle_get_*
//     and yse_patcher_dump_json: the return value is always the FULL length,
//     the buffer is always NUL-terminated, and a NULL buffer or cap == 0 is a
//     size query. A NULL handle clears the caller's buffer and returns 0.
//   * NULL-handle safety on every entry point, including the pairs where only
//     one of two handles is NULL.
//
// The graph surface needs no audio hardware. The suite's shared offline engine
// is brought up anyway because the gReceive value path routes through the
// patcher bus, so everything here runs on headless CI.

#include <doctest/doctest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "support/capilowcov_offline.hpp"
#include "support/device_block.hpp"
#include "support/guarded_bytes.hpp"
#include "support/pool_blocker.hpp"
#include "support/scoped_cwd.hpp"
#include "support/temp_root.hpp"
#include "support/timer_pacing.hpp"
#include "support/work_file.hpp"

// Engine-side only for #953's test: a C++ oscHandler that throws, installed on
// the engine patcher behind a C handle. No C host can write one.
#include "c_api/yse_c_internal.hpp"
#include "internal/namedBus.h"
#include "patcher/io/fileScheduler.h"
#include "patcher/patcher.hpp"
#include "patcher/patcherImplementation.h"

#include "yse_c/yse_bus.h"
#include "yse_c/yse_channel.h"
#include "yse_c/yse_common.h"
#include "yse_c/yse_dsp_modules.h"
#include "yse_c/yse_dsp_sample_buffer.h"
#include "yse_c/yse_enums.h"
#include "yse_c/yse_patcher.h"
#include "yse_c/yse_sound.h"
#include "yse_c/yse_system.h"

namespace {

  // Patcher object type names, as the flat C ABI sees them (the engine's
  // YSE::OBJ:: constants are C++ and deliberately not used here — a binding
  // only ever has the strings).
  constexpr const char* kSine = "~sine";
  constexpr const char* kMultiply = ".*";
  constexpr const char* kReceive = ".r";
  constexpr const char* kInt = ".i";
  // Subpatchers (issue #545): the façade and its two boundary objects.
  constexpr const char* kPatcher = "patcher";
  constexpr const char* kInlet = ".inlet";
  constexpr const char* kOutlet = ".outlet";
  constexpr const char* kAdd = ".+";
  // The bang chain of issue #626: a button, the metronome its bang has to
  // start, and a counter turning each emitted bang into a number the .i sink
  // holds — so the whole flow is readable back over this same ABI.
  constexpr const char* kButton = ".b";
  constexpr const char* kMetro = ".metro";
  constexpr const char* kCounter = ".counter";
  // Multi-cell GUI controls (issue #551) and the signal-rate subpatcher
  // boundary (issue #764), both reached through the ABI by #913.
  constexpr const char* kRSlider = ".rslider";
  constexpr const char* kMultiSlider = ".multislider";
  constexpr const char* kMatrixCtrl = ".matrixctrl";
  constexpr const char* kSigInlet = "~inlet";
  constexpr const char* kSigOutlet = "~outlet";
  // A structural re-parse target (issue #968): its argument is its outlet
  // count, so a set_params rebuilds it rather than patching it in place.
  constexpr const char* kGate = ".gate";
  // The preset bank (issue #1229): read-only GUI cells, active slot first and
  // then one occupancy flag per slot.
  constexpr const char* kPreset = ".preset";
  constexpr const char* kXYSlider = ".xyslider";
  // One object's saved state (issue #1350): a collection whose contents are
  // its state.
  constexpr const char* kColl = ".coll";

  // Read a snprintf-convention getter into a std::string, using the two-call
  // size-then-fill pattern a binding would use.
  template <typename Fn> std::string readString(Fn&& get) {
    const size_t need = get(nullptr, size_t{0});
    std::vector<char> buf(need + 1, '\0');
    get(buf.data(), buf.size());
    return std::string(buf.data());
  }

  // Every cell of a GUI control as a number, read one at a time through
  // yse_phandle_get_gui_value_at up to the count the ABI reports — the loop a
  // host repainting a structured control runs. Cells render as the engine's
  // float text ("30." and the like), so they are compared as numbers.
  std::vector<float> readCells(YsePHandle* h) {
    std::vector<float> out;
    const unsigned int count = yse_phandle_get_gui_value_count(h);
    for (unsigned int i = 0; i < count; ++i) {
      const std::string cell = readString(
          [h, i](char* b, size_t c) { return yse_phandle_get_gui_value_at(h, i, b, c); });
      out.push_back(std::strtof(cell.c_str(), nullptr));
    }
    return out;
  }

  // The whole-state read split on spaces, for comparing against the cells.
  std::vector<float> readWhole(YsePHandle* h) {
    const std::string whole =
        readString([h](char* b, size_t c) { return yse_phandle_get_gui_value(h, b, c); });
    std::vector<float> out;
    const char* cursor = whole.c_str();
    for (;;) {
      char* end = nullptr;
      const float v = std::strtof(cursor, &end);
      if (end == cursor) break;
      out.push_back(v);
      cursor = end;
    }
    return out;
  }

  // ─── send-callback recorders (issue #907)──────────────────────────────────

  struct SendMsg {
    std::string address;
    YseOutType kind;
    int i;
    float f;
    bool hasS;
    std::string s;
  };

  // Copies each delivery out and frees it the documented way — one
  // yse_patcher_free_message on the address, which releases `s` too.
  struct SendLog {
    std::mutex mtx;
    std::vector<SendMsg> msgs;

    static void YSE_C_CALLBACK record(void* ud, char* address, YseOutType kind, int i, float f,
                                      char* s) {
      auto* self = static_cast<SendLog*>(ud);
      SendMsg m{address != nullptr ? address : "", kind, i, f, s != nullptr, s != nullptr ? s : ""};
      yse_patcher_free_message(address);
      const std::lock_guard<std::mutex> lk(self->mtx);
      self->msgs.push_back(std::move(m));
    }

    std::vector<SendMsg> take() {
      const std::lock_guard<std::mutex> lk(mtx);
      std::vector<SendMsg> out;
      out.swap(msgs);
      return out;
    }
  };

  // Two distinct callbacks, each of which knows the tag its own user_data must
  // carry: a call that pairs one install's function with another's user_data
  // shows up as a mismatch.
  struct PairCheck {
    YsePatcherSendCallback cb;
    char tag;
    std::thread::id host{};
    std::atomic<int> calls{0};
    std::atomic<int> offHost{0};
    std::atomic<int> mismatched{0};

    static void check(void* ud, char* address, char expected) {
      auto* self = static_cast<PairCheck*>(ud);
      if (self->tag != expected) self->mismatched.fetch_add(1);
      self->calls.fetch_add(1);
      if (std::this_thread::get_id() != self->host) self->offHost.fetch_add(1);
      yse_patcher_free_message(address);
    }
    static void YSE_C_CALLBACK recordA(void* ud, char* address, YseOutType, int, float, char*) {
      check(ud, address, 'A');
    }
    static void YSE_C_CALLBACK recordB(void* ud, char* address, YseOutType, int, float, char*) {
      check(ud, address, 'B');
    }
  };

  // ─── render-path send recorder (issue #1353) ───────────────────────────────

  // Records every delivery with the thread it came on. A message to `holdAt`
  // parks the calling thread until release(), so a test can keep the engine's
  // drain busy while the patch goes on sending.
  struct RenderLog {
    std::mutex mtx;
    std::vector<SendMsg> msgs;
    std::vector<std::thread::id> threads;
    std::string holdAt;
    std::atomic<bool> holding{false};
    std::atomic<bool> released{false};

    static void YSE_C_CALLBACK record(void* ud, char* address, YseOutType kind, int i, float f,
                                      char* s) {
      auto* self = static_cast<RenderLog*>(ud);
      SendMsg m{address != nullptr ? address : "", kind, i, f, s != nullptr, s != nullptr ? s : ""};
      yse_patcher_free_message(address);
      const bool hold = !self->holdAt.empty() && m.address == self->holdAt;
      {
        const std::lock_guard<std::mutex> lk(self->mtx);
        self->msgs.push_back(std::move(m));
        self->threads.push_back(std::this_thread::get_id());
      }
      if (hold) {
        self->holding.store(true);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!self->released.load() && std::chrono::steady_clock::now() < deadline)
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    }

    std::size_t count() {
      const std::lock_guard<std::mutex> lk(mtx);
      return msgs.size();
    }
    // Pump the offline engine until n messages have arrived, bounded: the
    // drain runs on the engine's background thread.
    bool waitFor(std::size_t n) {
      for (int i = 0; i < 500 && count() < n; ++i)
        capilowcov::pump(1);
      return count() >= n;
    }
  };

  // ─── path-resolver hosts (issue #1255) ─────────────────────────────────────

  // One request as the callback delivered it, copied out before the strings are
  // freed the documented way: one yse_patcher_free_message on the name.
  struct PathAsk {
    YsePatcher* patcher;
    unsigned int id;
    std::string name;
    YsePathAccess access;
    std::string objectType;
    unsigned int objectId;
  };

  // An asynchronous host — what the Dart wrapper is: the callback only writes
  // the request down, and the test thread answers it later.
  struct AsyncHost {
    std::mutex mtx;
    std::vector<PathAsk> asks;

    static void YSE_C_CALLBACK record(void* ud, YsePatcher* p, unsigned int id, char* name,
                                      YsePathAccess access, char* objectType,
                                      unsigned int objectId) {
      auto* self = static_cast<AsyncHost*>(ud);
      PathAsk a{p, id, name, access, objectType, objectId};
      yse_patcher_free_message(name);
      const std::lock_guard<std::mutex> lk(self->mtx);
      self->asks.push_back(std::move(a));
    }

    std::size_t count() {
      const std::lock_guard<std::mutex> lk(mtx);
      return asks.size();
    }
    PathAsk last() {
      const std::lock_guard<std::mutex> lk(mtx);
      return asks.back();
    }
    // Pump the offline engine until the n-th request has arrived. The request
    // is posted from the background file thread, so it is waited for, bounded.
    bool waitFor(std::size_t n) {
      for (int i = 0; i < 500 && count() < n; ++i)
        capilowcov::pump(1);
      return count() >= n;
    }
  };

  // A synchronous host — a C/C++ one: it answers from inside the callback,
  // mapping every name into its own folder.
  struct SyncHost {
    std::string folder;
    std::atomic<int> calls{0};
    static void YSE_C_CALLBACK answer(void* ud, YsePatcher*, unsigned int id, char* name,
                                      YsePathAccess, char*, unsigned int) {
      auto* self = static_cast<SyncHost*>(ud);
      const std::string path = (std::filesystem::path(self->folder) / name).string();
      yse_patcher_free_message(name);
      self->calls.fetch_add(1);
      CHECK(yse_patcher_resolve_reply(id, path.c_str()) == YSE_OK);
    }
  };

  std::string fileText(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  }

} // namespace

TEST_SUITE("capilowcov") {

  // ─── patcher lifecycle and graph editing ───────────────────────────────────

  TEST_CASE("c-api patcher: create / init / object count / clear / destroy") {
    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    yse_patcher_init(p, 2);
    CHECK(yse_patcher_objects(p) == 0u);

    YsePHandle* sine = yse_patcher_create_object(p, kSine, nullptr);
    REQUIRE(sine != nullptr);
    CHECK(yse_patcher_objects(p) == 1u);

    YsePHandle* mul = yse_patcher_create_object(p, kMultiply, "2");
    REQUIRE(mul != nullptr);
    CHECK(yse_patcher_objects(p) == 2u);

    // An unknown type is refused without disturbing the graph.
    CHECK(yse_patcher_create_object(p, "not_a_real_object", nullptr) == nullptr);
    CHECK(yse_patcher_objects(p) == 2u);

    yse_patcher_delete_object(p, sine);
    CHECK(yse_patcher_objects(p) == 1u);

    yse_patcher_clear(p);
    CHECK(yse_patcher_objects(p) == 0u);

    yse_patcher_destroy(p);
  }

  // ─── naming (issue #896) ───────────────────────────────────────────────────

  TEST_CASE("c-api patcher: set_name / get_name round-trip, refusal and auto-name restore "
            "(#896)") {
    auto getName = [](YsePatcher* p) {
      return readString([p](char* b, size_t c) { return yse_patcher_get_name(p, b, c); });
    };

    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);

    // Before init there is no auto-name yet; a name set now is stashed.
    CHECK(getName(p).empty());
    CHECK(yse_patcher_set_name(p, "capi896early") == YSE_OK);
    CHECK(getName(p) == "capi896early");
    yse_patcher_init(p, 2);
    CHECK(getName(p) == "capi896early");

    // "" restores the auto-name: the patcher_<N> form the engine assigned.
    CHECK(yse_patcher_set_name(p, "") == YSE_OK);
    const std::string autoName = getName(p);
    CHECK(autoName.rfind("patcher_", 0) == 0);
    CHECK(autoName.size() > std::strlen("patcher_"));

    CHECK(yse_patcher_set_name(p, "capi896") == YSE_OK);
    CHECK(getName(p) == "capi896");
    // NULL is "" — the same auto-name comes back, not a fresh one.
    CHECK(yse_patcher_set_name(p, nullptr) == YSE_OK);
    CHECK(getName(p) == autoName);

    // The name budget is 55 characters (issue #921): 55 is accepted, 56 is
    // refused through the C error channel and the current name is kept.
    const std::string longest(55, 'n');
    CHECK(yse_patcher_set_name(p, longest.c_str()) == YSE_OK);
    CHECK(getName(p) == longest);
    yse_clear_last_error();
    const std::string tooLong(56, 'n');
    CHECK(yse_patcher_set_name(p, tooLong.c_str()) == YSE_ERR_INVALID_ARGUMENT);
    CHECK(std::string(yse_last_error()).find("refused") != std::string::npos);
    CHECK(getName(p) == longest);
    yse_clear_last_error();

    // snprintf contract: full length returned, truncated buffer NUL-terminated.
    REQUIRE(yse_patcher_set_name(p, "capi896") == YSE_OK);
    char small[4] = {'x', 'x', 'x', 'x'};
    CHECK(yse_patcher_get_name(p, small, sizeof(small)) == std::strlen("capi896"));
    CHECK(std::string(small) == "cap");
    CHECK(yse_patcher_get_name(p, nullptr, 0) == std::strlen("capi896"));

    // NULL patcher: INVALID_HANDLE, and the getter clears the buffer.
    CHECK(yse_patcher_set_name(nullptr, "x") == YSE_ERR_INVALID_HANDLE);
    char buf[8] = {'x', 'x', 'x', 'x', 'x', 'x', 'x', '\0'};
    CHECK(yse_patcher_get_name(nullptr, buf, sizeof(buf)) == 0u);
    CHECK(buf[0] == '\0');
    CHECK(yse_patcher_get_name(nullptr, nullptr, 0) == 0u);

    yse_patcher_destroy(p);
  }

  TEST_CASE("c-api patcher: a name set over the C API scopes shared stores across patchers "
            "(#896)") {
    // The end-to-end reason for the entry point: two patchers a C host names
    // alike share their name-scoped stores, and un-naming one isolates it again.
    YsePatcher* a = yse_patcher_create();
    YsePatcher* b = yse_patcher_create();
    REQUIRE(a != nullptr);
    REQUIRE(b != nullptr);
    yse_patcher_init(a, 2);
    yse_patcher_init(b, 2);
    REQUIRE(yse_patcher_set_name(a, "capi896shared") == YSE_OK);

    YsePHandle* writer = yse_patcher_create_object(a, ".array", "steps");
    YsePHandle* reader = yse_patcher_create_object(b, ".array", "steps");
    YsePHandle* sink = yse_patcher_create_object(b, kInt, nullptr);
    REQUIRE(writer != nullptr);
    REQUIRE(reader != nullptr);
    REQUIRE(sink != nullptr);
    yse_patcher_connect(b, reader, 0, sink, 0);

    yse_phandle_set_list(writer, 0, "append 5");
    yse_phandle_set_list(writer, 0, "append 6");
    auto readerSize = [&] {
      yse_phandle_set_list(reader, 0, "getsize");
      return readString(
          [sink](char* s, size_t c) { return yse_phandle_get_gui_value(sink, s, c); });
    };

    // Still auto-named: b has an array of its own.
    CHECK(readerSize() == "0");

    // Named alike after the objects exist: the rename re-anchors the reader.
    REQUIRE(yse_patcher_set_name(b, "capi896shared") == YSE_OK);
    CHECK(readerSize() == "2");

    // Back to the auto-name: isolated again.
    REQUIRE(yse_patcher_set_name(b, nullptr) == YSE_OK);
    CHECK(readerSize() == "0");

    yse_patcher_destroy(b);
    yse_patcher_destroy(a);
  }

  TEST_CASE("c-api patcher: handles are retrievable by list index and by ID") {
    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    yse_patcher_init(p, 2);

    YsePHandle* sine = yse_patcher_create_object(p, kSine, nullptr);
    REQUIRE(sine != nullptr);
    // The first object in a fresh patcher is ID 0. This used to read `id != 0u`,
    // which only ever held because the ID came from a process-wide counter that
    // had already run past 0 by the time any test looked — exactly the property
    // issue #730 removed. What the case is actually about is the round trip:
    // the ID a handle reports finds that same handle again.
    const unsigned int id = yse_phandle_get_id(sine);
    CHECK(id == 0u);

    CHECK(yse_patcher_get_handle_from_id(p, id) == sine);
    CHECK(yse_patcher_get_handle_from_list(p, 0) == sine);

    // Out-of-range lookups answer with NULL rather than a stale handle.
    CHECK(yse_patcher_get_handle_from_id(p, id + 9999) == nullptr);
    CHECK(yse_patcher_get_handle_from_list(p, 99) == nullptr);

    yse_patcher_destroy(p);
  }

  TEST_CASE("c-api patcher: connect / disconnect are visible through the handle") {
    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    yse_patcher_init(p, 2);

    YsePHandle* sine = yse_patcher_create_object(p, kSine, nullptr);
    YsePHandle* mul = yse_patcher_create_object(p, kMultiply, "2");
    REQUIRE(sine != nullptr);
    REQUIRE(mul != nullptr);

    CHECK(yse_phandle_get_connections(sine, 0) == 0u);

    yse_patcher_connect(p, sine, 0, mul, 0);
    REQUIRE(yse_phandle_get_connections(sine, 0) == 1u);
    CHECK(yse_phandle_get_connection_target(sine, 0, 0) == yse_phandle_get_id(mul));
    CHECK(yse_phandle_get_connection_target_inlet(sine, 0, 0) == 0u);

    yse_patcher_disconnect(p, sine, 0, mul, 0);
    CHECK(yse_phandle_get_connections(sine, 0) == 0u);

    yse_patcher_destroy(p);
  }

  // Issue #1410: a host that checks cords before they reach the engine needs to
  // tell a link cord from an audio cord, and the reason for a refusal.
  TEST_CASE("c-api patcher: connect_ex answers why a cord was refused (#1410)") {
    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    yse_patcher_init(p, 1);

    YsePHandle* tapin = yse_patcher_create_object(p, "~tapin", "1000");
    YsePHandle* other = yse_patcher_create_object(p, "~tapin", "1000");
    YsePHandle* tapout = yse_patcher_create_object(p, "~tapout", "10");
    YsePHandle* a = yse_patcher_create_object(p, "~*", "0.5");
    YsePHandle* b = yse_patcher_create_object(p, "~*", "0.5");
    REQUIRE(tapin != nullptr);
    REQUIRE(other != nullptr);
    REQUIRE(tapout != nullptr);
    REQUIRE(a != nullptr);
    REQUIRE(b != nullptr);

    // The issue's repro: ~tapin into ~* is refused, and now says why.
    CHECK(yse_patcher_connect_ex(p, tapin, 0, a, 0) == YSE_CONNECT_LINK_TARGET);
    CHECK(yse_phandle_get_connections(tapin, 0) == 0u);
    CHECK(yse_patcher_connect_ex(p, tapin, 0, tapout, 0) == YSE_CONNECT_OK);
    CHECK(yse_patcher_connect_ex(p, tapin, 0, tapout, 0) == YSE_CONNECT_DUPLICATE);
    CHECK(yse_patcher_connect_ex(p, other, 0, tapout, 0) == YSE_CONNECT_LINK_OCCUPIED);
    CHECK(yse_patcher_connect_ex(p, a, 0, b, 0) == YSE_CONNECT_OK);
    CHECK(yse_patcher_connect_ex(p, b, 0, a, 0) == YSE_CONNECT_SIGNAL_LOOP);
    CHECK(yse_patcher_connect_ex(p, a, 3, b, 0) == YSE_CONNECT_INVALID_PIN);
    // The legal feedback path: ~tapout -> ~* -> ~tapin.
    CHECK(yse_patcher_connect_ex(p, tapout, 0, b, 1) == YSE_CONNECT_OK);
    CHECK(yse_patcher_connect_ex(p, b, 0, tapin, 0) == YSE_CONNECT_OK);

    CHECK(yse_patcher_connect_ex(nullptr, a, 0, b, 0) == YSE_CONNECT_INVALID_HANDLE);
    CHECK(yse_patcher_connect_ex(p, nullptr, 0, b, 0) == YSE_CONNECT_INVALID_HANDLE);
    CHECK(yse_patcher_connect_ex(p, a, 0, nullptr, 0) == YSE_CONNECT_INVALID_HANDLE);

    YsePatcher* q = yse_patcher_create();
    REQUIRE(q != nullptr);
    yse_patcher_init(q, 1);
    YsePHandle* foreign = yse_patcher_create_object(q, "~*", "1");
    REQUIRE(foreign != nullptr);
    CHECK(yse_patcher_connect_ex(p, a, 0, foreign, 0) == YSE_CONNECT_FOREIGN_HANDLE);

    // The link pins, live.
    CHECK(yse_phandle_output_data_type(tapin, 0) == YSE_OUT_BUFFER);
    CHECK(yse_phandle_is_link_output(tapin, 0) == 1);
    CHECK(yse_phandle_is_link_output(tapin, 1) == 0);
    CHECK(yse_phandle_is_link_output(tapout, 0) == 0);
    CHECK(yse_phandle_is_link_output(nullptr, 0) == 0);
    CHECK(yse_phandle_accepts_link_input(tapout, 0) == 1);
    CHECK(yse_phandle_accepts_link_input(tapout, 1) == 0);
    CHECK(yse_phandle_accepts_link_input(a, 0) == 0);
    CHECK(yse_phandle_accepts_link_input(nullptr, 0) == 0);

    yse_patcher_destroy(q);
    yse_patcher_destroy(p);
  }

  TEST_CASE("c-api patcher: parse_json_ex counts the saved cords it dropped (#1410)") {
    // A saved patch with a cord from ~tapin into ~* (as an older build could
    // not write, but a hand-edited file can): the cord does not come back.
    YsePatcher* src = yse_patcher_create();
    REQUIRE(src != nullptr);
    yse_patcher_init(src, 1);
    YsePHandle* tapin = yse_patcher_create_object(src, "~tapin", "1000");
    YsePHandle* tapout = yse_patcher_create_object(src, "~tapout", "10");
    REQUIRE(tapin != nullptr);
    REQUIRE(tapout != nullptr);
    REQUIRE(yse_patcher_connect_ex(src, tapin, 0, tapout, 0) == YSE_CONNECT_OK);
    const size_t len = yse_patcher_dump_json(src, nullptr, 0);
    std::string clean(len + 1, '\0');
    yse_patcher_dump_json(src, clean.data(), clean.size());
    clean.resize(len);
    yse_patcher_destroy(src);

    YsePatcher* dst = yse_patcher_create();
    REQUIRE(dst != nullptr);
    unsigned int dropped = 99;
    // Before init: a failure, and the count says nothing was loaded.
    CHECK(yse_patcher_parse_json_ex(dst, clean.c_str(), &dropped) == YSE_ERR_NOT_INITIALIZED);
    CHECK(dropped == 0u);
    yse_patcher_init(dst, 1);
    dropped = 99;
    CHECK(yse_patcher_parse_json_ex(dst, clean.c_str(), &dropped) == YSE_OK);
    CHECK(dropped == 0u);
    yse_patcher_clear(dst);

    // The same file with the link retargeted at ~tapout's right inlet.
    std::string bad = clean;
    const std::string inlet0 = "\"Inlet\": 0";
    const size_t at = bad.find(inlet0);
    REQUIRE(at != std::string::npos);
    bad.replace(at, inlet0.size(), "\"Inlet\": 1");
    dropped = 99;
    CHECK(yse_patcher_parse_json_ex(dst, bad.c_str(), &dropped) == YSE_OK);
    CHECK(dropped == 1u);
    CHECK(yse_patcher_objects(dst) == 2u);
    CHECK(yse_patcher_parse_json_ex(dst, bad.c_str(), nullptr) == YSE_OK);

    dropped = 99;
    CHECK(yse_patcher_parse_json_ex(nullptr, clean.c_str(), &dropped) == YSE_ERR_INVALID_HANDLE);
    CHECK(dropped == 0u);
    yse_patcher_destroy(dst);
  }

  // Issue #966 at the C boundary: a binding's editor thread reading the cords
  // while another thread edits the patch. The three queries read the outlet's
  // live wiring, which delete / create / connect rewrite on the editing thread;
  // they now read it under the patcher mutex, so TSan and ASan stay quiet and
  // the answers are always either a real edge or the documented sentinels.
  TEST_CASE("c-api patcher: connection queries race no edit on another thread (#966)") {
    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    yse_patcher_init(p, 2);

    YsePHandle* from = yse_patcher_create_object(p, kInt, nullptr);
    REQUIRE(from != nullptr);
    constexpr int kChurned = 4;
    std::vector<YsePHandle*> churned;
    churned.reserve(kChurned);
    auto wireNew = [&] {
      YsePHandle* h = yse_patcher_create_object(p, kInt, nullptr);
      yse_patcher_connect(p, from, 0, h, 0);
      return h;
    };
    for (int i = 0; i < kChurned; i++)
      churned.push_back(wireNew());

    std::atomic<bool> stop{false};
    std::atomic<unsigned int> reads{0};
    std::atomic<unsigned int> wrong{0};
    std::thread reader([&] {
      while (!stop.load(std::memory_order_relaxed)) {
        const unsigned int count = yse_phandle_get_connections(from, 0);
        if (count > static_cast<unsigned int>(kChurned)) wrong.fetch_add(1);
        for (unsigned int i = 0; i <= count; i++) {
          const unsigned int inlet = yse_phandle_get_connection_target_inlet(from, 0, i);
          if (inlet != 0u && inlet != YSE_PATCHER_INLET_NONE) wrong.fetch_add(1);
          (void)yse_phandle_get_connection_target(from, 0, i);
        }
        reads.fetch_add(1, std::memory_order_relaxed);
      }
    });
    // The churn starts once the reader has read: it reads at least once,
    // however the threads are scheduled (#1293).
    while (reads.load(std::memory_order_relaxed) == 0u)
      std::this_thread::yield();

    for (int round = 0; round < 150; round++) {
      for (int i = 0; i < kChurned; i++) {
        yse_patcher_delete_object(p, churned[i]);
        churned[i] = wireNew();
      }
    }

    stop.store(true, std::memory_order_relaxed);
    reader.join();

    CHECK(reads.load() > 0u);
    CHECK(wrong.load() == 0u);
    REQUIRE(yse_phandle_get_connections(from, 0) == static_cast<unsigned int>(kChurned));
    for (unsigned int i = 0; i < static_cast<unsigned int>(kChurned); i++)
      CHECK(yse_phandle_get_connection_target(from, 0, i) == yse_phandle_get_id(churned[i]));

    yse_patcher_destroy(p);
  }

  // Issue #968 at the C boundary: a binding's GUI thread polling a handle while
  // another thread re-parses the same object into a different shape. Every
  // yse_phandle_* getter read the handle's object pointer unlocked, and the
  // structural yse_phandle_set_params writes it (TSan: data race on
  // `pHandle::object`). The getters now pin the patcher and load the pointer
  // atomically, or read it under the patcher mutex.
  TEST_CASE("c-api patcher: handle getters race no structural set_params (#968)") {
    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    yse_patcher_init(p, 2);

    YsePHandle* gate = yse_patcher_create_object(p, kGate, "2");
    YsePHandle* sink = yse_patcher_create_object(p, kInt, nullptr);
    REQUIRE(gate != nullptr);
    REQUIRE(sink != nullptr);
    yse_patcher_connect(p, gate, 0, sink, 0);

    std::atomic<bool> stop{false};
    std::atomic<unsigned int> reads{0};
    std::atomic<unsigned int> wrong{0};
    std::thread reader([&] {
      char buf[64];
      while (!stop.load(std::memory_order_relaxed)) {
        const int outs = yse_phandle_get_outputs(gate);
        if (outs != 2 && outs != 5) wrong.fetch_add(1);
        if (yse_phandle_get_inputs(gate) != 2) wrong.fetch_add(1);
        (void)yse_phandle_get_type(gate, buf, sizeof(buf));
        if (std::string(buf) != kGate) wrong.fetch_add(1);
        (void)yse_phandle_get_name(gate, buf, sizeof(buf));
        (void)yse_phandle_get_params(gate, buf, sizeof(buf));
        (void)yse_phandle_get_gui_property(gate, "x", buf, sizeof(buf));
        (void)yse_phandle_get_gui_value(gate, buf, sizeof(buf));
        (void)yse_phandle_get_id(gate);
        (void)yse_phandle_output_data_type(gate, 0);
        if (yse_phandle_get_connections(gate, 0) != 1u) wrong.fetch_add(1);
        reads.fetch_add(1, std::memory_order_relaxed);
      }
    });
    // The edits start once the reader has read: it reads at least once,
    // however the threads are scheduled (#1293).
    while (reads.load(std::memory_order_relaxed) == 0u)
      std::this_thread::yield();

    for (int round = 0; round < 200; round++)
      yse_phandle_set_params(gate, round % 2 == 0 ? "5" : "2");

    stop.store(true, std::memory_order_relaxed);
    reader.join();

    CHECK(reads.load() > 0u);
    CHECK(wrong.load() == 0u);
    CHECK(yse_phandle_get_outputs(gate) == 2);

    yse_patcher_destroy(p);
  }

  TEST_CASE("c-api patcher: connect / disconnect refuse another patcher's handles (#934)") {
    YsePatcher* p = yse_patcher_create();
    YsePatcher* q = yse_patcher_create();
    REQUIRE(p != nullptr);
    REQUIRE(q != nullptr);
    yse_patcher_init(p, 2);
    yse_patcher_init(q, 2);

    YsePHandle* sine = yse_patcher_create_object(p, kSine, nullptr);
    YsePHandle* mul = yse_patcher_create_object(p, kMultiply, "2");
    YsePHandle* foreign = yse_patcher_create_object(q, kMultiply, "2");
    REQUIRE(sine != nullptr);
    REQUIRE(mul != nullptr);
    REQUIRE(foreign != nullptr);

    yse_patcher_connect(p, sine, 0, foreign, 0);
    CHECK(yse_phandle_get_connections(sine, 0) == 0u);
    yse_patcher_connect(q, sine, 0, mul, 0);
    CHECK(yse_phandle_get_connections(sine, 0) == 0u);

    yse_patcher_connect(p, sine, 0, mul, 0);
    REQUIRE(yse_phandle_get_connections(sine, 0) == 1u);
    yse_patcher_disconnect(q, sine, 0, mul, 0);
    CHECK(yse_phandle_get_connections(sine, 0) == 1u);

    yse_patcher_destroy(q);
    yse_patcher_destroy(p);
  }

  TEST_CASE("c-api phandle: object-ID queries answer NONE, not 0, when there is no object") {
    // Issue #732. Object IDs are per-patcher and start at 0 since #730, so the
    // first object in every patch owns ID 0 — the value the blanket
    // "0 on NULL" convention used to hand back for a NULL handle and for an
    // out-of-range query. Both now answer YSE_PATCHER_ID_NONE, so a binding can
    // tell "object 0" from "no object".
    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    yse_patcher_init(p, 2);

    // mul is created first, so it is the object that owns ID 0 and the edge
    // below is an ordinary connection whose target ID is 0.
    YsePHandle* mul = yse_patcher_create_object(p, kMultiply, "2");
    YsePHandle* sine = yse_patcher_create_object(p, kSine, nullptr);
    REQUIRE(mul != nullptr);
    REQUIRE(sine != nullptr);
    REQUIRE(yse_phandle_get_id(mul) == 0u);

    CHECK(yse_phandle_get_id(nullptr) == YSE_PATCHER_ID_NONE);
    CHECK(yse_phandle_get_id(mul) != yse_phandle_get_id(nullptr));
    // The sentinel is never a real object, so looking it up finds nothing.
    CHECK(yse_patcher_get_handle_from_id(p, YSE_PATCHER_ID_NONE) == nullptr);

    yse_patcher_connect(p, sine, 0, mul, 0);
    REQUIRE(yse_phandle_get_connections(sine, 0) == 1u);

    // A genuine edge pointing at object 0 still reports 0 ...
    CHECK(yse_phandle_get_connection_target(sine, 0, 0) == 0u);
    // ... while every query that cannot name an object says so.
    CHECK(yse_phandle_get_connection_target(nullptr, 0, 0) == YSE_PATCHER_ID_NONE);
    CHECK(yse_phandle_get_connection_target(sine, 0, 1) == YSE_PATCHER_ID_NONE);
    CHECK(yse_phandle_get_connection_target(sine, 99, 0) == YSE_PATCHER_ID_NONE);

    // Issue #737: the other two edge queries pass the caller's outlet number
    // straight to the engine, which used to index outputs[] with it unchecked.
    // They now answer instead of reading past the end.
    CHECK(yse_phandle_get_connections(sine, 99) == 0u);
    CHECK(yse_phandle_get_connection_target_inlet(sine, 99, 0) == YSE_PATCHER_INLET_NONE);

    yse_patcher_destroy(p);
  }

  TEST_CASE(
      "c-api phandle: an inlet query answers INLET_NONE, not inlet 0, when there is no edge") {
    // Issue #736, the inlet-side twin of #732. Inlet 0 is the leftmost inlet
    // and the one most edges in a patch arrive at, so the blanket "0 on NULL"
    // convention made the commonest real answer indistinguishable from every
    // kind of failure. YSE_PATCHER_INLET_NONE is now the failure answer.
    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    yse_patcher_init(p, 2);

    YsePHandle* sine = yse_patcher_create_object(p, kSine, nullptr);
    YsePHandle* mul = yse_patcher_create_object(p, kMultiply, "2");
    REQUIRE(sine != nullptr);
    REQUIRE(mul != nullptr);
    REQUIRE(yse_phandle_get_inputs(mul) == 2);

    // Two edges off the same outlet, landing on inlet 0 and inlet 1.
    yse_patcher_connect(p, sine, 0, mul, 0);
    yse_patcher_connect(p, sine, 0, mul, 1);
    REQUIRE(yse_phandle_get_connections(sine, 0) == 2u);

    // A genuine edge into the leftmost inlet still reports 0 ...
    const unsigned int inlet0 = yse_phandle_get_connection_target_inlet(sine, 0, 0);
    CHECK(inlet0 == 0u);
    CHECK(yse_phandle_get_connection_target_inlet(sine, 0, 1) == 1u);

    // ... while every query that cannot name an inlet says so, and says
    // something the real inlet 0 above can never be. That distinctness is the
    // issue: before the fix all four of these were 0.
    CHECK(yse_phandle_get_connection_target_inlet(nullptr, 0, 0) == YSE_PATCHER_INLET_NONE);
    CHECK(yse_phandle_get_connection_target_inlet(sine, 0, 2) == YSE_PATCHER_INLET_NONE);
    CHECK(yse_phandle_get_connection_target_inlet(sine, 99, 0) == YSE_PATCHER_INLET_NONE);
    CHECK(yse_phandle_get_connection_target_inlet(nullptr, 0, 0) != inlet0);
    CHECK(yse_phandle_get_connection_target_inlet(sine, 0, 2) != inlet0);
    CHECK(yse_phandle_get_connection_target_inlet(sine, 99, 0) != inlet0);

    // The inlet sentinel carries the ID sentinel's number on purpose — it is
    // the one value neither an inlet index nor an object ID can reach — but it
    // is published under a name of its own so a binding does not compare an
    // inlet against an object-ID constant.
    CHECK(YSE_PATCHER_INLET_NONE == YSE_PATCHER_ID_NONE);

    yse_patcher_destroy(p);
  }

  TEST_CASE("c-api patcher: is_valid_object mirrors the registry") {
    CHECK(yse_patcher_is_valid_object(kSine) == 1);
    CHECK(yse_patcher_is_valid_object(kMultiply) == 1);
    CHECK(yse_patcher_is_valid_object("not_a_real_object") == 0);
    CHECK(yse_patcher_is_valid_object(nullptr) == 0);
  }

  // ─── JSON round-trip ───────────────────────────────────────────────────────

  TEST_CASE("c-api patcher: dump_json follows the snprintf convention") {
    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    yse_patcher_init(p, 2);
    REQUIRE(yse_patcher_create_object(p, kSine, nullptr) != nullptr);

    // Size query: NULL buffer, and cap == 0 with a real buffer.
    const size_t need = yse_patcher_dump_json(p, nullptr, 0);
    CHECK(need > 0u);
    char one = 'x';
    CHECK(yse_patcher_dump_json(p, &one, 0) == need);
    CHECK(one == 'x'); // cap == 0 must not write

    // Exact fit: need + 1 bytes hold the string plus its terminator.
    std::vector<char> exact(need + 1, '\1');
    CHECK(yse_patcher_dump_json(p, exact.data(), exact.size()) == need);
    CHECK(std::strlen(exact.data()) == need);

    // Truncation still returns the full length and still NUL-terminates.
    char small[8];
    std::memset(small, '\1', sizeof(small));
    CHECK(yse_patcher_dump_json(p, small, sizeof(small)) == need);
    CHECK(std::strlen(small) == sizeof(small) - 1);

    // NULL handle clears the buffer and reports nothing to copy.
    char scratch[4] = {'a', 'b', 'c', '\0'};
    CHECK(yse_patcher_dump_json(nullptr, scratch, sizeof(scratch)) == 0u);
    CHECK(scratch[0] == '\0');
    CHECK(yse_patcher_dump_json(nullptr, nullptr, 0) == 0u);

    yse_patcher_destroy(p);
  }

  TEST_CASE("c-api patcher: parse_json restores a dumped graph") {
    YsePatcher* src = yse_patcher_create();
    REQUIRE(src != nullptr);
    yse_patcher_init(src, 2);
    YsePHandle* sine = yse_patcher_create_object(src, kSine, nullptr);
    YsePHandle* mul = yse_patcher_create_object(src, kMultiply, "2");
    REQUIRE(sine != nullptr);
    REQUIRE(mul != nullptr);
    yse_patcher_connect(src, sine, 0, mul, 0);

    const std::string json =
        readString([src](char* b, size_t c) { return yse_patcher_dump_json(src, b, c); });
    REQUIRE(!json.empty());

    YsePatcher* dst = yse_patcher_create();
    REQUIRE(dst != nullptr);

    // Before init there is nothing to load into: refused, not a silent success
    // (issue #910).
    yse_clear_last_error();
    CHECK(yse_patcher_parse_json(dst, json.c_str()) == YSE_ERR_NOT_INITIALIZED);
    CHECK_FALSE(std::string(yse_last_error()).empty());
    CHECK(yse_patcher_objects(dst) == 0u);

    REQUIRE(yse_patcher_init(dst, 2) == YSE_OK);
    CHECK(yse_patcher_parse_json(dst, json.c_str()) == YSE_OK);
    CHECK(yse_patcher_objects(dst) == yse_patcher_objects(src));

    // Malformed input is told apart from success by its status and reported
    // through last_error, not thrown across the ABI (issue #910).
    const unsigned int before = yse_patcher_objects(dst);
    yse_clear_last_error();
    CHECK(yse_patcher_parse_json(dst, "{ this is not json") == YSE_ERR_EXCEPTION);
    CHECK_FALSE(std::string(yse_last_error()).empty());
    CHECK(yse_patcher_objects(dst) == before);

    // NULL handle / NULL content are refused with a status and a reason.
    yse_clear_last_error();
    CHECK(yse_patcher_parse_json(nullptr, json.c_str()) == YSE_ERR_INVALID_HANDLE);
    CHECK_FALSE(std::string(yse_last_error()).empty());
    yse_clear_last_error();
    CHECK(yse_patcher_parse_json(dst, nullptr) == YSE_ERR_INVALID_ARGUMENT);
    CHECK_FALSE(std::string(yse_last_error()).empty());
    yse_clear_last_error();

    yse_patcher_destroy(dst);
    yse_patcher_destroy(src);
  }

  TEST_CASE("c-api patcher: parse_json adds to the patch; clear first replaces it (#939)") {
    YsePatcher* src = yse_patcher_create();
    REQUIRE(src != nullptr);
    REQUIRE(yse_patcher_init(src, 2) == YSE_OK);
    REQUIRE(yse_patcher_create_object(src, kSine, nullptr) != nullptr);
    REQUIRE(yse_patcher_create_object(src, kMultiply, "2") != nullptr);
    const std::string json =
        readString([src](char* b, size_t c) { return yse_patcher_dump_json(src, b, c); });
    REQUIRE(!json.empty());

    YsePatcher* dst = yse_patcher_create();
    REQUIRE(dst != nullptr);
    REQUIRE(yse_patcher_init(dst, 2) == YSE_OK);
    YsePHandle* existing = yse_patcher_create_object(dst, kMultiply, "3");
    REQUIRE(existing != nullptr);

    // Additive: the object already there is kept, the file's two join it.
    CHECK(yse_patcher_parse_json(dst, json.c_str()) == YSE_OK);
    CHECK(yse_patcher_objects(dst) == 3u);
    CHECK(yse_patcher_get_handle_from_id(dst, 0) == existing);

    // Replace is clear + parse.
    yse_patcher_clear(dst);
    CHECK(yse_patcher_parse_json(dst, json.c_str()) == YSE_OK);
    CHECK(yse_patcher_objects(dst) == 2u);

    yse_patcher_destroy(dst);
    yse_patcher_destroy(src);
  }

  TEST_CASE("c-api patcher: a parse_json that fails mid-load loads nothing (#938)") {
    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    REQUIRE(yse_patcher_init(p, 2) == YSE_OK);
    YsePHandle* existing = yse_patcher_create_object(p, kMultiply, "3");
    REQUIRE(existing != nullptr);

    // The first record creates an object; the second cannot be built. The
    // status says nothing was loaded, and nothing was.
    yse_clear_last_error();
    CHECK(yse_patcher_parse_json(p, R"({"object 0":{"ID":0,"type":".mtof","parms":""},
                                        "object 1":{"ID":1,"type":"~sine","parms":"abc"}})") ==
          YSE_ERR_EXCEPTION);
    CHECK_FALSE(std::string(yse_last_error()).empty());
    CHECK(yse_patcher_objects(p) == 1u);
    CHECK(yse_patcher_get_handle_from_id(p, 0) == existing);
    CHECK(yse_patcher_get_handle_from_id(p, 1) == nullptr);
    yse_clear_last_error();

    yse_patcher_destroy(p);
  }

  TEST_CASE("c-api patcher: init reports its outcome as a YseStatus (#910)") {
    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);

    yse_clear_last_error();
    CHECK(yse_patcher_init(p, -1) == YSE_ERR_INVALID_ARGUMENT);
    CHECK_FALSE(std::string(yse_last_error()).empty());
    // The refused call left the patcher uninitialized.
    CHECK(yse_patcher_create_object(p, kSine, nullptr) == nullptr);

    CHECK(yse_patcher_init(p, 2) == YSE_OK);
    CHECK(yse_patcher_create_object(p, kSine, nullptr) != nullptr);
    // A repeat init is accepted and changes nothing, as the engine ignores it.
    CHECK(yse_patcher_init(p, 4) == YSE_OK);
    CHECK(yse_patcher_objects(p) == 1u);

    yse_clear_last_error();
    CHECK(yse_patcher_init(nullptr, 2) == YSE_ERR_INVALID_HANDLE);
    CHECK_FALSE(std::string(yse_last_error()).empty());
    yse_clear_last_error();

    yse_patcher_destroy(p);
  }

  // ─── mount state (issue #1351) ─────────────────────────────────────────────

  TEST_CASE("c-api patcher: is_mounted follows the sound that owns the patcher (#1351)") {
    if (!capilowcov::ensureOffline()) return; // engine unavailable → skip
    CHECK(yse_patcher_is_mounted(nullptr) == 0);

    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    CHECK(yse_patcher_is_mounted(p) == 0); // before init
    REQUIRE(yse_patcher_init(p, 2) == YSE_OK);
    CHECK(yse_patcher_is_mounted(p) == 0); // no sound has it yet
    YsePHandle* osc = yse_patcher_create_object(p, kSine, "440");
    YsePHandle* dac = yse_patcher_create_object(p, "~dac", nullptr);
    REQUIRE(osc != nullptr);
    REQUIRE(dac != nullptr);
    yse_patcher_connect(p, osc, 0, dac, 0);

    // A pump between steps lets the slow pool take each one, so the poll
    // below is a bounded wait, not a single read.
    auto waitUnmounted = [p] {
      for (int i = 0; i < 500 && yse_patcher_is_mounted(p) != 0; ++i)
        capilowcov::pump(1);
      return yse_patcher_is_mounted(p) == 0;
    };

    YseSound* first = yse_sound_create();
    REQUIRE(first != nullptr);
    REQUIRE(yse_sound_load_patcher(first, p, yse_channel_master(), 0.f) == YSE_OK);
    // Mounted from the load on, before the sound has played a block.
    CHECK(yse_patcher_is_mounted(p) != 0);
    yse_sound_play(first);
    capilowcov::pump(10);
    CHECK(yse_patcher_is_mounted(p) != 0);

    // A second sound is refused (one patcher per sound, #287) and changes
    // nothing about who owns the patcher.
    YseSound* second = yse_sound_create();
    REQUIRE(second != nullptr);
    CHECK(yse_sound_load_patcher(second, p, yse_channel_master(), 0.f) != YSE_OK);
    CHECK(yse_patcher_is_mounted(p) != 0);
    yse_sound_destroy(second);

    // Destroying the sound hands the patcher back once the manager has
    // released the sound's implementation.
    yse_sound_stop(first);
    capilowcov::pump(5);
    yse_sound_destroy(first);
    REQUIRE(waitUnmounted());

    // 0 means no sound holds it: another sound may take it, which a still
    // mounted patcher would refuse.
    YseSound* third = yse_sound_create();
    REQUIRE(third != nullptr);
    REQUIRE(yse_sound_load_patcher(third, p, yse_channel_master(), 0.f) == YSE_OK);
    CHECK(yse_patcher_is_mounted(p) != 0);
    yse_sound_destroy(third);
    REQUIRE(waitUnmounted());

    // Unmounted, so this frees the patch here rather than on the pool.
    yse_patcher_destroy(p);
  }

  // ─── shared names of a closing patcher (issue #1459) ───────────────────────

  TEST_CASE("c-api patcher: a closing patcher does not leave its samples to the next patch "
            "(#1459)") {
    // Phi's project switch: the old patch has a `~buffer drums` of 1000
    // samples, and the next one, opened in the same turn, a plain `~buffer
    // drums`. The old graph lives on while a write is in flight, or while the
    // audio thread has not let go of it.
    REQUIRE(capilowcov::ensureOffline());
    yse_patcher_release_shared_names(nullptr);
    const std::string path = TestHelpers::WorkFile("yse_capi_names_1459.wav");
    auto open = [] {
      YsePatcher* p = yse_patcher_create();
      REQUIRE(p != nullptr);
      yse_patcher_release_shared_names(p); // before init: nothing to give up
      REQUIRE(yse_patcher_init(p, 1) == YSE_OK);
      return p;
    };
    // A patch opened now, and what it finds in its `~buffer drums_1459`.
    auto openNext = [&open](unsigned int& frames) {
      YsePatcher* next = open();
      REQUIRE(yse_patcher_create_object(next, "~buffer", "drums_1459") != nullptr);
      YseDspSampleBuffer* b = yse_dsp_sample_buffer_find("drums_1459");
      REQUIRE(b != nullptr);
      frames = yse_dsp_sample_buffer_get_frames(b);
      yse_dsp_sample_buffer_destroy(b);
      return next;
    };
    auto framesInNextPatch = [&openNext] {
      unsigned int frames = 0;
      yse_patcher_destroy(openNext(frames));
      return frames;
    };

    YsePatcher* old = open();
    YsePHandle* drums = yse_patcher_create_object(old, "~buffer", "drums_1459");
    REQUIRE(drums != nullptr);
    yse_phandle_set_list(drums, 0, "sizeinsamps 1000");
    for (int i = 0; i < 500 && yse_patcher_file_requests_in_flight(old) != 0u; ++i)
      capilowcov::pump(1);
    REQUIRE(framesInNextPatch() == 1000u); // open, it shares them

    SUBCASE("a write in flight") {
      {
        TestHelpers::PoolBlocker blocker;
        REQUIRE(blocker.Park());
        yse_phandle_set_list(drums, 0, ("write " + path).c_str());
        REQUIRE(yse_patcher_file_requests_in_flight(old) == 1u);
        yse_patcher_release_shared_names(old);
        unsigned int frames = 1;
        YsePatcher* next = openNext(frames);
        CHECK(frames == 0u);
        CHECK(yse_patcher_file_requests_in_flight(old) == 1u);
        // First: destroying a patcher waits for its jobs on the held pool.
        blocker.Unpark();
        yse_patcher_destroy(next);
      }
      for (int i = 0; i < 500 && yse_patcher_file_requests_in_flight(old) != 0u; ++i)
        capilowcov::pump(1);
      yse_patcher_destroy(old);
      YseDspSampleBuffer* written = yse_dsp_sample_buffer_create(1, 0, 0.f);
      REQUIRE(written != nullptr);
      REQUIRE(yse_dsp_sample_buffer_read(written, path.c_str(), 0.f, -1.f, -1) == YSE_OK);
      CHECK(yse_dsp_sample_buffer_get_frames(written) == 1000u);
      yse_dsp_sample_buffer_destroy(written);
      std::error_code ec;
      std::filesystem::remove(path, ec);
    }
    SUBCASE("mounted, and nothing renders") {
      YseSound* sound = yse_sound_create();
      REQUIRE(sound != nullptr);
      REQUIRE(yse_sound_load_patcher(sound, old, yse_channel_master(), 0.f) == YSE_OK);
      yse_sound_play(sound);
      capilowcov::pump(5);
      SUBCASE("destroyed") {
        yse_sound_destroy(sound);
        REQUIRE(yse_patcher_is_mounted(old) != 0); // the engine still has the graph
        yse_patcher_destroy(old);
        CHECK(framesInNextPatch() == 0u);
      }
      SUBCASE("released while its sound still plays") {
        REQUIRE(yse_patcher_is_mounted(old) != 0);
        yse_patcher_release_shared_names(old);
        CHECK(framesInNextPatch() == 0u);
        REQUIRE(yse_patcher_is_mounted(old) != 0);
        yse_sound_destroy(sound);
        yse_patcher_destroy(old);
      }
      capilowcov::pump(20); // the engine lets the sound and the graph go
    }
    SUBCASE("a host handle keeps the name") {
      YseDspSampleBuffer* held = yse_dsp_sample_buffer_find("drums_1459");
      REQUIRE(held != nullptr);
      yse_patcher_release_shared_names(old);
      CHECK(framesInNextPatch() == 1000u);
      yse_dsp_sample_buffer_destroy(held);
      CHECK(framesInNextPatch() == 0u);
      yse_patcher_destroy(old);
    }
  }

  // ─── a live set_params and who renders the patch (issue #1409) ─────────────

  TEST_CASE("c-api patcher: set_params on control objects lands with or without a sound (#1409)") {
    // The issue's measurement, as a host such as dart-yse makes it: one int in
    // the hot inlet before and after a live set_params, read back on a .s. A
    // patch no sound plays never rendered the block its plan was queued for,
    // so the edit did nothing there. Each row runs three times: never mounted,
    // played by a sound, and again after that sound let go.
    if (!capilowcov::ensureOffline()) return; // engine unavailable → skip
    struct Row {
      const char* type;
      const char* args;
      const char* edited;
      int input;
      float before;
      float after;
    };
    const Row rows[] = {
        {".+", "5", "100", 1, 6.f, 101.f},
        {".*", "2", "10", 3, 6.f, 30.f},
        {".clip", "0 10", "0 2", 7, 7.f, 2.f},
        {".scale", "0 10 0 100", "0 10 0 1000", 5, 50.f, 500.f},
        {".pow", "2", "3", 2, 4.f, 8.f},
    };
    // What the object sends for `input`, as a number; NAN when it sent nothing.
    auto sendThrough = [](YsePHandle* object, SendLog& log, int input) {
      yse_phandle_set_int(object, 0, input);
      const std::vector<SendMsg> got = log.take();
      if (got.size() != 1u) return NAN;
      return got[0].kind == YSE_OUT_FLOAT ? got[0].f : static_cast<float>(got[0].i);
    };

    for (const Row& row : rows) {
      CAPTURE(row.type);
      SendLog log;
      YsePatcher* p = yse_patcher_create();
      REQUIRE(p != nullptr);
      REQUIRE(yse_patcher_init(p, 1) == YSE_OK);
      REQUIRE(yse_patcher_set_send_callback(p, &SendLog::record, &log) == YSE_OK);
      YsePHandle* object = yse_patcher_create_object(p, row.type, row.args);
      YsePHandle* send = yse_patcher_create_object(p, ".s", "out");
      REQUIRE(object != nullptr);
      REQUIRE(send != nullptr);
      yse_patcher_connect(p, object, 0, send, 0);

      // Never mounted: the edit lands before set_params returns.
      REQUIRE(yse_patcher_is_mounted(p) == 0);
      CHECK(sendThrough(object, log, row.input) == doctest::Approx(row.before));
      yse_phandle_set_params(object, row.edited);
      char params[64] = {};
      (void)yse_phandle_get_params(object, params, sizeof(params));
      CHECK(std::string(params) == row.edited);
      CHECK(sendThrough(object, log, row.input) == doctest::Approx(row.after));

      // Played by a sound: the edit waits for the next block it renders.
      YseSound* s = yse_sound_create();
      REQUIRE(s != nullptr);
      REQUIRE(yse_sound_load_patcher(s, p, yse_channel_master(), 0.f) == YSE_OK);
      yse_sound_play(s);
      capilowcov::pump(5);
      yse_phandle_set_params(object, row.args);
      CHECK(sendThrough(object, log, row.input) == doctest::Approx(row.after));
      float landed = NAN;
      for (int i = 0; i < 200; ++i) {
        capilowcov::pump(1);
        landed = sendThrough(object, log, row.input);
        if (landed == row.before) break;
      }
      CHECK(landed == doctest::Approx(row.before));

      // The sound let go: at once again.
      yse_sound_stop(s);
      capilowcov::pump(5);
      yse_sound_destroy(s);
      for (int i = 0; i < 500 && yse_patcher_is_mounted(p) != 0; ++i)
        capilowcov::pump(1);
      REQUIRE(yse_patcher_is_mounted(p) == 0);
      yse_phandle_set_params(object, row.edited);
      CHECK(sendThrough(object, log, row.input) == doctest::Approx(row.after));

      yse_patcher_destroy(p);
    }
  }

  TEST_CASE("c-api patcher: set_params on a mounted patch lands at once while its sound is "
            "silent (#1414)") {
    // #1409 landed an edit at once only on a patch no sound has. A sound that
    // has the patch and is not playing renders no block either, so there the
    // edit still waited: the object kept its old arguments while get_params
    // reported the new ones, a set_int computed with the old ones, and past 64
    // edits the queue dropped them. The sound now ends its patcher's render
    // run on the first block it does not render. Each row is edited mounted
    // and never played, playing, stopped, playing again and paused.
    if (!capilowcov::ensureOffline()) return; // engine unavailable → skip
    struct Row {
      const char* type;
      const char* args;
      const char* edited;
      int input;
      float before;
      float after;
    };
    const Row rows[] = {
        {".+", "5", "100", 1, 6.f, 101.f},
        {".clip", "0 10", "0 2", 7, 7.f, 2.f},
    };
    // What the object sends for `input`, as a number; NAN when it sent nothing.
    auto sendThrough = [](YsePHandle* object, SendLog& log, int input) {
      yse_phandle_set_int(object, 0, input);
      const std::vector<SendMsg> got = log.take();
      if (got.size() != 1u) return NAN;
      return got[0].kind == YSE_OUT_FLOAT ? got[0].f : static_cast<float>(got[0].i);
    };
    // Playing: an edit waits for the next block, and that block lands it.
    auto deferred = [&](YsePHandle* object, SendLog& log, const Row& row, const char* args,
                        float was, float now) {
      yse_phandle_set_params(object, args);
      CHECK(sendThrough(object, log, row.input) == doctest::Approx(was));
      float landed = NAN;
      for (int i = 0; i < 200; ++i) {
        capilowcov::pump(1);
        landed = sendThrough(object, log, row.input);
        if (landed == now) break;
      }
      CHECK(landed == doctest::Approx(now));
    };

    for (const Row& row : rows) {
      CAPTURE(row.type);
      SendLog log;
      YsePatcher* p = yse_patcher_create();
      REQUIRE(p != nullptr);
      REQUIRE(yse_patcher_init(p, 1) == YSE_OK);
      REQUIRE(yse_patcher_set_send_callback(p, &SendLog::record, &log) == YSE_OK);
      YsePHandle* object = yse_patcher_create_object(p, row.type, row.args);
      YsePHandle* send = yse_patcher_create_object(p, ".s", "out");
      REQUIRE(object != nullptr);
      REQUIRE(send != nullptr);
      yse_patcher_connect(p, object, 0, send, 0);

      // Mounted, never played (the issue's repro): at once.
      YseSound* s = yse_sound_create();
      REQUIRE(s != nullptr);
      REQUIRE(yse_sound_load_patcher(s, p, yse_channel_master(), 0.f) == YSE_OK);
      capilowcov::pump(5);
      REQUIRE(yse_patcher_is_mounted(p) != 0);
      CHECK(sendThrough(object, log, row.input) == doctest::Approx(row.before));
      yse_phandle_set_params(object, row.edited);
      char params[64] = {};
      (void)yse_phandle_get_params(object, params, sizeof(params));
      CHECK(std::string(params) == row.edited);
      CHECK(sendThrough(object, log, row.input) == doctest::Approx(row.after));

      // Playing: the edit waits for the next block.
      yse_sound_play(s);
      capilowcov::pump(5);
      deferred(object, log, row, row.args, row.after, row.before);

      // Stopped: at once again, every edit, past the queue's 64.
      yse_sound_stop(s);
      for (int i = 0; i < 200 && yse_sound_is_stopped(s) == 0; ++i)
        capilowcov::pump(1);
      capilowcov::pump(2);
      REQUIRE(yse_sound_is_stopped(s) != 0);
      for (int i = 0; i < 100; ++i) {
        yse_phandle_set_params(object, i % 2 == 0 ? row.edited : row.args);
        CHECK(sendThrough(object, log, row.input) ==
              doctest::Approx(i % 2 == 0 ? row.after : row.before));
      }

      // Playing again: waits again. Then paused: at once again.
      yse_sound_play(s);
      capilowcov::pump(5);
      deferred(object, log, row, row.edited, row.before, row.after);
      yse_sound_pause(s);
      for (int i = 0; i < 200 && yse_sound_is_paused(s) == 0; ++i)
        capilowcov::pump(1);
      capilowcov::pump(2);
      REQUIRE(yse_sound_is_paused(s) != 0);
      yse_phandle_set_params(object, row.args);
      CHECK(sendThrough(object, log, row.input) == doctest::Approx(row.before));

      yse_sound_destroy(s);
      for (int i = 0; i < 500 && yse_patcher_is_mounted(p) != 0; ++i)
        capilowcov::pump(1);
      yse_patcher_destroy(p);
    }
  }

  TEST_CASE("c-api patcher: set_params on a patcher insert lands at once while its host does not "
            "process it (#1415)") {
    // #1414 ends a sound's render run on the first block the sound does not
    // render. An insert's run, started by the first block its host processed
    // it, never ended: once the host stopped processing it, an edit waited
    // for a block that did not come, get_params reported arguments the
    // object did not use, a set_int computed with the old ones, and past 64
    // edits the queue dropped them. The engine now ends the run on the first
    // block it renders without the insert. The `.+` here is edited in an
    // insert on a sound (never played, playing, stopped, paused, bypassed,
    // detached) and then on a channel (processed, bypassed, detached, left
    // without a sound).
    if (!capilowcov::ensureOffline()) return; // engine unavailable → skip
    static constexpr const char* kArgs = "5";
    static constexpr const char* kEdited = "100";
    // What the `.+` sends for 1, as a number; NAN when it sent nothing.
    auto sendThrough = [](YsePHandle* object, SendLog& log) {
      yse_phandle_set_int(object, 0, 1);
      const std::vector<SendMsg> got = log.take();
      if (got.size() != 1u) return NAN;
      return got[0].kind == YSE_OUT_FLOAT ? got[0].f : static_cast<float>(got[0].i);
    };
    // Not processed: each edit lands before set_params returns, past the
    // queue's 64. Leaves the object at kArgs.
    auto atOnce = [&](YsePHandle* object, SendLog& log) {
      for (int i = 0; i < 80; ++i) {
        const bool edited = i % 2 == 0;
        yse_phandle_set_params(object, edited ? kEdited : kArgs);
        CHECK(sendThrough(object, log) == doctest::Approx(edited ? 101.f : 6.f));
      }
    };
    // Processed: the edit waits for the next block, and that block lands it.
    // Starts at kArgs, leaves the object at kEdited.
    auto deferred = [&](YsePHandle* object, SendLog& log) {
      yse_phandle_set_params(object, kEdited);
      CHECK(sendThrough(object, log) == doctest::Approx(6.f));
      float landed = NAN;
      for (int i = 0; i < 200; ++i) {
        capilowcov::pump(1);
        landed = sendThrough(object, log);
        if (landed == 101.f) break;
      }
      CHECK(landed == doctest::Approx(101.f));
    };
    // A playing sound for a host: an empty patch on `ch`, silent.
    auto hostSound = [](YsePatcher* host, YseChannel* ch) {
      YseSound* s = yse_sound_create();
      REQUIRE(s != nullptr);
      REQUIRE(yse_sound_load_patcher(s, host, ch, 0.f) == YSE_OK);
      capilowcov::pump(5);
      yse_sound_play(s);
      capilowcov::pump(5);
      return s;
    };

    SendLog log;
    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    REQUIRE(yse_patcher_init(p, 1) == YSE_OK);
    REQUIRE(yse_patcher_set_send_callback(p, &SendLog::record, &log) == YSE_OK);
    YsePHandle* add = yse_patcher_create_object(p, kAdd, kArgs);
    YsePHandle* send = yse_patcher_create_object(p, ".s", "out");
    REQUIRE(add != nullptr);
    REQUIRE(send != nullptr);
    yse_patcher_connect(p, add, 0, send, 0);
    YseDspObject* insert = yse_dsp_patcher_insert_create(p);
    REQUIRE(insert != nullptr);

    // ── On a sound ──
    YsePatcher* host = yse_patcher_create();
    REQUIRE(host != nullptr);
    REQUIRE(yse_patcher_init(host, 1) == YSE_OK);
    YseSound* s = yse_sound_create();
    REQUIRE(s != nullptr);
    REQUIRE(yse_sound_load_patcher(s, host, yse_channel_master(), 0.f) == YSE_OK);
    yse_sound_set_dsp(s, insert);
    capilowcov::pump(5);

    // Attached, never played: never processed, at once.
    atOnce(add, log);

    // Playing: waits for a block.
    yse_sound_play(s);
    capilowcov::pump(5);
    deferred(add, log);

    // Stopped (the issue's repro): at once again.
    yse_sound_stop(s);
    for (int i = 0; i < 200 && yse_sound_is_stopped(s) == 0; ++i)
      capilowcov::pump(1);
    capilowcov::pump(2);
    REQUIRE(yse_sound_is_stopped(s) != 0);
    atOnce(add, log);

    // Playing again, then paused.
    yse_sound_play(s);
    capilowcov::pump(5);
    deferred(add, log);
    yse_sound_pause(s);
    for (int i = 0; i < 200 && yse_sound_is_paused(s) == 0; ++i)
      capilowcov::pump(1);
    capilowcov::pump(2);
    REQUIRE(yse_sound_is_paused(s) != 0);
    atOnce(add, log);

    // Playing, then the insert bypassed: the sound skips it.
    yse_sound_play(s);
    capilowcov::pump(5);
    deferred(add, log);
    yse_dsp_object_set_bypass(insert, 1);
    capilowcov::pump(2);
    atOnce(add, log);
    yse_dsp_object_set_bypass(insert, 0);
    capilowcov::pump(2);
    deferred(add, log);

    // Detached from the playing sound.
    yse_sound_set_dsp(s, nullptr);
    capilowcov::pump(3);
    atOnce(add, log);
    yse_sound_destroy(s);
    for (int i = 0; i < 500 && yse_patcher_is_mounted(host) != 0; ++i)
      capilowcov::pump(1);

    // ── On a channel ──
    YseChannel* ch = yse_channel_create("capi_1415", yse_channel_master());
    REQUIRE(ch != nullptr);
    yse_channel_set_dsp(ch, insert);
    capilowcov::pump(3);
    // A channel with no sound renders nothing: the insert is not processed.
    atOnce(add, log);

    // A playing sound on the channel: the channel processes its inserts.
    s = hostSound(host, ch);
    deferred(add, log);
    yse_dsp_object_set_bypass(insert, 1);
    capilowcov::pump(2);
    atOnce(add, log);
    yse_dsp_object_set_bypass(insert, 0);
    capilowcov::pump(2);
    deferred(add, log);

    // The channel's last sound goes: nothing left for it to process.
    yse_sound_destroy(s);
    for (int i = 0; i < 500 && yse_patcher_is_mounted(host) != 0; ++i)
      capilowcov::pump(1);
    capilowcov::pump(3);
    atOnce(add, log);

    // Back with a sound, then detached from the channel.
    s = hostSound(host, ch);
    deferred(add, log);
    yse_channel_set_dsp(ch, nullptr);
    capilowcov::pump(3);
    atOnce(add, log);

    yse_sound_destroy(s);
    for (int i = 0; i < 500 && yse_patcher_is_mounted(host) != 0; ++i)
      capilowcov::pump(1);
    yse_channel_destroy(ch);
    capilowcov::pump(3);
    // The insert before the patcher it borrows.
    yse_dsp_object_destroy(insert);
    yse_patcher_destroy(host);
    yse_patcher_destroy(p);
  }

  // ─── who deletes a mounted patch (issue #1359) ─────────────────────────────

  TEST_CASE("patcher ownership: exactly one side deletes the graph (#1359)") {
    using YSE::PATCHER::patcherImplementation;

    SUBCASE("never mounted: the host deletes") {
      patcherImplementation g(1, nullptr);
      CHECK_FALSE(g.IsMounted());
      CHECK(g.ReleaseFromHost());
    }

    SUBCASE("host lets go first: the sound deletes") {
      patcherImplementation g(1, nullptr);
      REQUIRE(g.Mount());
      CHECK(g.IsMounted());
      CHECK_FALSE(g.Mount()); // one patcher per sound (#287)
      CHECK_FALSE(g.ReleaseFromHost());
      CHECK(g.ReleaseFromSound());
    }

    SUBCASE("sound lets go first: the host deletes, and may mount again before") {
      patcherImplementation g(1, nullptr);
      REQUIRE(g.Mount());
      CHECK_FALSE(g.ReleaseFromSound());
      CHECK_FALSE(g.IsMounted());
      REQUIRE(g.Mount());
      CHECK_FALSE(g.ReleaseFromSound());
      CHECK(g.ReleaseFromHost());
    }

    SUBCASE("both let go at once") {
      // The two releases race on two threads, released together by a spin
      // barrier. Whatever the interleaving, exactly one of them must claim the
      // delete: none leaks the graph, two would free it twice.
      constexpr int kRounds = 20000;
      std::atomic<patcherImplementation*> graph{nullptr};
      std::atomic<int> round{-1};
      std::atomic<int> done{0};
      std::atomic<int> claims{0};
      int badRounds = 0;
      auto side = [&](bool host) {
        for (int r = 0; r < kRounds; ++r) {
          while (round.load(std::memory_order_acquire) != r)
            std::this_thread::yield();
          patcherImplementation* g = graph.load(std::memory_order_acquire);
          if (host ? g->ReleaseFromHost() : g->ReleaseFromSound())
            claims.fetch_add(1, std::memory_order_acq_rel);
          done.fetch_add(1, std::memory_order_acq_rel);
        }
      };
      std::thread hostSide(side, true);
      std::thread soundSide(side, false);
      for (int r = 0; r < kRounds; ++r) {
        auto* g = new patcherImplementation(1, nullptr);
        REQUIRE(g->Mount());
        graph.store(g, std::memory_order_release);
        claims.store(0, std::memory_order_release);
        done.store(0, std::memory_order_release);
        round.store(r, std::memory_order_release);
        while (done.load(std::memory_order_acquire) != 2)
          std::this_thread::yield();
        if (claims.load(std::memory_order_acquire) != 1) ++badRounds;
        delete g; // the claiming side's delete, made here once both are done
      }
      hostSide.join();
      soundSide.join();
      CHECK(badRounds == 0);
    }
  }

  TEST_CASE("c-api patcher: a destroyed mounted patcher is freed exactly once (#1359)") {
    if (!capilowcov::ensureOffline()) return; // engine unavailable → skip
    using YSE::PATCHER::patcherImplementation;
    const std::size_t baseline = patcherImplementation::LiveCount();
    auto waitLive = [](std::size_t want) {
      for (int i = 0; i < 500 && patcherImplementation::LiveCount() != want; ++i)
        capilowcov::pump(1);
      return patcherImplementation::LiveCount() == want;
    };

    SUBCASE("patcher destroyed first: the sound manager frees it") {
      YsePatcher* p = yse_patcher_create();
      REQUIRE(yse_patcher_init(p, 1) == YSE_OK);
      CHECK(patcherImplementation::LiveCount() == baseline + 1);
      YseSound* s = yse_sound_create();
      REQUIRE(yse_sound_load_patcher(s, p, yse_channel_master(), 0.f) == YSE_OK);
      capilowcov::pump(2);
      yse_patcher_destroy(p); // still mounted: only detaches
      CHECK(patcherImplementation::LiveCount() == baseline + 1);
      yse_sound_destroy(s);
      CHECK(waitLive(baseline));
    }

    SUBCASE("sound released first: the host frees it on its own thread") {
      YsePatcher* p = yse_patcher_create();
      REQUIRE(yse_patcher_init(p, 1) == YSE_OK);
      YseSound* s = yse_sound_create();
      REQUIRE(yse_sound_load_patcher(s, p, yse_channel_master(), 0.f) == YSE_OK);
      capilowcov::pump(2);
      yse_sound_destroy(s);
      for (int i = 0; i < 500 && yse_patcher_is_mounted(p) != 0; ++i)
        capilowcov::pump(1);
      REQUIRE(yse_patcher_is_mounted(p) == 0);
      CHECK(patcherImplementation::LiveCount() == baseline + 1);
      yse_patcher_destroy(p);
      CHECK(patcherImplementation::LiveCount() == baseline);
    }

    SUBCASE("patcher destroyed while the manager releases the sound") {
      // The race the issue describes: the host destroys the patcher on its own
      // thread while this thread keeps the engine running and the slow pool's
      // delete job tears the sound down. The delay walks the destroy across the
      // job's run, so some rounds land before the sound lets go, some after,
      // and some inside the handoff. With the two-flag handoff this leaked
      // 10-15 graphs in 3000 rounds; each leak stays counted in LiveCount().
      YseSystem* sys = yse_system_get();
      constexpr int kRounds = 3000;
      constexpr int kJitterNs = 8000;
      for (int r = 0; r < kRounds; ++r) {
        YsePatcher* p = yse_patcher_create();
        REQUIRE(yse_patcher_init(p, 1) == YSE_OK);
        YseSound* s = yse_sound_create();
        REQUIRE(yse_sound_load_patcher(s, p, yse_channel_master(), 0.f) == YSE_OK);
        yse_system_update(sys);
        yse_system_render_offline(sys, 1);
        std::atomic<bool> go{false};
        std::atomic<bool> destroyed{false};
        std::thread host([&go, &destroyed, p, r] {
          while (!go.load(std::memory_order_acquire)) {}
          const auto until =
              std::chrono::steady_clock::now() + std::chrono::nanoseconds((r * 263) % kJitterNs);
          while (std::chrono::steady_clock::now() < until) {}
          yse_patcher_destroy(p);
          destroyed.store(true, std::memory_order_release);
        });
        yse_sound_destroy(s);
        go.store(true, std::memory_order_release);
        while (!destroyed.load(std::memory_order_acquire)) {
          yse_system_update(sys);
          yse_system_render_offline(sys, 1);
        }
        host.join();
      }
      CHECK(waitLive(baseline));
    }
  }

  // Issue #1513: the host has let go of a patch and its sound, and a value for
  // the patch comes in before the engine has freed them. Its callback goes on
  // using the engine: creating a sound and destroying a patcher both waited for
  // the pool, which waited for the callback's own send. The callback waits a
  // bounded time for the pool first, so without the fix this fails, not hangs.
  TEST_CASE("c-api patcher: a callback of a released patch can still use the engine (#1513)") {
    if (!capilowcov::ensureOffline()) return; // engine unavailable → skip
    using YSE::PATCHER::patcherImplementation;

    struct probeJob : YSE::INTERNAL::threadPoolJob {
      std::atomic<bool> ran{false};
      void run() override {
        ran.store(true, std::memory_order_release);
      }
    };
    struct Host {
      YsePatcher* unused = nullptr;
      YsePatcher* next = nullptr;
      YseSound* sound = nullptr;
      probeJob probe;
      int calls = 0;
      std::size_t subscribed = 1;
      YseStatus loaded = YSE_ERR_EXCEPTION;
    } host;

    const std::size_t baseline = patcherImplementation::LiveCount();
    host.unused = yse_patcher_create();
    host.next = yse_patcher_create();
    YsePatcher* p = yse_patcher_create();
    REQUIRE(yse_patcher_init(host.unused, 1) == YSE_OK);
    REQUIRE(yse_patcher_init(host.next, 1) == YSE_OK);
    REQUIRE(yse_patcher_init(p, 1) == YSE_OK);
    REQUIRE(yse_patcher_set_name(p, "t1513capi") == YSE_OK);
    YsePHandle* r = yse_patcher_create_object(p, kReceive, "x");
    YsePHandle* send = yse_patcher_create_object(p, ".s", "out");
    REQUIRE(r != nullptr);
    REQUIRE(send != nullptr);
    yse_patcher_connect(p, r, 0, send, 0);
    YseSound* s = yse_sound_create();
    REQUIRE(yse_sound_load_patcher(s, p, yse_channel_master(), 0.f) == YSE_OK);
    capilowcov::pump(2);

    YseBusSub* sub = yse_bus_subscribe(
        "patcher.t1513capi.out",
        [](const char*, YseBusValueKind, int, float, const char*, const float*, size_t,
           void* user) {
          auto& h = *static_cast<Host*>(user);
          if (h.calls++ != 0) return;
          // The engine runs on: it hands the sound to the pool's delete job.
          capilowcov::pump(4);
          YSE::INTERNAL::Global().addSlowJob(&h.probe);
          if (!TestHelpers::pacedUntil(
                  5000, [&h] { return h.probe.ran.load(std::memory_order_acquire); })) {
            return;
          }
          h.subscribed = YSE::INTERNAL::Bus().subscriberCount("patcher.t1513capi.x");
          yse_patcher_destroy(h.unused);
          h.unused = nullptr;
          h.sound = yse_sound_create();
          h.loaded = yse_sound_load_patcher(h.sound, h.next, yse_channel_master(), 0.f);
        },
        &host);
    REQUIRE(sub != nullptr);

    yse_patcher_destroy(p);
    yse_sound_destroy(s);
    CHECK(yse_bus_publish_float("patcher.t1513capi.x", 1.f) == YSE_OK);
    CHECK(host.calls == 1);
    CHECK(host.probe.ran.load()); // the pool was not waiting for the callback
    CHECK(host.subscribed == 0); // and had released the patch by then
    CHECK(host.unused == nullptr);
    CHECK(host.loaded == YSE_OK);

    yse_bus_unsubscribe(sub);
    yse_patcher_destroy(host.unused);
    yse_patcher_destroy(host.next);
    yse_sound_destroy(host.sound);
    for (int i = 0; i < 500 && patcherImplementation::LiveCount() != baseline; ++i)
      capilowcov::pump(1);
    CHECK(patcherImplementation::LiveCount() == baseline);
  }

  // Issue #1525, as a host meets it: the send callback, called by a .metro on the
  // timer thread, destroys another patcher, while a block that renders the patch
  // stops that .metro. The pool, which applies the stop, waited for the callback,
  // and the destroy waited for the pool. The callback waits a bounded time for
  // the pool first, so without the fix this fails, not hangs.
  TEST_CASE("c-api patcher: a .metro's send callback can use the engine as it stops (#1525)") {
    if (!capilowcov::ensureOffline()) return; // engine unavailable → skip
    const TestHelpers::DeviceTime realTime;

    struct probeJob : YSE::INTERNAL::threadPoolJob {
      std::atomic<bool> ran{false};
      void run() override {
        ran.store(true, std::memory_order_release);
      }
    };
    struct Host {
      std::thread::id main = std::this_thread::get_id();
      YsePatcher* unused = nullptr;
      probeJob probe;
      bool poolFree = false;
      std::atomic<int> ticks{0};
      std::atomic<bool> rendered{false};
      std::atomic<bool> done{false};
    } host;
    host.unused = yse_patcher_create();
    REQUIRE(yse_patcher_init(host.unused, 1) == YSE_OK);

    YsePatcher* p = yse_patcher_create();
    REQUIRE(yse_patcher_init(p, 1) == YSE_OK);
    YsePHandle* go = yse_patcher_create_object(p, kReceive, "go");
    YsePHandle* metro = yse_patcher_create_object(p, kMetro, "2");
    YsePHandle* send = yse_patcher_create_object(p, ".s", "tick");
    REQUIRE(go != nullptr);
    REQUIRE(metro != nullptr);
    REQUIRE(send != nullptr);
    yse_patcher_connect(p, go, 0, metro, 0);
    yse_patcher_connect(p, metro, 0, send, 0);
    REQUIRE(yse_patcher_set_send_callback(
                p,
                [](void* user, char* address, YseOutType, int, float, char*) {
                  yse_patcher_free_message(address);
                  auto& h = *static_cast<Host*>(user);
                  // The bang the start makes comes on the thread that started it.
                  if (std::this_thread::get_id() == h.main) return;
                  if (h.ticks.fetch_add(1) != 0) return;
                  if (TestHelpers::pacedUntil(20000, [&h] { return h.rendered.load(); })) {
                    YSE::INTERNAL::Global().addSlowJob(&h.probe);
                    h.poolFree = TestHelpers::pacedUntil(
                        5000, [&h] { return h.probe.ran.load(std::memory_order_acquire); });
                  }
                  if (h.poolFree) {
                    yse_patcher_destroy(h.unused);
                    h.unused = nullptr;
                  }
                  h.done = true;
                },
                &host) == YSE_OK);
    YseSound* s = yse_sound_create();
    REQUIRE(yse_sound_load_patcher(s, p, yse_channel_master(), 0.f) == YSE_OK);
    yse_sound_play(s);
    capilowcov::pump(5);

    yse_phandle_set_int(metro, 0, 1);
    REQUIRE(TestHelpers::pacedUntil(5000, [&] { return host.ticks.load() == 1; }));
    CHECK(yse_patcher_pass_int(p, 0, "go") == 1);
    capilowcov::pump(3);
    host.rendered = true;
    REQUIRE(TestHelpers::pacedUntil(30000, [&] { return host.done.load(); }));
    CHECK(host.poolFree);
    CHECK(host.unused == nullptr);
    // And it did stop.
    const int ticks = host.ticks.load();
    TestHelpers::paceWindow(20);
    CHECK(host.ticks.load() == ticks);

    yse_sound_destroy(s);
    yse_patcher_destroy(p);
    yse_patcher_destroy(host.unused);
    capilowcov::pump(4);
  }

  // Issue #1685: offline, a .metro in milliseconds ticks by what is rendered, in the
  // render call. Its send callback can use the engine there too: it destroys another
  // patcher, makes a sound, and stops and starts the .metro that called it.
  TEST_CASE("c-api patcher: offline, a .metro calls back in the render, on its time (#1685)") {
    if (!capilowcov::ensureOffline()) return; // engine unavailable → skip

    struct Host {
      std::thread::id main = std::this_thread::get_id();
      YsePatcher* unused = nullptr;
      YsePHandle* metro = nullptr;
      int rendered = 0; // blocks
      std::vector<int> ticks; // the block each came after
      int elsewhere = 0;
    } host;
    host.unused = yse_patcher_create();
    REQUIRE(yse_patcher_init(host.unused, 1) == YSE_OK);

    // No sound has this patch.
    YsePatcher* p = yse_patcher_create();
    REQUIRE(yse_patcher_init(p, 1) == YSE_OK);
    host.metro = yse_patcher_create_object(p, kMetro, "20");
    YsePHandle* send = yse_patcher_create_object(p, ".s", "tick");
    REQUIRE(host.metro != nullptr);
    REQUIRE(send != nullptr);
    yse_patcher_connect(p, host.metro, 0, send, 0);
    REQUIRE(yse_patcher_set_send_callback(
                p,
                [](void* user, char* address, YseOutType, int, float, char*) {
                  yse_patcher_free_message(address);
                  auto& h = *static_cast<Host*>(user);
                  if (std::this_thread::get_id() != h.main) ++h.elsewhere;
                  h.ticks.push_back(h.rendered);
                  if (h.ticks.size() == 2) {
                    yse_patcher_destroy(h.unused);
                    h.unused = nullptr;
                    yse_sound_destroy(yse_sound_create());
                  }
                  if (h.ticks.size() == 6) yse_phandle_set_int(h.metro, 0, 0);
                },
                &host) == YSE_OK);

    YseSystem* sys = yse_system_get();
    const double block = 1000.0 * YSE::STANDARD_BUFFERSIZE / YSE::SAMPLERATE; // ms
    const auto render = [&](int blocks) {
      for (int i = 0; i < blocks; ++i) {
        yse_system_update(sys);
        yse_system_render_offline(sys, 1);
        ++host.rendered;
      }
    };

    // The bang of the start, five ticks, and the last one stops it.
    yse_phandle_set_int(host.metro, 0, 1);
    TestHelpers::paceWindow(50); // real time does nothing
    CHECK(host.ticks == std::vector<int>{0});
    render(100);
    std::vector<int> expected = {0};
    for (int n = 1; n <= 5; ++n)
      expected.push_back(static_cast<int>(std::ceil(20.0 * n / block)) - 1);
    CHECK(host.ticks == expected);
    CHECK(host.unused == nullptr);

    // Once more, with many blocks in one call, and gone while it runs.
    host.ticks.assign(10, 0);
    yse_phandle_set_int(host.metro, 0, 1);
    yse_system_render_offline(sys, static_cast<int>(std::ceil(100.0 / block)));
    CHECK(host.ticks.size() == 16);
    yse_patcher_destroy(p);
    render(20);
    CHECK(host.ticks.size() == 16);
    CHECK(host.elsewhere == 0);
  }

  // ─── value path (PassBang / PassData) ──────────────────────────────────────

  TEST_CASE("c-api patcher: pass_* reports whether a receiver exists") {
    if (!capilowcov::ensureOffline()) return; // engine unavailable → skip

    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    yse_patcher_init(p, 2);

    // The gReceive's dataName comes from the object's argument string.
    REQUIRE(yse_patcher_create_object(p, kReceive, "cutoff") != nullptr);

    CHECK(yse_patcher_pass_bang(p, "cutoff") == 1);
    CHECK(yse_patcher_pass_int(p, 42, "cutoff") == 1);
    CHECK(yse_patcher_pass_float(p, 0.5f, "cutoff") == 1);
    CHECK(yse_patcher_pass_string(p, "open sesame", "cutoff") == 1);

    // No such receiver → the call reports failure rather than silently dropping.
    CHECK(yse_patcher_pass_bang(p, "nosuchtarget") == 0);
    CHECK(yse_patcher_pass_int(p, 1, "nosuchtarget") == 0);
    CHECK(yse_patcher_pass_float(p, 1.f, "nosuchtarget") == 0);
    CHECK(yse_patcher_pass_string(p, "v", "nosuchtarget") == 0);

    // NULL patcher / NULL target / NULL value all report failure.
    CHECK(yse_patcher_pass_bang(nullptr, "cutoff") == 0);
    CHECK(yse_patcher_pass_bang(p, nullptr) == 0);
    CHECK(yse_patcher_pass_int(nullptr, 1, "cutoff") == 0);
    CHECK(yse_patcher_pass_int(p, 1, nullptr) == 0);
    CHECK(yse_patcher_pass_float(nullptr, 1.f, "cutoff") == 0);
    CHECK(yse_patcher_pass_float(p, 1.f, nullptr) == 0);
    CHECK(yse_patcher_pass_string(nullptr, "v", "cutoff") == 0);
    CHECK(yse_patcher_pass_string(p, nullptr, "cutoff") == 0);
    CHECK(yse_patcher_pass_string(p, "v", nullptr) == 0);

    yse_patcher_destroy(p);
  }

  // ─── send callback (issue #907) ────────────────────────────────────────────

  TEST_CASE("c-api patcher: the send callback receives every unmatched pass_* kind (#907)") {
    if (!capilowcov::ensureOffline()) return; // engine unavailable → skip

    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    yse_patcher_init(p, 2);
    REQUIRE(yse_patcher_create_object(p, kReceive, "inside") != nullptr);

    SendLog log;
    REQUIRE(yse_patcher_set_send_callback(p, &SendLog::record, &log) == YSE_OK);

    // Nothing receives "out": each kind reaches the host and reports 1.
    CHECK(yse_patcher_pass_bang(p, "out") == 1);
    CHECK(yse_patcher_pass_int(p, 42, "out") == 1);
    CHECK(yse_patcher_pass_float(p, 0.25f, "out") == 1);
    CHECK(yse_patcher_pass_string(p, "open sesame", "out") == 1);

    const std::vector<SendMsg> got = log.take();
    REQUIRE(got.size() == 4u);
    for (const SendMsg& m : got)
      CHECK(m.address == "out");
    CHECK(got[0].kind == YSE_OUT_BANG);
    CHECK((got[0].i == 0 && got[0].f == 0.f && !got[0].hasS));
    CHECK(got[1].kind == YSE_OUT_INT);
    CHECK((got[1].i == 42 && got[1].f == 0.f && !got[1].hasS));
    CHECK(got[2].kind == YSE_OUT_FLOAT);
    CHECK((got[2].i == 0 && got[2].f == 0.25f && !got[2].hasS));
    CHECK(got[3].kind == YSE_OUT_LIST);
    CHECK(got[3].hasS);
    CHECK(got[3].s == "open sesame");

    // A name the patch does receive stays inside it.
    CHECK(yse_patcher_pass_int(p, 7, "inside") == 1);
    CHECK(log.take().empty());

    // Cleared: back to "no receiver" answering 0, and nothing is delivered.
    REQUIRE(yse_patcher_set_send_callback(p, nullptr, nullptr) == YSE_OK);
    CHECK(yse_patcher_pass_bang(p, "out") == 0);
    CHECK(yse_patcher_pass_string(p, "v", "out") == 0);
    CHECK(log.take().empty());

    yse_patcher_destroy(p);
  }

  TEST_CASE("c-api patcher: a .s inside the patch reaches the send callback (#907)") {
    if (!capilowcov::ensureOffline()) return; // engine unavailable → skip

    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    yse_patcher_init(p, 2);
    YsePHandle* send = yse_patcher_create_object(p, ".s", "toHost");
    REQUIRE(send != nullptr);

    SendLog log;
    REQUIRE(yse_patcher_set_send_callback(p, &SendLog::record, &log) == YSE_OK);

    // The host drives the patch; the patch talks back by the .s's own name.
    yse_phandle_set_bang(send, 0);
    yse_phandle_set_int(send, 0, 3);
    yse_phandle_set_float(send, 0, 1.5f);
    yse_phandle_set_list(send, 0, "a b c");

    const std::vector<SendMsg> got = log.take();
    REQUIRE(got.size() == 4u);
    for (const SendMsg& m : got)
      CHECK(m.address == "toHost");
    CHECK(got[0].kind == YSE_OUT_BANG);
    CHECK(got[1].kind == YSE_OUT_INT);
    CHECK(got[1].i == 3);
    CHECK(got[2].kind == YSE_OUT_FLOAT);
    CHECK(got[2].f == 1.5f);
    CHECK(got[3].kind == YSE_OUT_LIST);
    CHECK(got[3].s == "a b c");

    // Once a .r in the patch answers the name, the message stays inside.
    REQUIRE(yse_patcher_create_object(p, kReceive, "toHost") != nullptr);
    yse_phandle_set_int(send, 0, 4);
    CHECK(log.take().empty());

    yse_patcher_destroy(p);
  }

  TEST_CASE("c-api patcher: send callback install before init, replace, and NULL safety (#907)") {
    if (!capilowcov::ensureOffline()) return; // engine unavailable → skip

    CHECK(yse_patcher_set_send_callback(nullptr, &SendLog::record, nullptr) ==
          YSE_ERR_INVALID_HANDLE);
    yse_patcher_free_message(nullptr); // documented no-op

    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    SendLog first;
    SendLog second;
    // Installed before init: kept and applied by init, like a stashed name.
    REQUIRE(yse_patcher_set_send_callback(p, &SendLog::record, &first) == YSE_OK);
    yse_patcher_init(p, 2);
    CHECK(yse_patcher_pass_bang(p, "x") == 1);
    CHECK(first.take().size() == 1u);

    // A re-install replaces: the new pair gets the message, the old one not.
    REQUIRE(yse_patcher_set_send_callback(p, &SendLog::record, &second) == YSE_OK);
    CHECK(yse_patcher_pass_bang(p, "x") == 1);
    CHECK(first.take().empty());
    CHECK(second.take().size() == 1u);

    // Cleared before init on a fresh patcher: init installs nothing.
    YsePatcher* q = yse_patcher_create();
    REQUIRE(q != nullptr);
    REQUIRE(yse_patcher_set_send_callback(q, &SendLog::record, &first) == YSE_OK);
    REQUIRE(yse_patcher_set_send_callback(q, nullptr, nullptr) == YSE_OK);
    yse_patcher_init(q, 2);
    CHECK(yse_patcher_pass_bang(q, "x") == 0);
    CHECK(first.take().empty());

    yse_patcher_destroy(q);
    yse_patcher_destroy(p);
  }

  TEST_CASE("c-api patcher: a timer-driven .s calls back off the host thread while it "
            "re-installs, and destroy is the last word (#907)") {
    // The callback's second thread: a millisecond .metro ticks on its timer
    // worker, and each tick's bang runs the .s — and so the callback — there.
    // The host meanwhile flips between two (cb, user_data) pairs; every call
    // must see a matched pair. Once destroy returns, nothing calls back.
    if (!capilowcov::ensureOffline()) return; // engine unavailable → skip
    const TestHelpers::DeviceTime realTime;

    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    yse_patcher_init(p, 2);
    YsePHandle* metro = yse_patcher_create_object(p, kMetro, nullptr);
    YsePHandle* send = yse_patcher_create_object(p, ".s", "tick");
    REQUIRE(metro != nullptr);
    REQUIRE(send != nullptr);
    yse_patcher_connect(p, metro, 0, send, 0);

    PairCheck a{&PairCheck::recordA, 'A'};
    PairCheck b{&PairCheck::recordB, 'B'};
    REQUIRE(yse_patcher_set_send_callback(p, a.cb, &a) == YSE_OK);

    const std::thread::id host = std::this_thread::get_id();
    a.host = host;
    b.host = host;
    yse_phandle_set_int(metro, 1, 1); // 1 ms period
    yse_phandle_set_int(metro, 0, 1); // start

    // Re-install until the timer thread has called back a fair number of
    // times, bounded so a stalled timer fails rather than hangs.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    for (int n = 0; (a.offHost.load() + b.offHost.load()) < 50; ++n) {
      if (std::chrono::steady_clock::now() > deadline) break;
      PairCheck& next = (n % 2 == 0) ? b : a;
      REQUIRE(yse_patcher_set_send_callback(p, next.cb, &next) == YSE_OK);
      std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    CHECK(a.offHost.load() + b.offHost.load() >= 50);
    CHECK(a.mismatched.load() == 0);
    CHECK(b.mismatched.load() == 0);

    // Metro still running: destroy must wait out any call in progress and
    // leave nothing to call back afterwards.
    yse_patcher_destroy(p);
    const int after = a.calls.load() + b.calls.load();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(a.calls.load() + b.calls.load() == after);
  }

  // ─── render-path sends (issue #1353) ───────────────────────────────────────

  TEST_CASE("c-api patcher: a .s fired while the patch renders reaches the send callback "
            "(#1353)") {
    // pass_* values reach their .r at the top of a block, on the audio thread,
    // so the .s behind it fires while the patch renders. With no .r for its
    // name, every kind reaches the host, in order, on an engine thread.
    REQUIRE(capilowcov::ensureOffline());
    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    REQUIRE(yse_patcher_init(p, 1) == YSE_OK);
    YsePHandle* in = yse_patcher_create_object(p, kReceive, "in");
    YsePHandle* out = yse_patcher_create_object(p, ".s", "out");
    REQUIRE(in != nullptr);
    REQUIRE(out != nullptr);
    yse_patcher_connect(p, in, 0, out, 0);

    RenderLog log;
    REQUIRE(yse_patcher_set_send_callback(p, &RenderLog::record, &log) == YSE_OK);

    YseSound* snd = yse_sound_create();
    REQUIRE(snd != nullptr);
    REQUIRE(yse_sound_load_patcher(snd, p, yse_channel_master(), 0.f) == YSE_OK);
    yse_sound_play(snd);
    capilowcov::pump(10);

    CHECK(yse_patcher_pass_bang(p, "in") == 1);
    CHECK(yse_patcher_pass_int(p, 42, "in") == 1);
    CHECK(yse_patcher_pass_float(p, 0.25f, "in") == 1);
    CHECK(yse_patcher_pass_string(p, "open sesame", "in") == 1);
    REQUIRE(log.waitFor(4));
    capilowcov::pump(5); // nothing more arrives

    {
      const std::lock_guard<std::mutex> lk(log.mtx);
      REQUIRE(log.msgs.size() == 4u);
      for (const SendMsg& m : log.msgs)
        CHECK(m.address == "out");
      CHECK(log.msgs[0].kind == YSE_OUT_BANG);
      CHECK(log.msgs[1].kind == YSE_OUT_INT);
      CHECK(log.msgs[1].i == 42);
      CHECK(log.msgs[2].kind == YSE_OUT_FLOAT);
      CHECK(log.msgs[2].f == 0.25f);
      CHECK(log.msgs[3].kind == YSE_OUT_LIST);
      CHECK(log.msgs[3].s == "open sesame");
      for (const std::thread::id& t : log.threads)
        CHECK(t != std::this_thread::get_id());
    }

    // Once a .r in the patch answers the name, the value stays inside.
    REQUIRE(yse_patcher_create_object(p, kReceive, "out") != nullptr);
    CHECK(yse_patcher_pass_int(p, 7, "in") == 1);
    capilowcov::pump(20);
    CHECK(log.count() == 4u);

    yse_sound_stop(snd);
    capilowcov::pump(5);
    yse_sound_destroy(snd);
    capilowcov::pump(5);
    yse_patcher_destroy(p);
  }

  TEST_CASE("c-api patcher: a .coll read's file outlet reaches the send callback (#1353)") {
    // The flow dart-yse needs: the file outlet is the only sign a read has
    // landed, and it fires while the patch renders. Both the bare bang and a
    // number made from it reach the host.
    REQUIRE(capilowcov::ensureOffline());
    namespace fs = std::filesystem;
    const fs::path folder = TestHelpers::tempRoot() / "yse_capi_render_send_1353";
    std::error_code ec;
    fs::remove_all(folder, ec);
    fs::create_directories(folder);
    const fs::path file = folder / "notes.coll";
    {
      std::ofstream f(file, std::ios::binary);
      f << "0, 60;\n";
    }

    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    REQUIRE(yse_patcher_init(p, 1) == YSE_OK);
    YsePHandle* coll = yse_patcher_create_object(p, kColl, nullptr);
    YsePHandle* loaded = yse_patcher_create_object(p, ".s", "loaded");
    YsePHandle* seven = yse_patcher_create_object(p, kInt, "7");
    YsePHandle* loadedInt = yse_patcher_create_object(p, ".s", "loadedInt");
    REQUIRE(coll != nullptr);
    REQUIRE(loaded != nullptr);
    REQUIRE(seven != nullptr);
    REQUIRE(loadedInt != nullptr);
    yse_patcher_connect(p, coll, 3, loaded, 0);
    yse_patcher_connect(p, coll, 3, seven, 0);
    yse_patcher_connect(p, seven, 0, loadedInt, 0);

    RenderLog log;
    REQUIRE(yse_patcher_set_send_callback(p, &RenderLog::record, &log) == YSE_OK);

    YseSound* snd = yse_sound_create();
    REQUIRE(snd != nullptr);
    REQUIRE(yse_sound_load_patcher(snd, p, yse_channel_master(), 0.f) == YSE_OK);
    yse_sound_play(snd);
    capilowcov::pump(10);

    const std::string read = "read " + file.string();
    yse_phandle_set_list(coll, 0, read.c_str());
    REQUIRE(log.waitFor(2));
    capilowcov::pump(5);
    {
      const std::lock_guard<std::mutex> lk(log.mtx);
      REQUIRE(log.msgs.size() == 2u);
      // Fan-out order is the patch's business; each arrives once.
      int bangs = 0;
      int ints = 0;
      for (const SendMsg& m : log.msgs) {
        if (m.address == "loaded" && m.kind == YSE_OUT_BANG) ++bangs;
        if (m.address == "loadedInt" && m.kind == YSE_OUT_INT && m.i == 7) ++ints;
      }
      CHECK(bangs == 1);
      CHECK(ints == 1);
    }

    yse_sound_stop(snd);
    capilowcov::pump(5);
    yse_sound_destroy(snd);
    capilowcov::pump(5);
    yse_patcher_destroy(p);
    fs::remove_all(folder, ec);
  }

  TEST_CASE("c-api patcher: render-path sends keep their order and drop past a full queue "
            "(#1353)") {
    // The host holds the engine's drain inside its callback while one block
    // sends 300 numbers. The queue keeps the first 256 and drops the rest;
    // once released, the host gets exactly those, in order. An offline render
    // waits for the drain (issue #1684), so while it is held the blocks are
    // rendered as a device does.
    REQUIRE(capilowcov::ensureOffline());
    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    REQUIRE(yse_patcher_init(p, 1) == YSE_OK);
    YsePHandle* first = yse_patcher_create_object(p, kReceive, "first");
    YsePHandle* hold = yse_patcher_create_object(p, ".s", "hold");
    YsePHandle* go = yse_patcher_create_object(p, kReceive, "go");
    YsePHandle* uzi = yse_patcher_create_object(p, ".uzi", "300");
    YsePHandle* out = yse_patcher_create_object(p, ".s", "out");
    REQUIRE(first != nullptr);
    REQUIRE(hold != nullptr);
    REQUIRE(go != nullptr);
    REQUIRE(uzi != nullptr);
    REQUIRE(out != nullptr);
    yse_patcher_connect(p, first, 0, hold, 0);
    yse_patcher_connect(p, go, 0, uzi, 0);
    yse_patcher_connect(p, uzi, 2, out, 0); // the index, 1 to 300

    RenderLog log;
    log.holdAt = "hold";
    REQUIRE(yse_patcher_set_send_callback(p, &RenderLog::record, &log) == YSE_OK);

    YseSound* snd = yse_sound_create();
    REQUIRE(snd != nullptr);
    REQUIRE(yse_sound_load_patcher(snd, p, yse_channel_master(), 0.f) == YSE_OK);
    yse_sound_play(snd);
    capilowcov::pump(10);

    CHECK(yse_patcher_pass_bang(p, "first") == 1);
    REQUIRE(TestHelpers::pacedPump(
        5000, [&log] { return log.holding.load(); }, [] { TestHelpers::renderAsDevice(); }, 2));

    CHECK(yse_patcher_pass_bang(p, "go") == 1);
    TestHelpers::renderAsDevice(10); // the .uzi runs in one of these blocks
    log.released.store(true);
    REQUIRE(log.waitFor(1 + 256));
    capilowcov::pump(10); // and nothing past the queue's size arrives later

    {
      const std::lock_guard<std::mutex> lk(log.mtx);
      REQUIRE(log.msgs.size() == 1u + 256u);
      CHECK(log.msgs[0].address == "hold");
      bool inOrder = true;
      for (std::size_t n = 1; n < log.msgs.size(); ++n) {
        const SendMsg& m = log.msgs[n];
        if (m.address != "out" || m.kind != YSE_OUT_INT || m.i != static_cast<int>(n)) {
          inOrder = false;
        }
      }
      CHECK(inOrder);
    }

    yse_sound_stop(snd);
    capilowcov::pump(5);
    yse_sound_destroy(snd);
    capilowcov::pump(5);
    yse_patcher_destroy(p);
  }

  // ─── engine RNG seeding (issue #908) ───────────────────────────────────────

  TEST_CASE("c-api patcher: yse_random_seed makes a .random patch replay, yse_randomize "
            "moves it (#908)") {
    // The user-visible contract: a host seeds the engine generator through the
    // C ABI and a patch's .random draws replay. Drawn on this thread, which has
    // already drawn before — so the replay also proves a seed reaches a thread
    // whose stream was already running, not only fresh ones.
    if (!capilowcov::ensureOffline()) return; // engine unavailable → skip

    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    yse_patcher_init(p, 2);
    YsePHandle* random = yse_patcher_create_object(p, ".random", "1000000");
    YsePHandle* send = yse_patcher_create_object(p, ".s", "rng");
    REQUIRE(random != nullptr);
    REQUIRE(send != nullptr);
    yse_patcher_connect(p, random, 0, send, 0);

    SendLog log;
    REQUIRE(yse_patcher_set_send_callback(p, &SendLog::record, &log) == YSE_OK);

    auto draw = [&](int n) {
      for (int i = 0; i < n; ++i)
        yse_phandle_set_bang(random, 0);
      std::vector<int> values;
      for (const SendMsg& m : log.take()) {
        CHECK(m.kind == YSE_OUT_INT);
        values.push_back(m.i);
      }
      return values;
    };

    const int kN = 16;
    CHECK(draw(3).size() == 3u); // this thread's stream is running before the seed

    yse_random_seed(4242);
    const std::vector<int> first = draw(kN);
    REQUIRE(first.size() == static_cast<size_t>(kN));

    draw(5); // advance, then publish the same seed again
    yse_random_seed(4242);
    CHECK(draw(kN) == first);

    yse_random_seed(4243);
    CHECK(draw(kN) != first);

    yse_randomize();
    CHECK(draw(kN) != first);

    yse_patcher_destroy(p);
  }

  TEST_CASE("c-api patcher: two .random with the same seed argument send the same numbers, "
            "and `seed <n>` replays them (#1236)") {
    // The issue's user-visible contract, through the C ABI a host drives: a
    // seed argument makes a .random replayable on its own, whatever else draws
    // on the thread — here the two objects are banged interleaved, which on
    // one shared stream would hand them different numbers.
    if (!capilowcov::ensureOffline()) return; // engine unavailable → skip

    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    yse_patcher_init(p, 2);
    YsePHandle* a = yse_patcher_create_object(p, ".random", "1000000 4242");
    YsePHandle* b = yse_patcher_create_object(p, ".random", "1000000 4242");
    YsePHandle* other = yse_patcher_create_object(p, ".random", "1000000 4243");
    YsePHandle* sa = yse_patcher_create_object(p, ".s", "a");
    YsePHandle* sb = yse_patcher_create_object(p, ".s", "b");
    YsePHandle* so = yse_patcher_create_object(p, ".s", "o");
    REQUIRE(a != nullptr);
    REQUIRE(b != nullptr);
    REQUIRE(other != nullptr);
    REQUIRE(sa != nullptr);
    REQUIRE(sb != nullptr);
    REQUIRE(so != nullptr);
    yse_patcher_connect(p, a, 0, sa, 0);
    yse_patcher_connect(p, b, 0, sb, 0);
    yse_patcher_connect(p, other, 0, so, 0);

    SendLog log;
    REQUIRE(yse_patcher_set_send_callback(p, &SendLog::record, &log) == YSE_OK);

    const int kN = 32;
    for (int i = 0; i < kN; ++i) {
      yse_phandle_set_bang(a, 0);
      yse_random_seed(static_cast<unsigned int>(i + 1)); // the engine stream must not matter
      yse_phandle_set_bang(b, 0);
      yse_phandle_set_bang(other, 0);
    }
    std::vector<int> fromA, fromB, fromOther;
    for (const SendMsg& m : log.take()) {
      REQUIRE(m.kind == YSE_OUT_INT);
      if (m.address == "a") fromA.push_back(m.i);
      if (m.address == "b") fromB.push_back(m.i);
      if (m.address == "o") fromOther.push_back(m.i);
    }
    REQUIRE(fromA.size() == static_cast<size_t>(kN));
    CHECK(fromA == fromB);
    CHECK(fromOther.size() == static_cast<size_t>(kN));
    CHECK(fromOther != fromA);

    // `seed <n>` on the left inlet restarts the sequence and sends nothing.
    yse_phandle_set_list(a, 0, "seed 4242");
    CHECK(log.take().empty());
    for (int i = 0; i < kN; ++i)
      yse_phandle_set_bang(a, 0);
    std::vector<int> replay;
    for (const SendMsg& m : log.take())
      replay.push_back(m.i);
    CHECK(replay == fromA);

    yse_patcher_destroy(p);
  }

  // ─── pHandle accessors ─────────────────────────────────────────────────────

  TEST_CASE("c-api phandle: type / name / params / gui strings round-trip") {
    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    yse_patcher_init(p, 2);

    YsePHandle* h = yse_patcher_create_object(p, kInt, "7");
    REQUIRE(h != nullptr);

    CHECK(readString([h](char* b, size_t c) { return yse_phandle_get_type(h, b, c); }) == kInt);
    // Name and params are whatever the object reports; the contract under test
    // is that the size query and the fill agree.
    const std::string name =
        readString([h](char* b, size_t c) { return yse_phandle_get_name(h, b, c); });
    CHECK(name.size() == yse_phandle_get_name(h, nullptr, 0));
    const std::string params =
        readString([h](char* b, size_t c) { return yse_phandle_get_params(h, b, c); });
    CHECK(params.size() == yse_phandle_get_params(h, nullptr, 0));

    yse_phandle_set_params(h, "9");
    CHECK(yse_phandle_get_params(h, nullptr, 0) > 0u);

    // GUI properties are a free-form key/value store on the handle.
    yse_phandle_set_gui_property(h, "x", "120");
    CHECK(readString([h](char* b, size_t c) {
            return yse_phandle_get_gui_property(h, "x", b, c);
          }) == "120");
    // A NULL value clears rather than crashing.
    yse_phandle_set_gui_property(h, "x", nullptr);
    CHECK(readString([h](char* b, size_t c) {
            return yse_phandle_get_gui_property(h, "x", b, c);
          }).empty());
    // An unknown key reads back empty.
    CHECK(yse_phandle_get_gui_property(h, "never_set", nullptr, 0) == 0u);

    const std::string guiValue =
        readString([h](char* b, size_t c) { return yse_phandle_get_gui_value(h, b, c); });
    CHECK(guiValue.size() == yse_phandle_get_gui_value(h, nullptr, 0));

    yse_patcher_destroy(p);
  }

  TEST_CASE("c-api phandle: a malformed set_params is reported, not thrown across the ABI (#901)") {
    // `.i`'s param is an int, so a non-number makes the re-parse's std::stoi
    // throw. Before #901 that exception escaped the extern "C" function and
    // terminated the host; now the barrier reports it through yse_last_error()
    // and the object keeps the params it had.
    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    yse_patcher_init(p, 2);

    YsePHandle* h = yse_patcher_create_object(p, kInt, "7");
    REQUIRE(h != nullptr);
    const std::string before =
        readString([h](char* b, size_t c) { return yse_phandle_get_params(h, b, c); });

    yse_clear_last_error();
    yse_phandle_set_params(h, "not_a_number");
    CHECK(std::strlen(yse_last_error()) > 0u);
    CHECK(readString([h](char* b, size_t c) { return yse_phandle_get_params(h, b, c); }) == before);

    // The handle is still usable afterwards: a well-formed re-parse lands.
    yse_clear_last_error();
    yse_phandle_set_params(h, "9");
    CHECK(std::strlen(yse_last_error()) == 0u);
    CHECK(readString([h](char* b, size_t c) { return yse_phandle_get_params(h, b, c); }) == "9");

    yse_patcher_destroy(p);
  }

  TEST_CASE("c-api phandle: a throw in a set_bang / int / float cascade is reported, not "
            "thrown across the ABI (#953)") {
    if (!capilowcov::ensureOffline()) return; // engine unavailable → skip

    // The setters run the handler cascade on this thread: a .s whose name no
    // .r answers hands the value to the patcher's oscHandler. A C++ handler
    // may throw — it is ordinary C++ API — and before #953 only the list
    // setter stopped that at the ABI; the other three let it escape the
    // extern "C" function and terminate the host.
    struct ThrowingHandler final : YSE::oscHandler {
      void Send(const std::string&) override {
        throw std::runtime_error("handler refused bang");
      }
      void Send(const std::string&, int) override {
        throw std::runtime_error("handler refused int");
      }
      void Send(const std::string&, float) override {
        throw std::runtime_error("handler refused float");
      }
      void Send(const std::string&, const std::string&) override {
        throw std::runtime_error("handler refused list");
      }
    };
    ThrowingHandler handler; // outlives p: destroy detaches it first

    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    REQUIRE(yse_patcher_init(p, 2) == YSE_OK);
    YsePHandle* send = yse_patcher_create_object(p, ".s", "nowhere");
    REQUIRE(send != nullptr);
    yse_c::patcher_from_handle(p)->SetOscHandler(&handler);

    yse_clear_last_error();
    yse_phandle_set_bang(send, 0);
    CHECK(std::string(yse_last_error()) == "handler refused bang");

    yse_clear_last_error();
    yse_phandle_set_int(send, 0, 3);
    CHECK(std::string(yse_last_error()) == "handler refused int");

    yse_clear_last_error();
    yse_phandle_set_float(send, 0, 1.5f);
    CHECK(std::string(yse_last_error()) == "handler refused float");

    yse_clear_last_error();
    yse_phandle_set_list(send, 0, "a b");
    CHECK(std::string(yse_last_error()) == "handler refused list");

    // The patcher is still usable: once a .r answers the name, the value stays
    // inside and never reaches the throwing handler.
    REQUIRE(yse_patcher_create_object(p, kReceive, "nowhere") != nullptr);
    yse_clear_last_error();
    yse_phandle_set_float(send, 0, 2.5f);
    CHECK(std::strlen(yse_last_error()) == 0u);

    yse_patcher_destroy(p);
  }

  TEST_CASE("c-api phandle: a malformed set_params on a rebuilt object keeps the old one (#915)") {
    // `.i` above re-parses through the scalar plan, which throws before
    // anything is allocated. `.gate` registers parse/clear callbacks, so a
    // live set_params takes the structural rebuild instead: the patcher builds
    // a replacement and re-parses *that*, and its int param makes std::stoi
    // throw there. Before #915 the half-built replacement was leaked (ASan's
    // leak checker names it); now it is freed and the published object —
    // params, outlets and wiring — is untouched and still rebuildable.
    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    yse_patcher_init(p, 2);

    YsePHandle* gate = yse_patcher_create_object(p, ".gate", "3");
    YsePHandle* sink = yse_patcher_create_object(p, kInt, "");
    REQUIRE(gate != nullptr);
    REQUIRE(sink != nullptr);
    yse_patcher_connect(p, gate, 2, sink, 0);
    REQUIRE(yse_phandle_get_outputs(gate) == 3);
    REQUIRE(yse_phandle_get_connections(gate, 2) == 1u);

    yse_clear_last_error();
    yse_phandle_set_params(gate, "not_a_number");
    CHECK(std::strlen(yse_last_error()) > 0u);
    CHECK(readString([gate](char* b, size_t c) { return yse_phandle_get_params(gate, b, c); }) ==
          "3");
    CHECK(yse_phandle_get_outputs(gate) == 3);
    CHECK(yse_phandle_get_connections(gate, 2) == 1u);

    // A well-formed rebuild still lands on the same handle and keeps the cord.
    yse_clear_last_error();
    yse_phandle_set_params(gate, "4");
    CHECK(std::strlen(yse_last_error()) == 0u);
    CHECK(yse_phandle_get_outputs(gate) == 4);
    CHECK(yse_phandle_get_connections(gate, 2) == 1u);

    yse_patcher_destroy(p);
  }

  TEST_CASE("c-api patcher: a create whose args fail to parse leaves nothing behind (#919)") {
    // `.gate`'s int param makes std::stoi throw on a malformed creation arg.
    // Before #919 the freshly built object was held in a raw pointer across
    // that parse and leaked (ASan's leak checker names the gGate); now it is
    // freed, the create reports the error and returns NULL, and the patcher is
    // left exactly as it was — no extra object, no change to the saved patch —
    // so later creates still work.
    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    yse_patcher_init(p, 2);

    YsePHandle* first = yse_patcher_create_object(p, ".gate", "2");
    REQUIRE(first != nullptr);
    const unsigned int objectsBefore = yse_patcher_objects(p);
    const std::string jsonBefore =
        readString([p](char* b, size_t c) { return yse_patcher_dump_json(p, b, c); });

    yse_clear_last_error();
    CHECK(yse_patcher_create_object(p, ".gate", "not_a_number") == nullptr);
    CHECK(std::strlen(yse_last_error()) > 0u);
    CHECK(yse_patcher_objects(p) == objectsBefore);
    CHECK(readString([p](char* b, size_t c) { return yse_patcher_dump_json(p, b, c); }) ==
          jsonBefore);

    // A well-formed create afterwards lands and can be wired as usual.
    yse_clear_last_error();
    YsePHandle* second = yse_patcher_create_object(p, ".gate", "3");
    REQUIRE(second != nullptr);
    CHECK(std::strlen(yse_last_error()) == 0u);
    CHECK(yse_patcher_objects(p) == objectsBefore + 1u);
    CHECK(yse_phandle_get_outputs(second) == 3);
    yse_patcher_connect(p, first, 1, second, 0);
    CHECK(yse_phandle_get_connections(first, 1) == 1u);

    yse_patcher_destroy(p);
  }

  TEST_CASE("c-api patcher: creation arguments split on runs of whitespace (#936)") {
    // Two spaces in a row, or a leading one, used to hand std::stof an empty
    // token: create returned NULL with std::invalid_argument's text in
    // yse_last_error(). A tab was no separator at all.
    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    yse_patcher_init(p, 2);

    for (const char* args : {"0  10", " 0 10", "0\t10"}) {
      CAPTURE(args);
      yse_clear_last_error();
      YsePHandle* clip = yse_patcher_create_object(p, ".clip", args);
      REQUIRE(clip != nullptr);
      CHECK(std::strlen(yse_last_error()) == 0u);
      CHECK(readString([clip](char* b, size_t c) { return yse_phandle_get_params(clip, b, c); }) ==
            args);
    }

    yse_clear_last_error();
    YsePHandle* gate = yse_patcher_create_object(p, ".gate", "  3  ");
    REQUIRE(gate != nullptr);
    CHECK(std::strlen(yse_last_error()) == 0u);
    CHECK(yse_phandle_get_outputs(gate) == 3);

    yse_patcher_destroy(p);
  }

  TEST_CASE("c-api phandle: the GUI value protocol's cell form mirrors the engine") {
    // Issue #551. `.i` is a scalar control, so it is the one-cell case: it
    // reports one cell, cell 0 is exactly the whole-state read, and
    // everything past the end is empty. Since the #846 migration it also
    // claims the write round trip — the string the read produces goes back
    // through set_list, and "set 0 <value>" writes the one cell.
    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    yse_patcher_init(p, 2);

    YsePHandle* h = yse_patcher_create_object(p, kInt, "7");
    REQUIRE(h != nullptr);
    yse_phandle_set_int(h, 0, 42);

    CHECK(yse_phandle_get_gui_value_count(h) == 1u);
    CHECK(yse_phandle_gui_value_is_settable(h) == 1);

    const std::string whole =
        readString([h](char* b, size_t c) { return yse_phandle_get_gui_value(h, b, c); });
    const std::string cell0 =
        readString([h](char* b, size_t c) { return yse_phandle_get_gui_value_at(h, 0, b, c); });
    CHECK(cell0 == whole);
    CHECK(cell0 == "42");
    CHECK(cell0.size() == yse_phandle_get_gui_value_at(h, 0, nullptr, 0));

    // The write half the settable answer promises, driven through the ABI:
    // the cell form writes the one cell, and the whole-state form is the
    // exact string the read produced.
    yse_phandle_set_list(h, 0, "set 0 7");
    CHECK(readString([h](char* b, size_t c) { return yse_phandle_get_gui_value(h, b, c); }) == "7");
    yse_phandle_set_list(h, 0, whole.c_str());
    CHECK(readString([h](char* b, size_t c) { return yse_phandle_get_gui_value(h, b, c); }) ==
          whole);

    // Past the end is empty rather than the value again — the count can shrink
    // under a live set_params between a host's count read and its cell reads.
    char buf[16];
    buf[0] = 'x';
    CHECK(yse_phandle_get_gui_value_at(h, 1, buf, sizeof(buf)) == 0u);
    CHECK(buf[0] == '\0');
    CHECK(yse_phandle_get_gui_value_at(h, 4000000u, nullptr, 0) == 0u);

    // NULL is a no-object answer, not a one-cell one: a host looping to the
    // count must be handed nothing to read.
    CHECK(yse_phandle_get_gui_value_count(nullptr) == 0u);
    CHECK(yse_phandle_gui_value_is_settable(nullptr) == 0);
    buf[0] = 'x';
    CHECK(yse_phandle_get_gui_value_at(nullptr, 0, buf, sizeof(buf)) == 0u);
    CHECK(buf[0] == '\0');
    CHECK(yse_phandle_get_gui_value_at(nullptr, 0, nullptr, 0) == 0u);

    yse_patcher_destroy(p);
  }

  TEST_CASE("c-api phandle: multi-cell GUI controls report every cell through the ABI (#913)") {
    // The structured half of the protocol, which the one-cell .i above cannot
    // reach: a count above one, cells that differ from each other and from the
    // whole-state string, and the "set <index> <value>" cell write landing on
    // the one cell it names.
    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    yse_patcher_init(p, 2);

    SUBCASE(".rslider: two cells, low end first") {
      YsePHandle* h = yse_patcher_create_object(p, kRSlider, "0 127");
      REQUIRE(h != nullptr);
      CHECK(yse_phandle_gui_value_is_settable(h) == 1);
      CHECK(yse_phandle_get_gui_value_count(h) == 2u);

      yse_phandle_set_list(h, 0, "30 60");
      CHECK(readCells(h) == std::vector<float>{30.f, 60.f});
      CHECK(readWhole(h) == readCells(h));

      yse_phandle_set_list(h, 0, "set 1 90");
      CHECK(readCells(h) == std::vector<float>{30.f, 90.f});

      // Written high-then-low, the cells still present the range ordered.
      yse_phandle_set_list(h, 0, "80 20");
      CHECK(readCells(h) == std::vector<float>{20.f, 80.f});

      // Cell 0 is one end, not the whole state as on a scalar control.
      const std::string cell0 =
          readString([h](char* b, size_t c) { return yse_phandle_get_gui_value_at(h, 0, b, c); });
      const std::string whole =
          readString([h](char* b, size_t c) { return yse_phandle_get_gui_value(h, b, c); });
      CHECK(cell0 != whole);
      CHECK(yse_phandle_get_gui_value_at(h, 2, nullptr, 0) == 0u);
    }

    SUBCASE(".multislider: the count follows the bank") {
      YsePHandle* h = yse_patcher_create_object(p, kMultiSlider, "4 0 127");
      REQUIRE(h != nullptr);
      CHECK(yse_phandle_gui_value_is_settable(h) == 1);
      CHECK(yse_phandle_get_gui_value_count(h) == 4u);

      yse_phandle_set_list(h, 0, "10 20 30 40");
      CHECK(readCells(h) == std::vector<float>{10.f, 20.f, 30.f, 40.f});
      yse_phandle_set_list(h, 0, "set 2 99");
      CHECK(readCells(h) == std::vector<float>{10.f, 20.f, 99.f, 40.f});
      CHECK(readWhole(h) == readCells(h));

      // A longer list reshapes the bank, and the count a host loops to follows.
      yse_phandle_set_list(h, 0, "9 8 7 6 5 4");
      CHECK(yse_phandle_get_gui_value_count(h) == 6u);
      CHECK(readCells(h) == std::vector<float>{9.f, 8.f, 7.f, 6.f, 5.f, 4.f});
      CHECK(yse_phandle_get_gui_value_at(h, 6, nullptr, 0) == 0u);
    }

    SUBCASE(".matrixctrl: columns x rows cells, column-major") {
      YsePHandle* h = yse_patcher_create_object(p, kMatrixCtrl, "3 2 0 1");
      REQUIRE(h != nullptr);
      CHECK(yse_phandle_gui_value_is_settable(h) == 1);
      CHECK(yse_phandle_get_gui_value_count(h) == 6u);
      CHECK(readCells(h) == std::vector<float>(6, 0.f));

      // Max's <column> <row> <value>: cell (1, 0) of a two-row grid is index 2.
      yse_phandle_set_list(h, 0, "1 0 1");
      CHECK(readCells(h) == std::vector<float>{0.f, 0.f, 1.f, 0.f, 0.f, 0.f});
      // The protocol's flat-index write lands on the last cell.
      yse_phandle_set_list(h, 0, "set 5 1");
      CHECK(readCells(h) == std::vector<float>{0.f, 0.f, 1.f, 0.f, 0.f, 1.f});
      CHECK(readWhole(h) == readCells(h));
    }

    yse_patcher_destroy(p);
  }

  TEST_CASE("c-api phandle: .preset reports slot occupancy through its GUI cells (#1229)") {
    // What a host drawing the slot grid polls: the whole-state read stays the
    // active slot alone, and cells 1..slots say which slots hold a snapshot —
    // including a cable-style `clear <n>` of a slot that is not the active
    // one, which moves nothing else a host can see.
    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    yse_patcher_init(p, 2);
    YsePHandle* preset = yse_patcher_create_object(p, kPreset, "4");
    YsePHandle* pad = yse_patcher_create_object(p, kXYSlider, "0 127 0 127");
    REQUIRE(preset != nullptr);
    REQUIRE(pad != nullptr);

    CHECK(yse_phandle_gui_value_is_settable(preset) == 0);
    CHECK(yse_phandle_get_gui_value_count(preset) == 5u);

    const auto whole = [preset] {
      return readString(
          [preset](char* b, size_t c) { return yse_phandle_get_gui_value(preset, b, c); });
    };
    const auto cell = [preset](unsigned int i) {
      return readString(
          [preset, i](char* b, size_t c) { return yse_phandle_get_gui_value_at(preset, i, b, c); });
    };
    const auto occupancy = [&cell] {
      std::string out;
      for (unsigned int i = 1; i <= 4; i++)
        out += cell(i);
      return out;
    };

    CHECK(whole() == "-1");
    CHECK(cell(0) == "-1");
    CHECK(occupancy() == "0000");

    yse_phandle_set_list(pad, 0, "10 20");
    yse_phandle_set_list(preset, 0, "store 0");
    yse_phandle_set_list(preset, 0, "store 2");
    CHECK(whole() == "2");
    CHECK(cell(0) == "2");
    CHECK(occupancy() == "1010");

    yse_phandle_set_list(preset, 0, "clear 0");
    CHECK(whole() == "2");
    CHECK(occupancy() == "0010");

    yse_phandle_set_list(preset, 0, "clearall");
    CHECK(whole() == "-1");
    CHECK(occupancy() == "0000");

    // Past the last slot is "", as for every object.
    CHECK(yse_phandle_get_gui_value_at(preset, 5, nullptr, 0) == 0u);

    yse_patcher_destroy(p);
  }

  // ─── one object's saved state (issue #1350) ────────────────────────────────

  TEST_CASE("c-api phandle: get_state / set_state carry a .coll's contents to a copy (#1350)") {
    // The host's duplicate: a copy built from type and parameters starts
    // empty, and set_state hands it the original's contents.
    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    REQUIRE(yse_patcher_init(p, 2) == YSE_OK);
    YsePHandle* coll = yse_patcher_create_object(p, kColl, nullptr);
    YsePHandle* copy = yse_patcher_create_object(p, kColl, nullptr);
    YsePHandle* sink = yse_patcher_create_object(p, kInt, nullptr);
    REQUIRE(coll != nullptr);
    REQUIRE(copy != nullptr);
    REQUIRE(sink != nullptr);
    yse_phandle_set_list(coll, 0, "1 60 64 67");
    yse_phandle_set_list(coll, 0, "2 72");

    const auto state = [](YsePHandle* h) {
      return readString([h](char* b, size_t c) { return yse_phandle_get_state(h, b, c); });
    };

    // The "state" value of the object's dump record.
    const std::string saved = state(coll);
    CHECK(saved.find("\"entries\"") != std::string::npos);
    CHECK(saved.find("60 64 67") != std::string::npos);
    const std::string dump =
        readString([p](char* b, size_t c) { return yse_patcher_dump_json(p, b, c); });
    CHECK(dump.find("60 64 67") != std::string::npos);

    // snprintf convention: full length on a size query and on truncation.
    const size_t need = yse_phandle_get_state(coll, nullptr, 0);
    CHECK(need == saved.size());
    char small[8];
    std::memset(small, '\1', sizeof(small));
    CHECK(yse_phandle_get_state(coll, small, sizeof(small)) == need);
    CHECK(std::strlen(small) == sizeof(small) - 1);

    // Nothing saved is the empty string, not a failure.
    CHECK(state(copy).empty());
    CHECK(yse_phandle_get_state(sink, nullptr, 0) == 0u);

    // The copy is rebuilt with the state and keeps its handle, ID and cords.
    yse_patcher_connect(p, copy, 0, sink, 0);
    const unsigned int id = yse_phandle_get_id(copy);
    CHECK(yse_phandle_set_state(copy, saved.c_str()) == 1);
    CHECK(state(copy) == saved);
    CHECK(yse_phandle_get_id(copy) == id);
    CHECK(yse_patcher_get_handle_from_id(p, id) == copy);
    CHECK(yse_phandle_get_connections(copy, 0) == 1u);
    CHECK(yse_phandle_get_connection_target(copy, 0, 0) == yse_phandle_get_id(sink));
    // And it answers from the restored contents.
    yse_phandle_set_int(copy, 0, 2);
    CHECK(readString([sink](char* b, size_t c) { return yse_phandle_get_gui_value(sink, b, c); }) ==
          "72");
    // The original is untouched.
    CHECK(state(coll) == saved);

    // Empty and null restore nothing and succeed.
    CHECK(yse_phandle_set_state(copy, "") == 1);
    CHECK(yse_phandle_set_state(copy, "null") == 1);
    CHECK(state(copy) == saved);

    // Refusals leave the object as it was and say why.
    yse_clear_last_error();
    CHECK(yse_phandle_set_state(copy, "{ not json") == 0);
    CHECK_FALSE(std::string(yse_last_error()).empty());
    yse_clear_last_error();
    CHECK(yse_phandle_set_state(copy, "{\"entries\": 5, \"x\": [1}") == 0);
    CHECK_FALSE(std::string(yse_last_error()).empty());
    yse_clear_last_error();
    CHECK(yse_phandle_set_state(copy, nullptr) == 0);
    CHECK_FALSE(std::string(yse_last_error()).empty());
    yse_clear_last_error();
    CHECK(yse_phandle_set_state(nullptr, saved.c_str()) == 0);
    CHECK_FALSE(std::string(yse_last_error()).empty());
    yse_clear_last_error();
    CHECK(state(copy) == saved);
    CHECK(yse_phandle_get_connections(copy, 0) == 1u);

    // A NULL handle clears the buffer and reports nothing.
    char scratch[4] = {'a', 'b', 'c', '\0'};
    CHECK(yse_phandle_get_state(nullptr, scratch, sizeof(scratch)) == 0u);
    CHECK(scratch[0] == '\0');

    yse_patcher_destroy(p);
  }

  TEST_CASE("c-api phandle: a state the object cannot read leaves it as it was (#1350)") {
    // A RestoreState that throws on the rebuilt object: the rebuild is thrown
    // away before it is wired or published, and the live object stays.
    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    REQUIRE(yse_patcher_init(p, 2) == YSE_OK);
    YsePHandle* coll = yse_patcher_create_object(p, kColl, nullptr);
    YsePHandle* sink = yse_patcher_create_object(p, kInt, nullptr);
    REQUIRE(coll != nullptr);
    REQUIRE(sink != nullptr);
    yse_phandle_set_list(coll, 0, "1 5");
    yse_patcher_connect(p, coll, 0, sink, 0);
    const std::string saved =
        readString([coll](char* b, size_t c) { return yse_phandle_get_state(coll, b, c); });

    // Valid JSON, but an entry key of the wrong type: nlohmann's value()
    // throws a type error inside RestoreState.
    yse_clear_last_error();
    CHECK(yse_phandle_set_state(coll, "{\"entries\": [{\"key\": 1, \"value\": \"7\"}]}") == 0);
    CHECK_FALSE(std::string(yse_last_error()).empty());
    yse_clear_last_error();
    CHECK(readString([coll](char* b, size_t c) { return yse_phandle_get_state(coll, b, c); }) ==
          saved);
    CHECK(yse_phandle_get_connections(coll, 0) == 1u);
    yse_phandle_set_int(coll, 0, 1);
    CHECK(readString([sink](char* b, size_t c) { return yse_phandle_get_gui_value(sink, b, c); }) ==
          "5");

    yse_patcher_destroy(p);
  }

  TEST_CASE("c-api phandle: a named .coll keeps the contents its name holds (#1350)") {
    // Contents shared by name belong to the name: a set_state on one of its
    // objects is the load rule's "join, don't overwrite".
    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    REQUIRE(yse_patcher_init(p, 2) == YSE_OK);
    YsePHandle* first = yse_patcher_create_object(p, kColl, "shared1350");
    YsePHandle* second = yse_patcher_create_object(p, kColl, "shared1350");
    YsePHandle* other = yse_patcher_create_object(p, kColl, nullptr);
    REQUIRE(first != nullptr);
    REQUIRE(second != nullptr);
    REQUIRE(other != nullptr);
    yse_phandle_set_list(first, 0, "1 11");
    yse_phandle_set_list(other, 0, "1 99");
    const auto state = [](YsePHandle* h) {
      return readString([h](char* b, size_t c) { return yse_phandle_get_state(h, b, c); });
    };
    const std::string shared = state(first);
    CHECK(state(second) == shared);

    CHECK(yse_phandle_set_state(second, state(other).c_str()) == 1);
    CHECK(state(first) == shared);
    CHECK(state(second) == shared);

    yse_patcher_destroy(p);
  }

  TEST_CASE("c-api phandle: a .preset's state names objects by ID, not dump rank (#1350)") {
    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    REQUIRE(yse_patcher_init(p, 2) == YSE_OK);
    // IDs 0..3, then a hole at 1: the pad's ID (2) and its dump rank (1)
    // differ.
    REQUIRE(yse_patcher_create_object(p, kInt, nullptr) != nullptr);
    YsePHandle* gap = yse_patcher_create_object(p, kInt, nullptr);
    YsePHandle* pad = yse_patcher_create_object(p, kXYSlider, "0 127 0 127");
    YsePHandle* preset = yse_patcher_create_object(p, kPreset, "4");
    REQUIRE(gap != nullptr);
    REQUIRE(pad != nullptr);
    REQUIRE(preset != nullptr);
    // The .i at 0 is settable too and lands in the slot; delete the gap
    // before the store so only live objects are captured.
    yse_patcher_delete_object(p, gap);
    REQUIRE(yse_phandle_get_id(pad) == 2u);

    yse_phandle_set_list(pad, 0, "10 20");
    yse_phandle_set_list(preset, 0, "store 0");
    const std::string padValue =
        readString([pad](char* b, size_t c) { return yse_phandle_get_gui_value(pad, b, c); });

    const std::string saved =
        readString([preset](char* b, size_t c) { return yse_phandle_get_state(preset, b, c); });
    CHECK(saved.find("\"object\":2,") != std::string::npos);
    CHECK(saved.find("\"object\":1,") == std::string::npos);
    // The whole-patch dump still ranks, so a load renumbering the patch
    // lines up.
    const std::string dump =
        readString([p](char* b, size_t c) { return yse_patcher_dump_json(p, b, c); });
    CHECK(dump.find("\"object\": 1,") != std::string::npos);
    CHECK(dump.find("\"object\": 2,") == std::string::npos);

    // A host copying pad and preset remaps the pad's ID to its copy's.
    YsePHandle* padCopy = yse_patcher_create_object(p, kXYSlider, "0 127 0 127");
    YsePHandle* presetCopy = yse_patcher_create_object(p, kPreset, "4");
    REQUIRE(padCopy != nullptr);
    REQUIRE(presetCopy != nullptr);
    const std::string copyId = std::to_string(yse_phandle_get_id(padCopy));
    std::string remapped = saved;
    const std::size_t at = remapped.find("\"object\":2,");
    REQUIRE(at != std::string::npos);
    remapped.replace(at, std::strlen("\"object\":2,"), "\"object\":" + copyId + ",");
    CHECK(yse_phandle_set_state(presetCopy, remapped.c_str()) == 1);
    CHECK(readString([presetCopy](char* b, size_t c) {
            return yse_phandle_get_state(presetCopy, b, c);
          }) == remapped);

    // Recalling the copy's slot moves the copied pad, not the original.
    yse_phandle_set_list(pad, 0, "1 2");
    yse_phandle_set_int(presetCopy, 0, 0);
    CHECK(readString([padCopy](char* b, size_t c) {
            return yse_phandle_get_gui_value(padCopy, b, c);
          }) == padValue);
    CHECK(readString([pad](char* b, size_t c) { return yse_phandle_get_gui_value(pad, b, c); }) !=
          padValue);

    yse_patcher_destroy(p);
  }

  // #928: the cell write addresses the presented cell, not the storage slot
  // the end was written to, so "set 1" still moves the high end once the ends
  // are stored inverted.
  TEST_CASE("c-api phandle: .rslider \"set 1\" moves the high end of an inverted range (#928)") {
    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    yse_patcher_init(p, 2);
    YsePHandle* h = yse_patcher_create_object(p, kRSlider, "0 127");
    REQUIRE(h != nullptr);

    yse_phandle_set_list(h, 0, "60 30");
    REQUIRE(readCells(h) == std::vector<float>{30.f, 60.f});
    yse_phandle_set_list(h, 0, "set 1 90");
    CHECK(readCells(h) == std::vector<float>{30.f, 90.f});

    yse_patcher_destroy(p);
  }

  TEST_CASE("c-api phandle: .b and a GUI-less object are not settable (#913)") {
    // The 0 answer on real objects rather than on NULL. `.b`'s value is a
    // consume-on-read press report, which a restore could only replay; `~sine`
    // has no GUI state at all.
    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    yse_patcher_init(p, 2);

    YsePHandle* button = yse_patcher_create_object(p, kButton, nullptr);
    YsePHandle* sine = yse_patcher_create_object(p, kSine, nullptr);
    YsePHandle* number = yse_patcher_create_object(p, kInt, nullptr);
    REQUIRE(button != nullptr);
    REQUIRE(sine != nullptr);
    REQUIRE(number != nullptr);

    CHECK(yse_phandle_gui_value_is_settable(button) == 0);
    CHECK(yse_phandle_gui_value_is_settable(sine) == 0);
    // ...next to a control in the same patch that does make the promise, so a
    // stuck-at-0 answer would not pass.
    CHECK(yse_phandle_gui_value_is_settable(number) == 1);

    yse_patcher_destroy(p);
  }

  TEST_CASE("c-api phandle: a GUI-value size query does not consume a destructive poll (#1338)") {
    // `.b` and the momentary `.led` / `.textbutton` clear the press they
    // report. Before #1338 every call polled, so the size query took the press
    // and the fill read the idle value — for `.b` "off" cut to the "on"-sized
    // buffer, "of".
    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    yse_patcher_init(p, 2);

    YsePHandle* button = yse_patcher_create_object(p, kButton, nullptr);
    YsePHandle* led = yse_patcher_create_object(p, ".led", "momentary");
    YsePHandle* textButton = yse_patcher_create_object(p, ".textbutton", "momentary go");
    REQUIRE(button != nullptr);
    REQUIRE(led != nullptr);
    REQUIRE(textButton != nullptr);

    auto whole = [](YsePHandle* h) {
      return readString([h](char* b, size_t c) { return yse_phandle_get_gui_value(h, b, c); });
    };
    auto cell0 = [](YsePHandle* h) {
      return readString(
          [h](char* b, size_t c) { return yse_phandle_get_gui_value_at(h, 0, b, c); });
    };

    SUBCASE("size query then fill reports the press once") {
      yse_phandle_set_bang(button, 0);
      CHECK(whole(button) == "on");
      CHECK(whole(button) == "off");

      yse_phandle_set_int(led, 0, 1);
      CHECK(whole(led) == "1");
      CHECK(whole(led) == "0");

      yse_phandle_set_int(textButton, 0, 1);
      CHECK(whole(textButton) == "1");
      CHECK(whole(textButton) == "0");
    }

    SUBCASE("the per-cell read holds its poll the same way") {
      yse_phandle_set_bang(button, 0);
      CHECK(cell0(button) == "on");
      CHECK(cell0(button) == "off");

      yse_phandle_set_int(led, 0, 1);
      CHECK(cell0(led) == "1");
      CHECK(cell0(led) == "0");
    }

    SUBCASE("a buffer too small holds the read for a retry") {
      yse_phandle_set_bang(button, 0);
      char small[2];
      CHECK(yse_phandle_get_gui_value(button, small, sizeof(small)) == 2u);
      CHECK(std::string(small) == "o");
      // Still too small: the same held read, not a second poll.
      CHECK(yse_phandle_get_gui_value(button, small, sizeof(small)) == 2u);
      char big[8];
      CHECK(yse_phandle_get_gui_value(button, big, sizeof(big)) == 2u);
      CHECK(std::string(big) == "on");
      // The fitting read released the hold, so the next one polls.
      CHECK(yse_phandle_get_gui_value(button, big, sizeof(big)) == 3u);
      CHECK(std::string(big) == "off");
    }

    SUBCASE("a read that fits holds nothing back") {
      char big[8];
      yse_phandle_set_bang(button, 0);
      CHECK(yse_phandle_get_gui_value(button, big, sizeof(big)) == 2u);
      CHECK(std::string(big) == "on");
      yse_phandle_set_bang(button, 0);
      CHECK(yse_phandle_get_gui_value(button, big, sizeof(big)) == 2u);
      CHECK(std::string(big) == "on");
    }

    SUBCASE("a hold is per handle and per value") {
      yse_phandle_set_bang(button, 0);
      yse_phandle_set_int(led, 0, 1);
      // Size queries on two handles, then both fills: neither loses its press.
      const size_t buttonLen = yse_phandle_get_gui_value(button, nullptr, 0);
      const size_t ledLen = yse_phandle_get_gui_value(led, nullptr, 0);
      CHECK(buttonLen == 2u);
      CHECK(ledLen == 1u);
      char buf[8];
      CHECK(yse_phandle_get_gui_value(led, buf, sizeof(buf)) == 1u);
      CHECK(std::string(buf) == "1");
      CHECK(yse_phandle_get_gui_value(button, buf, sizeof(buf)) == 2u);
      CHECK(std::string(buf) == "on");

      // A hold on the whole state is not handed to a cell read: that read
      // polls, as mixing the two forms on one object always has.
      yse_phandle_set_int(led, 0, 1);
      CHECK(yse_phandle_get_gui_value(led, nullptr, 0) == 1u);
      CHECK(yse_phandle_get_gui_value_at(led, 0, buf, sizeof(buf)) == 1u);
      CHECK(std::string(buf) == "0");
    }

    yse_patcher_destroy(p);
  }

  TEST_CASE("c-api phandle: truncation still NUL-terminates and reports the full length") {
    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    yse_patcher_init(p, 2);
    YsePHandle* h = yse_patcher_create_object(p, kSine, nullptr);
    REQUIRE(h != nullptr);

    const size_t need = yse_phandle_get_type(h, nullptr, 0);
    REQUIRE(need >= 2u); // "~sine"

    char two[2];
    std::memset(two, '\1', sizeof(two));
    CHECK(yse_phandle_get_type(h, two, sizeof(two)) == need);
    CHECK(std::strlen(two) == 1u); // one char plus the terminator

    yse_patcher_destroy(p);
  }

  TEST_CASE("c-api phandle: port introspection and value setters") {
    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    yse_patcher_init(p, 2);

    YsePHandle* sine = yse_patcher_create_object(p, kSine, nullptr);
    YsePHandle* mul = yse_patcher_create_object(p, kMultiply, "2");
    REQUIRE(sine != nullptr);
    REQUIRE(mul != nullptr);

    CHECK(yse_phandle_get_inputs(sine) > 0);
    CHECK(yse_phandle_get_outputs(sine) > 0);
    // A DSP generator's first outlet carries a signal buffer.
    CHECK(yse_phandle_output_data_type(sine, 0) == YSE_OUT_BUFFER);
    // ... and the object reports which of its inlets are DSP inlets (#913):
    // ~sine's frequency inlet takes a signal, .*'s left inlet a number, and a
    // pin the object does not have names nothing and is no DSP inlet.
    CHECK(yse_phandle_is_dsp_input(sine, 0) == 1);
    CHECK(yse_phandle_is_dsp_input(mul, 0) == 0);
    CHECK(yse_phandle_is_dsp_input(mul, 1) == 0);
    CHECK(yse_phandle_is_dsp_input(sine, 99) == 0);

    // An out-of-range pin is reported as INVALID rather than read past the end.
    CHECK(yse_phandle_output_data_type(sine, 99) == YSE_OUT_INVALID);

    // The inlet setters are messages into the graph — they must be callable on
    // a live handle without an audio thread running.
    yse_phandle_set_bang(mul, 0);
    yse_phandle_set_int(mul, 1, 3);
    yse_phandle_set_float(mul, 1, 0.5f);
    yse_phandle_set_list(mul, 0, "1 2 3");

    yse_patcher_destroy(p);
  }

  // ─── .metro's left inlet, as a host meets it (issue #626) ──────────────────

  TEST_CASE("c-api patcher: a button starts .metro through inlet 0 (#626)") {
    // The engine half of this landed with #711 and is covered object-side in
    // Tests/patcher/test_generic_objects.cpp. What issue #626 is about is
    // whether it reaches a *host*, and that is a different question with its
    // own way of failing: phi gates a cord on the accepts mask this C API
    // reports (phi#439), so a bang method the mask does not advertise is a cord
    // the user cannot draw — engine behaviour nobody can trigger. Both halves
    // are asserted here, over the flat ABI a binding actually has: the mask a
    // palette reads, and the bang a drawn cord delivers.
    const char* label = nullptr;
    const char* doc = nullptr;
    const char* range = nullptr;
    unsigned int accepts = 0;
    yse_patcher_get_inlet_info(kMetro, 0, &label, &doc, &range, &accepts);
    CHECK((accepts & YSE_IN_ACCEPTS_BANG) != 0u);
    CHECK((accepts & YSE_IN_ACCEPTS_FLOAT) != 0u);
    CHECK((accepts & YSE_IN_ACCEPTS_INT) != 0u);

    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    yse_patcher_init(p, 2);

    YsePHandle* button = yse_patcher_create_object(p, kButton, nullptr);
    YsePHandle* metro = yse_patcher_create_object(p, kMetro, nullptr);
    YsePHandle* counter = yse_patcher_create_object(p, kCounter, nullptr);
    YsePHandle* sink = yse_patcher_create_object(p, kInt, nullptr);
    REQUIRE(button != nullptr);
    REQUIRE(metro != nullptr);
    REQUIRE(counter != nullptr);
    REQUIRE(sink != nullptr);

    // The patch of phi#439: .b ─▶ .metro ─▶ .counter ─▶ .i.
    yse_patcher_connect(p, button, 0, metro, 0);
    yse_patcher_connect(p, metro, 0, counter, 0);
    yse_patcher_connect(p, counter, 0, sink, 0);

    // An interval far longer than this test can run, set before anything starts
    // the metro, so every bang counted below is one the left inlet asked for
    // rather than one the timer worker delivered.
    yse_phandle_set_int(metro, 1, 1'000'000);

    const auto bangs = [&] {
      const std::string held =
          readString([&](char* b, size_t c) { return yse_phandle_get_gui_value(sink, b, c); });
      return std::strtol(held.c_str(), nullptr, 10);
    };
    CHECK(bangs() == 0);

    // Max, left inlet: "starts the metro object", plus "bang is sent
    // immediately when metro is started" — so one press, one bang out.
    yse_phandle_set_bang(button, 0);
    CHECK(bangs() == 1);

    // A second press re-starts a metro that is already running rather than
    // being swallowed: Max Basic Tutorial 4's "the button forces the metro
    // objects to restart in sync", which is what the method is for.
    yse_phandle_set_bang(button, 0);
    CHECK(bangs() == 2);

    // The float half of the same mask — Max's "performs the same function as
    // int" — driven straight at the inlet the way a .slider or .f wired in
    // would. 0 stops and emits nothing; 0.5 is "a number other than 0" and
    // starts, which a cast to int would not.
    yse_phandle_set_float(metro, 0, 0.f);
    CHECK(bangs() == 2);
    yse_phandle_set_float(metro, 0, 0.5f);
    CHECK(bangs() == 3);

    // Stopped before it is torn down, so no timer callback outlives the graph.
    yse_phandle_set_int(metro, 0, 0);
    yse_patcher_destroy(p);
  }

  // ─── one sender, several receivers (issue #1239) ───────────────────────────

  TEST_CASE("c-api patcher: one value into .s or .forward reaches every .r of the name in a "
            "mounted, rendering patch (#1239)") {
    // The repro from #1239 at the host's level: a patch mounted as a sound and
    // rendered offline, one sender and four `.r p`, each into `.trigger b` →
    // `.counter`. Every counter has to move once per value — not one of them,
    // and not twice — for `.s`, `.forward`, a `.s` fired on the render thread,
    // and `.s` with globalOnly, in a named patcher and an anonymous one, with
    // receivers created both before and after the sender.
    REQUIRE(capilowcov::ensureOffline());

    enum class Drive { Host, RenderThread };
    struct Variant {
      const char* label;
      const char* senderType;
      const char* senderArgs;
      Drive drive;
      const char* name; // nullptr leaves the patcher anonymous
    };
    const Variant variants[] = {
        {".s, anonymous", ".s", "p", Drive::Host, nullptr},
        {".s, named", ".s", "p", Drive::Host, "x.y"},
        {".s on the render thread, anonymous", ".s", "p", Drive::RenderThread, nullptr},
        {".s on the render thread, named", ".s", "p", Drive::RenderThread, "x.y"},
        {".forward, anonymous", ".forward", "p", Drive::Host, nullptr},
        {".forward, named", ".forward", "p", Drive::Host, "x.y"},
        {".forward on the render thread, named", ".forward", "p", Drive::RenderThread, "x.y"},
        {".s globalOnly, named", ".s", "p 1", Drive::Host, "x.y"},
    };

    const auto counterValue = [](YsePHandle* h) {
      return readString([h](char* b, size_t c) { return yse_phandle_get_gui_value(h, b, c); });
    };

    for (const Variant& v : variants) {
      const std::string label = v.label;
      CAPTURE(label);
      YsePatcher* patch = yse_patcher_create();
      REQUIRE(patch != nullptr);
      REQUIRE(yse_patcher_init(patch, 1) == YSE_OK);
      if (v.name != nullptr) REQUIRE(yse_patcher_set_name(patch, v.name) == YSE_OK);

      std::vector<YsePHandle*> counters;
      const auto addReceiver = [&] {
        YsePHandle* r = yse_patcher_create_object(patch, kReceive, "p");
        YsePHandle* t = yse_patcher_create_object(patch, ".trigger", "b");
        YsePHandle* c = yse_patcher_create_object(patch, kCounter, nullptr);
        REQUIRE(r != nullptr);
        REQUIRE(t != nullptr);
        REQUIRE(c != nullptr);
        yse_patcher_connect(patch, r, 0, t, 0);
        yse_patcher_connect(patch, t, 0, c, 0);
        counters.push_back(c);
      };

      // Two receivers before the sender and two after: the bug picked one by
      // creation order, and which side it picked depended on the name.
      addReceiver();
      addReceiver();
      YsePHandle* sender = yse_patcher_create_object(patch, v.senderType, v.senderArgs);
      REQUIRE(sender != nullptr);
      addReceiver();
      addReceiver();
      if (v.drive == Drive::RenderThread) {
        // `.r trig` → sender: the host value is drained at the top of a block,
        // so the sender fires on the audio thread.
        YsePHandle* trig = yse_patcher_create_object(patch, kReceive, "trig");
        REQUIRE(trig != nullptr);
        yse_patcher_connect(patch, trig, 0, sender, 0);
      }

      YseSound* snd = yse_sound_create();
      REQUIRE(snd != nullptr);
      REQUIRE(yse_sound_load_patcher(snd, patch, yse_channel_master(), 0.f) == YSE_OK);
      yse_sound_play(snd);

      // The sound is set up on the background pool, so how many blocks pass
      // before it renders depends on the machine (issue #1432). Wait for the
      // thing itself, here and for each value below.
      const auto pumpUntil = [](const auto& pred) {
        return TestHelpers::pacedPump(3000, pred, [] { capilowcov::pump(1); }, 0);
      };
      REQUIRE(pumpUntil([&] { return yse_sound_is_playing(snd) != 0; }));

      for (int value = 1; value <= 3; value++) {
        if (v.drive == Drive::Host) {
          yse_phandle_set_int(sender, 0, 5);
        } else {
          CHECK(yse_patcher_pass_int(patch, 5, "trig") != 0);
        }
        // A lost value runs the budget out, and the checks below name the
        // counter that missed it.
        pumpUntil([&] {
          return std::all_of(counters.begin(), counters.end(), [&](YsePHandle* c) {
            return std::strtol(counterValue(c).c_str(), nullptr, 10) >= value;
          });
        });
        capilowcov::pump(5); // a second delivery of the same value would land here
        for (std::size_t i = 0; i < counters.size(); i++) {
          CAPTURE(i);
          CHECK(counterValue(counters[i]) == std::to_string(value));
        }
      }

      yse_sound_stop(snd);
      capilowcov::pump(5);
      yse_sound_destroy(snd);
      capilowcov::pump(5);
      yse_patcher_destroy(patch);
    }
  }

  // ─── subpatchers ───────────────────────────────────────────────────────────

  TEST_CASE("c-api patcher: a subpatcher is addressed as one object (#545)") {
    // The whole subpatcher surface as a binding meets it: create the façade,
    // put objects inside it, and then connect and drive the *group* by pin
    // number without ever naming what is inside. The 15 read at the end could
    // only have been produced by the `.+ 10` behind the boundary.
    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    yse_patcher_init(p, 2);

    YsePHandle* sub = yse_patcher_create_object(p, kPatcher, nullptr);
    YsePHandle* in = yse_patcher_create_object(p, kInlet, "0");
    YsePHandle* add = yse_patcher_create_object(p, kAdd, "10");
    YsePHandle* out = yse_patcher_create_object(p, kOutlet, "0");
    YsePHandle* sink = yse_patcher_create_object(p, kInt, nullptr);
    REQUIRE(sub != nullptr);
    REQUIRE(in != nullptr);
    REQUIRE(add != nullptr);
    REQUIRE(out != nullptr);
    REQUIRE(sink != nullptr);

    yse_patcher_set_container(p, in, sub);
    yse_patcher_set_container(p, add, sub);
    yse_patcher_set_container(p, out, sub);
    CHECK(yse_patcher_get_container(p, add) == sub);
    CHECK(yse_patcher_get_container(p, sink) == nullptr);

    // A "patcher" object owns no pins of its own, so the pin queries answer 0
    // for one and the two subpatcher queries are what report the boundary.
    CHECK(yse_phandle_get_inputs(sub) == 0);
    CHECK(yse_phandle_get_outputs(sub) == 0);
    CHECK(yse_patcher_subpatcher_inlets(p, sub) == 1);
    CHECK(yse_patcher_subpatcher_outlets(p, sub) == 1);
    CHECK(yse_patcher_subpatcher_inlets(p, sink) == 0); // not a subpatcher

    yse_patcher_connect(p, in, 0, add, 0);
    yse_patcher_connect(p, add, 0, out, 0);
    yse_patcher_connect(p, sub, 0, sink, 0);

    yse_phandle_set_int(sub, 0, 5);
    CHECK(readString([&](char* b, size_t c) { return yse_phandle_get_gui_value(sink, b, c); }) ==
          "15");

    // Deleting the façade takes its contents with it, transitively; the object
    // that was never inside it survives.
    yse_patcher_delete_object(p, sub);
    CHECK(yse_patcher_objects(p) == 1u);

    yse_patcher_destroy(p);
  }

  TEST_CASE("c-api patcher: subpatcher pins count ~inlet / ~outlet boundaries (#764, #913)") {
    // Both rates share one index space: `.inlet 0` beside `~inlet 1` is two
    // inlets, and a sparse `~outlet 2` beside `.outlet 0` is three outlets —
    // the range a parent can address, not the number of boundary objects.
    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    yse_patcher_init(p, 2);

    YsePHandle* sub = yse_patcher_create_object(p, kPatcher, nullptr);
    REQUIRE(sub != nullptr);
    CHECK(yse_patcher_subpatcher_inlets(p, sub) == 0); // empty: no boundary yet
    CHECK(yse_patcher_subpatcher_outlets(p, sub) == 0);

    YsePHandle* cIn = yse_patcher_create_object(p, kInlet, "0");
    YsePHandle* sIn = yse_patcher_create_object(p, kSigInlet, "1");
    YsePHandle* cOut = yse_patcher_create_object(p, kOutlet, "0");
    YsePHandle* sOut = yse_patcher_create_object(p, kSigOutlet, "2");
    REQUIRE(cIn != nullptr);
    REQUIRE(sIn != nullptr);
    REQUIRE(cOut != nullptr);
    REQUIRE(sOut != nullptr);

    // A signal boundary alone is enough to give the subpatcher pins.
    yse_patcher_set_container(p, sIn, sub);
    yse_patcher_set_container(p, sOut, sub);
    CHECK(yse_patcher_subpatcher_inlets(p, sub) == 2);
    CHECK(yse_patcher_subpatcher_outlets(p, sub) == 3);

    // Adding the message boundary at index 0 fills the range, not extends it.
    yse_patcher_set_container(p, cIn, sub);
    yse_patcher_set_container(p, cOut, sub);
    CHECK(yse_patcher_subpatcher_inlets(p, sub) == 2);
    CHECK(yse_patcher_subpatcher_outlets(p, sub) == 3);

    // Each pin resolves to the boundary object claiming it, whatever its rate:
    // pin 1 is the signal inlet, pin 0 the message one.
    CHECK(yse_phandle_is_dsp_input(sub, 1) == 1);
    CHECK(yse_phandle_is_dsp_input(sub, 0) == 0);
    CHECK(yse_phandle_is_dsp_input(sub, 2) == 0); // past the boundary
    // The outlet side resolves the same way (#942): pin 0 the message outlet,
    // pin 2 the signal one, pin 1 claimed by nothing.
    CHECK(yse_phandle_output_data_type(sub, 0) == YSE_OUT_ANY);
    CHECK(yse_phandle_output_data_type(sub, 2) == YSE_OUT_BUFFER);
    CHECK(yse_phandle_output_data_type(sub, 1) == YSE_OUT_INVALID);
    CHECK(yse_phandle_output_data_type(sub, 3) == YSE_OUT_INVALID);

    // Taking the signal boundary back out shrinks the range to what is left.
    yse_patcher_set_container(p, sIn, nullptr);
    yse_patcher_set_container(p, sOut, nullptr);
    CHECK(yse_patcher_subpatcher_inlets(p, sub) == 1);
    CHECK(yse_patcher_subpatcher_outlets(p, sub) == 1);
    CHECK(yse_phandle_is_dsp_input(sub, 1) == 0);
    CHECK(yse_phandle_output_data_type(sub, 2) == YSE_OUT_INVALID);

    yse_patcher_destroy(p);
  }

  TEST_CASE("c-api patcher: the subpatcher entry points are NULL-safe (#545)") {
    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    yse_patcher_init(p, 2);
    YsePHandle* sub = yse_patcher_create_object(p, kPatcher, nullptr);
    YsePHandle* h = yse_patcher_create_object(p, kInt, nullptr);
    REQUIRE(sub != nullptr);
    REQUIRE(h != nullptr);

    yse_patcher_set_container(nullptr, h, sub);
    yse_patcher_set_container(p, nullptr, sub);
    // A NULL container is *meaningful* rather than a no-op — it is how an
    // object is moved back out to the top level — so this one has to take
    // effect, not be ignored.
    yse_patcher_set_container(p, h, sub);
    CHECK(yse_patcher_get_container(p, h) == sub);
    yse_patcher_set_container(p, h, nullptr);
    CHECK(yse_patcher_get_container(p, h) == nullptr);

    CHECK(yse_patcher_get_container(nullptr, h) == nullptr);
    CHECK(yse_patcher_get_container(p, nullptr) == nullptr);
    CHECK(yse_patcher_subpatcher_inlets(nullptr, sub) == 0);
    CHECK(yse_patcher_subpatcher_inlets(p, nullptr) == 0);
    CHECK(yse_patcher_subpatcher_outlets(nullptr, sub) == 0);
    CHECK(yse_patcher_subpatcher_outlets(p, nullptr) == 0);
    CHECK(yse_patcher_objects(p) == 2u); // none of the above changed the graph

    yse_patcher_destroy(p);
  }

  // ─── NULL contracts ────────────────────────────────────────────────────────

  // ─── parameters (issue #1481) ─────────────────────────────────────────────

  TEST_CASE("c-api patcher: a host lists, sets and reads the parameters of a patch (#1481)") {
    REQUIRE(capilowcov::ensureOffline());
    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    CHECK(yse_patcher_get_parameter_count(p) == 0u); // before init
    CHECK(yse_patcher_set_parameter(p, "cutoff", 1.f) == YSE_ERR_INVALID_ARGUMENT);
    REQUIRE(yse_patcher_init(p, 1) == YSE_OK);
    CHECK(yse_patcher_get_parameter_count(p) == 0u);
    REQUIRE(yse_patcher_create_object(p, ".param", "cutoff 800 20 20000 Hz") != nullptr);
    REQUIRE(yse_patcher_create_object(p, "~param", "gain 0.5 -1 1") != nullptr);
    REQUIRE(yse_patcher_create_object(p, ".param", "cutoff") != nullptr); // follows the first
    REQUIRE(yse_patcher_get_parameter_count(p) == 2u);

    const auto name = [p](unsigned int i) {
      return readString(
          [p, i](char* b, size_t c) { return yse_patcher_get_parameter_name(p, i, b, c); });
    };
    const auto unit = [p](unsigned int i) {
      return readString(
          [p, i](char* b, size_t c) { return yse_patcher_get_parameter_unit(p, i, b, c); });
    };
    CHECK(name(0) == "cutoff");
    CHECK(unit(0) == "Hz");
    CHECK(name(1) == "gain");
    CHECK(unit(1).empty());
    CHECK(name(2).empty());
    CHECK(unit(2).empty());
    char small[4] = {'x', 'x', 'x', 'x'};
    CHECK(yse_patcher_get_parameter_name(p, 0, small, sizeof small) == 6u);
    CHECK(std::string(small) == "cut");

    float start = -7.f;
    float low = -7.f;
    float high = -7.f;
    CHECK(yse_patcher_get_parameter_range(p, 2, &start, &low, &high) == YSE_ERR_INVALID_ARGUMENT);
    CHECK(start == -7.f);
    CHECK(low == -7.f);
    CHECK(high == -7.f);
    CHECK(yse_patcher_get_parameter_range(p, 0, &start, &low, &high) == YSE_OK);
    CHECK(start == 800.f);
    CHECK(low == 20.f);
    CHECK(high == 20000.f);
    CHECK(yse_patcher_get_parameter_range(p, 1, nullptr, &low, nullptr) == YSE_OK);
    CHECK(low == -1.f);

    // The value, with nothing that plays the patch.
    const auto value = [p](const char* which) {
      float v = -7.f;
      CHECK(yse_patcher_get_parameter(p, which, &v) == YSE_OK);
      return v;
    };
    CHECK(value("cutoff") == 800.f);
    CHECK(yse_patcher_set_parameter(p, "cutoff", 1200.f) == YSE_OK);
    CHECK(value("cutoff") == 1200.f);
    CHECK(yse_patcher_set_parameter(p, "cutoff", 1.f) == YSE_OK); // brought into its range
    CHECK(value("cutoff") == 20.f);
    CHECK(yse_patcher_pass_float(p, 0.25f, "gain") == 1); // it is a receiver too
    CHECK(value("gain") == 0.25f);

    const auto refused = [p](const char* which, float v) {
      yse_clear_last_error();
      const YseStatus status = yse_patcher_set_parameter(p, which, v);
      CHECK_FALSE(std::string(yse_last_error()).empty());
      return status;
    };
    CHECK(refused("resonance", 1.f) == YSE_ERR_INVALID_ARGUMENT);
    CHECK(refused("gain", std::nanf("")) == YSE_ERR_INVALID_ARGUMENT);
    CHECK(refused(nullptr, 1.f) == YSE_ERR_INVALID_ARGUMENT);
    CHECK(value("gain") == 0.25f);
    float untouched = -7.f;
    CHECK(yse_patcher_get_parameter(p, "resonance", &untouched) == YSE_ERR_INVALID_ARGUMENT);
    CHECK(untouched == -7.f);
    CHECK(yse_patcher_get_parameter(p, nullptr, &untouched) == YSE_ERR_INVALID_ARGUMENT);
    CHECK(yse_patcher_get_parameter(p, "gain", nullptr) == YSE_ERR_INVALID_ARGUMENT);
    yse_patcher_destroy(p);

    small[0] = 'x';
    CHECK(yse_patcher_get_parameter_count(nullptr) == 0u);
    CHECK(yse_patcher_get_parameter_name(nullptr, 0, small, sizeof small) == 0u);
    CHECK(small[0] == '\0');
    CHECK(yse_patcher_get_parameter_unit(nullptr, 0, nullptr, 0) == 0u);
    CHECK(yse_patcher_get_parameter_range(nullptr, 0, &start, &low, &high) ==
          YSE_ERR_INVALID_HANDLE);
    CHECK(yse_patcher_set_parameter(nullptr, "gain", 1.f) == YSE_ERR_INVALID_HANDLE);
    CHECK(yse_patcher_get_parameter(nullptr, "gain", &start) == YSE_ERR_INVALID_HANDLE);
  }

  TEST_CASE("c-api patcher: the parameters of a patch that is an effect work (#1481)") {
    REQUIRE(capilowcov::ensureOffline());
    // A source of 0.1, and an effect that multiplies it by its parameter.
    YsePatcher* source = yse_patcher_create();
    REQUIRE(yse_patcher_init(source, 1) == YSE_OK);
    YsePHandle* tone = yse_patcher_create_object(source, "~sig", "0.1");
    yse_patcher_connect(source, tone, 0, yse_patcher_create_object(source, "~dac", nullptr), 0);

    YsePatcher* effect = yse_patcher_create();
    REQUIRE(yse_patcher_init(effect, 1) == YSE_OK);
    YsePHandle* in = yse_patcher_create_object(effect, "~adc", nullptr);
    YsePHandle* amount = yse_patcher_create_object(effect, "~param", "amount 1 0 4 0");
    YsePHandle* scaled = yse_patcher_create_object(effect, "~*", nullptr);
    yse_patcher_connect(effect, in, 0, scaled, 0);
    yse_patcher_connect(effect, amount, 0, scaled, 1);
    REQUIRE(yse_patcher_connect_ex(effect, scaled, 0,
                                   yse_patcher_create_object(effect, "~dac", nullptr),
                                   0) == YSE_CONNECT_OK);
    YseDspObject* insert = yse_dsp_patcher_insert_create(effect);
    REQUIRE(insert != nullptr);

    YseChannel* ch = yse_channel_create("param_effect_1481", yse_channel_master());
    REQUIRE(ch != nullptr);
    YseSound* s = yse_sound_create();
    REQUIRE(yse_sound_load_patcher(s, source, ch, 1.f) == YSE_OK);
    yse_sound_set_dsp(s, insert);
    capilowcov::pump(5);
    yse_sound_play(s);
    capilowcov::pump(10);
    const float before = yse_channel_get_peak_linear_post(ch);
    REQUIRE(before > 0.001f);

    REQUIRE(yse_patcher_get_parameter_count(effect) == 1u);
    CHECK(yse_patcher_set_parameter(effect, "amount", 3.f) == YSE_OK);
    capilowcov::pump(10);
    CHECK(yse_channel_get_peak_linear_post(ch) == doctest::Approx(3.f * before).epsilon(0.01));

    yse_sound_destroy(s);
    capilowcov::pump(20);
    yse_dsp_object_destroy(insert);
    yse_patcher_destroy(effect);
    for (int i = 0; i < 500 && yse_patcher_is_mounted(source) != 0; ++i)
      capilowcov::pump(1);
    yse_patcher_destroy(source);
    yse_channel_destroy(ch);
    capilowcov::pump(20);
  }

  TEST_CASE("c-api patcher: every entry point is NULL-safe") {
    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    yse_patcher_init(p, 2);
    YsePHandle* h = yse_patcher_create_object(p, kSine, nullptr);
    REQUIRE(h != nullptr);

    CHECK(yse_patcher_init(nullptr, 2) == YSE_ERR_INVALID_HANDLE);
    CHECK(yse_patcher_create_object(nullptr, kSine, nullptr) == nullptr);
    CHECK(yse_patcher_create_object(p, nullptr, nullptr) == nullptr);
    yse_patcher_delete_object(nullptr, h);
    yse_patcher_delete_object(p, nullptr);
    yse_patcher_clear(nullptr);
    yse_patcher_connect(nullptr, h, 0, h, 0);
    yse_patcher_connect(p, nullptr, 0, h, 0);
    yse_patcher_connect(p, h, 0, nullptr, 0);
    yse_patcher_disconnect(nullptr, h, 0, h, 0);
    yse_patcher_disconnect(p, nullptr, 0, h, 0);
    yse_patcher_disconnect(p, h, 0, nullptr, 0);
    CHECK(yse_patcher_objects(nullptr) == 0u);
    CHECK(yse_patcher_get_handle_from_list(nullptr, 0) == nullptr);
    CHECK(yse_patcher_get_handle_from_id(nullptr, 0) == nullptr);
    CHECK(yse_patcher_objects(p) == 1u); // none of the above changed the graph

    yse_patcher_destroy(p);
    yse_patcher_destroy(nullptr);
  }

  TEST_CASE("c-api phandle: every accessor is NULL-safe and clears its out buffer") {
    char buf[8];
    const auto dirty = [&buf] { std::memset(buf, 'x', sizeof(buf)); };

    dirty();
    CHECK(yse_phandle_get_type(nullptr, buf, sizeof(buf)) == 0u);
    CHECK(buf[0] == '\0');
    dirty();
    CHECK(yse_phandle_get_name(nullptr, buf, sizeof(buf)) == 0u);
    CHECK(buf[0] == '\0');
    dirty();
    CHECK(yse_phandle_get_params(nullptr, buf, sizeof(buf)) == 0u);
    CHECK(buf[0] == '\0');
    dirty();
    CHECK(yse_phandle_get_gui_value(nullptr, buf, sizeof(buf)) == 0u);
    CHECK(buf[0] == '\0');
    dirty();
    CHECK(yse_phandle_get_gui_property(nullptr, "k", buf, sizeof(buf)) == 0u);
    CHECK(buf[0] == '\0');

    // A live-but-keyless call takes the same early-out path.
    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    yse_patcher_init(p, 2);
    YsePHandle* h = yse_patcher_create_object(p, kSine, nullptr);
    REQUIRE(h != nullptr);
    dirty();
    CHECK(yse_phandle_get_gui_property(h, nullptr, buf, sizeof(buf)) == 0u);
    CHECK(buf[0] == '\0');

    // NULL buffers are accepted everywhere as size queries.
    CHECK(yse_phandle_get_type(nullptr, nullptr, 0) == 0u);
    CHECK(yse_phandle_get_name(nullptr, nullptr, 0) == 0u);
    CHECK(yse_phandle_get_params(nullptr, nullptr, 0) == 0u);
    CHECK(yse_phandle_get_gui_value(nullptr, nullptr, 0) == 0u);
    CHECK(yse_phandle_get_gui_property(nullptr, "k", nullptr, 0) == 0u);

    yse_phandle_set_gui_property(nullptr, "k", "v");
    yse_phandle_set_gui_property(h, nullptr, "v");
    yse_phandle_set_bang(nullptr, 0);
    yse_phandle_set_int(nullptr, 0, 1);
    yse_phandle_set_float(nullptr, 0, 1.f);
    yse_phandle_set_list(nullptr, 0, "1");
    yse_phandle_set_list(h, 0, nullptr);
    yse_phandle_set_params(nullptr, "1");
    yse_phandle_set_params(h, nullptr);

    CHECK(yse_phandle_get_inputs(nullptr) == 0);
    CHECK(yse_phandle_get_outputs(nullptr) == 0);
    CHECK(yse_phandle_is_dsp_input(nullptr, 0) == 0);
    CHECK(yse_phandle_output_data_type(nullptr, 0) == YSE_OUT_INVALID);
    // The two object-ID queries opt out of the 0-on-NULL convention — 0 is a
    // real object's ID (issue #732) — and so does the inlet query, because 0
    // is a real inlet (issue #736).
    CHECK(yse_phandle_get_id(nullptr) == YSE_PATCHER_ID_NONE);
    CHECK(yse_phandle_get_connections(nullptr, 0) == 0u);
    CHECK(yse_phandle_get_connection_target(nullptr, 0, 0) == YSE_PATCHER_ID_NONE);
    CHECK(yse_phandle_get_connection_target_inlet(nullptr, 0, 0) == YSE_PATCHER_INLET_NONE);

    yse_patcher_destroy(p);
  }

  // ─── metadata JSON string ownership ────────────────────────────────────────

  TEST_CASE("c-api patcher: metadata json is heap-owned and freed by yse_free_string") {
    char* json = yse_patcher_get_metadata_json();
    REQUIRE(json != nullptr);
    CHECK(std::strlen(json) > 0u);
    yse_free_string(json);
    yse_free_string(nullptr); // documented as NULL-tolerant
  }

  // ─── the host's path resolver (issue #1255) ─────────────────────────────────

  TEST_CASE("c-api patcher: the host resolves every file a patch reads or writes (#1255)") {
    // The flow phi needs, over the flat ABI: a mounted, rendering patch whose
    // .textfile writes and reads "notes.txt", and the host deciding where that
    // file lives — answering later from its own thread, or at once from inside
    // the callback — or refusing, or not answering in time.
    REQUIRE(capilowcov::ensureOffline());
    namespace fs = std::filesystem;
    const fs::path folder = TestHelpers::tempRoot() / "yse_capi_resolver_1255";
    std::error_code ec;
    fs::remove_all(folder, ec);
    fs::create_directories(folder);
    const fs::path stored = folder / "project_notes.txt";

    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    REQUIRE(yse_patcher_init(p, 1) == YSE_OK);
    AsyncHost host;
    REQUIRE(yse_patcher_set_path_resolver(p, &AsyncHost::record, &host, 0) == YSE_OK);

    // .textfile ─file─▶ .counter, so every finished read is a number the host
    // can read back; ─lines─▶ .i for the line count after a read.
    YsePHandle* text = yse_patcher_create_object(p, ".textfile", nullptr);
    YsePHandle* loads = yse_patcher_create_object(p, kCounter, nullptr);
    YsePHandle* lines = yse_patcher_create_object(p, kInt, nullptr);
    REQUIRE(text != nullptr);
    REQUIRE(loads != nullptr);
    REQUIRE(lines != nullptr);
    yse_patcher_connect(p, text, 2, loads, 0);
    yse_patcher_connect(p, text, 1, lines, 0);
    const auto value = [](YsePHandle* h) {
      return readString([h](char* b, size_t c) { return yse_phandle_get_gui_value(h, b, c); });
    };

    YseSound* snd = yse_sound_create();
    REQUIRE(snd != nullptr);
    REQUIRE(yse_sound_load_patcher(snd, p, yse_channel_master(), 0.f) == YSE_OK);
    yse_sound_play(snd);
    capilowcov::pump(10);

    // ── write, answered later from the host's thread ──
    yse_phandle_set_list(text, 0, "hello resolver");
    yse_phandle_set_list(text, 0, "cr");
    yse_phandle_set_list(text, 0, "write notes.txt");
    REQUIRE(host.waitFor(1));
    PathAsk ask = host.last();
    CHECK(ask.patcher == p);
    CHECK(ask.id != 0u);
    CHECK(ask.name == "notes.txt");
    CHECK(ask.access == YSE_PATH_WRITE);
    CHECK(ask.objectType == ".textfile");
    CHECK(ask.objectId == yse_phandle_get_id(text));
    // Parked until the host answers.
    capilowcov::pump(5);
    CHECK_FALSE(fs::exists(stored));
    CHECK(yse_patcher_resolve_reply(ask.id, stored.string().c_str()) == YSE_OK);
    for (int i = 0; i < 500 && fileText(stored) != "hello resolver\n"; ++i)
      capilowcov::pump(1);
    CHECK(fileText(stored) == "hello resolver\n");
    // Answered once.
    CHECK(yse_patcher_resolve_reply(ask.id, stored.string().c_str()) == YSE_ERR_INVALID_ARGUMENT);

    // ── read, answered later ──
    yse_phandle_set_list(text, 0, "clear");
    yse_phandle_set_list(text, 0, "read notes.txt");
    REQUIRE(host.waitFor(2));
    ask = host.last();
    CHECK(ask.name == "notes.txt");
    CHECK(ask.access == YSE_PATH_READ);
    CHECK(yse_patcher_resolve_reply(ask.id, stored.string().c_str()) == YSE_OK);
    for (int i = 0; i < 500 && value(loads) != "1"; ++i)
      capilowcov::pump(1);
    CHECK(value(loads) == "1");
    yse_phandle_set_list(text, 0, "query");
    capilowcov::pump(2);
    CHECK(value(lines) == "1");

    // ── refused: fails like a missing file, the file outlet stays silent ──
    yse_phandle_set_list(text, 0, "read secret.txt");
    REQUIRE(host.waitFor(3));
    CHECK(yse_patcher_resolve_reply(host.last().id, nullptr) == YSE_OK);
    capilowcov::pump(20);
    CHECK(value(loads) == "1");

    // ── a path the engine cannot carry refuses too, and says so ──
    yse_phandle_set_list(text, 0, "read notes.txt");
    REQUIRE(host.waitFor(4));
    const std::string tooLong(600, 'x');
    CHECK(yse_patcher_resolve_reply(host.last().id, tooLong.c_str()) == YSE_ERR_INVALID_ARGUMENT);
    CHECK(std::string(yse_last_error()).find("refused") != std::string::npos);
    capilowcov::pump(20);
    CHECK(value(loads) == "1");

    // ── a synchronous host answers from inside the callback ──
    SyncHost sync;
    sync.folder = folder.string();
    fs::copy_file(stored, folder / "notes.txt", fs::copy_options::overwrite_existing);
    REQUIRE(yse_patcher_set_path_resolver(p, &SyncHost::answer, &sync, 0) == YSE_OK);
    yse_phandle_set_list(text, 0, "read notes.txt");
    for (int i = 0; i < 500 && value(loads) != "2"; ++i)
      capilowcov::pump(1);
    CHECK(sync.calls.load() == 1);
    CHECK(value(loads) == "2");

    // ── no answer in time: the request fails, a late answer finds nothing ──
    REQUIRE(yse_patcher_set_path_resolver(p, &AsyncHost::record, &host, 1) == YSE_OK);
    yse_phandle_set_list(text, 0, "read notes.txt");
    REQUIRE(host.waitFor(5));
    capilowcov::pump(20);
    CHECK(yse_patcher_resolve_reply(host.last().id, stored.string().c_str()) ==
          YSE_ERR_INVALID_ARGUMENT);
    capilowcov::pump(5);
    CHECK(value(loads) == "2");

    // ── removed: relative names resolve as before, nothing is asked ──
    REQUIRE(yse_patcher_set_path_resolver(p, nullptr, nullptr, 0) == YSE_OK);
    const std::string absolute = "read " + stored.string();
    yse_phandle_set_list(text, 0, absolute.c_str());
    for (int i = 0; i < 500 && value(loads) != "3"; ++i)
      capilowcov::pump(1);
    CHECK(value(loads) == "3");
    CHECK(host.count() == 5);

    yse_sound_stop(snd);
    capilowcov::pump(5);
    yse_sound_destroy(snd);
    capilowcov::pump(5);
    yse_patcher_destroy(p);
    fs::remove_all(folder, ec);
  }

  TEST_CASE("c-api patcher: a request outlives its patcher safely (#1255)") {
    // The host may answer after the patcher is gone; the answer is refused
    // rather than reaching freed memory. Not mounted: a patcher that does not
    // render still posts its requests, and destroying it frees its table at
    // once.
    REQUIRE(capilowcov::ensureOffline());
    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    AsyncHost host;
    // Before init: kept, and installed at init.
    REQUIRE(yse_patcher_set_path_resolver(p, &AsyncHost::record, &host, 0) == YSE_OK);
    REQUIRE(yse_patcher_init(p, 1) == YSE_OK);
    YsePHandle* coll = yse_patcher_create_object(p, ".coll", nullptr);
    REQUIRE(coll != nullptr);
    yse_phandle_set_list(coll, 0, "read songs.txt");
    REQUIRE(host.waitFor(1));
    CHECK(host.last().objectType == ".coll");
    const unsigned int id = host.last().id;
    yse_patcher_destroy(p);
    CHECK(yse_patcher_resolve_reply(id, "/nowhere/songs.txt") == YSE_ERR_INVALID_ARGUMENT);

    // NULL safety.
    CHECK(yse_patcher_set_path_resolver(nullptr, &AsyncHost::record, &host, 0) ==
          YSE_ERR_INVALID_HANDLE);
    CHECK(yse_patcher_resolve_reply(0, "/x") == YSE_ERR_INVALID_ARGUMENT);
  }

  TEST_CASE("c-api patcher: a host waits for in-flight file requests before destroy (#1371)") {
    // The teardown phi needs: the user sends a write, the patch is closed
    // before the host's resolver has answered. The host keeps answering until
    // the count reads 0 and only then destroys the patcher, so the write lands.
    REQUIRE(capilowcov::ensureOffline());
    namespace fs = std::filesystem;
    const fs::path stored = TestHelpers::tempRoot() / "yse_capi_in_flight_1371.txt";
    std::error_code ec;
    fs::remove(stored, ec);

    CHECK(yse_patcher_file_requests_in_flight(nullptr) == 0u);
    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    CHECK(yse_patcher_file_requests_in_flight(p) == 0u); // before init
    REQUIRE(yse_patcher_init(p, 1) == YSE_OK);
    CHECK(yse_patcher_file_requests_in_flight(p) == 0u); // no file table yet
    AsyncHost host;
    REQUIRE(yse_patcher_set_path_resolver(p, &AsyncHost::record, &host, 0) == YSE_OK);
    YsePHandle* coll = yse_patcher_create_object(p, ".coll", nullptr);
    REQUIRE(coll != nullptr);
    CHECK(yse_patcher_file_requests_in_flight(p) == 0u);

    yse_phandle_set_list(coll, 0, "1 cue");
    yse_phandle_set_list(coll, 0, "write cues.txt");
    REQUIRE(host.waitFor(1));
    CHECK(host.last().access == YSE_PATH_WRITE);
    // Parked on the host: in flight until it is answered.
    capilowcov::pump(5);
    CHECK(yse_patcher_file_requests_in_flight(p) == 1u);
    CHECK_FALSE(fs::exists(stored));

    CHECK(yse_patcher_resolve_reply(host.last().id, stored.string().c_str()) == YSE_OK);
    for (int i = 0; i < 500 && yse_patcher_file_requests_in_flight(p) != 0u; ++i)
      capilowcov::pump(1);
    CHECK(yse_patcher_file_requests_in_flight(p) == 0u);
    yse_patcher_destroy(p);
    CHECK(fileText(stored).find("cue") != std::string::npos);
    fs::remove(stored, ec);
  }

  TEST_CASE("c-api patcher: a write orphaned by destroy never lands in the working directory "
            "(#1378)") {
    // Phi's teardown of a tutorial it never rendered: a `.loadmess` sends a
    // .textfile some words and then `write sine.sfz` as the patch loads, and
    // the host disposes the patcher at once, the way dart-yse does: resolver
    // removed, then destroy. The write was made under the resolver but its
    // job had not run yet. It used to run with no resolver and take the
    // engine's own rules, so the file landed in the working directory; the
    // host only saw it there once it went on to create another patcher. It
    // fails instead (#1371), and nothing is written anywhere.
    REQUIRE(capilowcov::ensureOffline());
    namespace fs = std::filesystem;
    const TestHelpers::ScopedWorkingDirectory cwd("yse_capi_orphan_1378");
    const fs::path store = TestHelpers::tempRoot() / "yse_capi_orphan_1378_store";
    std::error_code ec;
    fs::remove_all(store, ec);
    fs::create_directories(store);

    // The patch, built live so the loadbang pass does not fire while it is.
    YsePatcher* src = yse_patcher_create();
    REQUIRE(src != nullptr);
    REQUIRE(yse_patcher_init(src, 1) == YSE_OK);
    YsePHandle* text = yse_patcher_create_object(src, ".textfile", nullptr);
    YsePHandle* words = yse_patcher_create_object(src, ".loadmess", "sine 440");
    YsePHandle* write = yse_patcher_create_object(src, ".loadmess", "write sine.sfz");
    REQUIRE(text != nullptr);
    REQUIRE(words != nullptr);
    REQUIRE(write != nullptr);
    yse_patcher_connect(src, words, 0, text, 0);
    yse_patcher_connect(src, write, 0, text, 0);
    const std::string json =
        readString([src](char* b, size_t c) { return yse_patcher_dump_json(src, b, c); });
    yse_patcher_destroy(src);
    REQUIRE(!json.empty());
    // Any other patch, for the second patcher the host creates.
    YsePatcher* other = yse_patcher_create();
    REQUIRE(other != nullptr);
    REQUIRE(yse_patcher_init(other, 1) == YSE_OK);
    REQUIRE(yse_patcher_create_object(other, ".textfile", nullptr) != nullptr);
    const std::string plain =
        readString([other](char* b, size_t c) { return yse_patcher_dump_json(other, b, c); });
    yse_patcher_destroy(other);

    SyncHost host;
    host.folder = store.string();
    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    REQUIRE(yse_patcher_init(p, 1) == YSE_OK);
    REQUIRE(yse_patcher_set_path_resolver(p, &SyncHost::answer, &host, 0) == YSE_OK);
    {
      // The write's job waits behind the pool's one worker until the resolver
      // is gone: the window between the request and its job.
      TestHelpers::PoolBlocker blocker;
      REQUIRE(blocker.Park());
      REQUIRE(yse_patcher_parse_json(p, json.c_str()) == YSE_OK);
      CHECK(yse_patcher_file_requests_in_flight(p) == 1u);
      REQUIRE(yse_patcher_set_path_resolver(p, nullptr, nullptr, 0) == YSE_OK);
      blocker.Unpark();
    }
    yse_patcher_destroy(p);

    YsePatcher* q = yse_patcher_create();
    REQUIRE(q != nullptr);
    REQUIRE(yse_patcher_init(q, 1) == YSE_OK);
    REQUIRE(yse_patcher_parse_json(q, plain.c_str()) == YSE_OK);
    capilowcov::pump(20);
    yse_patcher_destroy(q);

    CHECK(host.calls.load() == 0); // made under the resolver, never asked
    CHECK_FALSE(fs::exists(cwd.path() / "sine.sfz"));
    CHECK_FALSE(fs::exists(store / "sine.sfz"));

    // The same patch with the resolver kept writes, and where the host says.
    YsePatcher* kept = yse_patcher_create();
    REQUIRE(kept != nullptr);
    REQUIRE(yse_patcher_init(kept, 1) == YSE_OK);
    REQUIRE(yse_patcher_set_path_resolver(kept, &SyncHost::answer, &host, 0) == YSE_OK);
    REQUIRE(yse_patcher_parse_json(kept, json.c_str()) == YSE_OK);
    for (int i = 0; i < 500 && yse_patcher_file_requests_in_flight(kept) != 0u; ++i)
      capilowcov::pump(1);
    CHECK(yse_patcher_file_requests_in_flight(kept) == 0u);
    yse_patcher_destroy(kept);
    CHECK(host.calls.load() == 1);
    CHECK(fileText(store / "sine.sfz").find("sine 440") != std::string::npos);
    CHECK_FALSE(fs::exists(cwd.path() / "sine.sfz"));
    fs::remove_all(store, ec);
  }

  TEST_CASE("c-api patcher: a ~buffer message box of five loses nothing (#1374)") {
    // Phi's buffer-info tutorial through the C API on the offline engine: five
    // messages reach the ~buffer in one block. The patcher has four file
    // slots, so the fifth waits in the object for a later block.
    REQUIRE(capilowcov::ensureOffline());
    CHECK(yse_patcher_file_requests_dropped(nullptr) == 0u);
    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    CHECK(yse_patcher_file_requests_dropped(p) == 0u); // before init
    REQUIRE(yse_patcher_init(p, 1) == YSE_OK);
    CHECK(yse_patcher_file_requests_dropped(p) == 0u); // no file table yet
    YsePHandle* tone = yse_patcher_create_object(p, "~buffer", "tone_1374 1000");
    REQUIRE(tone != nullptr);
    // Results are delivered, and waiting messages move, only while the patch
    // renders: play it.
    YseSound* sound = yse_sound_create();
    REQUIRE(sound != nullptr);
    REQUIRE(yse_sound_load_patcher(sound, p, yse_channel_master(), 0.f) == YSE_OK);
    yse_sound_play(sound);
    YseDspSampleBuffer* b = yse_dsp_sample_buffer_find("tone_1374");
    REQUIRE(b != nullptr);

    for (const char* m :
         {"fill sin 220", "apply hanning", "fill sin 220", "apply hanning half", "normalize 0.3"})
      yse_phandle_set_list(tone, 0, m);

    std::vector<float> samples(yse_dsp_sample_buffer_get_frames(b));
    const auto peak = [&] {
      const unsigned int n = yse_dsp_sample_buffer_get_samples(
          b, 0, 0, samples.data(), static_cast<unsigned int>(samples.size()));
      float top = 0.f;
      for (unsigned int i = 0; i < n; ++i)
        top = std::max(top, std::fabs(samples[i]));
      return top;
    };
    for (int i = 0; i < 500 && std::fabs(peak() - 0.3f) > 1e-4f; ++i)
      capilowcov::pump(1);
    CHECK(peak() == doctest::Approx(0.3f));
    CHECK(yse_patcher_file_requests_dropped(p) == 0u);

    // A request that finds every slot taken and is not kept is lost and
    // counted: five reads into a .coll in one block.
    YsePHandle* coll = yse_patcher_create_object(p, ".coll", nullptr);
    REQUIRE(coll != nullptr);
    for (int i = 0; i < 500 && yse_patcher_file_requests_in_flight(p) != 0u; ++i)
      capilowcov::pump(1);
    capilowcov::pump(2); // deliver what finished, so all four slots are free
    for (int i = 0; i < 5; ++i)
      yse_phandle_set_list(coll, 0, "read no_such_file_1374.txt");
    capilowcov::pump(1);
    CHECK(yse_patcher_file_requests_dropped(p) == 1u);

    yse_dsp_sample_buffer_destroy(b);
    yse_sound_stop(sound);
    capilowcov::pump(5);
    yse_sound_destroy(sound);
    for (int i = 0; i < 500 && yse_patcher_is_mounted(p) != 0; ++i)
      capilowcov::pump(1);
    REQUIRE(yse_patcher_is_mounted(p) == 0);
    yse_patcher_destroy(p);
  }

  TEST_CASE("c-api patcher: a ~buffer write that waited for a slot keeps the host's resolver "
            "(#1379)") {
    // A host with an asynchronous resolver has four reads unanswered, so the
    // patcher's four file slots are taken and a `write` waits in the ~buffer.
    // The host then removes its resolver and refuses the reads. The write was
    // sent under the resolver: it fails (#1371) and is not put in the working
    // directory by the engine's own rules.
    REQUIRE(capilowcov::ensureOffline());
    namespace fs = std::filesystem;
    const TestHelpers::ScopedWorkingDirectory cwd("yse_capi_backlog_1379");
    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    REQUIRE(yse_patcher_init(p, 1) == YSE_OK);
    AsyncHost host;
    REQUIRE(yse_patcher_set_path_resolver(p, &AsyncHost::record, &host, 0) == YSE_OK);
    YsePHandle* tone = yse_patcher_create_object(p, "~buffer", "tone_1379 100");
    REQUIRE(tone != nullptr);
    // Results are delivered, and waiting messages move, only while the patch
    // renders: play it.
    YseSound* sound = yse_sound_create();
    REQUIRE(sound != nullptr);
    REQUIRE(yse_sound_load_patcher(sound, p, yse_channel_master(), 0.f) == YSE_OK);
    yse_sound_play(sound);
    capilowcov::pump(2);

    for (int i = 0; i < 4; ++i)
      yse_phandle_set_list(tone, 0, ("read in_" + std::to_string(i) + "_1379.wav").c_str());
    yse_phandle_set_list(tone, 0, "write tone_1379.wav");
    REQUIRE(host.waitFor(4));
    capilowcov::pump(5);
    CHECK(host.count() == 4u); // the write waits for a slot, not for the host
    CHECK(yse_patcher_file_requests_in_flight(p) == 4u);

    REQUIRE(yse_patcher_set_path_resolver(p, nullptr, nullptr, 0) == YSE_OK);
    std::vector<unsigned int> ids;
    {
      const std::lock_guard<std::mutex> lk(host.mtx);
      for (const PathAsk& a : host.asks)
        ids.push_back(a.id);
    }
    for (unsigned int id : ids)
      CHECK(yse_patcher_resolve_reply(id, nullptr) == YSE_OK);
    // The reads are delivered and the write armed in the same block, so the
    // count only reaches 0 once the write is done too.
    capilowcov::pump(10);
    for (int i = 0; i < 500 && yse_patcher_file_requests_in_flight(p) != 0u; ++i)
      capilowcov::pump(1);
    CHECK(yse_patcher_file_requests_in_flight(p) == 0u);
    CHECK(host.count() == 4u);
    CHECK_FALSE(fs::exists(cwd.path() / "tone_1379.wav"));

    // The same write sent with no resolver installed takes the engine's rules
    // and lands in the working directory: the check above can see it.
    yse_phandle_set_list(tone, 0, "write tone_1379.wav");
    for (int i = 0; i < 500 && !fs::exists(cwd.path() / "tone_1379.wav"); ++i)
      capilowcov::pump(1);
    CHECK(fs::exists(cwd.path() / "tone_1379.wav"));

    yse_sound_stop(sound);
    capilowcov::pump(5);
    yse_sound_destroy(sound);
    for (int i = 0; i < 500 && yse_patcher_is_mounted(p) != 0; ++i)
      capilowcov::pump(1);
    REQUIRE(yse_patcher_is_mounted(p) == 0);
    yse_patcher_destroy(p);
  }

  TEST_CASE("c-api patcher: an unterminated reply path is refused, not read past (#1323)") {
    // The FFI caller's string is not trusted to end. The engine carries at
    // most PATH_CAPACITY bytes, so the reply reads no further than that: a
    // full PATH_CAPACITY of path characters with no terminator, sitting right
    // before an inaccessible page, is refused. An unbounded scan faults here.
    constexpr std::size_t cap = YSE::PATCHER::fileScheduler::PATH_CAPACITY;
    const TestHelpers::GuardedBytes unterminated(cap, 'x');
    REQUIRE(unterminated.data() != nullptr);

    // No request waiting: still refused without the over-read.
    CHECK(yse_patcher_resolve_reply(0, unterminated.data()) == YSE_ERR_INVALID_ARGUMENT);

    // A waiting request: refused as over-long, and it says so.
    REQUIRE(capilowcov::ensureOffline());
    YsePatcher* p = yse_patcher_create();
    REQUIRE(p != nullptr);
    AsyncHost host;
    REQUIRE(yse_patcher_set_path_resolver(p, &AsyncHost::record, &host, 0) == YSE_OK);
    REQUIRE(yse_patcher_init(p, 1) == YSE_OK);
    YsePHandle* coll = yse_patcher_create_object(p, ".coll", nullptr);
    REQUIRE(coll != nullptr);
    yse_phandle_set_list(coll, 0, "read songs.txt");
    REQUIRE(host.waitFor(1));
    CHECK(yse_patcher_resolve_reply(host.last().id, unterminated.data()) ==
          YSE_ERR_INVALID_ARGUMENT);
    CHECK(std::string(yse_last_error()).find("refused") != std::string::npos);
    // Answered by the refusal: nothing is waiting any more.
    CHECK(yse_patcher_resolve_reply(host.last().id, "/nowhere/songs.txt") ==
          YSE_ERR_INVALID_ARGUMENT);
    yse_patcher_destroy(p);
  }

} // TEST_SUITE("capilowcov")
