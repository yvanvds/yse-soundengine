// Preloaded by run_midi_on_jack.sh (issue #1433). The ALSA sequencer still
// opens but lists no client, which is when RtMidi moves on to JACK.
//
// yse_alsa_list_clients(1) lets ALSA list its clients again, as when a first
// MIDI device turns up there while the process runs (issue #1445). A test
// finds the switch with dlsym, so it can tell whether this library is loaded.
//
// Built only on Linux (Tests/CMakeLists.txt), but the mingw syntax check
// compiles every TU in compile_commands.json, so the file guards itself.

#if defined(__linux__)

#include <dlfcn.h>

#include <atomic>
#include <cerrno>

namespace {
  std::atomic<bool> listClients{false};
}

extern "C" void yse_alsa_list_clients(int on) {
  listClients.store(on != 0);
}

extern "C" int snd_seq_query_next_client(void* seq, void* info) {
  if (!listClients.load()) return -ENOENT;
  using next = int (*)(void*, void*);
  static const auto real = reinterpret_cast<next>(dlsym(RTLD_NEXT, "snd_seq_query_next_client"));
  return real == nullptr ? -ENOENT : real(seq, info);
}

#endif // __linux__
