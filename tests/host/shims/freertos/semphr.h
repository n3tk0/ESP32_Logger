#pragma once
#include <freertos/FreeRTOS.h>
// Host shim — opaque semaphore handle type for DataPipeline.h's mutex externs.
typedef void* SemaphoreHandle_t;

// A lock that is always free: these tests run on one thread.
inline SemaphoreHandle_t xSemaphoreCreateMutex() { static int m; return &m; }
inline int xSemaphoreTake(SemaphoreHandle_t, TickType_t) { return 1; }
inline int xSemaphoreGive(SemaphoreHandle_t) { return 1; }
