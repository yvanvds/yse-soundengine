#include "headers/defines.hpp"

#if YSE_ENABLE_MIDI_DEVICE && YSE_LINUX

#include "jackConnections.h"

#if YSE_MIDI_JACK

#include <jack/jack.h>

void YSE::MIDI::jackConnections::closer::operator()(_jack_client* handle) const {
  jack_client_close(handle);
}

bool YSE::MIDI::jackConnections::isReady() {
  if (client == nullptr) client.reset(jack_client_open("YSE MIDI", JackNoStartServer, nullptr));
  return client != nullptr;
}

std::set<std::string> YSE::MIDI::jackConnections::connectedTo(const std::string& port) {
  std::set<std::string> names;
  if (port.empty() || !isReady()) return names;
  const jack_port_t* const handle = jack_port_by_name(client.get(), port.c_str());
  if (handle == nullptr) return names;
  const char** const connected = jack_port_get_all_connections(client.get(), handle);
  if (connected == nullptr) return names;
  for (const char** name = connected; *name != nullptr; ++name)
    names.insert(*name);
  jack_free(static_cast<void*>(connected));
  return names;
}

#else

void YSE::MIDI::jackConnections::closer::operator()(_jack_client*) const {}

bool YSE::MIDI::jackConnections::isReady() {
  return false;
}

std::set<std::string> YSE::MIDI::jackConnections::connectedTo(const std::string&) {
  return {};
}

#endif

#endif
