#!/bin/sh
# Build and run the VPN tests on this machine - no device needed: the order the
# VPN workers wake in, and AmneziaWG's options and datagrams.
set -e
here=$(dirname "$0")
out=$(mktemp -d)
cc -std=c11 -Wall -Wextra -O2 -I "$here/../include" -I "$here/../../kvm_config/test/stub" \
   "$here/test_vpn_wake.c" -o "$out/test_vpn_wake"
"$out/test_vpn_wake"
wg="$here/../../../third_party/microlink/components/microlink/components/wireguard_lwip/src"
# The ChaCha20 is wireguard_lwip's own, from the microlink submodule: not ours
# to hold to our warnings.
cc -std=c11 -O2 -w -c "$wg/crypto/refc/chacha20.c" -o "$out/chacha20.o"
cc -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -O2 -I "$here/../include" -I "$wg/crypto/refc" \
   "$here/test_awg.c" "$here/../kvm_awg.c" "$out/chacha20.o" -o "$out/test_awg"
"$out/test_awg"
rm -rf "$out"
