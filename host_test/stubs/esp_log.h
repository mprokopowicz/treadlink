#pragma once

// Host stand-in for ESP-IDF's esp_log.h: logs nothing, but still evaluates the
// arguments and lets the compiler check them against the format string.
#include <stdio.h>

#define STUB_LOG(tag, ...) do { (void)(tag); if (0) printf(__VA_ARGS__); } while (0)

#define ESP_LOGE(tag, ...) STUB_LOG(tag, __VA_ARGS__)
#define ESP_LOGW(tag, ...) STUB_LOG(tag, __VA_ARGS__)
#define ESP_LOGI(tag, ...) STUB_LOG(tag, __VA_ARGS__)
#define ESP_LOGD(tag, ...) STUB_LOG(tag, __VA_ARGS__)
