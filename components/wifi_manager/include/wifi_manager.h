#pragma once

#include "esp_err.h"
#include "config_store.h"
#include <stdbool.h>
#include <stdint.h>

// A snapshot for the status view. Fields that do not apply are zero or "".
typedef struct {
    bool station;           // set up to join a network
    bool connected;         // joined, with an IP address
    char hostname[33];
    uint8_t mac[6];         // station interface
    char ssid[33];          // the joined network
    uint8_t bssid[6];       // the access point in use
    int8_t rssi;            // dBm
    uint8_t channel;
    const char *security;
    const char *standard;   // as negotiated with the access point
    char ip[16], netmask[16], gateway[16], dns[16];
    bool hotspot;           // our own access point is running
    uint8_t hotspot_mac[6];
    uint8_t hotspot_channel;
    uint8_t hotspot_clients;
    char hotspot_ip[16];
} wifi_manager_info_t;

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
void wifi_manager_get_info(wifi_manager_info_t *info);
