#include "yse_c/yse_system.h"
#include "yse_c_internal.hpp"

#include "../system.hpp"
#include "../channel/channelInterface.hpp"
#include "../reverb/reverbInterface.hpp"
#include "../device/deviceInterface.hpp"
#include "../device/deviceSetup.hpp"
#include "../headers/constants.hpp"
#include "../utils/misc.hpp"

#include <atomic>
#include <cstring>
#include <exception>
#include <string>
#include <thread>

namespace {
  inline YSE::system* to_cpp(YseSystem* s) {
    return reinterpret_cast<YSE::system*>(s);
  }
  inline const YSE::deviceSetup* to_cpp(const YseDeviceSetup* s) {
    return reinterpret_cast<const YSE::deviceSetup*>(s);
  }
  inline const YSE::channel* to_cpp(const YseChannel* c) {
    return reinterpret_cast<const YSE::channel*>(c);
  }

  size_t copy_string(const std::string& src, char* buf, size_t cap) {
    if (buf != nullptr && cap > 0) {
      const size_t n = src.size() < cap - 1 ? src.size() : cap - 1;
      std::memcpy(buf, src.data(), n);
      buf[n] = '\0';
    }
    return src.size();
  }

  // ─── Occlusion callback bridge (issue #906) ──────────────────────────────
  //
  // YSE::system::occlusionCallback() takes a bare function pointer with no
  // user_data slot, so the C bridge installs a static trampoline there and
  // keeps the host's (cb, user_data) in one process-global pair node. The
  // engine calls the trampoline from SOUND::updateOcclusion() on the thread
  // that runs System().update() — never the audio callback (#209) — but the
  // install may come from any host thread, so the node is still published and
  // reclaimed like yse_midi.cpp's raw bridge:
  //
  //   * One immutable node behind one atomic pointer, swapped with a single
  //     exchange, so a dispatch never pairs one install's callback with
  //     another's user_data (#902, #916).
  //   * Reclaiming the replaced node — grace period: the trampoline bumps
  //     g_occlusionReaders, loads the node, copies cb and user_data onto its
  //     stack and drops the count, all before calling user code. The installer
  //     exchanges the pointer, then waits for the count to read zero before
  //     deleting the old node. Every access is seq_cst, so either the
  //     installer sees the dispatcher's increment (and waits out its
  //     decrement) or the dispatcher's load follows the exchange and sees the
  //     new node. User code is never inside the waited-on window, so a
  //     callback that re-installs from inside itself cannot deadlock.
  struct OcclusionPair {
    YseOcclusionCallback cb;
    void* user_data;
  };

  std::atomic<OcclusionPair*> g_occlusion{nullptr};
  std::atomic<unsigned int> g_occlusionReaders{0};

  float occlusion_trampoline(const YSE::Pos& source, const YSE::Pos& listener) {
    g_occlusionReaders.fetch_add(1, std::memory_order_seq_cst);
    const OcclusionPair* pair = g_occlusion.load(std::memory_order_seq_cst);
    YseOcclusionCallback cb = pair != nullptr ? pair->cb : nullptr;
    void* user = pair != nullptr ? pair->user_data : nullptr;
    g_occlusionReaders.fetch_sub(1, std::memory_order_seq_cst);
    // Only reachable with no pair when an update already running on another
    // thread loaded the trampoline just before a removal detached it: report
    // "not occluded" for the rest of that one tick.
    if (cb == nullptr) return 0.f;
    const yse_pos_t src{source.x, source.y, source.z};
    const yse_pos_t lis{listener.x, listener.y, listener.z};
    return cb(&src, &lis, user);
  }
} // namespace

extern "C" {

YSE_C_API YseSystem* yse_system_get(void) {
  return reinterpret_cast<YseSystem*>(&YSE::System());
}

YSE_C_API YseStatus yse_system_init(YseSystem* sys) {
  if (!sys) return YSE_ERR_INVALID_HANDLE;
  try {
    if (!to_cpp(sys)->init()) {
      yse_c::set_last_error("System().init() returned false (no audio device available)");
      return YSE_ERR_AUDIO_DEVICE;
    }
    return YSE_OK;
  } catch (const std::exception& e) {
    yse_c::set_last_error(e.what());
    return YSE_ERR_EXCEPTION;
  } catch (...) {
    yse_c::set_last_error("unknown C++ exception in yse_system_init");
    return YSE_ERR_EXCEPTION;
  }
}

YSE_C_API YseStatus yse_system_init_offline(YseSystem* sys) {
  if (!sys) return YSE_ERR_INVALID_HANDLE;
  try {
    if (!to_cpp(sys)->initOffline()) {
      yse_c::set_last_error("System().initOffline() returned false");
      return YSE_ERR_GENERIC;
    }
    return YSE_OK;
  } catch (const std::exception& e) {
    yse_c::set_last_error(e.what());
    return YSE_ERR_EXCEPTION;
  } catch (...) {
    yse_c::set_last_error("unknown C++ exception in yse_system_init_offline");
    return YSE_ERR_EXCEPTION;
  }
}

YSE_C_API void yse_system_render_offline(YseSystem* sys, int blocks) {
  if (!sys) return;
  to_cpp(sys)->renderOffline(blocks);
}

YSE_C_API void yse_system_update(YseSystem* sys) {
  if (!sys) return;
  to_cpp(sys)->update();
}

YSE_C_API void yse_system_close(YseSystem* sys) {
  if (!sys) return;
  to_cpp(sys)->close();
}

YSE_C_API void yse_system_pause(YseSystem* sys) {
  if (!sys) return;
  to_cpp(sys)->pause();
}

YSE_C_API void yse_system_resume(YseSystem* sys) {
  if (!sys) return;
  to_cpp(sys)->resume();
}

YSE_C_API int yse_system_missed_callbacks(YseSystem* sys) {
  if (!sys) return 0;
  return to_cpp(sys)->missedCallbacks();
}

YSE_C_API unsigned int yse_system_sample_dropouts(YseSystem* sys) {
  if (!sys) return 0;
  return to_cpp(sys)->sampleDropouts();
}

YSE_C_API float yse_system_cpu_load(YseSystem* sys) {
  if (!sys) return 0.0f;
  return to_cpp(sys)->cpuLoad();
}

YSE_C_API void yse_system_request_sample_rate(YseSystem* sys, unsigned int rate_hz) {
  if (!sys) return;
  to_cpp(sys)->requestSampleRate(rate_hz);
}

YSE_C_API unsigned int yse_system_get_requested_sample_rate(YseSystem* sys) {
  if (!sys) return 0;
  return to_cpp(sys)->requestSampleRate();
}

YSE_C_API YseStatus yse_system_set_render_threads(YseSystem* sys, int count) {
  if (!sys) return YSE_ERR_INVALID_HANDLE;
  try {
    // Applying the count joins and spawns render workers, and spawning a
    // thread can throw std::system_error.
    to_cpp(sys)->renderThreads(count);
    return YSE_OK;
  } catch (const std::exception& e) {
    yse_c::set_last_error(e.what());
    return YSE_ERR_EXCEPTION;
  } catch (...) {
    yse_c::set_last_error("unknown C++ exception in yse_system_set_render_threads");
    return YSE_ERR_EXCEPTION;
  }
}

YSE_C_API int yse_system_get_render_threads(YseSystem* sys) {
  if (!sys) return 0;
  return to_cpp(sys)->renderThreads();
}

YSE_C_API int yse_system_get_active_render_threads(YseSystem* sys) {
  if (!sys) return 0;
  return to_cpp(sys)->activeRenderThreads();
}

YSE_C_API double yse_system_get_sample_rate(YseSystem* sys) {
  if (!sys) return 0.0;
  return to_cpp(sys)->getSampleRate();
}

YSE_C_API double yse_system_get_active_sample_rate(YseSystem* sys) {
  if (!sys) return 0.0;
  return to_cpp(sys)->getActiveSampleRate();
}

YSE_C_API int yse_system_get_active_buffer_size(YseSystem* sys) {
  if (!sys) return 0;
  return to_cpp(sys)->getActiveBufferSize();
}

YSE_C_API int yse_system_get_active_output_latency(YseSystem* sys) {
  if (!sys) return 0;
  return to_cpp(sys)->getActiveOutputLatency();
}

YSE_C_API void yse_system_sleep(YseSystem* sys, unsigned int ms) {
  if (!sys) return;
  to_cpp(sys)->sleep(ms);
}

YSE_C_API void yse_system_set_max_sounds(YseSystem* sys, int value) {
  if (!sys) return;
  to_cpp(sys)->maxSounds(value);
}

YSE_C_API int yse_system_get_max_sounds(YseSystem* sys) {
  if (!sys) return 0;
  return to_cpp(sys)->maxSounds();
}

YSE_C_API YseStatus yse_system_create_clock(YseSystem* sys, const char* name, float initial_tempo) {
  if (!sys) {
    yse_c::set_last_error("yse_system_create_clock: system handle is NULL");
    return YSE_ERR_INVALID_HANDLE;
  }
  if (!name || name[0] == '\0') {
    yse_c::set_last_error("yse_system_create_clock: name must be a non-empty string");
    return YSE_ERR_INVALID_ARGUMENT;
  }
  return yse_c::guard("yse_system_create_clock", YSE_ERR_EXCEPTION, [&] {
    // With the name known non-empty, the engine's only refusal left is a live
    // clock already owning it (first registration wins).
    if (!to_cpp(sys)->createClock(name, initial_tempo)) {
      yse_c::set_last_error(std::string("yse_system_create_clock: a live clock named \"") + name +
                            "\" already exists; it is unchanged");
      return YSE_ERR_INVALID_ARGUMENT;
    }
    return YSE_OK;
  });
}

YSE_C_API void yse_system_destroy_clock(YseSystem* sys, const char* name) {
  if (!sys || !name) return;
  try {
    to_cpp(sys)->destroyClock(name);
  } catch (...) {
    yse_c::set_last_error("unknown C++ exception in yse_system_destroy_clock");
  }
}

YSE_C_API int yse_system_clock_exists(YseSystem* sys, const char* name) {
  if (!sys || !name) return 0;
  try {
    return to_cpp(sys)->clockExists(name) ? 1 : 0;
  } catch (...) {
    yse_c::set_last_error("unknown C++ exception in yse_system_clock_exists");
    return 0;
  }
}

YSE_C_API void yse_system_set_tempo(YseSystem* sys, const char* name, float bpm,
                                    float ramp_seconds) {
  if (!sys || !name) return;
  try {
    to_cpp(sys)->setTempo(name, bpm, ramp_seconds);
  } catch (...) {
    yse_c::set_last_error("unknown C++ exception in yse_system_set_tempo");
  }
}

YSE_C_API YseStatus yse_system_set_clock_host_owned(YseSystem* sys, const char* name,
                                                    int host_owned) {
  if (!sys) {
    yse_c::set_last_error("yse_system_set_clock_host_owned: system handle is NULL");
    return YSE_ERR_INVALID_HANDLE;
  }
  if (!name || name[0] == '\0') {
    yse_c::set_last_error("yse_system_set_clock_host_owned: name must be a non-empty string");
    return YSE_ERR_INVALID_ARGUMENT;
  }
  return yse_c::guard("yse_system_set_clock_host_owned", YSE_ERR_EXCEPTION, [&] {
    if (!to_cpp(sys)->setClockHostOwned(name, host_owned != 0)) {
      yse_c::set_last_error(std::string("yse_system_set_clock_host_owned: no live clock named \"") +
                            name + "\"");
      return YSE_ERR_INVALID_ARGUMENT;
    }
    return YSE_OK;
  });
}

YSE_C_API int yse_system_clock_host_owned(YseSystem* sys, const char* name) {
  if (!sys || !name) return 0;
  try {
    return to_cpp(sys)->isClockHostOwned(name) ? 1 : 0;
  } catch (...) {
    yse_c::set_last_error("unknown C++ exception in yse_system_clock_host_owned");
    return 0;
  }
}

YSE_C_API double yse_system_beat_position(YseSystem* sys, const char* name) {
  if (!sys || !name) return 0.0;
  try {
    return to_cpp(sys)->beatPosition(name);
  } catch (...) {
    yse_c::set_last_error("unknown C++ exception in yse_system_beat_position");
    return 0.0;
  }
}

YSE_C_API float yse_system_current_tempo(YseSystem* sys, const char* name) {
  if (!sys || !name) return 0.0f;
  try {
    return to_cpp(sys)->currentTempo(name);
  } catch (...) {
    yse_c::set_last_error("unknown C++ exception in yse_system_current_tempo");
    return 0.0f;
  }
}

YSE_C_API void yse_system_audio_test(YseSystem* sys, int on) {
  if (!sys) return;
  to_cpp(sys)->AudioTest(on != 0);
}

YSE_C_API void yse_system_auto_reconnect(YseSystem* sys, int on, int delay_ms) {
  if (!sys) return;
  to_cpp(sys)->autoReconnect(on != 0, delay_ms);
}

YSE_C_API void yse_system_auto_reconnect_config(YseSystem* sys, int on, int delay_ms,
                                                int fallback_to_default, int max_attempts) {
  if (!sys) return;
  to_cpp(sys)->autoReconnect(on != 0, delay_ms, fallback_to_default != 0, max_attempts);
}

YSE_C_API YseReconnectState yse_system_get_reconnect_state(YseSystem* sys) {
  if (!sys) return YSE_RS_NONE;
  return static_cast<YseReconnectState>(to_cpp(sys)->reconnectState());
}

YSE_C_API unsigned int yse_system_get_reconnect_count(YseSystem* sys) {
  if (!sys) return 0;
  return to_cpp(sys)->reconnectCount();
}

YSE_C_API size_t yse_system_active_device(YseSystem* sys, char* buf, size_t cap) {
  if (!sys) {
    if (buf && cap > 0) buf[0] = '\0';
    return 0;
  }
  return yse_c::guard_string("yse_system_active_device", buf, cap,
                             [&] { return copy_string(to_cpp(sys)->getActiveDevice(), buf, cap); });
}

YSE_C_API size_t yse_system_active_host(YseSystem* sys, char* buf, size_t cap) {
  if (!sys) {
    if (buf && cap > 0) buf[0] = '\0';
    return 0;
  }
  return yse_c::guard_string("yse_system_active_host", buf, cap,
                             [&] { return copy_string(to_cpp(sys)->getActiveHost(), buf, cap); });
}

// ─── devices ───────────────────────────────────────────────────────────────

YSE_C_API unsigned int yse_system_num_devices(YseSystem* sys) {
  if (!sys) return 0;
  return to_cpp(sys)->getNumDevices();
}

YSE_C_API YseDevice* yse_system_get_device(YseSystem* sys, unsigned int idx) {
  if (!sys) return nullptr;
  try {
    const YSE::device& d = to_cpp(sys)->getDevice(idx);
    // The engine owns the storage; we hand out a borrowed mutable view.
    return reinterpret_cast<YseDevice*>(const_cast<YSE::device*>(&d));
  } catch (const std::exception& e) {
    // The engine getter bound-checks with .at(), so an out-of-range index
    // lands here and yields NULL instead of a pointer past the end of the
    // device list (issue #581).
    yse_c::set_last_error(e.what());
    return nullptr;
  } catch (...) {
    yse_c::set_last_error("unknown C++ exception in yse_system_get_device");
    return nullptr;
  }
}

YSE_C_API YseStatus yse_system_refresh_devices(YseSystem* sys) {
  if (!sys) return YSE_ERR_INVALID_HANDLE;
  try {
    if (!to_cpp(sys)->refreshDevices()) {
      // The backend's own error text goes to the log as an audio-device
      // message; the engine reports the failure itself as a bool.
      yse_c::set_last_error("yse_system_refresh_devices: the audio backend could not be started "
                            "(no audio subsystem reachable); the device list is empty and the "
                            "backend's error is in the engine log");
      return YSE_ERR_AUDIO_DEVICE;
    }
    return YSE_OK;
  } catch (const std::exception& e) {
    yse_c::set_last_error(e.what());
    return YSE_ERR_EXCEPTION;
  } catch (...) {
    yse_c::set_last_error("unknown C++ exception in yse_system_refresh_devices");
    return YSE_ERR_EXCEPTION;
  }
}

YSE_C_API YseStatus yse_system_open_device(YseSystem* sys, const YseDeviceSetup* setup,
                                           YseChannelType layout) {
  if (!sys) return YSE_ERR_INVALID_HANDLE;
  if (!setup) {
    yse_c::set_last_error("yse_system_open_device: setup is NULL");
    return YSE_ERR_INVALID_ARGUMENT;
  }
  try {
    // The engine refuses a setup it cannot open (no output device, an unknown
    // device id, a stream error, an offline backend) by returning false rather
    // than throwing, so the refusal has to be translated here (issue #900).
    if (!to_cpp(sys)->openDevice(*to_cpp(setup), static_cast<YSE::CHANNEL_TYPE>(layout))) {
      yse_c::set_last_error("yse_system_open_device: the device setup was refused (no output "
                            "device, unknown device id, or the stream failed to open); nothing "
                            "was opened and the running stream is unchanged");
      return YSE_ERR_AUDIO_DEVICE;
    }
    return YSE_OK;
  } catch (const std::exception& e) {
    yse_c::set_last_error(e.what());
    return YSE_ERR_AUDIO_DEVICE;
  } catch (...) {
    yse_c::set_last_error("unknown C++ exception in yse_system_open_device");
    return YSE_ERR_AUDIO_DEVICE;
  }
}

YSE_C_API void yse_system_set_channel_configuration(YseSystem* sys, YseChannelType layout,
                                                    int outputs) {
  if (!sys) return;
  to_cpp(sys)->setChannelConfiguration(static_cast<YSE::CHANNEL_TYPE>(layout), outputs);
}

YSE_C_API void yse_system_close_current_device(YseSystem* sys) {
  if (!sys) return;
  to_cpp(sys)->closeCurrentDevice();
}

YSE_C_API size_t yse_system_default_device(YseSystem* sys, char* buf, size_t cap) {
  if (!sys) {
    if (buf && cap > 0) buf[0] = '\0';
    return 0;
  }
  return yse_c::guard_string("yse_system_default_device", buf, cap, [&] {
    return copy_string(to_cpp(sys)->getDefaultDevice(), buf, cap);
  });
}

YSE_C_API size_t yse_system_default_host(YseSystem* sys, char* buf, size_t cap) {
  if (!sys) {
    if (buf && cap > 0) buf[0] = '\0';
    return 0;
  }
  return yse_c::guard_string("yse_system_default_host", buf, cap,
                             [&] { return copy_string(to_cpp(sys)->getDefaultHost(), buf, cap); });
}

// ─── MIDI device enumeration ───────────────────────────────────────────────

YSE_C_API unsigned int yse_system_num_midi_in_devices(YseSystem* sys) {
#if YSE_ENABLE_MIDI_DEVICE
  if (!sys) return 0;
  return to_cpp(sys)->getNumMidiInDevices();
#else
  (void)sys;
  return 0;
#endif
}

YSE_C_API unsigned int yse_system_num_midi_out_devices(YseSystem* sys) {
#if YSE_ENABLE_MIDI_DEVICE
  if (!sys) return 0;
  return to_cpp(sys)->getNumMidiOutDevices();
#else
  (void)sys;
  return 0;
#endif
}

YSE_C_API size_t yse_system_midi_in_device_name(YseSystem* sys, unsigned int id, char* buf,
                                                size_t cap) {
  if (buf && cap > 0) buf[0] = '\0';
#if YSE_ENABLE_MIDI_DEVICE
  if (!sys) return 0;
  return yse_c::guard_string("yse_system_midi_in_device_name", buf, cap, [&] {
    return copy_string(to_cpp(sys)->getMidiInDeviceName(id), buf, cap);
  });
#else
  (void)sys;
  (void)id;
  (void)buf;
  (void)cap;
  return 0;
#endif
}

YSE_C_API size_t yse_system_midi_out_device_name(YseSystem* sys, unsigned int id, char* buf,
                                                 size_t cap) {
  if (buf && cap > 0) buf[0] = '\0';
#if YSE_ENABLE_MIDI_DEVICE
  if (!sys) return 0;
  return yse_c::guard_string("yse_system_midi_out_device_name", buf, cap, [&] {
    return copy_string(to_cpp(sys)->getMidiOutDeviceName(id), buf, cap);
  });
#else
  (void)sys;
  (void)id;
  (void)buf;
  (void)cap;
  return 0;
#endif
}

// ─── global reverb ─────────────────────────────────────────────────────────

YSE_C_API YseReverb* yse_system_get_global_reverb(YseSystem* sys) {
  if (!sys) return nullptr;
  return reinterpret_cast<YseReverb*>(&to_cpp(sys)->getGlobalReverb());
}

// ─── underwater FX ─────────────────────────────────────────────────────────

YSE_C_API void yse_system_underwater_fx(YseSystem* sys, const YseChannel* target) {
  if (!sys || !target) return;
  to_cpp(sys)->underWaterFX(*to_cpp(target));
}

YSE_C_API void yse_system_set_underwater_depth(YseSystem* sys, float depth) {
  if (!sys) return;
  to_cpp(sys)->setUnderWaterDepth(depth);
}

// ─── occlusion ─────────────────────────────────────────────────────────────

YSE_C_API void yse_system_set_occlusion_callback(YseSystem* sys, YseOcclusionCallback cb,
                                                 void* user_data) {
  if (!sys) return;
  // The install allocates, so it runs inside the ABI exception barrier.
  yse_c::guard_void("yse_system_set_occlusion_callback", [&] {
    OcclusionPair* next = cb != nullptr ? new OcclusionPair{cb, user_data} : nullptr;
    OcclusionPair* old = g_occlusion.exchange(next, std::memory_order_seq_cst);
    if (next != nullptr) {
      to_cpp(sys)->occlusionCallback(&occlusion_trampoline);
    } else if (to_cpp(sys)->occlusionCallback() == &occlusion_trampoline) {
      // Detach only our own trampoline: a C++ host that installed its own
      // engine callback directly keeps it.
      to_cpp(sys)->occlusionCallback(nullptr);
    }
    // Grace period for `old` — see the bridge comment above.
    while (g_occlusionReaders.load(std::memory_order_seq_cst) != 0) {
      std::this_thread::yield();
    }
    delete old;
  });
}

YSE_C_API unsigned int yse_block_size(void) {
  return YSE::STANDARD_BUFFERSIZE;
}

// Both run in this translation unit, inside the engine library, so they reach
// the library's own copy of the header-inline generator state — the one the
// engine's draws use — rather than the host's (issue #908).
YSE_C_API void yse_randomize(void) {
  YSE::Randomize();
}

YSE_C_API void yse_random_seed(unsigned int seed) {
  YSE::RandomSeed(seed);
}

} // extern "C"
