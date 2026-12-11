/*
 * Holds core 1 still while core 0 creates the first tasks.
 *
 * Core 1 leaves the startup code into a two-instruction loop that waits for the
 * scheduler. When the linker puts the end of that loop at the end of a cache line,
 * core 0 now and then takes a store access fault while it fills the stacks of the
 * main and idle tasks, in plain internal RAM: 15 boots of 130 on a P4 v3.2, and
 * none of 130 with core 1 stopped. So some images panicked and others never did.
 * In a freshly updated slot the bootloader takes that panic for a bad image and
 * goes back to the old one.
 *
 * Core 1 has nothing to do until the scheduler runs. Linked with --wrap, see
 * CMakeLists.txt.
 */
#include "esp_cpu.h"
#include "freertos/FreeRTOS.h"
#include "sdkconfig.h"

#if !CONFIG_FREERTOS_UNICORE
void __real_esp_startup_start_app(void);
void __wrap_esp_startup_start_app(void)
{
    esp_cpu_stall(1);
    __real_esp_startup_start_app(); /* ends in xPortStartScheduler() */
}

BaseType_t __real_xPortStartScheduler(void);
BaseType_t __wrap_xPortStartScheduler(void)
{
    if (esp_cpu_get_core_id() == 0) {
        esp_cpu_unstall(1);
    }
    return __real_xPortStartScheduler();
}
#endif
