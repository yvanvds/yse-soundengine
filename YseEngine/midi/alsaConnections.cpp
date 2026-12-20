#include "headers/defines.hpp"

#if YSE_ENABLE_MIDI_DEVICE && YSE_LINUX

#include "alsaConnections.h"

#include <alsa/asoundlib.h>

#include <charconv>
#include <system_error>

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

void YSE::MIDI::alsaConnections::closer::operator()(_snd_seq* handle) const {
  snd_seq_close(handle);
}

std::set<int> YSE::MIDI::alsaConnections::sendersTo(const alsaAddress& destination) {
  std::set<int> senders;
  if (destination.client < 0 || destination.port < 0) return senders;
  if (sequencer == nullptr) {
    snd_seq_t* handle = nullptr;
    if (snd_seq_open(&handle, "default", SND_SEQ_OPEN_OUTPUT, SND_SEQ_NONBLOCK) < 0) {
      return senders;
    }
    sequencer.reset(handle);
    snd_seq_set_client_name(handle, "YSE MIDI");
  }

  snd_seq_addr_t root;
  root.client = static_cast<unsigned char>(destination.client);
  root.port = static_cast<unsigned char>(destination.port);
  snd_seq_query_subscribe_t* raw = nullptr;
  if (snd_seq_query_subscribe_malloc(&raw) < 0) return senders;
  const std::unique_ptr<snd_seq_query_subscribe_t, decltype(&snd_seq_query_subscribe_free)> query(
      raw, &snd_seq_query_subscribe_free);
  snd_seq_query_subscribe_set_root(raw, &root);
  snd_seq_query_subscribe_set_type(raw, SND_SEQ_QUERY_SUBS_WRITE);
  for (int index = 0;; ++index) {
    snd_seq_query_subscribe_set_index(raw, index);
    if (snd_seq_query_port_subscribers(sequencer.get(), raw) < 0) break;
    senders.insert(snd_seq_query_subscribe_get_addr(raw)->client);
  }
  return senders;
}

#endif
