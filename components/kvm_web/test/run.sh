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

cfg=$here/../../kvm_config
cjson=${CJSON_DIR:-$here/../../../managed_components/espressif__cjson/cJSON}
if [ -f "$cjson/cJSON.c" ]; then
    cc -std=gnu11 -Wall -Wextra -O2 -I "$cfg/test/stub" -I "$here/.." -I "$cfg" \
       -I "$cfg/include" -I "$here/../../kvm_board/include" -I "$cjson" \
       "$here/test_net_snap.c" "$here/../net_snap.c" "$cfg/test/fake_nvs.c" "$cfg/kvm_settings.c" \
       "$cfg/kvm_settings_table.c" "$cfg/kvm_profiles.c" "$cfg/profile_match.c" \
       "$cfg/pin_conflict.c" "$cfg/usb_budget.c" "$cjson/cJSON.c" -o "$out/test_net_snap"
    "$out/test_net_snap"
else
    echo "net_snap: skipped, no cJSON at $cjson (build the firmware once, or set CJSON_DIR)"
fi
rm -rf "$out"
