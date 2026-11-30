#!/bin/sh
# Build and run the KVM switch command tests on this machine - no device needed.
set -e
here=$(dirname "$0")
out=$(mktemp -d)
cc -std=c11 -Wall -Wextra -O2 -I "$here/../include" \
   "$here/test_kvmsw_expand.c" "$here/../kvmsw_expand.c" -o "$out/test_kvmsw_expand"
"$out/test_kvmsw_expand"
rm -rf "$out"
