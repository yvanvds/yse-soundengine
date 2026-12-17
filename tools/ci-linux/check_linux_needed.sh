#!/usr/bin/env bash
# Fail when a shared library needs (DT_NEEDED) a library outside the list of
# sonames that every supported Linux release provides (#1412).
#
# The release workflow runs this on the built libyse.so before packaging.
# v3.2.1 linked the distro's librtmidi and so needed librtmidi.so.6, Ubuntu
# 24.04's soname. Ubuntu 26.04 ships only librtmidi.so.7, so it would not load
# there. RtMidi is now linked statically (YSE_STATIC_RTMIDI). What remains
# dynamic is listed below. These sonames are the same on Ubuntu 24.04 and
# 26.04, and they have not changed in over a decade. A new entry needs that
# checked first: it is a package every consumer installs, and the archive
# README and release notes (docs/release-notes/linux-runtime-deps.md) name it.
#
# Usage: check_linux_needed.sh <library.so>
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

ALLOWED=(
    # glibc and the GCC runtime
    libc.so.6
    libm.so.6
    libgcc_s.so.1
    libstdc++.so.6
    ld-linux-x86-64.so.2
    # audio runtime (packages: docs/release-notes/linux-runtime-deps.md)
    libportaudio.so.2
    libsndfile.so.1
    libasound.so.2
    libjack.so.0
)

NEEDED=$(readelf -d "$SO" | sed -nE 's/.*\(NEEDED\).*\[(.*)\]/\1/p')

if [[ -z "$NEEDED" ]]; then
    echo "error: no NEEDED entries found in $SO" >&2
    exit 2
fi

echo "$SO"
echo "  NEEDED: $(paste -sd' ' <<<"$NEEDED")"

UNEXPECTED=()
while read -r lib; do
    ok=0
    for allowed in "${ALLOWED[@]}"; do
        [[ "$lib" == "$allowed" ]] && ok=1 && break
    done
    [[ $ok -eq 1 ]] || UNEXPECTED+=("$lib")
done <<<"$NEEDED"

if [[ ${#UNEXPECTED[@]} -gt 0 ]]; then
    echo "error: $SO needs libraries outside the supported set:" >&2
    printf '  %s\n' "${UNEXPECTED[@]}" >&2
    echo "A librtmidi entry means RtMidi was linked dynamically: configure with" >&2
    echo "YSE_STATIC_RTMIDI=ON (the Linux default)." >&2
    exit 1
fi

echo "OK: every NEEDED library is in the supported set"
