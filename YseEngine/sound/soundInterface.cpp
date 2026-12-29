/*
  ==============================================================================

    sound.cpp
    Created: 28 Jan 2014 11:50:15am
    Author:  yvan

  ==============================================================================
*/

#include "../internalHeaders.h"
#include "../patcher/patcherImplementation.h"
#include "../synth/synthInterface.hpp"

#include <cmath>
#include <mutex>
#include <unordered_set>
#include <variant>
#include <vector>

namespace {
  // Process-wide registry of sound names currently claimed as bus producers.
  // Naming happens on the main thread; the mutex is a cheap defensive guard
  // against construction from multiple threads and never sits on the audio
  // path. The "sound." prefix lives in its own namespace, independent of
  // channel names.
  std::mutex& soundNameMutex() {
    static std::mutex m;
    return m;
  }

  std::unordered_set<std::string>& soundNames() {
    static std::unordered_set<std::string> names;
    return names;
  }

  // Returns true when the name was free and is now claimed by the caller.
  bool claimSoundName(const std::string& name) {
    std::lock_guard<std::mutex> lock(soundNameMutex());
    return soundNames().insert(name).second;
  }

  void releaseSoundName(const std::string& name) {
    std::lock_guard<std::mutex> lock(soundNameMutex());
    soundNames().erase(name);
  }

  // Registry of sounds with occlusion enabled (issue #209). The user occlusion
  // callback used to run inside SOUND::implementationObject::update(), which
  // executes on the audio callback thread — a real-time violation, since the
  // callback typically raycasts through game-world geometry (locks, allocation,
  // blocking I/O). Instead we track the occlusion-enabled interface objects here
  // and run their callbacks on the control thread in SOUND::updateOcclusion(),
  // delivering the result to the implementation over the existing message queue.
  //
  // Registration and iteration both happen on the application thread (occlusion
  // setter / destructor / System().update()); the mutex is a cheap defensive
  // guard against construction from multiple threads and never sits on the
  // audio path.
  std::mutex& occlusionMutex() {
    static std::mutex m;
    return m;
  }

  std::unordered_set<YSE::sound*>& occlusionSounds() {
    static std::unordered_set<YSE::sound*> s;
    return s;
  }

  void registerOcclusion(YSE::sound* s) {
    std::lock_guard<std::mutex> lock(occlusionMutex());
    occlusionSounds().insert(s);
  }

  void unregisterOcclusion(YSE::sound* s) {
    std::lock_guard<std::mutex> lock(occlusionMutex());
    occlusionSounds().erase(s);
  }
} // namespace

YSE::sound::sound()
  : pimpl(nullptr),
    _pos(0.f),
    _spread(0),
    _volume(0.f),
    _speed(1.f),
    _size(0.f),
    _loop(0.f),
    _relative(false),
    _doppler(true),
    _pan2D(false),
    _occlusion(false),
    _fadeAndStopTime(0),
    _dsp(nullptr),
    _parent(nullptr) {}

YSE::sound::~sound() {
  unregisterFromBus();
  // Drop out of the control-thread occlusion registry before the interface goes
  // away, so updateOcclusion() can never touch a destroyed sound (issue #209).
  unregisterOcclusion(this);
  if (pimpl != nullptr) {
    letGo();
    Log().sendMessage("removed sound");
  }
}

// The implementation, or nullptr when this sound has none. The engine can refuse
// a source after create(), while it loads. It then keeps the implementation
// until this object lets go of it, which happens here, on the first call the
// host makes (issue #1565). The background pool used to delete it and clear
// `pimpl` itself, under a call that was using it. Now only the host's thread
// writes `pimpl`; System().close() does so too, and is called on that thread.
YSE::SOUND::implementationObject* YSE::sound::live() {
  if (pimpl != nullptr && pimpl->isRefused()) letGo();
  return pimpl;
}

void YSE::sound::letGo() {
  // From here on the engine may delete the implementation at any moment.
  pimpl->removeInterface();
  pimpl = nullptr;
  // A delete job may have passed over it because it still had its interface.
  SOUND::Manager().requestDelete();
}

YSE::sound& YSE::sound::name(const std::string& n) {
  if (n == _name) return *this;
  unregisterFromBus();
  _name = n;
  registerOnBus();
  return *this;
}

void YSE::sound::registerOnBus() {
  if (_name.empty()) return;
  // No bus before System::init() or after System::close(). Naming while the
  // engine is down is a silent no-op (mirrors the patcher gReceive contract).
  if (!INTERNAL::Global().isActive()) return;

  if (!claimSoundName(_name)) {
    INTERNAL::LogImpl().emit(E_FILE_ERROR, "sound name '" + _name +
                                               "' is already in use; bus registration rejected");
    return;
  }
  _busOwner = true;

  using YSE::INTERNAL::Bus;
  using YSE::INTERNAL::BusValue;
  const std::string base = "sound." + _name + ".";

  // The callbacks fire on the main thread (synchronous T_GUI publish or the
  // drainPending() tick). Each guards isValid() so values arriving before
  // create() — or after the sound is gone — are dropped instead of touching a
  // null implementation.
  _busHandles[0] = Bus().subscribe(base + "volume", [this](const BusValue& v) {
    if (auto* f = std::get_if<float>(&v)) {
      if (isValid()) volume(*f);
    } else if (auto* i = std::get_if<int>(&v)) {
      if (isValid()) volume(static_cast<float>(*i));
    }
  });
  _busHandles[1] = Bus().subscribe(base + "speed", [this](const BusValue& v) {
    if (auto* f = std::get_if<float>(&v)) {
      if (isValid()) speed(*f);
    } else if (auto* i = std::get_if<int>(&v)) {
      if (isValid()) speed(static_cast<float>(*i));
    }
  });
  _busHandles[2] = Bus().subscribe(base + "position", [this](const BusValue& v) {
    if (auto* vec = std::get_if<std::vector<float>>(&v)) {
      if (vec->size() == 3 && isValid()) pos(Pos((*vec)[0], (*vec)[1], (*vec)[2]));
    }
  });
}

void YSE::sound::unregisterFromBus() {
  if (!_busOwner) return;
  // Guard the bus access: a sound destructed after System::close() must not
  // touch the torn-down bus. The name registry is independent of the bus, so
  // releasing the name is always safe.
  if (INTERNAL::Global().isActive()) {
    for (auto& handle : _busHandles) {
      if (handle != 0) INTERNAL::Bus().unsubscribe(handle);
    }
  }
  for (auto& handle : _busHandles)
    handle = 0;
  releaseSoundName(_name);
  _busOwner = false;
}

// The create() overloads hand `loop` / `volume` to the implementation, which
// applies them (looping flag, fader). The getters, however, read the cached
// interface state, so that state has to be seeded with the same arguments or
// looping() / volume() keep reporting the constructor defaults for a sound that
// is in fact looping at the requested volume (issue #583). Seeding happens only
// on the success path: a create() that failed leaves pimpl null and the sound at
// its defaults, which is what the null-pimpl no-op contract (#579) promises.
// The volume is mirrored exactly as passed, not clamped, so the getter reports
// what the implementation's fader actually received.
//
// The overloads without a `loop` argument (dsp / patcher / synth) set the
// implementation's looping flag to false, which already matches the interface
// default — only the volume needs seeding there.

void YSE::sound::create(const char* fileName, channel* ch, bool loop, float volume,
                        bool streaming) {
  live(); // lets go of a refused source, so the sound can be created again
  assert(pimpl == nullptr);

  pimpl = SOUND::Manager().addImplementation(this);
  if (ch == nullptr) ch = &CHANNEL::Manager().master();

  if (pimpl->create(fileName, ch, loop, volume, streaming)) {
    _loop = loop;
    _volume = volume;
    SOUND::Manager().setup(pimpl);
  } else {
    // Detach before dropping our handle (issue #815): the refused impl stays
    // registered with SOUND::Manager, so if its `head` still pointed here it
    // would write `h->pimpl = nullptr` through freed storage when the manager
    // clears its list at system::close() — long after ~sound() ran and found a
    // null pimpl with nothing left to detach.
    pimpl->removeInterface();
    // Then retire it: an unpublished impl flagged OBJECT_RELEASE was never
    // reclaimed, because only the inUse pass promotes RELEASE to DELETE and
    // this impl never got there (issue #817). The manager flags it for the
    // slow-pool delete job instead.
    SOUND::Manager().releaseUnpublished(pimpl);
    pimpl = nullptr;
  }
}

void YSE::sound::create(YSE::DSP::buffer& buffer, channel* ch, bool loop, float volume) {
  live(); // lets go of a refused source, so the sound can be created again
  assert(pimpl == nullptr);

  pimpl = SOUND::Manager().addImplementation(this);
  if (ch == nullptr) ch = &CHANNEL::Manager().master();

  pimpl->create(buffer, ch, loop, volume);
  _loop = loop;
  _volume = volume;
  SOUND::Manager().setup(pimpl);
}

void YSE::sound::create(MULTICHANNELBUFFER& buffer, channel* ch, bool loop, float volume) {
  live(); // lets go of a refused source, so the sound can be created again
  assert(pimpl == nullptr);

  pimpl = SOUND::Manager().addImplementation(this);
  if (ch == nullptr) ch = &CHANNEL::Manager().master();

  pimpl->create(buffer, ch, loop, volume);
  _loop = loop;
  _volume = volume;
  SOUND::Manager().setup(pimpl);
}

void YSE::sound::create(YSE::DSP::dspSourceObject& dsp, channel* ch, float volume) {
  live(); // lets go of a refused source, so the sound can be created again
  assert(pimpl == nullptr);

  pimpl = SOUND::Manager().addImplementation(this);
  if (ch == nullptr) ch = &CHANNEL::Manager().master();
  pimpl->create(dsp, ch, volume);
  _volume = volume;
  SOUND::Manager().setup(pimpl);
}

void YSE::sound::create(YSE::patcher& patch, channel* ch, float volume) {
  live(); // lets go of a refused source, so the sound can be created again
  assert(pimpl == nullptr);

  pimpl = SOUND::Manager().addImplementation(this);
  if (ch == nullptr) ch = &CHANNEL::Manager().master();
  // create() refuses when the patcher is already owned by another sound
  // (issue #287); on refusal the impl is released and the sound stays invalid.
  if (pimpl->create(patch.pimpl, ch, volume)) {
    _volume = volume;
    SOUND::Manager().setup(pimpl);
  } else {
    // Same detach as the file overload above (issue #815). This is the path the
    // ASan report came from: the refusal branch of the impl's patcher create()
    // returns before it ever reaches a `head = nullptr` of its own, so without
    // this the orphaned impl kept a back-pointer to a sound the caller is free
    // to delete immediately.
    pimpl->removeInterface();
    // ...and the same retirement as the file overload (issue #817), so a
    // per-frame retry of an already-owned patcher doesn't park one impl per
    // attempt in the manager's list.
    SOUND::Manager().releaseUnpublished(pimpl);
    pimpl = nullptr;
  }
}

void YSE::sound::create(YSE::synth& synth, channel* ch, float volume) {
  live(); // lets go of a refused source, so the sound can be created again
  assert(pimpl == nullptr);

  // Ensure the synth has a live implementation, then attach its aggregate
  // output source through the existing dspSourceObject render path. All
  // synth-specific work (drain / allocate / mix) happens inside that source's
  // process(), which the sound already knows how to call — no new audio-thread
  // path is opened (docs/design/synth_core.md §9).
  if (!synth.isValid()) synth.create();
  // Seal the synth's voice groups: the setup pool only claims an attached
  // synth, so every addVoices() made before this call is cloned (#1177).
  synth.pimpl->markAttached();

  pimpl = SOUND::Manager().addImplementation(this);
  if (ch == nullptr) ch = &CHANNEL::Manager().master();
  // Attach as a pre-spatialized source (issue #169): the synth's aggregate now
  // produces a device-width, per-voice-panned bed which the sound plays straight
  // through without re-panning (docs/design/per_note_positioning.md §7).
  pimpl->create(synth.pimpl->getOutputSource(), ch, volume, /*preSpatialized=*/true);
  _volume = volume;
  SOUND::Manager().setup(pimpl);
}

Bool YSE::sound::isValid() {
  return live() != nullptr;
}

// Everything below this line talks to the implementation, which only exists
// between a successful create() and the destructor. A sound that was never
// created — or whose create() failed and nulled pimpl again (see the file /
// patcher overloads above), or whose source was refused while it loaded — is
// still a perfectly usable object, so every entry point guards with live()
// instead of dereferencing: mutators are no-ops that leave the cached interface
// state untouched, and implementation-backed queries return zero / false (issue
// #579). This matches the NULL-handle contract the C wrappers in
// c_api/yse_sound.cpp already publish, which could not see this second,
// un-created state behind a valid handle. The guards are on the control thread
// only — nothing here runs on the audio callback.

void YSE::sound::pos(const Pos& v) {
  if (live() == nullptr) return;
  if (_pos != v) {
    _pos = v;
    SOUND::messageObject m;
    m.ID = SOUND::POSITION;
    m.vecValue[0] = v.x;
    m.vecValue[1] = v.y;
    m.vecValue[2] = v.z;
    pimpl->sendMessage(m);
  }
}

YSE::Pos YSE::sound::pos() {
  return _pos;
}

void YSE::sound::spread(Flt value) {
  if (live() == nullptr) return;
  Clamp(value, 0.f, 1.f);
  if (_spread != value) {
    _spread = value;
    SOUND::messageObject m;
    m.ID = SOUND::SPREAD;
    m.floatValue = value;
    pimpl->sendMessage(m);
  }
}

Flt YSE::sound::spread() {
  return _spread;
}

/// @cond INTERNAL
// Documented in soundInterface.hpp. Doxygen cannot see through the UInt typedef
// to match this definition against the header's unsigned int declaration, so
// hide it.
void YSE::sound::volume(Flt value, UInt time) {
  if (live() == nullptr) return;
  Clamp(value, 0.f, 1.f);
  if (_volume != value) {
    _volume = value;
    SOUND::messageObject m;
    m.ID = SOUND::VOLUME_VALUE;
    m.floatValue = value;
    pimpl->sendMessage(m);

    if (time > 0) {
      SOUND::messageObject m2;
      m2.ID = SOUND::VOLUME_TIME;
      m2.uintValue = time;
      pimpl->sendMessage(m2);
    }
  }
}
/// @endcond

Flt YSE::sound::volume() {
  return _volume;
}

void YSE::sound::speed(Flt value) {
  if (live() == nullptr) return;
  // The playhead never comes back from an infinity or a NaN (#1561).
  if (!std::isfinite(value)) return;
  if (_speed != value) {
    _speed = value;
    SOUND::messageObject m;
    m.ID = SOUND::SPEED;
    m.floatValue = value;
    pimpl->sendMessage(m);
  }
}

Flt YSE::sound::speed() {
  return _speed;
}

void YSE::sound::size(Flt value) {
  if (live() == nullptr) return;
  if (_size != value) {
    _size = value;
    SOUND::messageObject m;
    m.ID = SOUND::SIZE;
    m.floatValue = value;
    pimpl->sendMessage(m);
  }
}

Flt YSE::sound::size() {
  return _size;
}

void YSE::sound::looping(Bool value) {
  if (live() == nullptr) return;
  if (_loop != value) {
    _loop = value;
    SOUND::messageObject m;
    m.ID = SOUND::LOOP;
    m.boolValue = value;
    pimpl->sendMessage(m);
  }
}

Bool YSE::sound::looping() {
  return _loop;
}

void YSE::sound::play() {
  if (live() == nullptr) return;
  SOUND::messageObject m;
  m.ID = SOUND::INTENT;
  m.intentValue = SI_PLAY;
  pimpl->sendMessage(m);
}

void YSE::sound::pause() {
  if (live() == nullptr) return;
  SOUND::messageObject m;
  m.ID = SOUND::INTENT;
  m.intentValue = SI_PAUSE;
  pimpl->sendMessage(m);
}

void YSE::sound::stop() {
  if (live() == nullptr) return;
  SOUND::messageObject m;
  m.ID = SOUND::INTENT;
  m.intentValue = SI_STOP;
  pimpl->sendMessage(m);
}

void YSE::sound::toggle() {
  if (live() == nullptr) return;
  SOUND::messageObject m;
  m.ID = SOUND::INTENT;
  m.intentValue = SI_TOGGLE;
  pimpl->sendMessage(m);
}

void YSE::sound::restart() {
  if (live() == nullptr) return;
  SOUND::messageObject m;
  m.ID = SOUND::INTENT;
  m.intentValue = SI_RESTART;
  pimpl->sendMessage(m);
}

Bool YSE::sound::isPlaying() {
  if (live() == nullptr) return false;
  return (pimpl->_head_status == SS_PLAYING || pimpl->_head_status == SS_PLAYING_FULL_VOLUME);
}

Bool YSE::sound::isPaused() {
  if (live() == nullptr) return false;
  return pimpl->_head_status == SS_PAUSED;
}

Bool YSE::sound::isStopped() {
  if (live() == nullptr) return false;
  return pimpl->_head_status == SS_STOPPED;
}

void YSE::sound::occlusion(Bool value) {
  if (live() == nullptr) return;
  if (_occlusion != value) {
    _occlusion = value;
    // Enrol / withdraw from the control-thread occlusion driver (issue #209).
    // The driver only runs the user callback for sounds that are registered.
    if (value) {
      registerOcclusion(this);
    } else {
      unregisterOcclusion(this);
    }
    SOUND::messageObject m;
    m.ID = SOUND::OCCLUSION;
    m.boolValue = value;
    pimpl->sendMessage(m);
  }
}

Bool YSE::sound::occlusion() {
  return _occlusion;
}

Bool YSE::sound::isStreaming() {
  if (live() == nullptr) return false;
  return pimpl->_head_streaming;
}

void YSE::sound::setDSP(YSE::DSP::dspObject* value) {
  if (live() == nullptr) return;
  if (_dsp != value) {
    _dsp = value;
    // Sets it up here, not in its first block (issue #1632). A sound that is
    // still loading does that in setup().
    pimpl->insert.attach(value);
    SOUND::messageObject m;
    m.ID = SOUND::DSP;
    m.ptrValue = value;
    pimpl->sendMessage(m);
  }
}

YSE::DSP::dspObject* YSE::sound::getDSP() {
  return _dsp;
}

void YSE::sound::time(Flt value) {
  if (live() == nullptr) return;
  // Clamping does not catch a NaN, and the reader never gets away from one (#1555).
  if (std::isnan(value)) return;
  // don't compare with local time var in this case because
  // that value is set by the implementation
  SOUND::messageObject m;
  m.ID = SOUND::TIME;
  m.floatValue = value;
  pimpl->sendMessage(m);
}

Flt YSE::sound::time() {
  if (live() == nullptr) return 0.f;
  return pimpl->_head_time;
}

UInt YSE::sound::length() {
  if (live() == nullptr) return 0;
  return pimpl->_head_length;
}

void YSE::sound::relative(Bool value) {
  if (live() == nullptr) return;
  if (_relative != value) {
    _relative = value;
    SOUND::messageObject m;
    m.ID = SOUND::RELATIVE;
    m.boolValue = value;
    pimpl->sendMessage(m);
  }
}

Bool YSE::sound::relative() {
  return _relative;
}

void YSE::sound::doppler(Bool value) {
  if (live() == nullptr) return;
  if (_doppler != value) {
    _doppler = value;
    SOUND::messageObject m;
    m.ID = SOUND::DOPPLER;
    m.boolValue = value;
    pimpl->sendMessage(m);
  }
}

Bool YSE::sound::doppler() {
  return _doppler;
}

void YSE::sound::pan2D(Bool value) {
  if (live() == nullptr) return;
  if (_pan2D != value) {
    _relative = value;
    _doppler = !value;
    _pan2D = value;
    SOUND::messageObject m;
    m.ID = SOUND::PAN2D;
    m.boolValue = value;
    pimpl->sendMessage(m);
  }
}

Bool YSE::sound::pan2D() {
  return _pan2D;
}

Bool YSE::sound::isReady() {
  if (live() != nullptr && pimpl->getStatus() == OBJECT_READY) return true;
  return false;
}

void YSE::sound::fadeAndStop(UInt time) {
  if (live() == nullptr) return;
  // The fade leaves the fader at 0. Without this, volume() would skip the value
  // the sound had before the fade as unchanged (issue #1529).
  _volume = 0.f;
  SOUND::messageObject m;
  m.ID = SOUND::FADE_AND_STOP;
  m.uintValue = time;
  pimpl->sendMessage(m);
}

void YSE::sound::moveTo(channel& target) {
  if (live() == nullptr) return;
  if (_parent != &target) {
    _parent = &target;
    SOUND::messageObject m;
    m.ID = SOUND::MOVE;
    m.ptrValue = _parent;
    pimpl->sendMessage(m);
  }
}

void YSE::SOUND::updateOcclusion() {
  // Runs on the application (control) thread, driven once per System().update().
  // This is the whole point of issue #209: the user occlusion callback must not
  // execute on the audio callback thread, where a raycast's locks / allocations
  // / blocking I/O would cause priority-inversion stalls and dropouts.
  occlusionFunc cb = System().occlusionCallback();
  if (cb == nullptr) return;

  const Flt df = INTERNAL::Settings().distanceFactor;
  // Scale the listener position exactly as listenerImplementation::update()
  // does (newPos = pos * distanceFactor), but compute it here from the atomic
  // listener position so we never read the audio thread's non-atomic newPos.
  const Pos listenerScaled = Listener().pos() * df;

  // Snapshot the registry under the lock, then invoke callbacks with the lock
  // released. A user callback that (pathologically) creates or destroys a sound
  // would otherwise re-enter the registry mutex and deadlock, or mutate the set
  // mid-iteration.
  std::vector<YSE::sound*> snapshot;
  {
    std::lock_guard<std::mutex> lock(occlusionMutex());
    snapshot.assign(occlusionSounds().begin(), occlusionSounds().end());
  }

  for (YSE::sound* s : snapshot) {
    if (s->live() == nullptr) continue; // create() not (yet) succeeded, or source refused
    Flt occ = cb(s->_pos * df, listenerScaled);
    Clamp(occ, 0.f, 1.f);
    // Only enqueue when the value changes — matches the compare-then-send
    // pattern of every other setter and keeps the SPSC queue near-empty when
    // occlusion is static.
    if (s->_occlusionValue != occ) {
      s->_occlusionValue = occ;
      SOUND::messageObject m;
      m.ID = SOUND::OCCLUSION_VALUE;
      m.floatValue = occ;
      s->pimpl->sendMessage(m);
    }
  }
}
