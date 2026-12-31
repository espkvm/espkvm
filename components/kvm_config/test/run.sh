#!/bin/sh
# Build and run the settings tests on this machine - no device needed. The
# pin-conflict rule is a set comparison over small structs, the USB budget
# plain arithmetic. The profiles run the real settings store and table over a
# fake NVS (stub/, fake_nvs.c); they need cJSON, which an ESP-IDF build of the
# firmware has fetched. Without that build they are skipped while CJSON_DIR is
# unset; once it is set, it must name a directory tools/fetch-cjson.sh filled,
# or the run fails.
set -e
here=$(dirname "$0")
out=$(mktemp -d)
cc -std=c11 -Wall -Wextra -O2 -I "$here/.." \
   "$here/test_pin_conflict.c" "$here/../pin_conflict.c" -o "$out/test_pin_conflict"
"$out/test_pin_conflict"
cc -std=c11 -Wall -Wextra -O2 -I "$here/../include" \
   "$here/test_usb_budget.c" "$here/../usb_budget.c" -o "$out/test_usb_budget"
"$out/test_usb_budget"
cc -std=c11 -Wall -Wextra -O2 -I "$here/../include" \
   "$here/test_install_via.c" "$here/../install_via_decide.c" -o "$out/test_install_via"
"$out/test_install_via"

# Set means meant: a job that names a cJSON must not skip these quietly, nor
# compile any other cJSON than the one the firmware ships.
if [ -n "${CJSON_DIR+set}" ]; then
    cjson=$CJSON_DIR
    if [ -z "$cjson" ] || ! "$here/../../../tools/fetch-cjson.sh" --check "$cjson" >/dev/null; then
        echo "profiles: CJSON_DIR='$cjson' is not the firmware's cJSON (tools/fetch-cjson.sh fetches it; unset CJSON_DIR to use a firmware build's)" >&2
        rm -rf "$out"
        exit 1
    fi
else
    cjson=$here/../../../managed_components/espressif__cjson/cJSON
fi
if [ -f "$cjson/cJSON.c" ] && [ -f "$cjson/cJSON.h" ]; then
    cc -std=gnu11 -pthread -Wall -Wextra -O2 -I "$here/stub" -I "$here/.." -I "$here/../include" \
       -I "$here/../../kvm_board/include" -I "$cjson" \
       "$here/test_profiles.c" "$here/fake_nvs.c" "$here/../kvm_settings.c" \
       "$here/../kvm_settings_table.c" "$here/../kvm_profiles.c" "$here/../profile_match.c" \
       "$here/../pin_conflict.c" "$here/../usb_budget.c" "$cjson/cJSON.c" -o "$out/test_profiles"
    "$out/test_profiles"
else
    echo "profiles: skipped, no cJSON at $cjson (build the firmware once, or set CJSON_DIR)"
fi
rm -rf "$out"
