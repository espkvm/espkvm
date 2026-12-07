#!/bin/sh
# Build and run the VPN wake-order test on this machine - no device needed.
set -e
here=$(dirname "$0")
out=$(mktemp -d)
cc -std=c11 -Wall -Wextra -O2 -I "$here/../include" -I "$here/../../kvm_config/test/stub" \
   "$here/test_vpn_wake.c" -o "$out/test_vpn_wake"
"$out/test_vpn_wake"
rm -rf "$out"
