#pragma once

// Host stand-in for FreeRTOS.h
#include <stdint.h>

typedef uint32_t TickType_t;
typedef int BaseType_t;

#define portMAX_DELAY ((TickType_t)0xffffffffu)
#define pdTRUE  1
#define pdFALSE 0
