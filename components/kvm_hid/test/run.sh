#!/bin/sh
# Build and run the optical drive's MMC replies and the USB network's transmit retry
# on this machine - no device needed.
set -e
here=$(dirname "$0")
out=$(mktemp -d)
cc -std=c11 -Wall -Wextra -O2 -I "$here/../include" \
   "$here/test_mmc.c" "$here/../mmc.c" -o "$out/test_mmc"
"$out/test_mmc"
cc -std=c11 -Wall -Wextra -O2 "$here/test_usb_net_retry.c" -o "$out/test_usb_net_retry"
"$out/test_usb_net_retry"
rm -rf "$out"
