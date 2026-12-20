// Preloaded by run_midi_on_jack.sh (issue #1433). The ALSA sequencer still
// opens but lists no client, which is when RtMidi moves on to JACK.

#include <cerrno>

extern "C" int snd_seq_query_next_client(void*, void*) {
  return -ENOENT;
}
