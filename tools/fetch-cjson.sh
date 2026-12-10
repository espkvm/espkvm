#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
#
# Fetch cJSON for the host tests that run the settings store, without building
# the firmware. A firmware build fetches the same code as the espressif/cjson
# ESP-IDF component; REV is the upstream commit that component ships (its
# sbom_cJSON.yml), and SHA_C and SHA_H are the SHA-256 of the two files the
# tests compile, the same bytes as the component's copies. Move all three when
# dependencies.lock moves espressif/cjson.
#
#   tools/fetch-cjson.sh && tools/test.sh host
#   tools/fetch-cjson.sh some/dir         # fetch into some/dir instead (some/ must exist)
#   tools/fetch-cjson.sh --check some/dir # only check some/dir, never fetch
#
# Prints the directory, which holds cJSON.c and cJSON.h and nothing else: the
# tests put it on the include path, where any other header could stand in for a
# system one. A directory that already holds exactly those two files is reused;
# any other existing one is refused, never replaced. --check fails on a
# directory that is missing or would be refused, and fetches nothing.
set -eu
REV=b2890c8d76bbb64e710585ebc0a917196b9c67e7
SHA_C=607e756460fa0de37d20a7a9181f2de29c97bfb7ce5a0e6c2f548243836cd852
SHA_H=25b0145150d500498e4d209cec69c18c42cf818bffcc54690be3b895a2a16dee

check=
if [ "${1-}" = --check ]; then
    check=1
    shift
    if [ $# -ne 1 ]; then
        echo "usage: $0 --check DIR" >&2
        exit 2
    fi
elif [ $# -gt 1 ]; then
    echo "usage: $0 [DIR]" >&2
    exit 2
fi
unset CDPATH
here=$(cd -- "$(dirname -- "$0")/.." && pwd)
dir=${1-$here/.cjson}
if [ -z "$dir" ]; then
    echo "$0: the directory is empty" >&2
    exit 2
fi
# A trailing slash would make a symlinked target look like a directory.
while [ "${#dir}" -gt 1 ] && [ "${dir%/}" != "$dir" ]; do dir=${dir%/}; done

sha256() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum -- "$1"
    else
        shasum -a 256 -- "$1"
    fi | cut -c1-64
}
# holds_pinned DIR: DIR holds the two pinned files, as regular files, and
# nothing else.
holds_pinned() {
    # -P: list the directory the checksums and the compiler open, which a
    # logical cd through a symlink and .. would not.
    [ "$(cd -P -- "$1" && LC_ALL=C ls -A)" = "cJSON.c
cJSON.h" ] || return 1
    for f in cJSON.c cJSON.h; do
        [ -f "$1/$f" ] && [ ! -L "$1/$f" ] || return 1
    done
    [ "$(sha256 "$1/cJSON.c")" = "$SHA_C" ] && [ "$(sha256 "$1/cJSON.h")" = "$SHA_H" ]
}
refuse() {
    echo "$dir exists and does not hold just cJSON at $REV: remove it, or name another directory" >&2
    exit 1
}

if [ -e "$dir" ] || [ -L "$dir" ]; then
    if [ -d "$dir" ] && [ ! -L "$dir" ] && holds_pinned "$dir"; then
        echo "$dir"
        exit 0
    fi
    refuse
fi
if [ -n "$check" ]; then
    echo "$dir does not exist" >&2
    exit 1
fi

# Download into a private directory next to the target and rename it into
# place once both files check out, so no run ever sees, reuses or removes a
# half-written one. Any way out before that, an interrupt included, removes
# the private directory.
tmp=$(mktemp -d "$(dirname -- "$dir")/.cjson-fetch.XXXXXX")
# The second path is where the mv below puts the staging directory if another
# run published the target first.
trap 'rm -rf "$tmp" "$dir/${tmp##*/}"' EXIT
trap 'exit 1' HUP INT TERM
for f in cJSON.c cJSON.h; do
    curl -fsSL --retry 3 --retry-delay 2 --proto '=https' -o "$tmp/$f" "https://raw.githubusercontent.com/DaveGamble/cJSON/$REV/$f"
done
if ! holds_pinned "$tmp"; then
    echo "cJSON.c and cJSON.h at $REV do not match their pinned SHA-256" >&2
    exit 1
fi
# mv into a directory that another run published meanwhile would land inside
# it rather than replace it: take that copy back out and use the other run's.
mv -- "$tmp" "$dir"
nested=$dir/${tmp##*/}
if [ -e "$nested" ]; then
    rm -rf -- "$nested"
    [ -d "$dir" ] && [ ! -L "$dir" ] && holds_pinned "$dir" || refuse
fi
trap - EXIT HUP INT TERM
echo "$dir"
