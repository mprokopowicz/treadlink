#pragma once

// Host stand-in for FreeRTOS mutexes. Tests are single threaded, so taking a
// mutex twice (a deadlock on the device) or giving a free one aborts.
#include <assert.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"

typedef struct {
    int taken;
} stub_mutex_t;

typedef stub_mutex_t *SemaphoreHandle_t;

static inline SemaphoreHandle_t xSemaphoreCreateMutex(void)
{
    return calloc(1, sizeof(stub_mutex_t));
}

static inline BaseType_t xSemaphoreTake(SemaphoreHandle_t mutex, TickType_t wait)
{
    (void)wait;
    assert(mutex && !mutex->taken);
    mutex->taken = 1;
    return pdTRUE;
}

static inline BaseType_t xSemaphoreGive(SemaphoreHandle_t mutex)
{
    assert(mutex && mutex->taken);
    mutex->taken = 0;
    return pdTRUE;
}
