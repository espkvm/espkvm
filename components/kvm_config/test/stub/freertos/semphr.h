#pragma once
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
/* Real mutexes, so the tests can race two tasks over the settings. A test may
 * define these to see a task wait for a mutex, or let go of one. */
__attribute__((weak)) void stub_mutex_contended(void) {}
__attribute__((weak)) void stub_mutex_given(void) {}
typedef pthread_mutex_t *SemaphoreHandle_t;
static inline SemaphoreHandle_t xSemaphoreCreateMutex(void)
{
    pthread_mutex_t *m = malloc(sizeof(*m));
    if (m) {
        pthread_mutex_init(m, NULL);
    }
    return m;
}
static inline int xSemaphoreTake(SemaphoreHandle_t h, uint32_t t)
{
    (void)t;
    if (pthread_mutex_trylock(h) == EBUSY) {
        stub_mutex_contended();
        return pthread_mutex_lock(h) == 0;
    }
    return 1;
}
static inline int xSemaphoreGive(SemaphoreHandle_t h)
{
    const int ok = pthread_mutex_unlock(h) == 0;
    stub_mutex_given();
    return ok;
}
