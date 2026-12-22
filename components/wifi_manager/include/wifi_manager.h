#pragma once

#include "esp_err.h"
#include "config_store.h"
#include <stdbool.h>

esp_err_t wifi_manager_init(void);

// Start the "TreadLink" access point. An invalid ap_pass (not 8-63 chars)
// is replaced by the default password.
esp_err_t wifi_manager_start_ap(const char *ap_pass);

// Join a network. Falls back to the access point if the SSID is empty or the
// driver rejects the settings, and adds the access point (while still retrying
// the network) if there is no IP address after 30 s.
esp_err_t wifi_manager_start_sta(const char *ssid, const char *pass, const char *ap_pass);

bool wifi_manager_is_connected(void);
esp_err_t wifi_manager_get_ip(char *buf, size_t len);
