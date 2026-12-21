#!/usr/bin/env bash
# Run the recreated MIDI port cases (#1429, #1430) on RtMidi's JACK backend
# (#1433), and the case that brings ALSA's ports back while the list is on
# JACK (#1445).
#
# RtMidi uses JACK only when ALSA lists no port, so in an ordinary run those
# cases never reach it. Here a preloaded library empties ALSA's list, and the
# JACK server is a PipeWire daemon of the test's own: no devices, no D-Bus, and
# its socket in a temporary directory, so it never meets the desktop's audio
# services.
#
# Exits 77 (skipped) without PipeWire, or when yse_tests loads another libjack,
# which cannot talk to it.
#
# Usage: run_midi_on_jack.sh <yse_tests> <alsa_without_ports library>
set -euo pipefail

TESTS=$1
PRELOAD=$2

if ! command -v pipewire >/dev/null; then
    echo "skipped: no pipewire"
    exit 77
fi
# Into a variable: with pipefail, grep -q closing the pipe early could fail it.
LIBS=$(ldd "$TESTS")
JACK=$(sed -nE 's/.*libjack\.so\.0 => ([^ ]+).*/\1/p' <<<"$LIBS")
if [[ -z "$JACK" || $(readlink -f "$JACK") != *pipewire* ]]; then
    echo "skipped: libjack is '${JACK:-not linked}', not PipeWire's"
    exit 77
fi

DIR=$(mktemp -d)
DAEMON=
cleanup() {
    if [[ -n "$DAEMON" ]]; then
        kill "$DAEMON" 2>/dev/null || true
        wait "$DAEMON" 2>/dev/null || true
    fi
    rm -rf "$DIR"
}
trap cleanup EXIT

cat >"$DIR/pipewire.conf" <<'CONF'
context.properties = {
    core.daemon = true
    core.name = yse-test
    support.dbus = false
}
context.spa-libs = {
    support.* = support/libspa-support
    audio.convert.* = audioconvert/libspa-audioconvert
}
context.modules = [
    { name = libpipewire-module-protocol-native
      args = { sockets = [ { name = "yse-test" } ] } }
    { name = libpipewire-module-metadata }
    { name = libpipewire-module-spa-node-factory }
    { name = libpipewire-module-client-node }
    { name = libpipewire-module-access
      args = { access.socket = { yse-test = "unrestricted" } } }
    { name = libpipewire-module-link-factory }
]
context.objects = [
    { factory = metadata args = { metadata.name = default } }
    # What drives the graph, in place of a sound card.
    { factory = spa-node-factory
      args = { factory.name = support.node.driver
               node.name = Dummy-Driver
               node.group = pipewire.dummy
               priority.driver = 20000 } }
]
CONF

unset DBUS_SESSION_BUS_ADDRESS
export PIPEWIRE_RUNTIME_DIR=$DIR PIPEWIRE_REMOTE=yse-test
PIPEWIRE_CONFIG_DIR=$DIR pipewire -c pipewire.conf >"$DIR/pipewire.log" 2>&1 &
DAEMON=$!
for _ in $(seq 200); do
    [[ -S "$DIR/yse-test" ]] && break
    sleep 0.05
done
if [[ ! -S "$DIR/yse-test" ]]; then
    echo "error: the test's own pipewire did not start" >&2
    cat "$DIR/pipewire.log" >&2
    exit 1
fi

# Each set in a process of its own: the #1445 case needs the device list's
# first look to be its own.
STATUS=0
for CASES in '*recreated under the same name*' '*backend the list comes from*'; do
    JACK_NO_START_SERVER=1 LD_PRELOAD=$PRELOAD \
        "$TESTS" --test-case="$CASES" >>"$DIR/tests.log" 2>&1 || STATUS=$?
    if [[ $STATUS -ne 0 ]]; then break; fi
done
cat "$DIR/tests.log"
if [[ $STATUS -ne 0 ]]; then
    tail -n 20 "$DIR/pipewire.log"
    exit "$STATUS"
fi
# The cases pass without checking anything on a host they cannot use.
if grep -E 'no virtual MIDI ports|under another listing|too many MIDI inputs|not under run_midi_on_jack' \
    "$DIR/tests.log"; then
    echo "error: a case did not run on JACK" >&2
    exit 1
fi
