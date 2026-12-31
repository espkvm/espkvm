#!/bin/sh
# One-time passwords against the RFC's own vectors, release tags compared, when the
# network guard counts the device as on a network, the URL media task's selections
# (url_media.c over a fake HTTP client and media layer), and the guard's USB network
# hold across a rollback (over the real settings store, as kvm_config's tests run
# it), on this machine.
set -e
here=$(dirname "$0")
out=$(mktemp -d)
cc -std=c11 -Wall -Wextra -O2 -I "$here/.." "$here/test_totp.c" "$here/../totp.c" -o "$out/test_totp"
"$out/test_totp"
cc -std=c11 -Wall -Wextra -O2 -I "$here/.." "$here/test_fw_version.c" "$here/../fw_version.c" -o "$out/test_fw_version"
"$out/test_fw_version"
cc -std=c11 -Wall -Wextra -O2 -I "$here/.." "$here/test_net_health.c" -o "$out/test_net_health"
"$out/test_net_health"
cc -std=gnu11 -pthread -Wall -Wextra -O2 -I "$here/url_stub" -I "$here/.." -I "$here/../include" \
   -I "$here/../../kvm_media/include" "$here/test_url_media.c" "$here/../url_media.c" -o "$out/test_url_media"
"$out/test_url_media"

# The release signature check needs libsodium: the firmware's copy, built here in
# the parts it uses (a few seconds). Skipped without a firmware build, as cJSON is.
sodium=$here/../../../managed_components/espressif__libsodium
if [ -f "$sodium/libsodium/src/libsodium/include/sodium.h" ]; then
    src=$sodium/libsodium/src/libsodium
    mkdir -p "$out/sodium/sodium"
    cp "$sodium/port_include/sodium/version.h" "$out/sodium/sodium/"
    for f in $(find "$src/crypto_sign/crypto_sign.c" "$src/crypto_sign/ed25519" "$src/crypto_core/ed25519/ref10" "$src/crypto_generichash" \
               "$src/crypto_hash/sha512" "$src/crypto_verify" "$src/sodium" -name '*.c' | grep -v -e /sse -e avx -e /version.c -e /core.c -e /obsolete.c); do
        cc -c -O1 -w -DCONFIGURED -DNATIVE_LITTLE_ENDIAN -I "$out/sodium" -I "$src/include" \
           -I "$src/include/sodium" "$f" -o "$out/sodium/$(echo "$f" | tr / _).o"
    done
    cc -std=c11 -Wall -Wextra -O2 -I "$here/.." -I "$out/sodium" -I "$src/include" "$here/test_fw_sig.c" \
       "$here/../fw_sig.c" "$here/../fw_version.c" "$out"/sodium/*.o -o "$out/test_fw_sig"
    (cd "$here/../../.." && "$out/test_fw_sig" components/kvm_web/test/fw_sig minisign.pub)
else
    echo "fw_sig: skipped, no libsodium at $sodium (build the firmware once)"
fi

cfg=$here/../../kvm_config
# Set means meant: a job that names a cJSON must not skip these quietly, nor
# compile any other cJSON than the one the firmware ships.
if [ -n "${CJSON_DIR+set}" ]; then
    cjson=$CJSON_DIR
    if [ -z "$cjson" ] || ! "$here/../../../tools/fetch-cjson.sh" --check "$cjson" >/dev/null; then
        echo "net_snap: CJSON_DIR='$cjson' is not the firmware's cJSON (tools/fetch-cjson.sh fetches it; unset CJSON_DIR to use a firmware build's)" >&2
        rm -rf "$out"
        exit 1
    fi
else
    cjson=$here/../../../managed_components/espressif__cjson/cJSON
fi
if [ -f "$cjson/cJSON.c" ] && [ -f "$cjson/cJSON.h" ]; then
    cc -std=gnu11 -Wall -Wextra -O2 -I "$cfg/test/stub" -I "$here/.." -I "$cfg" \
       -I "$cfg/include" -I "$here/../../kvm_board/include" -I "$cjson" \
       "$here/test_net_snap.c" "$here/../net_snap.c" "$cfg/test/fake_nvs.c" "$cfg/kvm_settings.c" \
       "$cfg/kvm_settings_table.c" "$cfg/kvm_profiles.c" "$cfg/profile_match.c" \
       "$cfg/pin_conflict.c" "$cfg/usb_budget.c" "$cjson/cJSON.c" -o "$out/test_net_snap"
    "$out/test_net_snap"
    cc -std=c11 -Wall -Wextra -O2 -I "$here/.." -I "$cjson" "$here/test_mcp_rpc.c" "$here/../mcp_rpc.c" \
       "$cjson/cJSON.c" -o "$out/test_mcp_rpc"
    "$out/test_mcp_rpc"
else
    echo "net_snap: skipped, no cJSON at $cjson (build the firmware once, or set CJSON_DIR)"
fi
rm -rf "$out"
