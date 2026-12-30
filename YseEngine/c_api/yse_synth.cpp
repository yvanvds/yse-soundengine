#include "yse_c/yse_synth.h"
#include "yse_c_internal.hpp"
#include "yse_dsp_sample_buffer_internal.hpp"
#include "yse_instrument_internal.hpp"

#include "../synth/synthInterface.hpp"
#include "../synth/granularVoice.hpp"
#include "../synth/sineVoice.hpp"
#include "../synth/samplerVoice.hpp"
#include "../synth/patcherVoice.hpp"
#include "../synth/vaVoice.hpp"
#include "../synth/voiceFactory.hpp"
#include "../synth/wavetableVoice.hpp"
#include "../synth/voiceParameters.hpp"
#include "../synth/dspVoice.hpp"
#include "../synth/positionHandler.hpp"
#include "../synth/positionHandlers.hpp"
#include "../dsp/fm/fmVoice.hpp"
#include "../dsp/fm/fmPatch.hpp"
#include "../dsp/lfo.hpp"
#include "../sound/soundInterface.hpp"
#include "../channel/channelInterface.hpp"
#include "../utils/vector.hpp"
#include "../music/note.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {

  // A synth handle owns its YSE::synth plus the built-in voice prototypes
  // handed to addVoices(). The engine records a raw prototype pointer at
  // add-voices time and clones from it LATER, on the setup pool
  // (docs/design/synth_core.md §3/§8) — it never copies or owns the
  // prototype. So the C API must keep each prototype alive past setup; the
  // simplest correct owner is the handle itself, freeing them on destroy.
  // All allocation here happens on the control thread (never the audio
  // thread), matching the C++ contract.
  //
  // Member order matters (issue #1175): `synth` is declared LAST so it is
  // destroyed FIRST. Its destructor detaches from the implementation and drops
  // the pending raw prototype pointers before the prototypes below are freed,
  // so a synth destroyed before its setup ran never has freed voices cloned.
  struct YseSynthImpl {
    std::vector<std::unique_ptr<YSE::SYNTH::dspVoice>> prototypes;
    // The position-handler prototype (issue #171). Like a voice prototype, the
    // engine records a raw pointer at set-position-handler time and clones from
    // it LATER on the setup pool; it never copies or owns it. So the handle owns
    // the single attached prototype and frees it on destroy. Allocated on the
    // control thread only.
    std::unique_ptr<YSE::SYNTH::positionHandler> positionHandler;

    // The live, shared patch of the synth's VA / FM voice group (issue #178),
    // if one was added. add_voices_va / add_voices_fm record the prototype's
    // shared patch here so the yse_synth_va_set_* / yse_synth_fm_set_* setters
    // can steer it after the prototype has been cloned. The voice clones share
    // the same patch object, so a setter reaches every voice. Null until the
    // matching add-voices is called.
    std::shared_ptr<YSE::SYNTH::vaParams> vaPatch;
    std::shared_ptr<YSE::SYNTH::fmPatch> fmPatch;

    // The patches of the wavetable groups, by the number of the group (issue #1598):
    // where the yse_synth_load_wavetable functions put a new wavetable.
    std::map<int, std::shared_ptr<YSE::SYNTH::wavetableParams>> wavetablePatches;
    // The same for the granular groups and yse_synth_set_sample_buffer (issue #1601).
    std::map<int, std::shared_ptr<YSE::SYNTH::granularParams>> granularPatches;

    // Set by yse_synth_attach_to_sound (issue #1336). The attach seals the
    // voice pool and the position handler, and the engine drops a later
    // add-voices / handler call with only a log warning, so the C API checks
    // this first and returns an error instead. Checking up front also keeps a
    // rejected call from touching the handle: a refused handler swap must not
    // free the prototype the engine still holds for the pending setup pass.
    // Control thread only, like the attach itself.
    bool attached{false};

    YSE::synth synth; // keep last: see the member-order note above
  };

  inline YseSynthImpl* to_impl(YseSynth* h) {
    return reinterpret_cast<YseSynthImpl*>(h);
  }

  // Refuse a pool-shaping call on an attached synth (issue #1336). Returns true
  // (and records the error) when `fn` must return YSE_ERR_GENERIC.
  bool rejectIfAttached(YseSynth* h, const char* fn) {
    if (!to_impl(h)->attached) return false;
    yse_c::set_last_error(std::string(fn) +
                          ": the synth is already attached to a sound; call it before "
                          "yse_synth_attach_to_sound");
    return true;
  }
  // Whether an enum value from C, which can be any number, is one of the `count`
  // that the engine has.
  constexpr bool isOneOf(int value, int count) {
    return value >= 0 && value < count;
  }

  // (definition of yse_c::synth_from_handle appears after this namespace, once
  // to_impl / YseSynthImpl are in scope)
  inline YSE::sound* to_cpp(YseSound* s) {
    return reinterpret_cast<YSE::sound*>(s);
  }
  inline YSE::channel* to_cpp(YseChannel* ch) {
    return reinterpret_cast<YSE::channel*>(ch);
  }

  // ---- note-callback trampolines (issue #899) --------------------------------
  // The engine's onNoteEvent hook is `void(*)(bool, float*, float*)`, the C
  // typedef is `void(*)(int, float*, float*)`. Calling one through the other is
  // UB (and on SysV x86-64 the callee may read dirty upper bits of note_on), so
  // the engine always gets a trampoline with its own signature, which forwards
  // `note_on ? 1 : 0` to the C callback through the C callback's own type.
  //
  // The hook has no user_data, so each trampoline reads its C callback from its
  // own atomic slot. Slots are keyed by the C callback pointer: synths sharing a
  // C callback share a trampoline. A slot is bound once (CAS from null) and
  // never rebound, so a trampoline the audio thread already loaded can never
  // dispatch to a different callback — no reclaim race, no lock, no allocation.
  // The cost is a process-wide cap on distinct C note callbacks.
  using EngineNoteCb = void (*)(bool, float*, float*);
  constexpr std::size_t kNoteTrampolineSlots = 256;

  std::array<std::atomic<YseSynthNoteCallback>, kNoteTrampolineSlots> g_noteSlots{};

  template <std::size_t I> void noteTrampoline(bool noteOn, float* noteNumber, float* velocity) {
    // Audio thread: acquire-load pairs with the release CAS that bound the slot.
    const YseSynthNoteCallback cb = g_noteSlots[I].load(std::memory_order_acquire);
    if (cb != nullptr) cb(noteOn ? 1 : 0, noteNumber, velocity);
  }

  template <std::size_t... Is>
  constexpr std::array<EngineNoteCb, sizeof...(Is)>
  makeNoteTrampolines(std::index_sequence<Is...> /*unused*/) {
    return {{&noteTrampoline<Is>...}};
  }

  constexpr std::array<EngineNoteCb, kNoteTrampolineSlots> kNoteTrampolines =
      makeNoteTrampolines(std::make_index_sequence<kNoteTrampolineSlots>{});

  // Control thread: find the slot bound to cb, or bind the first free one.
  // Slots fill in order and are never cleared, so the scan can stop at the
  // first slot it binds or finds bound to cb. Returns nullptr when full.
  EngineNoteCb noteTrampolineFor(YseSynthNoteCallback cb) {
    for (std::size_t i = 0; i < kNoteTrampolineSlots; ++i) {
      YseSynthNoteCallback expected = g_noteSlots[i].load(std::memory_order_acquire);
      if (expected == nullptr &&
          g_noteSlots[i].compare_exchange_strong(expected, cb, std::memory_order_acq_rel,
                                                 std::memory_order_acquire)) {
        return kNoteTrampolines[i];
      }
      // Either already bound, or a concurrent binder won the CAS (expected now
      // holds the winner): reuse the slot if it carries our callback.
      if (expected == cb) return kNoteTrampolines[i];
    }
    return nullptr;
  }

} // namespace

// Cross-TU accessor declared in yse_c_internal.hpp: hand the engine synth out
// to yse_music.cpp so a player can be created bound to it (issue #268). Kept
// here, in the only TU that knows YseSynthImpl's layout.
namespace yse_c {
  YSE::synth* synth_from_handle(YseSynth* h) {
    return h ? &to_impl(h)->synth : nullptr;
  }
} // namespace yse_c

extern "C" {

// ─── lifecycle ─────────────────────────────────────────────────────────

YSE_C_API YseSynth* yse_synth_create(void) {
  try {
    auto* impl = new YseSynthImpl();
    impl->synth.create(); // register with the engine so the handle is live
    return reinterpret_cast<YseSynth*>(impl);
  } catch (const std::exception& e) {
    yse_c::set_last_error(e.what());
    return nullptr;
  } catch (...) {
    yse_c::set_last_error("yse_synth_create: unknown C++ exception");
    return nullptr;
  }
}

YSE_C_API void yse_synth_destroy(YseSynth* h) {
  if (h) delete to_impl(h);
}

YSE_C_API int yse_synth_is_valid(YseSynth* h) {
  return h && to_impl(h)->synth.isValid() ? 1 : 0;
}

YSE_C_API void yse_synth_set_name(YseSynth* h, const char* name) {
  // NULL is treated as "" (clear), so FFI callers can always pass through.
  // Runs on the control thread; the engine's name() does the bus
  // (de)registration and logs a duplicate-name rejection itself.
  if (!h) return;
  yse_c::guard_void("yse_synth_set_name", [&] { to_impl(h)->synth.name(name ? name : ""); });
}

// ─── voice groups ──────────────────────────────────────────────────────

YSE_C_API YseStatus yse_synth_add_voices_sine(YseSynth* h, int num_voices, int channel,
                                              int lowest_note, int highest_note, float attack,
                                              float decay, float sustain, float release) {
  if (!h) return YSE_ERR_INVALID_HANDLE;
  if (num_voices <= 0) {
    yse_c::set_last_error("yse_synth_add_voices_sine: num_voices must be positive");
    return YSE_ERR_INVALID_ARGUMENT;
  }
  if (rejectIfAttached(h, "yse_synth_add_voices_sine")) return YSE_ERR_GENERIC;
  try {
    auto* impl = to_impl(h);
    // Build and configure the prototype, then hand ownership to the handle
    // BEFORE addVoices records its pointer — the pointed-to voice never moves
    // (only the unique_ptr does), so the pointer stays valid across the setup
    // pool's clone().
    auto proto = std::make_unique<YSE::SYNTH::sineVoice>();
    proto->attack(attack).decay(decay).sustain(sustain).release(release);
    YSE::SYNTH::dspVoice* raw = proto.get();
    impl->prototypes.push_back(std::move(proto));
    impl->synth.addVoices(*raw, num_voices, channel, lowest_note, highest_note);
    return YSE_OK;
  } catch (const std::exception& e) {
    yse_c::set_last_error(e.what());
    return YSE_ERR_EXCEPTION;
  } catch (...) {
    yse_c::set_last_error("yse_synth_add_voices_sine: unknown C++ exception");
    return YSE_ERR_EXCEPTION;
  }
}

// ─── instrument voice groups (issue #178) ──────────────────────────────

YSE_C_API YseStatus yse_synth_add_voices_sampler(YseSynth* h, YseSfzInstrument* instrument,
                                                 int num_voices, int channel, int lowest_note,
                                                 int highest_note) {
  return yse_synth_add_voices_sampler_ex(h, instrument, num_voices, channel, lowest_note,
                                         highest_note, 1);
}

YSE_C_API YseStatus yse_synth_add_voices_sampler_ex(YseSynth* h, YseSfzInstrument* instrument,
                                                    int num_voices, int channel, int lowest_note,
                                                    int highest_note, int outputs) {
  if (!h) return YSE_ERR_INVALID_HANDLE;
  if (num_voices <= 0) {
    yse_c::set_last_error("yse_synth_add_voices_sampler: num_voices must be positive");
    return YSE_ERR_INVALID_ARGUMENT;
  }
  if (outputs != 1 && outputs != 2) {
    yse_c::set_last_error("yse_synth_add_voices_sampler_ex: outputs must be 1 or 2");
    return YSE_ERR_INVALID_ARGUMENT;
  }
  if (rejectIfAttached(h, "yse_synth_add_voices_sampler")) return YSE_ERR_GENERIC;
  // Validated against the instrument-handle registry; a NULL / destroyed handle
  // returns nullptr (and is logged) rather than dereferencing junk.
  auto inst = yse_c::sampler_instrument_from_handle(instrument);
  if (!inst) {
    yse_c::set_last_error("yse_synth_add_voices_sampler: instrument handle is NULL or destroyed");
    return YSE_ERR_INVALID_ARGUMENT;
  }
  try {
    auto* impl = to_impl(h);
    // Same prototype-ownership discipline as the sine path: build the prototype,
    // hand ownership to the handle BEFORE addVoices records its raw pointer. The
    // clones share the immutable region table + resident PCM (never duplicated).
    auto proto = std::make_unique<YSE::SYNTH::samplerVoice>(outputs);
    proto->setInstrument(inst);
    YSE::SYNTH::dspVoice* raw = proto.get();
    impl->prototypes.push_back(std::move(proto));
    impl->synth.addVoices(*raw, num_voices, channel, lowest_note, highest_note);
    return YSE_OK;
  } catch (const std::exception& e) {
    yse_c::set_last_error(e.what());
    return YSE_ERR_EXCEPTION;
  } catch (...) {
    yse_c::set_last_error("yse_synth_add_voices_sampler: unknown C++ exception");
    return YSE_ERR_EXCEPTION;
  }
}

namespace {
  // Adds a group of one of the types that createVoice() makes, for the function
  // called `fn`.
  YseStatus addVoicesOfType(YseSynth* h, YseVoiceType type, int num_voices, int channel,
                            int lowest_note, int highest_note, const char* fn) {
    if (!h) return YSE_ERR_INVALID_HANDLE;
    if (num_voices <= 0) {
      yse_c::set_last_error(std::string(fn) + ": num_voices must be positive");
      return YSE_ERR_INVALID_ARGUMENT;
    }
    // Before the cast below: a C host can pass any number.
    if (static_cast<int>(type) < 0 || static_cast<int>(type) >= YSE::SYNTH::VOICE_TYPE_COUNT_) {
      yse_c::set_last_error(std::string(fn) + ": no such voice type");
      return YSE_ERR_INVALID_ARGUMENT;
    }
    if (rejectIfAttached(h, fn)) return YSE_ERR_GENERIC;
    try {
      auto* impl = to_impl(h);
      std::unique_ptr<YSE::SYNTH::dspVoice> proto =
          YSE::SYNTH::createVoice(static_cast<YSE::SYNTH::VOICE_TYPE>(type));
      // Record the shared patch so the va / fm setters can steer it after
      // cloning; the clones share it (carried across clone() by shared_ptr).
      if (auto* voice = dynamic_cast<YSE::SYNTH::vaVoice*>(proto.get()))
        impl->vaPatch = voice->patch();
      if (auto* voice = dynamic_cast<YSE::SYNTH::fmVoice*>(proto.get()))
        impl->fmPatch = voice->patch();
      if (auto* voice = dynamic_cast<YSE::SYNTH::wavetableVoice*>(proto.get()))
        impl->wavetablePatches[impl->synth.getNumGroups()] = voice->patch();
      if (auto* voice = dynamic_cast<YSE::SYNTH::granularVoice*>(proto.get()))
        impl->granularPatches[impl->synth.getNumGroups()] = voice->patch();
      YSE::SYNTH::dspVoice* raw = proto.get();
      impl->prototypes.push_back(std::move(proto));
      impl->synth.addVoices(*raw, num_voices, channel, lowest_note, highest_note);
      return YSE_OK;
    } catch (const std::exception& e) {
      yse_c::set_last_error(e.what());
      return YSE_ERR_EXCEPTION;
    } catch (...) {
      yse_c::set_unknown_exception(fn);
      return YSE_ERR_EXCEPTION;
    }
  }
} // namespace

YSE_C_API YseStatus yse_synth_add_voices(YseSynth* h, YseVoiceType type, int num_voices,
                                         int channel, int lowest_note, int highest_note) {
  return addVoicesOfType(h, type, num_voices, channel, lowest_note, highest_note,
                         "yse_synth_add_voices");
}

YSE_C_API YseStatus yse_synth_add_voices_va(YseSynth* h, int num_voices, int channel,
                                            int lowest_note, int highest_note) {
  return addVoicesOfType(h, YSE_VOICE_VA, num_voices, channel, lowest_note, highest_note,
                         "yse_synth_add_voices_va");
}

YSE_C_API YseStatus yse_synth_add_voices_fm(YseSynth* h, int num_voices, int channel,
                                            int lowest_note, int highest_note) {
  return addVoicesOfType(h, YSE_VOICE_FM, num_voices, channel, lowest_note, highest_note,
                         "yse_synth_add_voices_fm");
}

// ─── voices that play a patch (issue #1481) ────────────────────────────

YSE_C_API YseStatus yse_synth_add_voices_patcher(YseSynth* h, YsePatcher* patcher, int num_voices,
                                                 int channel, int lowest_note, int highest_note,
                                                 float release_limit) {
  if (!h) return YSE_ERR_INVALID_HANDLE;
  if (num_voices <= 0) {
    yse_c::set_last_error("yse_synth_add_voices_patcher: num_voices must be positive");
    return YSE_ERR_INVALID_ARGUMENT;
  }
  if (!(release_limit >= 0.f)) { // refuses not-a-number too
    yse_c::set_last_error("yse_synth_add_voices_patcher: release_limit must be 0 or more seconds");
    return YSE_ERR_INVALID_ARGUMENT;
  }
  if (rejectIfAttached(h, "yse_synth_add_voices_patcher")) return YSE_ERR_GENERIC;
  if (!patcher) {
    yse_c::set_last_error("yse_synth_add_voices_patcher: patcher handle is NULL");
    return YSE_ERR_INVALID_ARGUMENT;
  }
  if (!yse_c::patcher_is_initialized(patcher)) {
    yse_c::set_last_error("yse_synth_add_voices_patcher: patcher not initialized (call "
                          "yse_patcher_init first)");
    return YSE_ERR_NOT_INITIALIZED;
  }
  try {
    auto* impl = to_impl(h);
    // The same prototype ownership as above. The prototype shares the source of
    // the voices with the patcher, so the patcher may go before the setup pool
    // clones it.
    auto proto = std::make_unique<YSE::SYNTH::patcherVoice>(*yse_c::patcher_from_handle(patcher));
    proto->releaseLimit(release_limit);
    YSE::SYNTH::dspVoice* raw = proto.get();
    impl->prototypes.push_back(std::move(proto));
    impl->synth.addVoices(*raw, num_voices, channel, lowest_note, highest_note);
    return YSE_OK;
  } catch (const std::exception& e) {
    yse_c::set_last_error(e.what());
    return YSE_ERR_EXCEPTION;
  } catch (...) {
    yse_c::set_last_error("yse_synth_add_voices_patcher: unknown C++ exception");
    return YSE_ERR_EXCEPTION;
  }
}

// ─── parameters of the voices (issue #1586) ────────────────────────────

namespace {
  // The parameters of a group; null for a NULL handle, no such group, and voices
  // without any.
  std::shared_ptr<YSE::SYNTH::voiceParameters> parametersOf(YseSynth* h, int group) {
    return h ? to_impl(h)->synth.parameterList(group) : nullptr;
  }

  // Parameter `index` of a group, or an empty one. A copy: nothing keeps the list.
  YSE::SYNTH::voiceParameter parameterInfo(YseSynth* h, int group, unsigned int index) {
    const auto list = parametersOf(h, group);
    const auto* info = list ? list->info(static_cast<int>(index)) : nullptr;
    return info ? *info : YSE::SYNTH::voiceParameter();
  }

  // The checks that setting and reading by name share. On YSE_OK `list` has a
  // parameter called `name`.
  YseStatus findParameter(YseSynth* h, int group, const char* name,
                          std::shared_ptr<YSE::SYNTH::voiceParameters>& list, const char* fn) {
    if (!h) {
      yse_c::set_last_error(std::string(fn) + ": synth handle is NULL");
      return YSE_ERR_INVALID_HANDLE;
    }
    if (!name) {
      yse_c::set_last_error(std::string(fn) + ": name is NULL");
      return YSE_ERR_INVALID_ARGUMENT;
    }
    if (group < 0 || group >= to_impl(h)->synth.getNumGroups()) {
      yse_c::set_last_error(std::string(fn) + ": the synth has no voice group " +
                            std::to_string(group));
      return YSE_ERR_INVALID_ARGUMENT;
    }
    list = parametersOf(h, group);
    if (!list || list->find(name) < 0) {
      yse_c::set_last_error(std::string(fn) + ": the voices of group " + std::to_string(group) +
                            " have no parameter \"" + name + "\"");
      return YSE_ERR_INVALID_ARGUMENT;
    }
    return YSE_OK;
  }

  size_t copy_string(const std::string& src, char* buf, size_t cap) {
    if (buf != nullptr && cap > 0) buf[src.copy(buf, cap - 1)] = '\0';
    return src.size();
  }
} // namespace

YSE_C_API int yse_synth_get_num_groups(YseSynth* h) {
  return h ? to_impl(h)->synth.getNumGroups() : 0;
}

YSE_C_API unsigned int yse_synth_get_parameter_count(YseSynth* h, int group) {
  const auto list = parametersOf(h, group);
  return list ? static_cast<unsigned int>(list->size()) : 0;
}

YSE_C_API size_t yse_synth_get_parameter_name(YseSynth* h, int group, unsigned int index, char* buf,
                                              size_t cap) {
  return yse_c::guard_string("yse_synth_get_parameter_name", buf, cap, [&] {
    return copy_string(parameterInfo(h, group, index).name, buf, cap);
  });
}

YSE_C_API size_t yse_synth_get_parameter_unit(YseSynth* h, int group, unsigned int index, char* buf,
                                              size_t cap) {
  return yse_c::guard_string("yse_synth_get_parameter_unit", buf, cap, [&] {
    return copy_string(parameterInfo(h, group, index).unit, buf, cap);
  });
}

YSE_C_API YseStatus yse_synth_get_parameter_range(YseSynth* h, int group, unsigned int index,
                                                  float* default_value, float* minimum,
                                                  float* maximum) {
  if (!h) {
    yse_c::set_last_error("yse_synth_get_parameter_range: synth handle is NULL");
    return YSE_ERR_INVALID_HANDLE;
  }
  return yse_c::guard("yse_synth_get_parameter_range", YSE_ERR_EXCEPTION, [&] {
    const YSE::SYNTH::voiceParameter info = parameterInfo(h, group, index);
    if (info.name.empty()) {
      yse_c::set_last_error("yse_synth_get_parameter_range: voice group " + std::to_string(group) +
                            " has no parameter " + std::to_string(index));
      return YSE_ERR_INVALID_ARGUMENT;
    }
    if (default_value) *default_value = info.defaultValue;
    if (minimum) *minimum = info.minimum;
    if (maximum) *maximum = info.maximum;
    return YSE_OK;
  });
}

YSE_C_API unsigned int yse_synth_get_parameter_label_count(YseSynth* h, int group,
                                                           unsigned int index) {
  return yse_c::guard("yse_synth_get_parameter_label_count", 0u, [&] {
    return static_cast<unsigned int>(parameterInfo(h, group, index).labels.size());
  });
}

YSE_C_API size_t yse_synth_get_parameter_label(YseSynth* h, int group, unsigned int index,
                                               unsigned int label, char* buf, size_t cap) {
  return yse_c::guard_string("yse_synth_get_parameter_label", buf, cap, [&] {
    const YSE::SYNTH::voiceParameter info = parameterInfo(h, group, index);
    return copy_string(label < info.labels.size() ? info.labels[label] : std::string(), buf, cap);
  });
}

YSE_C_API YseStatus yse_synth_set_parameter(YseSynth* h, int group, const char* name, float value) {
  return yse_c::guard("yse_synth_set_parameter", YSE_ERR_EXCEPTION, [&] {
    std::shared_ptr<YSE::SYNTH::voiceParameters> list;
    const YseStatus status = findParameter(h, group, name, list, "yse_synth_set_parameter");
    if (status == YSE_OK && !list->set(name, value)) {
      yse_c::set_last_error("yse_synth_set_parameter: the value is not a finite number");
      return YSE_ERR_INVALID_ARGUMENT;
    }
    return status;
  });
}

YSE_C_API YseStatus yse_synth_get_parameter(YseSynth* h, int group, const char* name,
                                            float* value) {
  return yse_c::guard("yse_synth_get_parameter", YSE_ERR_EXCEPTION, [&] {
    std::shared_ptr<YSE::SYNTH::voiceParameters> list;
    const YseStatus status = findParameter(h, group, name, list, "yse_synth_get_parameter");
    if (status != YSE_OK) return status;
    if (!value) {
      yse_c::set_last_error("yse_synth_get_parameter: value is NULL");
      return YSE_ERR_INVALID_ARGUMENT;
    }
    list->get(name, *value);
    return YSE_OK;
  });
}

// ─── wavetables (issue #1598) ──────────────────────────────────────────

namespace {
  // Calls `load(patch, error)` for the wavetables of a group, and returns `refused`
  // when that returns false.
  YseStatus
  loadWavetable(YseSynth* h, int group, int oscillator, const void* from, YseStatus refused,
                const char* fn,
                const std::function<bool(YSE::SYNTH::wavetableParams&, std::string*)>& load) {
    if (!h) {
      yse_c::set_last_error(std::string(fn) + ": synth handle is NULL");
      return YSE_ERR_INVALID_HANDLE;
    }
    const auto invalid = [fn](const std::string& reason) {
      yse_c::set_last_error(std::string(fn) + ": " + reason);
      return YSE_ERR_INVALID_ARGUMENT;
    };
    if (!from) return invalid("there is nothing to load from: it is NULL");
    if (oscillator < 0 || oscillator >= YSE::SYNTH::wavetableParams::OSCILLATORS)
      return invalid("there is no oscillator " + std::to_string(oscillator));
    const auto& patches = to_impl(h)->wavetablePatches;
    const auto found = patches.find(group);
    if (found == patches.end())
      return invalid("group " + std::to_string(group) + " has no wavetable voices");
    std::string error;
    if (load(*found->second, &error)) return YSE_OK;
    yse_c::set_last_error(std::string(fn) + ": " + error);
    return refused;
  }
} // namespace

YSE_C_API YseStatus yse_synth_load_wavetable_file(YseSynth* h, int group, int oscillator,
                                                  const char* path) {
  return yse_c::guard("yse_synth_load_wavetable_file", YSE_ERR_EXCEPTION, [&] {
    return loadWavetable(h, group, oscillator, path, YSE_ERR_FILE_NOT_FOUND,
                         "yse_synth_load_wavetable_file",
                         [&](YSE::SYNTH::wavetableParams& patch, std::string* error) {
                           return patch.loadWavetable(oscillator, path, 0, error);
                         });
  });
}

YSE_C_API YseStatus yse_synth_load_wavetable(YseSynth* h, int group, int oscillator,
                                             const float* samples, size_t count,
                                             unsigned int frame_length) {
  return yse_c::guard("yse_synth_load_wavetable", YSE_ERR_EXCEPTION, [&] {
    return loadWavetable(
        h, group, oscillator, samples, YSE_ERR_INVALID_ARGUMENT, "yse_synth_load_wavetable",
        [&](YSE::SYNTH::wavetableParams& patch, std::string* error) {
          return patch.loadWavetable(oscillator, samples, count, frame_length, error);
        });
  });
}

// ─── granular voices (issue #1601) ─────────────────────────────────────

YSE_C_API YseStatus yse_synth_set_sample_buffer(YseSynth* h, int group,
                                                YseDspSampleBuffer* buffer) {
  return yse_c::guard("yse_synth_set_sample_buffer", YSE_ERR_EXCEPTION, [&] {
    if (!h) {
      yse_c::set_last_error("yse_synth_set_sample_buffer: synth handle is NULL");
      return YSE_ERR_INVALID_HANDLE;
    }
    const auto& patches = to_impl(h)->granularPatches;
    const auto found = patches.find(group);
    if (found == patches.end()) {
      yse_c::set_last_error("yse_synth_set_sample_buffer: group " + std::to_string(group) +
                            " has no granular voices");
      return YSE_ERR_INVALID_ARGUMENT;
    }
    found->second->setBuffer(buffer != nullptr ? buffer->buffer : nullptr);
    return YSE_OK;
  });
}

// ─── VA patch parameters (issue #178) ──────────────────────────────────

namespace {
  // The synth's VA patch, or nullptr for a NULL handle / no VA group. Setters
  // below no-op on nullptr, matching the header's null-safe contract.
  inline YSE::SYNTH::vaParams* va(YseSynth* h) {
    return h ? to_impl(h)->vaPatch.get() : nullptr;
  }
  inline bool oscInRange(int osc) {
    return osc >= 0 && osc < YSE::SYNTH::vaParams::kNumOsc;
  }
} // namespace

YSE_C_API void yse_synth_va_set_osc_wave(YseSynth* h, int osc, YseVaWaveform wave) {
  auto* p = va(h);
  if (p && oscInRange(osc))
    p->oscWave[osc].store(static_cast<int>(wave), std::memory_order_relaxed);
}
YSE_C_API void yse_synth_va_set_osc_detune(YseSynth* h, int osc, float semitones) {
  auto* p = va(h);
  if (p && oscInRange(osc)) p->oscDetune[osc].store(semitones, std::memory_order_relaxed);
}
YSE_C_API void yse_synth_va_set_osc_level(YseSynth* h, int osc, float level) {
  auto* p = va(h);
  if (p && oscInRange(osc)) p->oscLevel[osc].store(level, std::memory_order_relaxed);
}
YSE_C_API void yse_synth_va_set_osc_pulse_width(YseSynth* h, int osc, float width) {
  auto* p = va(h);
  if (p && oscInRange(osc)) p->oscPulseWidth[osc].store(width, std::memory_order_relaxed);
}
YSE_C_API void yse_synth_va_set_wavetable_position(YseSynth* h, float position) {
  if (auto* p = va(h)) p->wavetablePosition.store(position, std::memory_order_relaxed);
}
YSE_C_API void yse_synth_va_set_cutoff(YseSynth* h, float hz) {
  if (auto* p = va(h)) p->cutoff.store(hz, std::memory_order_relaxed);
}
YSE_C_API void yse_synth_va_set_resonance(YseSynth* h, float resonance) {
  if (auto* p = va(h)) p->resonance.store(resonance, std::memory_order_relaxed);
}
YSE_C_API void yse_synth_va_set_key_tracking(YseSynth* h, float amount) {
  if (auto* p = va(h)) p->keyTracking.store(amount, std::memory_order_relaxed);
}
YSE_C_API void yse_synth_va_set_filter_env_amount(YseSynth* h, float octaves) {
  if (auto* p = va(h)) p->filterEnvAmount.store(octaves, std::memory_order_relaxed);
}
YSE_C_API void yse_synth_va_set_filter_vel_amount(YseSynth* h, float octaves) {
  if (auto* p = va(h)) p->filterVelAmount.store(octaves, std::memory_order_relaxed);
}
YSE_C_API void yse_synth_va_set_amp_attack(YseSynth* h, float seconds) {
  if (auto* p = va(h)) p->ampAttack.store(seconds, std::memory_order_relaxed);
}
YSE_C_API void yse_synth_va_set_amp_decay(YseSynth* h, float seconds) {
  if (auto* p = va(h)) p->ampDecay.store(seconds, std::memory_order_relaxed);
}
YSE_C_API void yse_synth_va_set_amp_sustain(YseSynth* h, float level) {
  if (auto* p = va(h)) p->ampSustain.store(level, std::memory_order_relaxed);
}
YSE_C_API void yse_synth_va_set_amp_release(YseSynth* h, float seconds) {
  if (auto* p = va(h)) p->ampRelease.store(seconds, std::memory_order_relaxed);
}
YSE_C_API void yse_synth_va_set_amp_vel_amount(YseSynth* h, float amount) {
  if (auto* p = va(h)) p->ampVelAmount.store(amount, std::memory_order_relaxed);
}
YSE_C_API void yse_synth_va_set_filter_attack(YseSynth* h, float seconds) {
  if (auto* p = va(h)) p->filterAttack.store(seconds, std::memory_order_relaxed);
}
YSE_C_API void yse_synth_va_set_filter_decay(YseSynth* h, float seconds) {
  if (auto* p = va(h)) p->filterDecay.store(seconds, std::memory_order_relaxed);
}
YSE_C_API void yse_synth_va_set_filter_sustain(YseSynth* h, float level) {
  if (auto* p = va(h)) p->filterSustain.store(level, std::memory_order_relaxed);
}
YSE_C_API void yse_synth_va_set_filter_release(YseSynth* h, float seconds) {
  if (auto* p = va(h)) p->filterRelease.store(seconds, std::memory_order_relaxed);
}
YSE_C_API void yse_synth_va_set_lfo_type(YseSynth* h, YseLfoType type) {
  if (auto* p = va(h)) p->lfoType.store(static_cast<int>(type), std::memory_order_relaxed);
}
YSE_C_API void yse_synth_va_set_lfo_rate(YseSynth* h, float hz) {
  if (auto* p = va(h)) p->lfoRate.store(hz, std::memory_order_relaxed);
}
YSE_C_API void yse_synth_va_set_lfo_to_pitch(YseSynth* h, float semitones) {
  if (auto* p = va(h)) p->lfoToPitch.store(semitones, std::memory_order_relaxed);
}
YSE_C_API void yse_synth_va_set_lfo_to_cutoff(YseSynth* h, float octaves) {
  if (auto* p = va(h)) p->lfoToCutoff.store(octaves, std::memory_order_relaxed);
}
YSE_C_API void yse_synth_va_set_lfo_to_wavetable(YseSynth* h, float amount) {
  if (auto* p = va(h)) p->lfoToWavetable.store(amount, std::memory_order_relaxed);
}
YSE_C_API void yse_synth_va_set_gain(YseSynth* h, float gain) {
  if (auto* p = va(h)) p->gain.store(gain, std::memory_order_relaxed);
}

YSE_C_API void yse_synth_va_load_wavetable(YseSynth* h, int slot, const float* cycle,
                                           size_t length) {
  auto* p = va(h);
  if (!p || !cycle || length == 0 || slot < 0) return;
  // Setup-thread reshape of the morph bank; copy into a vector for the engine
  // API. Off the audio thread by contract (documented in the header).
  yse_c::guard_void("yse_synth_va_load_wavetable", [&] {
    std::vector<Flt> cyc(cycle, cycle + length);
    p->loadWavetable(slot, cyc);
  });
}

// ─── FM patch (issue #178) ─────────────────────────────────────────────

namespace {
  inline YSE::SYNTH::fmPatch* fm(YseSynth* h) {
    return h ? to_impl(h)->fmPatch.get() : nullptr;
  }
  // Clamp a C int into a DX7 byte field's valid range before storing, so a
  // stray C value can never overflow the uint8_t or index a routing table out
  // of bounds (the header documents the ranges; the engine also clamps).
  inline U8 clampByte(int v, int lo, int hi) {
    return static_cast<U8>(v < lo ? lo : (v > hi ? hi : v));
  }
  inline bool fmOpInRange(int op) {
    return op >= 0 && op < 6;
  }
} // namespace

YSE_C_API YseStatus yse_synth_fm_set_patch(YseSynth* h, YseDx7Bank* bank, int index) {
  if (!h) return YSE_ERR_INVALID_HANDLE;
  auto* p = fm(h);
  if (!p) return YSE_ERR_INVALID_HANDLE; // no FM group established
  const YSE::SYNTH::dx7Bank* b = yse_c::dx7_bank_from_handle(bank);
  if (!b) {
    yse_c::set_last_error("yse_synth_fm_set_patch: bank handle is NULL or destroyed");
    return YSE_ERR_INVALID_ARGUMENT;
  }
  if (index < 0 || static_cast<size_t>(index) >= b->voices.size()) {
    yse_c::set_last_error("yse_synth_fm_set_patch: patch index out of range");
    return YSE_ERR_INVALID_ARGUMENT;
  }
  *p = b->voices[static_cast<size_t>(index)]; // plain-data copy; next note-on bakes it
  return YSE_OK;
}

YSE_C_API void yse_synth_fm_set_algorithm(YseSynth* h, int algorithm) {
  if (auto* p = fm(h)) p->algorithm = clampByte(algorithm, 0, 31);
}
YSE_C_API void yse_synth_fm_set_feedback(YseSynth* h, int feedback) {
  if (auto* p = fm(h)) p->feedback = clampByte(feedback, 0, 7);
}
YSE_C_API void yse_synth_fm_set_transpose(YseSynth* h, int transpose) {
  if (auto* p = fm(h)) p->transpose = clampByte(transpose, 0, 48);
}
YSE_C_API void yse_synth_fm_set_lfo_speed(YseSynth* h, int speed) {
  if (auto* p = fm(h)) p->lfoSpeed = clampByte(speed, 0, 99);
}
YSE_C_API void yse_synth_fm_set_lfo_delay(YseSynth* h, int delay) {
  if (auto* p = fm(h)) p->lfoDelay = clampByte(delay, 0, 99);
}
YSE_C_API void yse_synth_fm_set_lfo_waveform(YseSynth* h, int waveform) {
  if (auto* p = fm(h)) p->lfoWaveform = clampByte(waveform, 0, 5);
}
YSE_C_API void yse_synth_fm_set_lfo_pitch_mod_depth(YseSynth* h, int depth) {
  if (auto* p = fm(h)) p->lfoPitchModDepth = clampByte(depth, 0, 99);
}
YSE_C_API void yse_synth_fm_set_lfo_amp_mod_depth(YseSynth* h, int depth) {
  if (auto* p = fm(h)) p->lfoAmpModDepth = clampByte(depth, 0, 99);
}
YSE_C_API void yse_synth_fm_set_pitch_mod_sens(YseSynth* h, int sensitivity) {
  if (auto* p = fm(h)) p->pitchModSens = clampByte(sensitivity, 0, 7);
}
YSE_C_API void yse_synth_fm_set_op_output_level(YseSynth* h, int op, int level) {
  auto* p = fm(h);
  if (p && fmOpInRange(op)) p->op[op].outputLevel = clampByte(level, 0, 99);
}
YSE_C_API void yse_synth_fm_set_op_freq_coarse(YseSynth* h, int op, int coarse) {
  auto* p = fm(h);
  if (p && fmOpInRange(op)) p->op[op].freqCoarse = clampByte(coarse, 0, 31);
}
YSE_C_API void yse_synth_fm_set_op_freq_fine(YseSynth* h, int op, int fine) {
  auto* p = fm(h);
  if (p && fmOpInRange(op)) p->op[op].freqFine = clampByte(fine, 0, 99);
}
YSE_C_API void yse_synth_fm_set_op_detune(YseSynth* h, int op, int detune) {
  auto* p = fm(h);
  if (p && fmOpInRange(op)) p->op[op].detune = clampByte(detune, 0, 14);
}
YSE_C_API void yse_synth_fm_set_op_osc_mode(YseSynth* h, int op, int mode) {
  auto* p = fm(h);
  if (p && fmOpInRange(op)) p->op[op].oscMode = clampByte(mode, 0, 1);
}
YSE_C_API void yse_synth_fm_set_op_enabled(YseSynth* h, int op, int enabled) {
  auto* p = fm(h);
  if (p && fmOpInRange(op)) {
    U8 bit = static_cast<U8>(1u << op);
    if (enabled)
      p->opEnabled = static_cast<U8>(p->opEnabled | bit);
    else
      p->opEnabled = static_cast<U8>(p->opEnabled & ~bit);
  }
}

YSE_C_API int yse_synth_get_num_voices(YseSynth* h) {
  return h ? to_impl(h)->synth.getNumVoices() : 0;
}

// ─── notes and control ─────────────────────────────────────────────────

YSE_C_API void yse_synth_note_on(YseSynth* h, int channel, int note_number, float velocity) {
  if (h) to_impl(h)->synth.noteOn(channel, note_number, velocity);
}
YSE_C_API void yse_synth_note_off(YseSynth* h, int channel, int note_number, float velocity) {
  if (h) to_impl(h)->synth.noteOff(channel, note_number, velocity);
}
YSE_C_API void yse_synth_note_on_note(YseSynth* h, const YseNote* note) {
  if (h && note) to_impl(h)->synth.noteOn(*reinterpret_cast<const YSE::MUSIC::note*>(note));
}
YSE_C_API void yse_synth_note_off_note(YseSynth* h, const YseNote* note) {
  if (h && note) to_impl(h)->synth.noteOff(*reinterpret_cast<const YSE::MUSIC::note*>(note));
}
YSE_C_API void yse_synth_all_notes_off(YseSynth* h, int channel) {
  if (h) to_impl(h)->synth.allNotesOff(channel);
}
YSE_C_API void yse_synth_pitch_wheel(YseSynth* h, int channel, float value) {
  if (h) to_impl(h)->synth.pitchWheel(channel, value);
}
YSE_C_API void yse_synth_controller(YseSynth* h, int channel, int number, float value) {
  if (h) to_impl(h)->synth.controller(channel, number, value);
}
YSE_C_API void yse_synth_aftertouch(YseSynth* h, int channel, int note_number, float value) {
  if (h) to_impl(h)->synth.aftertouch(channel, note_number, value);
}
YSE_C_API void yse_synth_sustain(YseSynth* h, int channel, int down) {
  if (h) to_impl(h)->synth.sustain(channel, down != 0);
}
YSE_C_API void yse_synth_sostenuto(YseSynth* h, int channel, int down) {
  if (h) to_impl(h)->synth.sostenuto(channel, down != 0);
}
YSE_C_API void yse_synth_soft_pedal(YseSynth* h, int channel, int down) {
  if (h) to_impl(h)->synth.softPedal(channel, down != 0);
}
YSE_C_API void yse_synth_legato(YseSynth* h, int on, float offset, float crossfade, float glide) {
  if (h) to_impl(h)->synth.legato(on != 0, offset, crossfade, glide);
}
YSE_C_API void yse_synth_mono(YseSynth* h, YseSynthMonoMode mode, YseSynthNotePriority priority) {
  if (!h || !isOneOf(mode, YSE::SYNTH::MONO_MODE_COUNT_) ||
      !isOneOf(priority, YSE::SYNTH::NOTE_PRIORITY_COUNT_)) {
    return;
  }
  to_impl(h)->synth.mono(static_cast<YSE::SYNTH::MONO_MODE>(mode),
                         static_cast<YSE::SYNTH::NOTE_PRIORITY>(priority));
}
YSE_C_API void yse_synth_glide(YseSynth* h, float seconds, YseSynthGlideMode mode) {
  if (!h || !isOneOf(mode, YSE::SYNTH::GLIDE_MODE_COUNT_)) return;
  to_impl(h)->synth.glide(seconds, static_cast<YSE::SYNTH::GLIDE_MODE>(mode));
}
YSE_C_API void yse_synth_pitch_bend_range(YseSynth* h, int channel, float semitones) {
  if (h) to_impl(h)->synth.pitchBendRange(channel, semitones);
}
YSE_C_API void yse_synth_mpe(YseSynth* h, int lower_members, int upper_members) {
  if (h) to_impl(h)->synth.mpe(lower_members, upper_members);
}

YSE_C_API void yse_synth_set_note_callback(YseSynth* h, YseSynthNoteCallback cb) {
  if (!h) return;
  // The engine's onNoteEvent hook is a bare captureless function pointer that
  // the engine stores atomically (release-store, audio-thread acquire-load —
  // see synthImplementation::setNoteCallback). NULL clears the hook.
  if (cb == nullptr) {
    to_impl(h)->synth.onNoteEvent(nullptr);
    return;
  }
  // Never hand the C callback to the engine directly: its `int note_on` type
  // differs from the engine's `bool`, and calling through a mismatched
  // function type is UB (issue #899). Install the trampoline bound to cb.
  const EngineNoteCb tramp = noteTrampolineFor(cb);
  if (tramp == nullptr) {
    yse_c::set_last_error("yse_synth_set_note_callback: too many distinct note callbacks "
                          "(limit " +
                          std::to_string(kNoteTrampolineSlots) + "); previous hook left installed");
    return;
  }
  to_impl(h)->synth.onNoteEvent(tramp);
}

// ─── attachment ────────────────────────────────────────────────────────

YSE_C_API YseStatus yse_synth_attach_to_sound(YseSynth* h, YseSound* sound, YseChannel* channel,
                                              float volume) {
  if (!h) return YSE_ERR_INVALID_HANDLE;
  if (!sound) {
    yse_c::set_last_error("yse_synth_attach_to_sound: sound handle is NULL");
    return YSE_ERR_INVALID_ARGUMENT;
  }
  try {
    if (!yse_c::channel_takes_sounds("yse_synth_attach_to_sound", channel))
      return YSE_ERR_INVALID_ARGUMENT;
    // sound::create(synth&) marks the engine synth attached before anything
    // else, so mirror that before the call: a refused late add-voices is the
    // safe side of a failed attach (issue #1336).
    to_impl(h)->attached = true;
    to_cpp(sound)->create(to_impl(h)->synth, to_cpp(channel), volume);
    // create() leaves the sound invalid if it could not attach the synth's
    // aggregate source; surface that as an error for C consumers.
    if (!to_cpp(sound)->isValid()) {
      yse_c::set_last_error("sound not created from synth (attach failed)");
      return YSE_ERR_GENERIC;
    }
    return YSE_OK;
  } catch (const std::exception& e) {
    yse_c::set_last_error(e.what());
    return YSE_ERR_EXCEPTION;
  } catch (...) {
    yse_c::set_last_error("yse_synth_attach_to_sound: unknown C++ exception");
    return YSE_ERR_EXCEPTION;
  }
}

// ─── per-note 3D positioning (issue #171) ──────────────────────────────

YSE_C_API YseStatus yse_synth_set_position_handler(YseSynth* h, YseSynthPositionHandler kind,
                                                   const YseSynthPositionParams* params) {
  if (!h) return YSE_ERR_INVALID_HANDLE;
  // Drift tripwire: if a built-in handler kind is added to yse_enums.h, this
  // dispatch (and the count) must grow to match. See yse_enums_check.cpp.
  static_assert(YSE_POSITION_HANDLER_COUNT == 3,
                "add a case below when a built-in position-handler kind is added");
  if (rejectIfAttached(h, "yse_synth_set_position_handler")) return YSE_ERR_GENERIC;
  try {
    auto* impl = to_impl(h);
    std::unique_ptr<YSE::SYNTH::positionHandler> proto;
    switch (kind) {
    case YSE_POSITION_HANDLER_STATIC: {
      auto p = std::make_unique<YSE::SYNTH::staticHandler>();
      if (params) p->position(YSE::Pos(params->static_x, params->static_y, params->static_z));
      proto = std::move(p);
      break;
    }
    case YSE_POSITION_HANDLER_RANDOM_SPREAD: {
      auto p = std::make_unique<YSE::SYNTH::randomSpreadHandler>();
      if (params) p->radius(params->spread_radius).seed(params->spread_seed);
      proto = std::move(p);
      break;
    }
    case YSE_POSITION_HANDLER_ORBIT: {
      auto p = std::make_unique<YSE::SYNTH::orbitHandler>();
      if (params)
        p->radius(params->orbit_radius)
            .velocityRadius(params->orbit_velocity_radius)
            .aftertouchWiden(params->orbit_aftertouch_widen)
            .rate(params->orbit_rate)
            .height(params->orbit_height)
            .releaseSlow(params->orbit_release_slow);
      proto = std::move(p);
      break;
    }
    case YSE_POSITION_HANDLER_COUNT:
    default:
      yse_c::set_last_error("yse_synth_set_position_handler: unknown handler kind");
      return YSE_ERR_INVALID_ARGUMENT;
    }
    // Keep the prototype alive past the setup pool's clone() (the engine records
    // a raw pointer and clones LATER). The handle owns it; swapping in a new
    // prototype frees any earlier one, which is safe because only an unattached
    // synth gets here (checked above, issue #1336): the engine replaces its
    // recorded pointer and setup has not read the old one. The pointed-to
    // object never moves (only the unique_ptr does), so the recorded pointer
    // stays valid.
    YSE::SYNTH::positionHandler* raw = proto.get();
    impl->positionHandler = std::move(proto);
    impl->synth.positionHandler(*raw);
    return YSE_OK;
  } catch (const std::exception& e) {
    yse_c::set_last_error(e.what());
    return YSE_ERR_EXCEPTION;
  } catch (...) {
    yse_c::set_last_error("yse_synth_set_position_handler: unknown C++ exception");
    return YSE_ERR_EXCEPTION;
  }
}

YSE_C_API void yse_synth_handler_param(YseSynth* h, int index, float value) {
  if (h) to_impl(h)->synth.handlerParam(index, value);
}

YSE_C_API void yse_synth_note_position(YseSynth* h, int channel, int note_number, float x, float y,
                                       float z) {
  if (h) to_impl(h)->synth.notePosition(channel, note_number, YSE::Pos(x, y, z));
}

YSE_C_API void yse_synth_get_voice_position(YseSynth* h, int channel, int note_number, float* x,
                                            float* y, float* z) {
  YSE::Pos p = h ? to_impl(h)->synth.getVoicePosition(channel, note_number) : YSE::Pos(0.f);
  if (x) *x = p.x;
  if (y) *y = p.y;
  if (z) *z = p.z;
}

} // extern "C"
