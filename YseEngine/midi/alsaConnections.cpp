#include "headers/defines.hpp"

#if YSE_ENABLE_MIDI_DEVICE && YSE_LINUX

#include "alsaConnections.h"

#include <alsa/asoundlib.h>

#include <algorithm>
#include <charconv>
#include <iterator>
#include <system_error>
#include <vector>

YSE::MIDI::alsaAddress YSE::MIDI::ParseAlsaAddress(const std::string& listedName) {
  const std::size_t space = listedName.rfind(' ');
  if (space == std::string::npos) return {};
  const char* const end = listedName.data() + listedName.size();
  alsaAddress address;
  const auto client = std::from_chars(listedName.data() + space + 1, end, address.client);
  if (client.ec != std::errc() || client.ptr == end || *client.ptr != ':') return {};
  const auto port = std::from_chars(client.ptr + 1, end, address.port);
  if (port.ec != std::errc() || port.ptr != end) return {};
  return address;
}

int YSE::MIDI::AddedClient(const std::set<int>& before, const std::set<int>& after) {
  std::vector<int> added;
  std::set_difference(after.begin(), after.end(), before.begin(), before.end(),
                      std::back_inserter(added));
  return added.size() == 1 ? added.front() : -1;
}

void YSE::MIDI::alsaConnections::closer::operator()(_snd_seq* handle) const {
  snd_seq_close(handle);
}

std::set<int> YSE::MIDI::alsaConnections::sendersTo(const alsaAddress& destination) {
  return connectedTo(destination, SND_SEQ_QUERY_SUBS_WRITE);
}

std::set<int> YSE::MIDI::alsaConnections::receiversOf(const alsaAddress& source) {
  return connectedTo(source, SND_SEQ_QUERY_SUBS_READ);
}

std::set<int> YSE::MIDI::alsaConnections::connectedTo(const alsaAddress& address, int type) {
  std::set<int> clients;
  if (address.client < 0 || address.port < 0) return clients;
  if (sequencer == nullptr) {
    snd_seq_t* handle = nullptr;
    if (snd_seq_open(&handle, "default", SND_SEQ_OPEN_OUTPUT, SND_SEQ_NONBLOCK) < 0) {
      return clients;
    }
    sequencer.reset(handle);
    snd_seq_set_client_name(handle, "YSE MIDI");
  }

  snd_seq_addr_t root;
  root.client = static_cast<unsigned char>(address.client);
  root.port = static_cast<unsigned char>(address.port);
  snd_seq_query_subscribe_t* raw = nullptr;
  if (snd_seq_query_subscribe_malloc(&raw) < 0) return clients;
  const std::unique_ptr<snd_seq_query_subscribe_t, decltype(&snd_seq_query_subscribe_free)> query(
      raw, &snd_seq_query_subscribe_free);
  snd_seq_query_subscribe_set_root(raw, &root);
  snd_seq_query_subscribe_set_type(raw, static_cast<snd_seq_query_subs_type_t>(type));
  for (int index = 0;; ++index) {
    snd_seq_query_subscribe_set_index(raw, index);
    if (snd_seq_query_port_subscribers(sequencer.get(), raw) < 0) break;
    clients.insert(snd_seq_query_subscribe_get_addr(raw)->client);
  }
  return clients;
}

#endif
