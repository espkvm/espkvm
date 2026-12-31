/*
 * Host test: how the running firmware got onto the device.
 */
#include "kvm_install_via.h"

#include <stdio.h>
#include <string.h>

static int failures;
static void check(const char *got, const char *want, const char *what)
{
    const int ok = strcmp(got, want) == 0;
    printf("%-64s %s\n", what, ok ? "ok" : "FAIL");
    if (!ok) {
        failures++;
    }
}

#define D kvm_install_via_decide

int main(void)
{
    check(D("", "", "1.0.0", "", "", false, "", false), "flash", "erased flash: no record, no id");
    check(D("", "", "1.0.0", "", "", true, "", false), "", "from a build with no record: unknown");
    check(D("1.0.0", "url", "1.0.0", "", "", true, "", false), "url", "same version: the stored answer");
    check(D("1.0.0", "usb", "1.0.0", "url", "1.0.1", true, "", false), "usb", "a mark for a version that never booted");
    check(D("0.99.4", "url", "1.0.0", "url", "1.0.0", true, "", false), "url", "downloaded by the device");
    check(D("0.99.4", "url", "1.0.0", "upload", "1.0.0", true, "", false), "upload", "a file from the console");
    check(D("1.0.0", "url", "0.99.4", "slot", "0.99.4", true, "", false), "slot", "the console switched slots");
    check(D("1.0.0", "url", "0.99.4", "url", "1.0.1", true, "", false), "usb", "a stale mark for another version");
    check(D("1.0.0", "url", "0.99.4", "", "", true, "1.0.0", false), "rollback", "the bootloader threw out the new image");
    check(D("1.0.0", "url", "0.99.4", "", "", true, "", true), "rollback", "the boot guard went back");
    check(D("1.0.0", "url", "0.99.4", "", "", true, "0.98.0", false), "usb", "an old bad image does not count");
    check(D("1.0.0", "url", "1.0.1", "", "", true, "", false), "usb", "written over USB, settings kept");

    printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}
