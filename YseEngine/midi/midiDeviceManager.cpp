#include "headers/defines.hpp"

#if YSE_ENABLE_MIDI_DEVICE

#include "midiDeviceManager.h"
#include "device.hpp"
#include "midiOutSender.h"
#include "internalHeaders.h"

#include <algorithm>
#include <chrono>
#include <iterator>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

YSE::MIDI::deviceManager& YSE::MIDI::DeviceManager() {
  // Never destroyed, so a midiOut or a clip transport freed during static
  // destruction can still give its port back (issue #1580). The ports close at
  // exit all the same, once the sender has sent what is queued for them.
  static deviceManager* const instance =
      new deviceManager(); // NOLINT(cppcoreguidelines-owning-memory): leaked on purpose
  struct closeAtExit {
    ~closeAtExit() {
      // Implicitly noexcept, and both take locks.
      try {
        OutSender().finish();
        instance->shutdown();
      } catch (...) {
        INTERNAL::EmitNoThrow(E_ERROR, "MIDI ports: closing at exit swallowed exception");
      }
    }
  };
  static const closeAtExit close;
  return *instance;
}

// simple conversion pipe between RtMidi and our log system
void YSE::MIDI::GenerateMidiError(const RtMidiError& error) {
  switch (error.getType()) {
  case RtMidiError::Type::WARNING: {
    INTERNAL::LogImpl().emit(E_MIDI_WARNING, error.getMessage());
    break;
  }
  case RtMidiError::Type::DEBUG_WARNING: {
    INTERNAL::LogImpl().emit(E_MIDI_DEBUG_WARNING, error.getMessage());
    break;
  }
  case RtMidiError::Type::UNSPECIFIED: {
    INTERNAL::LogImpl().emit(E_MIDI_UNSPECIFIED, error.getMessage());
    break;
  }
  case RtMidiError::Type::NO_DEVICES_FOUND: {
    INTERNAL::LogImpl().emit(E_MIDI_NO_DEVICES_FOUND, error.getMessage());
    break;
  }
  case RtMidiError::Type::INVALID_DEVICE: {
    INTERNAL::LogImpl().emit(E_MIDI_INVALID_DEVICE, error.getMessage());
    break;
  }
  case RtMidiError::Type::MEMORY_ERROR: {
    INTERNAL::LogImpl().emit(E_MIDI_MEMORY_ERROR, error.getMessage());
    break;
  }
  case RtMidiError::Type::INVALID_PARAMETER: {
    INTERNAL::LogImpl().emit(E_MIDI_INVALID_PARAMETER, error.getMessage());
    break;
  }
  case RtMidiError::Type::INVALID_USE: {
    INTERNAL::LogImpl().emit(E_MIDI_INVALID_USE, error.getMessage());
    break;
  }
  case RtMidiError::Type::DRIVER_ERROR: {
    INTERNAL::LogImpl().emit(E_MIDI_DRIVER_ERROR, error.getMessage());
    break;
  }
  case RtMidiError::Type::SYSTEM_ERROR: {
    INTERNAL::LogImpl().emit(E_MIDI_SYSTEM_ERROR, error.getMessage());
    break;
  }
  case RtMidiError::Type::THREAD_ERROR: {
    INTERNAL::LogImpl().emit(E_MIDI_THREAD_ERROR, error.getMessage());
    break;
  }
  }
}

YSE::MIDI::deviceManager::deviceManager() {
  // Made before the guard in DeviceManager(), so destroyed after it: a send that
  // fails while the ports close at exit is still logged.
  (void)INTERNAL::LogImpl();
}

YSE::MIDI::deviceManager::~deviceManager() {
  try {
    shutdown();
  } catch (...) {
    INTERNAL::EmitNoThrow(E_ERROR, "MIDI::deviceManager destructor swallowed exception");
  }
}

void YSE::MIDI::deviceManager::shutdown() {
  const std::scoped_lock lock(mutex_);
  // First, so a midiOut asked meanwhile no longer touches its port.
  down.store(true, std::memory_order_release);
  for (const auto& [id, entry] : midiOutPorts) {
    entry.port->closePort();
  }
  midiOutPorts.clear();
  midiIn.reset();
  midiOut.reset();
  initialized = false;
#if YSE_LINUX
  alsa = {};
  jack = {};
#endif
}

unsigned int YSE::MIDI::deviceManager::getNumMidiInDevices() {
  const std::scoped_lock lock(mutex_);
  if (isPrepared()) {
    return midiIn->getPortCount();
  }
  return 0;
}

unsigned int YSE::MIDI::deviceManager::getNumMidiOutDevices() {
  const std::scoped_lock lock(mutex_);
  if (isPrepared()) {
    return midiOut->getPortCount();
  }
  return 0;
}

// The name getters answer "" when the backend never came up (issue #585). The
// old literal "Invalid Call" was a sentinel only in this file's own head: at the
// C boundary yse_system_midi_in_device_name() copies it out verbatim, so a
// binding enumerating ports on a host without a MIDI backend — headless Linux
// has no ALSA sequencer, so MidiInAlsa::initialize fails — was handed a
// twelve-character "device". An empty name is the answer the rest of the surface
// already gives: getNumMidi*Devices() returns 0 on this same not-prepared path,
// and with a live backend an out-of-range ID yields "" from RtMidi's getPortName.
const std::string YSE::MIDI::deviceManager::getMidiInDeviceName(unsigned int ID) {
  const std::scoped_lock lock(mutex_);
  if (isPrepared()) {
    return midiIn->getPortName(ID);
  }
  return "";
}

const std::string YSE::MIDI::deviceManager::getMidiOutDeviceName(unsigned int ID) {
  const std::scoped_lock lock(mutex_);
  if (isPrepared()) {
    return midiOut->getPortName(ID);
  }
  return "";
}

std::string YSE::MIDI::deviceManager::listedMidiIn(unsigned int ID) {
  // The count first: RtMidi prints a warning when asked for a port that is not
  // there.
  return isPrepared() && ID < midiIn->getPortCount() ? midiIn->getPortName(ID) : "";
}

#if YSE_LINUX
std::set<std::string>
YSE::MIDI::deviceManager::connectionsOf(RtMidi::Api api, const std::string& name, direction way) {
  if (api == RtMidi::UNIX_JACK) return jack.connectedTo(name);
  std::set<std::string> clients;
  if (api != RtMidi::LINUX_ALSA) return clients;
  const alsaAddress address = ParseAlsaAddress(name);
  for (const int client :
       way == direction::OUT ? alsa.sendersTo(address) : alsa.receiversOf(address))
    clients.insert(std::to_string(client));
  return clients;
}

std::string YSE::MIDI::deviceManager::addedConnection(RtMidi::Api api, const std::string& name,
                                                      direction way,
                                                      const std::set<std::string>& before) {
  // PipeWire's JACK tells each client about a new connection separately, so
  // `jack` can hear of it a moment after RtMidi's client made it. ALSA and
  // JACK2 answer with it at once.
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
  for (;;) {
    const std::set<std::string> after = connectionsOf(api, name, way);
    std::vector<std::string> added;
    std::set_difference(after.begin(), after.end(), before.begin(), before.end(),
                        std::back_inserter(added));
    if (added.size() == 1) return added.front();
    if (!added.empty() || api != RtMidi::UNIX_JACK || name.empty() || !jack.isReady() ||
        std::chrono::steady_clock::now() >= deadline) {
      return "";
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
}
#endif

YSE::MIDI::inSource YSE::MIDI::deviceManager::openMidiInPort(YSE::midiIn& device, unsigned int ID) {
  const std::scoped_lock lock(mutex_);
  inSource source;
  source.name = listedMidiIn(ID);
  // Asked before opening rather than instead of checking the result: RtMidi
  // reports "no MIDI input sources found" by printing to stderr from inside
  // openPort, once per attempt, which on a machine with no hardware turns every
  // subscription into console noise nothing can filter.
  if (!isPrepared() || ID >= midiIn->getPortCount()) return source;
  const RtMidi::Api api = midiIn->getCurrentApi();
  source.api = api;
#if YSE_LINUX
  const std::set<std::string> before = connectionsOf(api, source.name, direction::IN);
#endif
  device.open(ID, api);
#if YSE_LINUX
  if (device.isOpen()) {
    source.connection = addedConnection(api, source.name, direction::IN, before);
  }
#endif
  return source;
}

bool YSE::MIDI::deviceManager::isMidiInPort(unsigned int ID, const inSource& source) {
  const std::scoped_lock lock(mutex_);
  if (listedMidiIn(ID) != source.name) return false;
  if (source.name.empty()) return true;
  // Listed now by another backend, under a name that happens to match.
  if (source.api != midiIn->getCurrentApi()) return false;
#if YSE_LINUX
  return connectionsOf(source.api, source.name, direction::IN).count(source.connection) != 0;
#else
  return true;
#endif
}

RtMidiOut* YSE::MIDI::deviceManager::acquireMidiOutPort(unsigned int ID) {
  const std::scoped_lock lock(mutex_);
  if (isShutDown()) return nullptr;
  try {
    // An index only says where a port is listed now: it names another one as
    // soon as a port before it goes away (issue #1425). So an open port is
    // shared only while its index still carries the name it was opened under,
    // and only while it is still connected (issue #1429).
    const bool prepared = isPrepared();
    const std::string name = prepared ? midiOut->getPortName(ID) : "";
    // The listing backend, which the port is opened on too (issue #1445).
    const RtMidi::Api api = prepared ? midiOut->getCurrentApi() : RtMidi::UNSPECIFIED;
    const auto [first, last] = midiOutPorts.equal_range(ID);
    for (auto it = first; it != last; ++it) {
      if (name.empty() || it->second.name != name || it->second.port->getCurrentApi() != api ||
          !isConnected(it->second)) {
        continue;
      }
      // Possibly one released and still waiting for the sender to close it:
      // taking a reference keeps it open, and the close request it already made
      // no longer finds zero references when it comes due.
      it->second.references++;
      return it->second.port.get();
    }

    outPort entry;
    entry.port = std::make_unique<RtMidiOut>(api);
    entry.references = 1;
    entry.name = name;
#if YSE_LINUX
    const std::set<std::string> before = connectionsOf(api, name, direction::OUT);
#endif
    entry.port->openPort(ID);
#if YSE_LINUX
    // Another process connecting at the same moment leaves it undecided (""):
    // the port works, but is not shared.
    entry.connection = addedConnection(api, name, direction::OUT, before);
#endif
    auto iter = midiOutPorts.emplace(ID, std::move(entry));
    return iter->second.port.get();
  } catch (RtMidiError& error) {
    MIDI::GenerateMidiError(error);
    return nullptr;
  }
}

bool YSE::MIDI::ApiHasVirtualPorts(RtMidi::Api api) {
  return api == RtMidi::LINUX_ALSA || api == RtMidi::UNIX_JACK || api == RtMidi::MACOSX_CORE;
}

RtMidiOut* YSE::MIDI::deviceManager::acquireVirtualMidiOutPort(const std::string& name,
                                                               M_VIRTUAL_PORT& result) {
  result = VP_FAILED;
  if (isShutDown()) return nullptr;
  // On the backend this process lists (issue #1445), so it finds its own port.
  const RtMidi::Api api = backend();
  std::unique_ptr<RtMidiOut> port;
  try {
    // The client takes the port's name too, so the port is listed as
    // "<name>:<name> ..." on ALSA rather than under RtMidi's default client.
    port = std::make_unique<RtMidiOut>(api, name);
  } catch (RtMidiError& error) {
    MIDI::GenerateMidiError(error);
    return nullptr;
  }
  // Windows MM only warns that it has no virtual ports, so ask the backend
  // rather than wait for an error that never comes.
  if (!ApiHasVirtualPorts(port->getCurrentApi())) {
    result = VP_UNSUPPORTED;
    return nullptr;
  }
  try {
    port->openVirtualPort(name);
  } catch (RtMidiError& error) {
    MIDI::GenerateMidiError(error);
    return nullptr;
  }

  const std::scoped_lock lock(mutex_);
  // Again under the lock: nothing would close a port added after shutdown().
  if (isShutDown()) return nullptr;
  outPort entry;
  entry.port = std::move(port);
  entry.references = 1;
  auto iter = midiOutPorts.emplace(nextVirtualKey--, std::move(entry));
  result = VP_OPENED;
  return iter->second.port.get();
}

bool YSE::MIDI::deviceManager::isConnected(const outPort& entry) {
#if YSE_LINUX
  return connectionsOf(entry.port->getCurrentApi(), entry.name, direction::OUT)
             .count(entry.connection) != 0;
#else
  (void)entry;
  return true;
#endif
}

YSE::MIDI::deviceManager::outPortMap::iterator
YSE::MIDI::deviceManager::findOutPort(RtMidiOut* port) {
  // A linear walk: one entry per open device, and never on the audio thread.
  for (auto it = midiOutPorts.begin(); it != midiOutPorts.end(); ++it) {
    if (it->second.port.get() == port) return it;
  }
  return midiOutPorts.end();
}

void YSE::MIDI::deviceManager::retainMidiOutPort(RtMidiOut* port) {
  if (port == nullptr) return;
  const std::scoped_lock lock(mutex_);
  if (auto it = findOutPort(port); it != midiOutPorts.end()) it->second.references++;
}

void YSE::MIDI::deviceManager::releaseMidiOutPort(RtMidiOut* port) {
  if (port == nullptr) return;
  std::uint64_t generation = 0;
  {
    const std::scoped_lock lock(mutex_);
    auto it = findOutPort(port);
    if (it == midiOutPorts.end() || it->second.references == 0) return;
    if (--it->second.references > 0) return;
    generation = ++nextCloseGeneration;
    it->second.closeGeneration = generation;
  }
  // Outside `mutex_`: the sender may close inline (when its worker is not
  // running), which calls straight back into finishMidiOutPortClose.
  OutSender().requestClose(port, generation);
}

void YSE::MIDI::deviceManager::finishMidiOutPortClose(RtMidiOut* port, std::uint64_t generation) {
  const std::scoped_lock lock(mutex_);
  auto it = findOutPort(port);
  if (it == midiOutPorts.end()) return;
  // Acquired again since this close was asked for (and perhaps released again,
  // which made a newer request that carries a newer generation).
  if (it->second.references != 0 || it->second.closeGeneration != generation) return;
  // Destroying the RtMidiOut is what gives the device back: closePort alone
  // leaves the backend's client (the ALSA sequencer client, for one) in place.
  it->second.port->closePort();
  midiOutPorts.erase(it);
}

std::size_t YSE::MIDI::deviceManager::openMidiOutPortCount() {
  const std::scoped_lock lock(mutex_);
  return midiOutPorts.size();
}

unsigned int YSE::MIDI::deviceManager::midiOutPortReferences(RtMidiOut* port) {
  const std::scoped_lock lock(mutex_);
  auto it = findOutPort(port);
  return it == midiOutPorts.end() ? 0 : it->second.references;
}

bool YSE::MIDI::deviceManager::isPrepared() {
  if (isShutDown()) return false;
  // The input list first: it is the one with a port on nearly every machine
  // (ALSA's Midi Through), so the output list is seldom asked as well.
  if (initialized && (midiIn->getPortCount() != 0 || midiOut->getPortCount() != 0)) return true;
  return chooseBackend();
}

bool YSE::MIDI::deviceManager::chooseBackend() {
  const RtMidi::Api current = initialized ? midiIn->getCurrentApi() : RtMidi::UNSPECIFIED;
  std::vector<RtMidi::Api> apis;
  RtMidi::getCompiledApi(apis);
  std::unique_ptr<RtMidiIn> in;
  std::unique_ptr<RtMidiOut> out;
  for (const RtMidi::Api api : apis) {
    // Known to list nothing: building it again would only open another client.
    if (api == current) continue;
    std::unique_ptr<RtMidiIn> probeIn;
    std::unique_ptr<RtMidiOut> probeOut;
    // A backend that fails to come up ends the search, as it ends RtMidi's own:
    // headless Linux has no ALSA sequencer, and there was never a JACK
    // fallback for that.
    try {
      probeIn = std::make_unique<RtMidiIn>(api);
      probeOut = std::make_unique<RtMidiOut>(api);
    } catch (RtMidiError& error) {
      GenerateMidiError(error);
      const RtMidiError::Type type = error.getType();
      if (type != RtMidiError::Type::WARNING && type != RtMidiError::Type::DEBUG_WARNING) {
        return initialized;
      }
      continue;
    }
    const bool listed = probeIn->getPortCount() != 0 || probeOut->getPortCount() != 0;
    if (listed || !initialized) {
      in = std::move(probeIn);
      out = std::move(probeOut);
    }
    if (listed) break;
  }
  if (in && out) {
    midiIn = std::move(in);
    midiOut = std::move(out);
    initialized = true;
  }
  return initialized;
}

RtMidi::Api YSE::MIDI::deviceManager::backend() {
  const std::scoped_lock lock(mutex_);
  return isPrepared() ? midiIn->getCurrentApi() : RtMidi::UNSPECIFIED;
}

#endif