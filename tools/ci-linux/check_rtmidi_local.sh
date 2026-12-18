#!/usr/bin/env bash
# Fail when a shared library's dynamic symbol table holds an RtMidi symbol
# (#1420).
#
# libyse.so links RtMidi statically (YSE_STATIC_RTMIDI, #1412), and RtMidi's
# symbols have to stay local to it. RtMidi.h marks its classes
# visibility("default"), so an exported copy of one of its inline members binds
# at load time: a module earlier in the lookup order that exports the same
# member, compiled against another RtMidi.h, takes libyse's calls over.
# --exclude-libs keeps the yse_rtmidi archive's own symbols local, and
# cmake/YseRtMidiLocal.map the inline members and typeinfo the compiler emits
# into YSE's own objects. Undefined RtMidi symbols fail too: with RtMidi linked
# in, libyse needs none from elsewhere.
#
# ctest runs this on the built libyse.so (yse_rtmidi_local), and the release
# workflow on the release build.
#
# Usage: check_rtmidi_local.sh <library.so>
set -euo pipefail

if [[ $# -ne 1 ]]; then
    echo "usage: $0 <library.so>" >&2
    exit 2
fi

SO=$1

if [[ ! -f "$SO" ]]; then
    echo "error: $SO not found" >&2
    exit 2
fi

SYMS=$(nm -D --demangle "$SO")

if [[ -z "$SYMS" ]]; then
    echo "error: no dynamic symbols found in $SO" >&2
    exit 2
fi

# The classes RtMidi.h declares. YSE's own names spell it rtMidi, lower case.
LEAKED=$(grep -E 'RtMidi|\bMidi(In|Out)?Api\b' <<<"$SYMS" || true)

echo "$SO"
echo "  dynamic symbols: $(wc -l <<<"$SYMS")"

if [[ -n "$LEAKED" ]]; then
    echo "error: $SO has RtMidi symbols in its dynamic symbol table:" >&2
    sed 's/^/  /' <<<"$LEAKED" >&2
    echo "A defined one is not covered by cmake/YseRtMidiLocal.map, an" >&2
    echo "undefined one means RtMidi was not linked in statically, and a YSE" >&2
    echo "symbol here means YSE's own API names an RtMidi type." >&2
    exit 1
fi

echo "OK: no RtMidi symbol in the dynamic symbol table"
