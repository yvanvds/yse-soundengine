// Tests for the YSE MIDI input class + C API (Phase C of dart-yse#2 engine
// support, tracked in yvanvds/yse-soundengine#52).
//
// Coverage:
//   - midiIn default state (closed, no device)
//   - midiIn::create on an out-of-range port stays closed without crashing
//   - setRawCallback / setParsedCallback round-trip with nullptr detach
//   - close() is safe on a never-opened port and idempotent
//   - dispatch() (private) fans out to raw + parsed subscribers with correct
//     nibble splitting; out-of-range / short messages report missing data
//     bytes as 0
//   - Detach (setRawCallback/setParsedCallback with nullptr) stops further
//     callbacks
//   - C API mirrors the C++ class: create/destroy, is_open, callback setters,
//     free_message handles nullptr
//   - Re-installing a callback (engine raw / parsed, C raw / parsed) never
//     pairs one install's callback with another's user_data (#916, #917)
//   - Detaching or replacing a callback (engine raw / parsed, C raw / parsed)
//     waits for an in-flight call into the old callback to return, and a
//     callback may still detach itself from inside a dispatch (#1176)
//   - A port closes safely while messages keep arriving, against a fake
//     RtMidi backend and on real virtual ports where there are any (#1434)
//
// Windows / Linux only — the entire TU is gated on the same condition that
// gates device.cpp. No engine initialisation is required (the MIDI subsystem
// is independent of the PortAudio device manager).

#include <doctest/doctest.h>
#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>
#include "headers/defines.hpp"

#if YSE_ENABLE_MIDI_DEVICE

#include "RtMidi.h"
#include "c_api/yse_c_internal.hpp"
#include "midi/device.hpp"
#include "midi/midiDeviceManager.h"
#include "synth/synthInterface.hpp"
#include "yse_c/yse_midi.h"
#include "support/midi_dispatch_tester.hpp"
#include "support/midi_port_list.hpp"
#include "support/timer_pacing.hpp"

namespace {

  // Shared sinks for the dispatch tests. Static so callback pointers are
  // always-valid C function pointers (no closure state needed).
  struct RawSink {
    std::atomic<int> calls{0};
    std::atomic<double> lastTs{0.0};
    std::atomic<std::size_t> lastLen{0};
    unsigned char lastBytes[8]{};
  };
  struct ParsedSink {
    std::atomic<int> calls{0};
    std::atomic<double> lastTs{0.0};
    std::atomic<unsigned char> status{0};
    std::atomic<unsigned char> channel{0};
    std::atomic<unsigned char> data1{0};
    std::atomic<unsigned char> data2{0};
  };

  RawSink g_raw;
  ParsedSink g_parsed;

  void rawCb(double ts, const unsigned char* bytes, std::size_t len, void*) {
    g_raw.calls.fetch_add(1, std::memory_order_relaxed);
    g_raw.lastTs.store(ts, std::memory_order_relaxed);
    g_raw.lastLen.store(len, std::memory_order_relaxed);
    const std::size_t n = len < sizeof(g_raw.lastBytes) ? len : sizeof(g_raw.lastBytes);
    std::memcpy(g_raw.lastBytes, bytes, n);
  }

  void parsedCb(double ts, unsigned char s, unsigned char c, unsigned char d1, unsigned char d2,
                void*) {
    g_parsed.calls.fetch_add(1, std::memory_order_relaxed);
    g_parsed.lastTs.store(ts, std::memory_order_relaxed);
    g_parsed.status.store(s, std::memory_order_relaxed);
    g_parsed.channel.store(c, std::memory_order_relaxed);
    g_parsed.data1.store(d1, std::memory_order_relaxed);
    g_parsed.data2.store(d2, std::memory_order_relaxed);
  }

  // Issue #916: each raw callback owns a context tagged with its own letter,
  // so a call that arrives with the other install's user_data is counted.
  struct TaggedCtx {
    int tag = 0;
    std::atomic<int> calls{0};
    std::atomic<int> mismatched{0};
  };

  void YSE_C_CALLBACK rawReceiveA(double, unsigned char* bytes, std::size_t, void* user_data) {
    auto* ctx = static_cast<TaggedCtx*>(user_data);
    if (ctx->tag != 'A') ctx->mismatched.fetch_add(1, std::memory_order_relaxed);
    ctx->calls.fetch_add(1, std::memory_order_relaxed);
    yse_midi_in_free_message(bytes);
  }

  void YSE_C_CALLBACK rawReceiveB(double, unsigned char* bytes, std::size_t, void* user_data) {
    auto* ctx = static_cast<TaggedCtx*>(user_data);
    if (ctx->tag != 'B') ctx->mismatched.fetch_add(1, std::memory_order_relaxed);
    ctx->calls.fetch_add(1, std::memory_order_relaxed);
    yse_midi_in_free_message(bytes);
  }

  // Issue #917: the same tagged check for the parsed C callback and for the
  // engine's own raw / parsed setters.
  void noteMismatch(void* user_data, int expected) {
    auto* ctx = static_cast<TaggedCtx*>(user_data);
    if (ctx->tag != expected) ctx->mismatched.fetch_add(1, std::memory_order_relaxed);
    ctx->calls.fetch_add(1, std::memory_order_relaxed);
  }

  void YSE_C_CALLBACK parsedReceiveA(double, unsigned char, unsigned char, unsigned char,
                                     unsigned char, void* user_data) {
    noteMismatch(user_data, 'A');
  }

  void YSE_C_CALLBACK parsedReceiveB(double, unsigned char, unsigned char, unsigned char,
                                     unsigned char, void* user_data) {
    noteMismatch(user_data, 'B');
  }

  void engineRawA(double, const unsigned char*, std::size_t, void* user_data) {
    noteMismatch(user_data, 'A');
  }

  void engineRawB(double, const unsigned char*, std::size_t, void* user_data) {
    noteMismatch(user_data, 'B');
  }

  void engineParsedA(double, unsigned char, unsigned char, unsigned char, unsigned char,
                     void* user_data) {
    noteMismatch(user_data, 'A');
  }

  void engineParsedB(double, unsigned char, unsigned char, unsigned char, unsigned char,
                     void* user_data) {
    noteMismatch(user_data, 'B');
  }

  // Swaps between two tagged installs (install(true) = A, install(false) = B)
  // while another thread, standing in for RtMidi's input thread, feeds `port`.
  // Ends with detach(), then checks nothing fires afterwards, every call
  // arrived with its own context, and both installs were actually reached.
  // Under TSan this also exercises the reader-count reclamation of the
  // replaced pair.
  template <typename Install, typename Detach>
  void runSwapRace(YSE::midiIn& port, Install install, Detach detach) {
    TaggedCtx a;
    a.tag = 'A';
    TaggedCtx b;
    b.tag = 'B';
    install(true, &a);

    std::atomic<bool> stop{false};
    const unsigned char msg[3] = {0x90, 0x3C, 0x64};
    std::thread input([&] {
      while (!stop.load(std::memory_order_acquire))
        MidiInDispatchTester::dispatch(port, 0.0, msg, 3);
    });

    // Keep swapping until the input thread has delivered a good number of
    // messages through both installs (a thread can start late), bounded in
    // time so a stalled thread fails the count check below rather than hanging.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    for (int i = 0; std::chrono::steady_clock::now() < deadline; ++i) {
      if (i % 2 == 0)
        install(false, &b);
      else
        install(true, &a);
      if (i >= 20000 && a.calls.load(std::memory_order_relaxed) >= 5000 &&
          b.calls.load(std::memory_order_relaxed) >= 5000)
        break;
    }
    // Detaching must be just as consistent, and leaves nothing installed.
    detach();
    stop.store(true, std::memory_order_release);
    input.join();

    const int aCalls = a.calls.load();
    const int bCalls = b.calls.load();
    MidiInDispatchTester::dispatch(port, 0.0, msg, 3);
    CHECK(a.calls.load() == aCalls);
    CHECK(b.calls.load() == bCalls);

    CHECK(a.mismatched.load() == 0);
    CHECK(b.mismatched.load() == 0);
    CHECK(aCalls > 0);
    CHECK(bCalls > 0);
  }

  // Issue #1176: a callback that parks on the input thread until the test
  // releases it, so a detach can be issued while the call is in flight.
  struct Gate {
    std::atomic<bool> entered{false};
    std::atomic<bool> release{false};
    std::atomic<bool> exited{false};
  };

  void parkInGate(void* user_data) {
    auto* gate = static_cast<Gate*>(user_data);
    gate->entered.store(true, std::memory_order_seq_cst);
    while (!gate->release.load(std::memory_order_seq_cst))
      std::this_thread::yield();
    gate->exited.store(true, std::memory_order_seq_cst);
  }

  void YSE_C_CALLBACK gatedCRaw(double, unsigned char* bytes, std::size_t, void* user_data) {
    yse_midi_in_free_message(bytes);
    parkInGate(user_data);
  }

  void YSE_C_CALLBACK gatedCParsed(double, unsigned char, unsigned char, unsigned char,
                                   unsigned char, void* user_data) {
    parkInGate(user_data);
  }

  void gatedEngineRaw(double, const unsigned char*, std::size_t, void* user_data) {
    parkInGate(user_data);
  }

  void gatedEngineParsed(double, unsigned char, unsigned char, unsigned char, unsigned char,
                         void* user_data) {
    parkInGate(user_data);
  }

  // Parks a dispatch of `port` (on a thread standing in for RtMidi's input
  // thread) inside the gated callback, detaches from a second thread, and
  // checks the detach did not return before the parked call did. Without the
  // #1176 fix the detach returns at once while the call is still parked, so
  // the 100 ms grace below is a margin for a slow machine, not a race window:
  // a correct build can never return early.
  template <typename Detach>
  void runDetachWaitsForInFlightCall(YSE::midiIn& port, Gate& gate, Detach detach) {
    const unsigned char msg[3] = {0x90, 0x3C, 0x64};
    std::thread input([&] { MidiInDispatchTester::dispatch(port, 0.0, msg, 3); });

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!gate.entered.load(std::memory_order_seq_cst) &&
           std::chrono::steady_clock::now() < deadline)
      std::this_thread::yield();
    const bool entered = gate.entered.load(std::memory_order_seq_cst);

    std::atomic<bool> returned{false};
    std::atomic<bool> exitedAtReturn{false};
    std::thread setter([&] {
      detach();
      exitedAtReturn.store(gate.exited.load(std::memory_order_seq_cst), std::memory_order_seq_cst);
      returned.store(true, std::memory_order_seq_cst);
    });
    if (entered) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    const bool returnedWhileParked = returned.load(std::memory_order_seq_cst);
    gate.release.store(true, std::memory_order_seq_cst);
    setter.join();
    input.join();

    REQUIRE(entered);
    CHECK_FALSE(returnedWhileParked);
    CHECK(exitedAtReturn.load());
  }

  // Issue #1176: a callback that detaches its own port from inside the call
  // must not wait on its own dispatch.
  struct SelfDetachCtx {
    YseMidiIn* handle = nullptr;
    YSE::midiIn* port = nullptr;
    std::atomic<int> calls{0};
  };

  void YSE_C_CALLBACK selfDetachCRaw(double, unsigned char* bytes, std::size_t, void* user_data) {
    yse_midi_in_free_message(bytes);
    auto* ctx = static_cast<SelfDetachCtx*>(user_data);
    ctx->calls.fetch_add(1, std::memory_order_relaxed);
    yse_midi_in_set_raw_callback(ctx->handle, nullptr, nullptr);
  }

  void selfDetachEngineParsed(double, unsigned char, unsigned char, unsigned char, unsigned char,
                              void* user_data) {
    auto* ctx = static_cast<SelfDetachCtx*>(user_data);
    ctx->calls.fetch_add(1, std::memory_order_relaxed);
    ctx->port->setParsedCallback(nullptr, nullptr);
  }

  // Issue #1436: the same for a callback that disconnects a synth.
  struct SelfDisconnectCtx {
    YSE::midiIn* port = nullptr;
    YSE::synth* synth = nullptr;
    std::atomic<int> calls{0};
  };

  void selfDisconnect(double, const unsigned char*, std::size_t, void* user_data) {
    auto* ctx = static_cast<SelfDisconnectCtx*>(user_data);
    ctx->calls.fetch_add(1, std::memory_order_relaxed);
    ctx->port->disconnect(*ctx->synth);
    ctx->port->setRawCallback(nullptr, nullptr);
  }

  // Dispatches `port` twice on a worker thread and fails (rather than hanging
  // the suite) if the self-detaching callback deadlocks on its own dispatch.
  template <typename Ctx> void runSelfDetach(YSE::midiIn& port, Ctx& ctx) {
    const unsigned char msg[3] = {0x90, 0x3C, 0x64};
    std::atomic<bool> done{false};
    std::thread input([&] {
      MidiInDispatchTester::dispatch(port, 0.0, msg, 3);
      MidiInDispatchTester::dispatch(port, 0.0, msg, 3);
      done.store(true, std::memory_order_release);
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!done.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline)
      std::this_thread::yield();
    const bool finished = done.load(std::memory_order_acquire);
    if (finished)
      input.join();
    else
      input.detach(); // deadlocked: leak the thread so the failure is reported
    REQUIRE(finished);
    CHECK(ctx.calls.load() == 1);
  }

  void resetSinks() {
    g_raw.calls.store(0, std::memory_order_relaxed);
    g_raw.lastLen.store(0, std::memory_order_relaxed);
    std::memset(g_raw.lastBytes, 0, sizeof(g_raw.lastBytes));
    g_parsed.calls.store(0, std::memory_order_relaxed);
    g_parsed.status.store(0, std::memory_order_relaxed);
    g_parsed.channel.store(0, std::memory_order_relaxed);
    g_parsed.data1.store(0, std::memory_order_relaxed);
    g_parsed.data2.store(0, std::memory_order_relaxed);
  }

  // Issue #1434: what a port's callback heard, and the messages its backend
  // had to deliver with no callback set.
  struct BusyCounts {
    std::atomic<int> heard{0};
    int withoutCallback = 0;
  };

  void countHeard(double, const unsigned char*, std::size_t, void* user_data) {
    static_cast<BusyCounts*>(user_data)->heard.fetch_add(1, std::memory_order_relaxed);
  }

  // An RtMidi backend to which a message arrives at every moment its input
  // thread can still be running. ALSA and Windows MM stop delivering inside
  // closePort(), JACK only in its destructor.
  class BusyBackend : public MidiInApi {
  public:
    BusyBackend(BusyCounts& c, bool connected) : MidiInApi(0), counts(c) {
      connected_ = connected;
    }
    ~BusyBackend() override {
      deliver();
    }
    BusyBackend(const BusyBackend&) = delete;
    BusyBackend& operator=(const BusyBackend&) = delete;
    BusyBackend(BusyBackend&&) = delete;
    BusyBackend& operator=(BusyBackend&&) = delete;

    void closePort() override {
      deliver();
      connected_ = false;
    }
    RtMidi::Api getCurrentApi() override {
      return RtMidi::UNSPECIFIED;
    }
    void openPort(unsigned int, const std::string&) override {}
    void openVirtualPort(const std::string&) override {}
    void setClientName(const std::string&) override {}
    void setPortName(const std::string&) override {}
    unsigned int getPortCount() override {
      return 1;
    }
    std::string getPortName(unsigned int) override {
      return "busy";
    }

  protected:
    void initialize(const std::string&) override {}

  private:
    // As the backends' input handlers do, but counting the call that would
    // have crashed.
    void deliver() {
      if (!inputData_.usingCallback || inputData_.userCallback == nullptr) {
        ++counts.withoutCallback;
        return;
      }
      std::vector<unsigned char> note{0x90, 60, 100};
      inputData_.userCallback(0.0, &note, inputData_.userData);
    }

    BusyCounts& counts;
  };

  // RtMidi has no way to pass a backend in, so this swaps the one it opened.
  // Throws RtMidiError on a host with no sequencer.
  class BusyRtMidiIn : public RtMidiIn {
  public:
    BusyRtMidiIn(BusyCounts& counts, bool connected) {
      delete rtapi_;
      rtapi_ = nullptr;
      rtapi_ = new BusyBackend(counts, connected);
    }
  };

  // Sends notes on `out` from a thread of its own for as long as it lives.
  class MidiStream {
  public:
    explicit MidiStream(YSE::midiOut& out)
      : sender([this, &out] {
          while (!stop.load(std::memory_order_acquire)) {
            out.NoteOn(YSE::MIDI::CH_01, static_cast<unsigned char>(60), 100);
            std::this_thread::sleep_for(std::chrono::microseconds(20));
          }
        }) {}
    ~MidiStream() {
      stop.store(true, std::memory_order_release);
      sender.join();
    }
    MidiStream(const MidiStream&) = delete;
    MidiStream& operator=(const MidiStream&) = delete;
    MidiStream(MidiStream&&) = delete;
    MidiStream& operator=(MidiStream&&) = delete;

  private:
    std::atomic<bool> stop{false};
    std::thread sender;
  };

} // namespace

TEST_SUITE("midi") {

  // ─── midiIn default state ────────────────────────────────────────────────────

  TEST_CASE("midiIn: default-constructed instance is closed") {
    YSE::midiIn in;
    CHECK_FALSE(in.isOpen());
  }

  TEST_CASE("midiIn: close() on a never-opened instance is safe") {
    YSE::midiIn in;
    in.close();
    CHECK_FALSE(in.isOpen());
  }

  TEST_CASE("midiIn: create on an out-of-range port leaves the instance closed") {
    YSE::midiIn in;
    in.create(9999);
    CHECK_FALSE(in.isOpen());
  }

  TEST_CASE("midiIn: setRawCallback / setParsedCallback accept nullptr without crashing") {
    YSE::midiIn in;
    in.setRawCallback(nullptr, nullptr);
    in.setParsedCallback(nullptr, nullptr);
    CHECK(true);
  }

  // ─── Dispatch fan-out via the friend test struct ────────────────────────────

  TEST_CASE("midiIn dispatch: raw callback receives the original bytes") {
    resetSinks();
    YSE::midiIn in;
    in.setRawCallback(rawCb, nullptr);

    const unsigned char msg[3] = {0x91, 0x3C, 0x64}; // Note-On ch 1, C4, vel 100
    MidiInDispatchTester::dispatch(in, 1.25, msg, 3);

    CHECK(g_raw.calls.load() == 1);
    CHECK(g_raw.lastTs.load() == doctest::Approx(1.25));
    CHECK(g_raw.lastLen.load() == 3);
    CHECK(g_raw.lastBytes[0] == 0x91);
    CHECK(g_raw.lastBytes[1] == 0x3C);
    CHECK(g_raw.lastBytes[2] == 0x64);
  }

  TEST_CASE("midiIn dispatch: parsed callback splits status / channel / data bytes") {
    resetSinks();
    YSE::midiIn in;
    in.setParsedCallback(parsedCb, nullptr);

    // Note-On on channel 6 (0x96), pitch 60, velocity 100.
    const unsigned char msg[3] = {0x96, 0x3C, 0x64};
    MidiInDispatchTester::dispatch(in, 0.5, msg, 3);

    CHECK(g_parsed.calls.load() == 1);
    CHECK(g_parsed.lastTs.load() == doctest::Approx(0.5));
    CHECK(g_parsed.status.load() == 0x90); // Note-On status nibble
    CHECK(g_parsed.channel.load() == 0x06); // channel nibble
    CHECK(g_parsed.data1.load() == 0x3C);
    CHECK(g_parsed.data2.load() == 0x64);
  }

  TEST_CASE("midiIn dispatch: 2-byte message (Program Change) reports data2 as 0") {
    resetSinks();
    YSE::midiIn in;
    in.setParsedCallback(parsedCb, nullptr);

    const unsigned char msg[2] = {0xC2, 0x05}; // Program Change ch 2, program 5
    MidiInDispatchTester::dispatch(in, 0.0, msg, 2);

    CHECK(g_parsed.status.load() == 0xC0);
    CHECK(g_parsed.channel.load() == 0x02);
    CHECK(g_parsed.data1.load() == 0x05);
    CHECK(g_parsed.data2.load() == 0x00);
  }

  TEST_CASE("midiIn dispatch: 1-byte message (clock) reports data1/data2 as 0") {
    resetSinks();
    YSE::midiIn in;
    in.setParsedCallback(parsedCb, nullptr);

    const unsigned char msg[1] = {0xF8}; // MIDI Timing Clock
    MidiInDispatchTester::dispatch(in, 0.0, msg, 1);

    CHECK(g_parsed.status.load() == 0xF0);
    CHECK(g_parsed.data1.load() == 0x00);
    CHECK(g_parsed.data2.load() == 0x00);
  }

  TEST_CASE("midiIn dispatch: empty buffer dispatches nothing") {
    resetSinks();
    YSE::midiIn in;
    in.setRawCallback(rawCb, nullptr);
    in.setParsedCallback(parsedCb, nullptr);

    // dispatch() guards against zero-length input in the raw branch; the
    // parsed branch indexes bytes[0] so the trampoline's empty-buffer check
    // is what we rely on. Drive directly to confirm the dispatch member
    // itself is also safe.
    MidiInDispatchTester::dispatch(in, 0.0, nullptr, 0);
    // The trampoline never delivers a zero-length message to dispatch in
    // production, but the unit guard here keeps the member function safe.
    // No callback should have fired.
    CHECK(g_raw.calls.load() == 0);
  }

  TEST_CASE("midiIn dispatch: detaching the raw callback stops further raw fires") {
    resetSinks();
    YSE::midiIn in;
    in.setRawCallback(rawCb, nullptr);

    const unsigned char msg[3] = {0x90, 0x3C, 0x64};
    MidiInDispatchTester::dispatch(in, 0.0, msg, 3);
    CHECK(g_raw.calls.load() == 1);

    in.setRawCallback(nullptr, nullptr);
    MidiInDispatchTester::dispatch(in, 0.0, msg, 3);
    CHECK(g_raw.calls.load() == 1); // unchanged
  }

  TEST_CASE("midiIn dispatch: both callbacks fire independently when both are set") {
    resetSinks();
    YSE::midiIn in;
    in.setRawCallback(rawCb, nullptr);
    in.setParsedCallback(parsedCb, nullptr);

    const unsigned char msg[3] = {0xB4, 0x07, 0x40}; // CC ch 4, controller 7, value 64
    MidiInDispatchTester::dispatch(in, 2.0, msg, 3);

    CHECK(g_raw.calls.load() == 1);
    CHECK(g_parsed.calls.load() == 1);
    CHECK(g_parsed.status.load() == 0xB0);
    CHECK(g_parsed.channel.load() == 0x04);
  }

  // ─── C API mirror ───────────────────────────────────────────────────────────

  TEST_CASE("yse_midi_in C API: create/destroy lifecycle") {
    YseMidiIn* m = yse_midi_in_create();
    REQUIRE(m != nullptr);
    CHECK(yse_midi_in_is_open(m) == 0);
    yse_midi_in_destroy(m);
  }

  TEST_CASE("yse_midi_in C API: open on an invalid port leaves the handle closed") {
    YseMidiIn* m = yse_midi_in_create();
    REQUIRE(m != nullptr);
    yse_midi_in_open(m, 9999);
    CHECK(yse_midi_in_is_open(m) == 0);
    yse_midi_in_destroy(m);
  }

  TEST_CASE("yse_midi_in C API: callback setters accept nullptr without crashing") {
    YseMidiIn* m = yse_midi_in_create();
    REQUIRE(m != nullptr);
    yse_midi_in_set_raw_callback(m, nullptr, nullptr);
    yse_midi_in_set_parsed_callback(m, nullptr, nullptr);
    yse_midi_in_destroy(m);
    CHECK(true);
  }

  // Issue #916: the raw bridge kept cb and user_data as two separate atomics,
  // so a message dispatched in the middle of a re-install could reach
  // callback A with callback B's user_data. Two callbacks, each owning a
  // tagged context, are swapped back and forth while another thread (standing
  // in for RtMidi's input thread) feeds the port; every call must arrive with
  // its own context. Under TSan this also exercises the reader-count
  // reclamation of the replaced pair.
  TEST_CASE("yse_midi_in C API: re-installing the raw callback never pairs it with another "
            "install's user_data") {
    YseMidiIn* m = yse_midi_in_create();
    REQUIRE(m != nullptr);
    YSE::midiIn* port = yse_c::midi_in_from_handle(m);
    REQUIRE(port != nullptr);
    runSwapRace(
        *port,
        [m](bool useA, TaggedCtx* ctx) {
          yse_midi_in_set_raw_callback(m, useA ? &rawReceiveA : &rawReceiveB, ctx);
        },
        [m] { yse_midi_in_set_raw_callback(m, nullptr, nullptr); });
    yse_midi_in_destroy(m);
  }

  // Issue #917: the parsed C callback passes straight through to
  // midiIn::setParsedCallback, which kept cb and user_data as two atomics.
  TEST_CASE("yse_midi_in C API: re-installing the parsed callback never pairs it with another "
            "install's user_data") {
    YseMidiIn* m = yse_midi_in_create();
    REQUIRE(m != nullptr);
    YSE::midiIn* port = yse_c::midi_in_from_handle(m);
    REQUIRE(port != nullptr);
    runSwapRace(
        *port,
        [m](bool useA, TaggedCtx* ctx) {
          yse_midi_in_set_parsed_callback(m, useA ? &parsedReceiveA : &parsedReceiveB, ctx);
        },
        [m] { yse_midi_in_set_parsed_callback(m, nullptr, nullptr); });
    yse_midi_in_destroy(m);
  }

  // Issue #917: C++ users of the engine setters get the same guarantee.
  TEST_CASE("midiIn: re-installing the raw callback never pairs it with another install's "
            "user_data") {
    YSE::midiIn in;
    runSwapRace(
        in,
        [&in](bool useA, TaggedCtx* ctx) {
          in.setRawCallback(useA ? &engineRawA : &engineRawB, ctx);
        },
        [&in] { in.setRawCallback(nullptr, nullptr); });
  }

  TEST_CASE("midiIn: re-installing the parsed callback never pairs it with another install's "
            "user_data") {
    YSE::midiIn in;
    runSwapRace(
        in,
        [&in](bool useA, TaggedCtx* ctx) {
          in.setParsedCallback(useA ? &engineParsedA : &engineParsedB, ctx);
        },
        [&in] { in.setParsedCallback(nullptr, nullptr); });
  }

  // Issue #1176: once a setter that removes a callback returns, no thread may
  // still be inside that callback or about to call it, so the host can free
  // what it points into (dart-yse closes its NativeCallable right after).
  TEST_CASE("yse_midi_in C API: detaching the raw callback waits for an in-flight call") {
    YseMidiIn* m = yse_midi_in_create();
    REQUIRE(m != nullptr);
    YSE::midiIn* port = yse_c::midi_in_from_handle(m);
    REQUIRE(port != nullptr);
    Gate gate;
    yse_midi_in_set_raw_callback(m, &gatedCRaw, &gate);
    runDetachWaitsForInFlightCall(*port, gate,
                                  [m] { yse_midi_in_set_raw_callback(m, nullptr, nullptr); });
    yse_midi_in_destroy(m);
  }

  TEST_CASE("yse_midi_in C API: replacing the parsed callback waits for an in-flight call") {
    YseMidiIn* m = yse_midi_in_create();
    REQUIRE(m != nullptr);
    YSE::midiIn* port = yse_c::midi_in_from_handle(m);
    REQUIRE(port != nullptr);
    Gate gate;
    Gate unused;
    yse_midi_in_set_parsed_callback(m, &gatedCParsed, &gate);
    runDetachWaitsForInFlightCall(
        *port, gate, [m, &unused] { yse_midi_in_set_parsed_callback(m, &gatedCParsed, &unused); });
    yse_midi_in_set_parsed_callback(m, nullptr, nullptr);
    yse_midi_in_destroy(m);
  }

  TEST_CASE("midiIn: detaching the raw callback waits for an in-flight call") {
    YSE::midiIn in;
    Gate gate;
    in.setRawCallback(&gatedEngineRaw, &gate);
    runDetachWaitsForInFlightCall(in, gate, [&in] { in.setRawCallback(nullptr, nullptr); });
  }

  TEST_CASE("midiIn: detaching the parsed callback waits for an in-flight call") {
    YSE::midiIn in;
    Gate gate;
    in.setParsedCallback(&gatedEngineParsed, &gate);
    runDetachWaitsForInFlightCall(in, gate, [&in] { in.setParsedCallback(nullptr, nullptr); });
  }

  // Issue #1176: the wait must skip the caller's own dispatch, or a callback
  // that detaches itself would deadlock on the input thread.
  TEST_CASE("yse_midi_in C API: a raw callback can detach itself from inside the call") {
    YseMidiIn* m = yse_midi_in_create();
    REQUIRE(m != nullptr);
    SelfDetachCtx ctx;
    ctx.handle = m;
    ctx.port = yse_c::midi_in_from_handle(m);
    REQUIRE(ctx.port != nullptr);
    yse_midi_in_set_raw_callback(m, &selfDetachCRaw, &ctx);
    runSelfDetach(*ctx.port, ctx);
    yse_midi_in_destroy(m);
  }

  TEST_CASE("midiIn: a parsed callback can detach itself from inside the call") {
    YSE::midiIn in;
    SelfDetachCtx ctx;
    ctx.port = &in;
    in.setParsedCallback(&selfDetachEngineParsed, &ctx);
    runSelfDetach(in, ctx);
  }

  // ─── disconnecting a synth that is still receiving (issue #1436) ──────────

  TEST_CASE("midiIn: disconnecting a synth waits for an in-flight dispatch (#1436)") {
    // The host may destroy the synth once disconnect() returns, so it must not
    // return while the input thread is still inside a dispatch.
    YSE::midiIn in;
    YSE::synth syn;
    in.connect(syn);
    Gate gate;
    in.setRawCallback(&gatedEngineRaw, &gate);
    runDetachWaitsForInFlightCall(in, gate, [&] { in.disconnect(syn); });
  }

  TEST_CASE("midiIn: a callback can disconnect a synth from inside the call (#1436)") {
    YSE::midiIn in;
    YSE::synth syn;
    in.connect(syn);
    SelfDisconnectCtx ctx;
    ctx.port = &in;
    ctx.synth = &syn;
    in.setRawCallback(&selfDisconnect, &ctx);
    runSelfDetach(in, ctx);
  }

  TEST_CASE("midiIn: a synth can be destroyed right after disconnect while messages keep "
            "arriving (#1436)") {
    // ASan and TSan see the input thread use a freed synth here if disconnect()
    // does not wait.
    YSE::midiIn in;
    std::atomic<bool> stop{false};
    std::atomic<int> sent{0};
    std::thread input([&] {
      const unsigned char msg[3] = {0x90, 0x3C, 0x64};
      while (!stop.load(std::memory_order_acquire)) {
        MidiInDispatchTester::dispatch(in, 0.0, msg, 3);
        sent.fetch_add(1, std::memory_order_relaxed);
      }
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    for (int i = 0; std::chrono::steady_clock::now() < deadline; ++i) {
      auto syn = std::make_unique<YSE::synth>();
      in.connect(*syn);
      in.disconnect(*syn);
      syn.reset();
      if (i >= 20000 && sent.load(std::memory_order_relaxed) >= 5000) break;
    }
    stop.store(true, std::memory_order_release);
    input.join();
    CHECK(sent.load() > 0);
  }

  // ─── closing a port that is still receiving (issue #1434) ─────────────────

  TEST_CASE("midiIn: the callback stays set until the backend can deliver no more (#1434)") {
    // close() used to cancel RtMidi's callback first. A message arriving just
    // then made the input thread call a null pointer.
    for (const bool virtualPort : {false, true}) {
      CAPTURE(virtualPort);
      BusyCounts counts;
      YSE::midiIn in;
      in.setRawCallback(&countHeard, &counts);
      try {
        MidiInDispatchTester::adopt(in, new BusyRtMidiIn(counts, !virtualPort), virtualPort);
      } catch (const RtMidiError&) {
        MESSAGE("no MIDI sequencer on this host");
        return;
      }
      REQUIRE(in.isOpen());
      in.close();
      CHECK_FALSE(in.isOpen());
      // Once from closePort(), which a virtual port gets from its destructor
      // only, and once from the destructor.
      CHECK(counts.heard.load() == (virtualPort ? 1 : 2));
      CHECK(counts.withoutCallback == 0);
    }
  }

  TEST_CASE("midiIn: a port opens and closes while messages keep arriving (#1434)") {
    // The same on real ports. Under TSan this also checks that both ways to
    // open set the callback before the input thread starts.
    const std::string name =
        "yse-busy-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    YSE::midiOut source;
    if (source.createVirtual(name + "-out") != YSE::MIDI::VP_OPENED) {
      MESSAGE("no virtual MIDI ports on this host");
      return;
    }

    BusyCounts counts;
    YSE::midiIn in;
    in.setRawCallback(&countHeard, &counts);
    // Waits until the open port is receiving, closes it and checks that
    // nothing arrives any more.
    const auto closeWhileBusy = [&] {
      REQUIRE(in.isOpen());
      const int before = counts.heard.load();
      CHECK(TestHelpers::pacedUntil(5000, [&] { return counts.heard.load() > before; }));
      in.close();
      const int closed = counts.heard.load();
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
      CHECK(counts.heard.load() == closed);
    };

    {
      const MidiStream stream(source);
      for (int i = 0; i < 10; ++i) {
        TestHelpers::onSteadyMidiPorts([&] {
          const int index = TestHelpers::awaitMidiPort(name + "-out", /*outputs=*/false);
          REQUIRE(index >= 0);
          in.create(static_cast<unsigned int>(index));
          if (TestHelpers::findMidiPort(name + "-out", /*outputs=*/false) != index) return false;
          closeWhileBusy();
          return true;
        });
      }
    }

    for (int i = 0; i < 10; ++i) {
      TestHelpers::onSteadyMidiPorts([&] {
        REQUIRE(in.createVirtual(name + "-in") == YSE::MIDI::VP_OPENED);
        const int index = TestHelpers::awaitMidiPort(name + "-in", /*outputs=*/true);
        REQUIRE(index >= 0);
        YSE::midiOut out;
        out.create(static_cast<unsigned int>(index));
        if (TestHelpers::findMidiPort(name + "-in", /*outputs=*/true) != index) return false;
        const MidiStream stream(out);
        closeWhileBusy();
        return true;
      });
    }
  }

  TEST_CASE("yse_midi_in C API: free_message safely handles nullptr") {
    yse_midi_in_free_message(nullptr);
    CHECK(true);
  }

  TEST_CASE("yse_midi_in C API: NULL handle returns 0 on is_open") {
    CHECK(yse_midi_in_is_open(nullptr) == 0);
  }

} // TEST_SUITE("midi")

#endif // YSE_ENABLE_MIDI_DEVICE
