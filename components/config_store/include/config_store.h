#pragma once

#include "esp_err.h"
#include <stdint.h>
#include <stdbool.h>

#define CONFIG_AP_PASS_DEFAULT "treadlink"

typedef struct {
    char treadmill_addr[18];    // "AA:BB:CC:DD:EE:FF"
    uint8_t treadmill_addr_type;
    char treadmill_name[32];
    bool auto_connect;
    float cadence_factor;       // speed-to-cadence multiplier
    float cadence_offset;       // cadence base offset
    bool speed_is_mph;          // web UI display unit only
    uint8_t wifi_mode;          // 0=AP, 1=STA
    char wifi_ssid[33];
    char wifi_pass[65];
    bool treadmill_sends_mph;   // quirk: treadmill reports and accepts mph
    bool cadence_per_foot;      // send one-foot cadence to the watch
    char ap_pass[65];           // TreadLink AP password, 8-63 chars
    char web_pin[17];           // web UI PIN, empty = none
} treadlink_config_t;

esp_err_t config_store_init(void);
esp_err_t config_store_load(treadlink_config_t *config);
esp_err_t config_store_save(const treadlink_config_t *config);
void config_store_defaults(treadlink_config_t *config);
