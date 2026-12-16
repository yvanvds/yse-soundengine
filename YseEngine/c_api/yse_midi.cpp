#include "yse_c/yse_midi.h"
#include "yse_c_internal.hpp"

#include "../midi/midifile.hpp"
#include "../midi/midiNote.hpp"
#include "../headers/enums.hpp"

#if YSE_ENABLE_MIDI_DEVICE
#include "../midi/device.hpp"
#include "../midi/midiInHub.h"
#define YSE_C_HAVE_MIDI_OUT 1
#else
#define YSE_C_HAVE_MIDI_OUT 0
#endif

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <string>
#include <thread>

namespace {
  inline YSE::MIDI::file* to_cpp(YseMidiFile* f) {
    return reinterpret_cast<YSE::MIDI::file*>(f);
  }
  inline YSE::MIDI::midiNote* to_cpp(YseMidiNote* n) {
    return reinterpret_cast<YSE::MIDI::midiNote*>(n);
  }
#if YSE_C_HAVE_MIDI_OUT
  inline YSE::midiOut* to_cpp(YseMidiOut* m) {
    return reinterpret_cast<YSE::midiOut*>(m);
  }
  // Shared tail of yse_midi_{in,out}_open_virtual (#1411): the engine's
  // outcome as a status, with the last error set on failure.
  YseStatus virtual_status(const char* fn, YSE::MIDI::M_VIRTUAL_PORT result, const char* name) {
    switch (result) {
    case YSE::MIDI::VP_OPENED:
      return YSE_OK;
    case YSE::MIDI::VP_UNSUPPORTED:
      yse_c::set_last_error(std::string(fn) + ": this MIDI backend has no virtual ports");
      return YSE_ERR_UNSUPPORTED;
    case YSE::MIDI::VP_FAILED:
      break;
    }
    yse_c::set_last_error(std::string(fn) + ": the MIDI backend refused virtual port '" + name +
                          "' (the log says why)");
    return YSE_ERR_MIDI;
  }

  // Argument checks shared by both open_virtual calls; YSE_OK to go on.
  YseStatus virtual_args(const char* fn, const void* handle, const char* name) {
    if (handle == nullptr) return YSE_ERR_INVALID_HANDLE;
    if (name == nullptr || name[0] == '\0') {
      yse_c::set_last_error(std::string(fn) + ": name is NULL or empty");
      return YSE_ERR_INVALID_ARGUMENT;
    }
    return YSE_OK;
  }

  inline YSE::MIDI::M_CHANNEL ch(int channel) {
    if (channel < 0) channel = 0;
    if (channel > 15) channel = 15;
    return static_cast<YSE::MIDI::M_CHANNEL>(channel);
  }

  // The C API needs to convert the C++ midiIn's zero-copy byte pointer into
  // a malloc'd buffer that the receiver owns (mirrors the log-callback
  // ownership contract). A wrapper struct carries that bridge state per
  // YseMidiIn handle.
  //
  // ### One pair, one pointer (issue #916)
  //
  // The user-facing callback and its user_data used to be two separate
  // atomics, stored one after the other. A message dispatched between the two
  // stores of a re-install could call the old callback with the new user_data.
  // Each install now builds an immutable RawPair and publishes it with one
  // atomic exchange, so a dispatch sees either the whole old pair or the whole
  // new one — the shape the log bridge got in #902.
  //
  // ### Reclaiming the old pair, and waiting out the old callback (#1176)
  //
  // The log bridge frees its old pair behind the log sink's mutex, which every
  // dispatch holds across the call into the host callback. The RtMidi input
  // thread holds no lock the installer could wait on, so this bridge uses its
  // own quiescence handshake instead: the dispatcher bumps rawReaders, loads
  // the pair, copies cb and user_data onto its stack, calls cb, and only then
  // drops rawReaders. The installer exchanges the pointer, then waits for
  // rawReaders to read zero before deleting what it swapped out. Every access
  // here is seq_cst, so either the installer's read of the counter sees a
  // dispatcher's increment (and waits for its release decrement), or the
  // dispatcher's load of the pair comes after the exchange in the single total
  // order and sees the new pair.
  //
  // Because the count stays raised across the call (#916 dropped it before),
  // the wait also covers the callback itself: once the setter returns, no
  // thread is inside the old callback or about to call it, so the host may
  // free what it points into — the guarantee the log bridge gives. A callback
  // that re-installs from inside itself would wait on its own increment, so
  // each dispatch records its impl on a thread_local chain of stack frames and
  // the installer waits only for the readers that are not its own thread's.
  // YSE::midiIn::dispatch() does the same for the engine-side pair.
  struct RawPair {
    YseMidiInRawCallback cb;
    void* user_data;
  };

  struct YseMidiInImpl {
    YSE::midiIn cpp;
    std::atomic<RawPair*> raw{nullptr};
    std::atomic<unsigned int> rawReaders{0};

    YseMidiInImpl() = default;
    YseMidiInImpl(const YseMidiInImpl&) = delete;
    YseMidiInImpl& operator=(const YseMidiInImpl&) = delete;
    YseMidiInImpl(YseMidiInImpl&&) = delete;
    YseMidiInImpl& operator=(YseMidiInImpl&&) = delete;

    ~YseMidiInImpl() {
      // Stop input delivery before freeing the last installed pair.
      cpp.close();
      delete raw.load(std::memory_order_acquire);
    }
  };

  inline YseMidiInImpl* to_impl(YseMidiIn* m) {
    return reinterpret_cast<YseMidiInImpl*>(m);
  }

  // The thread_local chain of impls this thread is dispatching for (#1176).
  struct BridgeFrame {
    const YseMidiInImpl* impl;
    BridgeFrame* outer;
  };
  thread_local BridgeFrame* tls_bridge_frames = nullptr;

  // Raises impl->rawReaders and pushes a frame for the scope's lifetime;
  // drops both on exit.
  struct BridgeReadScope {
    YseMidiInImpl* impl;
    BridgeFrame frame;
    explicit BridgeReadScope(YseMidiInImpl* i) : impl(i), frame{i, tls_bridge_frames} {
      impl->rawReaders.fetch_add(1, std::memory_order_seq_cst);
      tls_bridge_frames = &frame;
    }
    ~BridgeReadScope() {
      tls_bridge_frames = frame.outer;
      impl->rawReaders.fetch_sub(1, std::memory_order_release);
    }
    BridgeReadScope(const BridgeReadScope&) = delete;
    BridgeReadScope& operator=(const BridgeReadScope&) = delete;
    BridgeReadScope(BridgeReadScope&&) = delete;
    BridgeReadScope& operator=(BridgeReadScope&&) = delete;
  };

  // Waits until every rawReaders increment left is the calling thread's own.
  void await_raw_readers(const YseMidiInImpl* impl) {
    unsigned int own = 0;
    for (const BridgeFrame* f = tls_bridge_frames; f != nullptr; f = f->outer)
      if (f->impl == impl) ++own;
    while (impl->rawReaders.load(std::memory_order_seq_cst) > own)
      std::this_thread::yield();
  }

  // Bridge registered with YSE::midiIn::setRawCallback. user_data is the
  // YseMidiInImpl pointer; the user-facing (cb, user_data) pair lives on the
  // impl behind one atomic pointer so it can be swapped from the host thread
  // while the RtMidi input thread is dispatching (see the notes above).
  void c_raw_bridge(double ts, const unsigned char* bytes, std::size_t len, void* userData) {
    auto* impl = static_cast<YseMidiInImpl*>(userData);
    if (!impl || len == 0) return;
    const BridgeReadScope scope(impl);
    const RawPair* pair = impl->raw.load(std::memory_order_seq_cst);
    YseMidiInRawCallback cb = pair != nullptr ? pair->cb : nullptr;
    void* user = pair != nullptr ? pair->user_data : nullptr;
    if (!cb) return;
    // Strings/buffers passed across NativeCallable.listener bridges to Dart
    // are marshalled by pointer value, not deep copy — by the time the Dart
    // handler runs, the std::vector backing the RtMidi-side pointer has been
    // re-used. malloc a copy and hand ownership to the receiver.
    auto* heap = static_cast<unsigned char*>(std::malloc(len));
    if (!heap) return;
    std::memcpy(heap, bytes, len);
    cb(ts, heap, len, user);
  }
#endif
} // namespace

#if YSE_C_HAVE_MIDI_OUT
YSE::midiIn* yse_c::midi_in_from_handle(YseMidiIn* h) {
  return h != nullptr ? &to_impl(h)->cpp : nullptr;
}
#endif

extern "C" {

// ─── midi file ─────────────────────────────────────────────────────

YSE_C_API YseMidiFile* yse_midi_file_create(void) {
  try {
    return reinterpret_cast<YseMidiFile*>(new YSE::MIDI::file());
  } catch (const std::exception& e) {
    yse_c::set_last_error(e.what());
    return nullptr;
  } catch (...) {
    yse_c::set_last_error("midi_file_create: unknown C++ exception");
    return nullptr;
  }
}
YSE_C_API void yse_midi_file_destroy(YseMidiFile* f) {
  if (f) delete to_cpp(f);
}

YSE_C_API YseStatus yse_midi_file_load(YseMidiFile* f, const char* filename) {
  if (!f) return YSE_ERR_INVALID_HANDLE;
  if (!filename) {
    yse_c::set_last_error("yse_midi_file_load: filename is NULL");
    return YSE_ERR_INVALID_ARGUMENT;
  }
  try {
    if (!to_cpp(f)->create(filename)) {
      yse_c::set_last_error(std::string("midi file load failed for: ") + filename);
      return YSE_ERR_FILE_NOT_FOUND;
    }
    return YSE_OK;
  } catch (const std::exception& e) {
    yse_c::set_last_error(e.what());
    return YSE_ERR_EXCEPTION;
  } catch (...) {
    yse_c::set_last_error("midi_file_load: unknown C++ exception");
    return YSE_ERR_EXCEPTION;
  }
}

YSE_C_API void yse_midi_file_play(YseMidiFile* f) {
  if (f) to_cpp(f)->play();
}
YSE_C_API void yse_midi_file_pause(YseMidiFile* f) {
  if (f) to_cpp(f)->pause();
}
YSE_C_API void yse_midi_file_stop(YseMidiFile* f) {
  if (f) to_cpp(f)->stop();
}

YSE_C_API void yse_midi_file_connect_synth(YseMidiFile* f, YseSynth* synth) {
  if (!f) return;
  // synth_from_handle (defined in yse_synth.cpp) yields the engine synth backing
  // the opaque YseSynth; a NULL / never-created handle yields nullptr. connect()
  // only records the pointer in the file's fixed-size, lock-free synth table, so
  // no loaded file or active playback is required here. Mirrors the always-on
  // midifile surface (unlike midi device I/O, this is not RtMidi-gated).
  YSE::synth* s = yse_c::synth_from_handle(synth);
  if (s) to_cpp(f)->connect(*s);
}

YSE_C_API void yse_midi_file_disconnect_synth(YseMidiFile* f, YseSynth* synth) {
  if (!f) return;
  YSE::synth* s = yse_c::synth_from_handle(synth);
  if (s) to_cpp(f)->disconnect(*s);
}

// ─── midi out (Windows/Linux only) ─────────────────────────────────

#if YSE_C_HAVE_MIDI_OUT

YSE_C_API YseMidiOut* yse_midi_out_create(void) {
  try {
    return reinterpret_cast<YseMidiOut*>(new YSE::midiOut());
  } catch (const std::exception& e) {
    yse_c::set_last_error(e.what());
    return nullptr;
  } catch (...) {
    yse_c::set_last_error("midi_out_create: unknown C++ exception");
    return nullptr;
  }
}
YSE_C_API void yse_midi_out_destroy(YseMidiOut* m) {
  if (m) delete to_cpp(m);
}

YSE_C_API void yse_midi_out_open(YseMidiOut* m, unsigned int port) {
  if (m) to_cpp(m)->create(port);
}

YSE_C_API YseStatus yse_midi_out_open_virtual(YseMidiOut* m, const char* name) {
  static constexpr const char* fn = "yse_midi_out_open_virtual";
  if (const YseStatus st = virtual_args(fn, m, name); st != YSE_OK) return st;
  try {
    return virtual_status(fn, to_cpp(m)->createVirtual(name), name);
  } catch (const std::exception& e) {
    yse_c::set_last_error(e.what());
    return YSE_ERR_EXCEPTION;
  } catch (...) {
    yse_c::set_last_error("yse_midi_out_open_virtual: unknown C++ exception");
    return YSE_ERR_EXCEPTION;
  }
}

YSE_C_API void yse_midi_out_note_on(YseMidiOut* m, int channel, int pitch, int velocity) {
  if (m)
    to_cpp(m)->NoteOn(ch(channel), static_cast<unsigned char>(pitch),
                      static_cast<unsigned char>(velocity));
}
YSE_C_API void yse_midi_out_note_off(YseMidiOut* m, int channel, int pitch, int velocity) {
  if (m)
    to_cpp(m)->NoteOff(ch(channel), static_cast<unsigned char>(pitch),
                       static_cast<unsigned char>(velocity));
}
YSE_C_API void yse_midi_out_poly_pressure(YseMidiOut* m, int channel, int pitch, int value) {
  if (m)
    to_cpp(m)->PolyPressure(ch(channel), static_cast<unsigned char>(pitch),
                            static_cast<unsigned char>(value));
}
YSE_C_API void yse_midi_out_channel_pressure(YseMidiOut* m, int channel, int value) {
  if (m) to_cpp(m)->ChannelPressure(ch(channel), static_cast<unsigned char>(value));
}
YSE_C_API void yse_midi_out_program_change(YseMidiOut* m, int channel, int value) {
  if (m) to_cpp(m)->ProgramChange(ch(channel), static_cast<unsigned char>(value));
}
YSE_C_API void yse_midi_out_control_change(YseMidiOut* m, int channel, int controller, int value) {
  if (m)
    to_cpp(m)->ControlChange(ch(channel), static_cast<unsigned char>(controller),
                             static_cast<unsigned char>(value));
}
YSE_C_API void yse_midi_out_all_notes_off_channel(YseMidiOut* m, int channel) {
  if (m) to_cpp(m)->AllNotesOff(ch(channel));
}
YSE_C_API void yse_midi_out_all_notes_off(YseMidiOut* m) {
  if (m) to_cpp(m)->AllNotesOff();
}
YSE_C_API void yse_midi_out_reset_channel(YseMidiOut* m, int channel) {
  if (m) to_cpp(m)->Reset(ch(channel));
}
YSE_C_API void yse_midi_out_reset(YseMidiOut* m) {
  if (m) to_cpp(m)->Reset();
}

YSE_C_API void yse_midi_out_local_control(YseMidiOut* m, int on) {
  if (m) to_cpp(m)->LocalControl(on != 0);
}
YSE_C_API void yse_midi_out_omni(YseMidiOut* m, int on) {
  if (m) to_cpp(m)->Omni(on != 0);
}
YSE_C_API void yse_midi_out_poly(YseMidiOut* m, int on) {
  if (m) to_cpp(m)->Poly(on != 0);
}

YSE_C_API void yse_midi_out_raw3(YseMidiOut* m, unsigned char a, unsigned char b, unsigned char c) {
  if (m) to_cpp(m)->Raw(a, b, c);
}

YSE_C_API void yse_midi_out_raw(YseMidiOut* m, const unsigned char* data, size_t length) {
  if (!m || !data || length == 0) return;
  // RtMidi reports a failed send (e.g. a malformed SysEx) by throwing when no
  // error callback is installed; keep that from crossing the C boundary.
  yse_c::guard_void("yse_midi_out_raw", [&] { to_cpp(m)->Raw(data, length); });
}

// ─── midi input ─────────────────────────────────────────────────────

YSE_C_API YseMidiIn* yse_midi_in_create(void) {
  try {
    return reinterpret_cast<YseMidiIn*>(new YseMidiInImpl());
  } catch (const std::exception& e) {
    yse_c::set_last_error(e.what());
    return nullptr;
  } catch (...) {
    yse_c::set_last_error("midi_in_create: unknown C++ exception");
    return nullptr;
  }
}

YSE_C_API void yse_midi_in_destroy(YseMidiIn* m) {
  if (m) delete to_impl(m);
}

YSE_C_API void yse_midi_in_open(YseMidiIn* m, unsigned int port) {
  if (m) to_impl(m)->cpp.create(port);
}

YSE_C_API YseStatus yse_midi_in_open_virtual(YseMidiIn* m, const char* name) {
  static constexpr const char* fn = "yse_midi_in_open_virtual";
  if (const YseStatus st = virtual_args(fn, m, name); st != YSE_OK) return st;
  try {
    return virtual_status(fn, to_impl(m)->cpp.createVirtual(name), name);
  } catch (const std::exception& e) {
    yse_c::set_last_error(e.what());
    return YSE_ERR_EXCEPTION;
  } catch (...) {
    yse_c::set_last_error("yse_midi_in_open_virtual: unknown C++ exception");
    return YSE_ERR_EXCEPTION;
  }
}

YSE_C_API void yse_midi_in_close(YseMidiIn* m) {
  if (m) to_impl(m)->cpp.close();
}

YSE_C_API int yse_midi_in_is_open(YseMidiIn* m) {
  return (m && to_impl(m)->cpp.isOpen()) ? 1 : 0;
}

YSE_C_API void yse_midi_in_set_raw_callback(YseMidiIn* m, YseMidiInRawCallback cb,
                                            void* user_data) {
  if (!m) return;
  auto* impl = to_impl(m);
  // The install allocates, so it runs inside the ABI exception barrier.
  yse_c::guard_void("yse_midi_in_set_raw_callback", [&] {
    // Publish (cb, user_data) as one unit (issue #916).
    RawPair* next = cb != nullptr ? new RawPair{cb, user_data} : nullptr;
    RawPair* old = impl->raw.exchange(next, std::memory_order_seq_cst);
    // Wire (or detach) the C++ side. The bridge carries impl* through the
    // user_data slot so multiple YseMidiIn instances stay independent.
    impl->cpp.setRawCallback(cb ? &c_raw_bridge : nullptr, impl);
    if (old == nullptr) return;
    // Quiescence: once no other dispatcher is between its increment and
    // decrement of rawReaders, none can still be reading `old` or be inside
    // (or about to call) its callback (see the notes above).
    await_raw_readers(impl);
    delete old;
  });
}

YSE_C_API void yse_midi_in_set_parsed_callback(YseMidiIn* m, YseMidiInParsedCallback cb,
                                               void* user_data) {
  if (!m) return;
  // The parsed callback signature is layout-compatible between the C ABI
  // typedef and the C++ class typedef (same scalar args, same calling
  // convention), so pass straight through. midiIn publishes (cb, user_data)
  // as one pair (issue #917); that install allocates, so it runs inside the
  // ABI exception barrier.
  auto* impl = to_impl(m);
  yse_c::guard_void("yse_midi_in_set_parsed_callback", [&] {
    impl->cpp.setParsedCallback(reinterpret_cast<YSE::midiIn::ParsedCallback>(cb), user_data);
  });
}

YSE_C_API void yse_midi_in_free_message(unsigned char* bytes) {
  if (bytes) std::free(bytes);
}

YSE_C_API void yse_midi_in_connect_synth(YseMidiIn* m, YseSynth* synth, int channel_filter) {
  if (!m) return;
  // synth_from_handle (defined in yse_synth.cpp) yields the engine synth backing
  // the opaque YseSynth; a NULL / never-created handle yields nullptr. connect()
  // only records the pointer in the port's lock-free subscriber table, so no
  // engine device or open port is required here.
  YSE::synth* s = yse_c::synth_from_handle(synth);
  if (s) to_impl(m)->cpp.connect(*s, channel_filter);
}

YSE_C_API void yse_midi_in_disconnect_synth(YseMidiIn* m, YseSynth* synth) {
  if (!m) return;
  YSE::synth* s = yse_c::synth_from_handle(synth);
  if (s) to_impl(m)->cpp.disconnect(*s);
}

YSE_C_API YseStatus yse_midi_in_inject(unsigned int port, const unsigned char* bytes,
                                       size_t length) {
  if (bytes == nullptr || length == 0) {
    yse_c::set_last_error("yse_midi_in_inject: no bytes to inject");
    return YSE_ERR_INVALID_ARGUMENT;
  }
  try {
    if (port >= YSE::MIDI::inHub::kMaxPorts) {
      yse_c::set_last_error("yse_midi_in_inject: port " + std::to_string(port) +
                            " is past the patcher's input ports (0.." +
                            std::to_string(YSE::MIDI::inHub::kMaxPorts - 1) + ")");
      return YSE_ERR_INVALID_ARGUMENT;
    }
    YSE::MIDI::inHub& hub = YSE::MIDI::InHub();
    // Every subscription queue is single-producer. On a port the hub holds a
    // real device for, that producer is RtMidi's input thread, and a second
    // pusher would corrupt the queue, so injection is refused there rather
    // than racing it (#1247).
    if (hub.PortIsOpen(port)) {
      yse_c::set_last_error("yse_midi_in_inject: MIDI input port " + std::to_string(port) +
                            " is open on a real device; inject on a port without one");
      return YSE_ERR_MIDI;
    }
    hub.Deliver(port, bytes, length);
    return YSE_OK;
  } catch (const std::exception& e) {
    yse_c::set_last_error(e.what());
    return YSE_ERR_EXCEPTION;
  } catch (...) {
    yse_c::set_last_error("yse_midi_in_inject: unknown C++ exception");
    return YSE_ERR_EXCEPTION;
  }
}

#else
// Stub the midiOut surface on platforms without RtMidi so the C ABI is
// uniform across builds. Each call sets last_error and returns / no-ops.
YSE_C_API YseMidiOut* yse_midi_out_create(void) {
  yse_c::set_last_error("midiOut is Windows/Linux only");
  return nullptr;
}
YSE_C_API void yse_midi_out_destroy(YseMidiOut*) {}
YSE_C_API void yse_midi_out_open(YseMidiOut*, unsigned int) {}
YSE_C_API YseStatus yse_midi_out_open_virtual(YseMidiOut* m, const char*) {
  if (m == nullptr) return YSE_ERR_INVALID_HANDLE;
  yse_c::set_last_error("yse_midi_out_open_virtual: MIDI output is Windows/Linux only");
  return YSE_ERR_UNSUPPORTED;
}
YSE_C_API void yse_midi_out_note_on(YseMidiOut*, int, int, int) {}
YSE_C_API void yse_midi_out_note_off(YseMidiOut*, int, int, int) {}
YSE_C_API void yse_midi_out_poly_pressure(YseMidiOut*, int, int, int) {}
YSE_C_API void yse_midi_out_channel_pressure(YseMidiOut*, int, int) {}
YSE_C_API void yse_midi_out_program_change(YseMidiOut*, int, int) {}
YSE_C_API void yse_midi_out_control_change(YseMidiOut*, int, int, int) {}
YSE_C_API void yse_midi_out_all_notes_off_channel(YseMidiOut*, int) {}
YSE_C_API void yse_midi_out_all_notes_off(YseMidiOut*) {}
YSE_C_API void yse_midi_out_reset_channel(YseMidiOut*, int) {}
YSE_C_API void yse_midi_out_reset(YseMidiOut*) {}
YSE_C_API void yse_midi_out_local_control(YseMidiOut*, int) {}
YSE_C_API void yse_midi_out_omni(YseMidiOut*, int) {}
YSE_C_API void yse_midi_out_poly(YseMidiOut*, int) {}
YSE_C_API void yse_midi_out_raw3(YseMidiOut*, unsigned char, unsigned char, unsigned char) {}
YSE_C_API void yse_midi_out_raw(YseMidiOut*, const unsigned char*, size_t) {}

// midi input stubs — same RtMidi gate as the output side.
YSE_C_API YseMidiIn* yse_midi_in_create(void) {
  yse_c::set_last_error("midiIn is Windows/Linux only");
  return nullptr;
}
YSE_C_API void yse_midi_in_destroy(YseMidiIn*) {}
YSE_C_API void yse_midi_in_open(YseMidiIn*, unsigned int) {}
YSE_C_API YseStatus yse_midi_in_open_virtual(YseMidiIn* m, const char*) {
  if (m == nullptr) return YSE_ERR_INVALID_HANDLE;
  yse_c::set_last_error("yse_midi_in_open_virtual: MIDI input is Windows/Linux only");
  return YSE_ERR_UNSUPPORTED;
}
YSE_C_API void yse_midi_in_close(YseMidiIn*) {}
YSE_C_API int yse_midi_in_is_open(YseMidiIn*) {
  return 0;
}
YSE_C_API void yse_midi_in_set_raw_callback(YseMidiIn*, YseMidiInRawCallback, void*) {}
YSE_C_API void yse_midi_in_set_parsed_callback(YseMidiIn*, YseMidiInParsedCallback, void*) {}
YSE_C_API void yse_midi_in_free_message(unsigned char* bytes) {
  if (bytes) std::free(bytes);
}
YSE_C_API void yse_midi_in_connect_synth(YseMidiIn*, YseSynth*, int) {}
YSE_C_API void yse_midi_in_disconnect_synth(YseMidiIn*, YseSynth*) {}
YSE_C_API YseStatus yse_midi_in_inject(unsigned int, const unsigned char*, size_t) {
  yse_c::set_last_error("MIDI input is Windows/Linux only");
  return YSE_ERR_MIDI;
}
#endif

// ─── midiNote ──────────────────────────────────────────────────────

YSE_C_API YseMidiNote* yse_midi_note_create(unsigned char note, unsigned int velocity) {
  try {
    return reinterpret_cast<YseMidiNote*>(new YSE::MIDI::midiNote(note, velocity));
  } catch (const std::exception& e) {
    yse_c::set_last_error(e.what());
    return nullptr;
  } catch (...) {
    yse_c::set_last_error("midi_note_create: unknown C++ exception");
    return nullptr;
  }
}
YSE_C_API void yse_midi_note_destroy(YseMidiNote* n) {
  if (n) delete to_cpp(n);
}

YSE_C_API void yse_midi_note_set_note(YseMidiNote* n, unsigned char v) {
  if (n) to_cpp(n)->note(v);
}
YSE_C_API unsigned char yse_midi_note_get_note(YseMidiNote* n) {
  return n ? to_cpp(n)->note() : 0;
}
YSE_C_API void yse_midi_note_set_velocity(YseMidiNote* n, unsigned char v) {
  if (n) to_cpp(n)->velocity(v);
}
YSE_C_API unsigned char yse_midi_note_get_velocity(YseMidiNote* n) {
  return n ? to_cpp(n)->velocity() : 0;
}

} // extern "C"
