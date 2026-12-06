#!/usr/bin/env bash
# Fail when a shared library needs a glibc symbol version newer than the
# supported Linux baseline (#1335).
#
# The release workflow runs this on the built libyse.so before packaging.
# v3.2.0 was built on an ubuntu-latest runner that had moved to 26.04 and
# shipped needing GLIBC_2.43, so it would not load on Ubuntu 24.04 (glibc
# 2.39), the documented baseline.
#
# Usage: check_glibc_baseline.sh <library.so> [max-glibc-version]
#   max-glibc-version defaults to 2.39 (Ubuntu 24.04).
set -euo pipefail

if [[ $# -lt 1 || $# -gt 2 ]]; then
    echo "usage: $0 <library.so> [max-glibc-version]" >&2
    exit 2
fi

SO=$1
MAX=${2:-2.39}

if [[ ! -f "$SO" ]]; then
    echo "error: $SO not found" >&2
    exit 2
fi

# Every GLIBC_x.y[.z] version the library references, newest last. GLIBCXX_*
# (libstdc++) and GLIBC_PRIVATE do not match the pattern.
VERSIONS=$(objdump -T "$SO" | grep -oE '\bGLIBC_[0-9]+(\.[0-9]+)+\b' \
    | sed 's/^GLIBC_//' | sort -uV || true)

if [[ -z "$VERSIONS" ]]; then
    echo "error: no GLIBC_* symbol versions found in $SO" >&2
    exit 2
fi

NEWEST=$(tail -n1 <<<"$VERSIONS")

echo "$SO"
echo "  NEEDED:" $(readelf -d "$SO" | sed -nE 's/.*\(NEEDED\).*\[(.*)\]/\1/p')
echo "  newest glibc symbol version: GLIBC_$NEWEST (baseline: GLIBC_$MAX)"

# Versions above the baseline: everything that sorts after MAX.
TOO_NEW=$(printf '%s\n%s\n' "$VERSIONS" "$MAX" | sort -uV \
    | sed -n "/^${MAX//./\\.}\$/,\$p" | tail -n +2)

if [[ -n "$TOO_NEW" ]]; then
    echo "error: $SO needs glibc newer than $MAX:" >&2
    while read -r v; do
        echo "  GLIBC_$v:" >&2
        objdump -T "$SO" | grep -E "GLIBC_${v//./\\.}([^.0-9]|\$)" \
            | awk '{print "    " $NF}' >&2
    done <<<"$TOO_NEW"
    echo "Build on the baseline runner image (ubuntu-24.04), not ubuntu-latest." >&2
    exit 1
fi

echo "OK: within the glibc $MAX baseline"
