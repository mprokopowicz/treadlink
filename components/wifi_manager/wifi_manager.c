#include "wifi_manager.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_timer.h"
#include "esp_log.h"
#include <string.h>

static const char *TAG = "wifi_mgr";

// Station mode timing
#define STA_FALLBACK_MS          30000  // no IP for this long: start the AP too
#define STA_RETRY_INITIAL_MS     1000
#define STA_RETRY_MAX_MS         5000   // before the fallback AP is up
#define STA_RETRY_AP_INITIAL_MS  10000
#define STA_RETRY_AP_MAX_MS      60000
#define STA_RETRY_MAX_DEFERRALS  5      // retries skipped while the AP is in use

// Timer callbacks only post events, so all state changes happen in the event task
ESP_EVENT_DEFINE_BASE(WIFI_MGR_EVENT);
enum { WIFI_MGR_EVENT_RETRY, WIFI_MGR_EVENT_FALLBACK };

static esp_netif_t *s_netif_ap;
static esp_netif_t *s_netif_sta;
static bool s_sta_connected;
static bool s_sta_mode;       // joining a network is configured
static bool s_ap_fallback;    // AP running next to the station
static uint32_t s_retry_ms;
static uint8_t s_retry_deferrals;
static char s_ap_pass[64];
static esp_timer_handle_t s_retry_timer;
static esp_timer_handle_t s_fallback_timer;

static void set_ap_pass(const char *ap_pass)
{
    size_t len = ap_pass ? strlen(ap_pass) : 0;
    if (len < 8 || len > 63) {
        ap_pass = CONFIG_AP_PASS_DEFAULT;
    }
    strlcpy(s_ap_pass, ap_pass, sizeof(s_ap_pass));
}

// The mode must already include the AP interface
static esp_err_t configure_ap(void)
{
    wifi_config_t wifi_config = {
        .ap = {
            .ssid = "TreadLink",
            .ssid_len = 9,
            .channel = 6,
            .max_connection = 4,
            .authmode = WIFI_AUTH_WPA2_PSK,
            .pmf_cfg = {
                .required = false,
            },
        },
    };
    memcpy(wifi_config.ap.password, s_ap_pass, strlen(s_ap_pass));

    esp_err_t err = esp_wifi_set_config(WIFI_IF_AP, &wifi_config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "AP password rejected (%s), using the default", esp_err_to_name(err));
        memset(wifi_config.ap.password, 0, sizeof(wifi_config.ap.password));
        memcpy(wifi_config.ap.password, CONFIG_AP_PASS_DEFAULT, strlen(CONFIG_AP_PASS_DEFAULT));
        err = esp_wifi_set_config(WIFI_IF_AP, &wifi_config);
    }
    return err;
}

static void schedule_retry(void)
{
    uint32_t max_ms = s_ap_fallback ? STA_RETRY_AP_MAX_MS : STA_RETRY_MAX_MS;
    if (s_retry_ms > max_ms) s_retry_ms = max_ms;

    esp_timer_stop(s_retry_timer); // fails harmlessly if not running
    esp_timer_start_once(s_retry_timer, (uint64_t)s_retry_ms * 1000);
    s_retry_ms *= 2;
}

static void try_connect(void)
{
    esp_err_t err = esp_wifi_connect();
    if (err != ESP_OK) {
        // No disconnect event will follow, so retry from here
        ESP_LOGW(TAG, "STA connect failed: %s", esp_err_to_name(err));
        schedule_retry();
    }
}

static bool ap_has_clients(void)
{
    wifi_sta_list_t list = {0};
    return esp_wifi_ap_get_sta_list(&list) == ESP_OK && list.num > 0;
}

static void start_fallback_ap(void)
{
    ESP_LOGW(TAG, "No network after %d s, starting the TreadLink AP", STA_FALLBACK_MS / 1000);
    esp_err_t err = esp_wifi_set_mode(WIFI_MODE_APSTA);
    if (err == ESP_OK) {
        err = configure_ap();
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Fallback AP failed: %s", esp_err_to_name(err));
        esp_timer_start_once(s_fallback_timer, STA_FALLBACK_MS * 1000ULL);
        return;
    }
    s_ap_fallback = true;
    s_retry_ms = STA_RETRY_AP_INITIAL_MS;
    ESP_LOGI(TAG, "AP started: SSID=TreadLink, IP=192.168.4.1");
}

// Turn the fallback AP off again, unless someone is using it
static void stop_fallback_ap_if_unused(void)
{
    if (s_ap_fallback && !ap_has_clients() && esp_wifi_set_mode(WIFI_MODE_STA) == ESP_OK) {
        s_ap_fallback = false;
        ESP_LOGI(TAG, "Network is back, fallback AP stopped");
    }
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT) {
        switch (event_id) {
        case WIFI_EVENT_AP_STACONNECTED: {
            wifi_event_ap_staconnected_t *evt = event_data;
            ESP_LOGI(TAG, "Station connected (AID=%d)", evt->aid);
            break;
        }
        case WIFI_EVENT_AP_STADISCONNECTED: {
            wifi_event_ap_stadisconnected_t *evt = event_data;
            ESP_LOGI(TAG, "Station disconnected (AID=%d)", evt->aid);
            if (s_sta_mode && s_sta_connected) {
                stop_fallback_ap_if_unused();
            }
            break;
        }
        case WIFI_EVENT_STA_START:
            if (s_sta_mode) {
                try_connect();
            }
            break;
        case WIFI_EVENT_STA_DISCONNECTED:
            s_sta_connected = false;
            if (!s_sta_mode) break;
            ESP_LOGW(TAG, "STA disconnected, retrying...");
            if (!s_ap_fallback && !esp_timer_is_active(s_fallback_timer)) {
                esp_timer_start_once(s_fallback_timer, STA_FALLBACK_MS * 1000ULL);
            }
            schedule_retry();
            break;
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *evt = event_data;
        ESP_LOGI(TAG, "Got IP: " IPSTR, IP2STR(&evt->ip_info.ip));
        s_sta_connected = true;
        if (s_sta_mode) {
            esp_timer_stop(s_fallback_timer);
            esp_timer_stop(s_retry_timer);
            s_retry_ms = STA_RETRY_INITIAL_MS;
            s_retry_deferrals = 0;
            stop_fallback_ap_if_unused();
        }
    } else if (event_base == WIFI_MGR_EVENT) {
        if (!s_sta_mode || s_sta_connected) return;

        if (event_id == WIFI_MGR_EVENT_FALLBACK) {
            if (!s_ap_fallback) start_fallback_ap();
        } else if (event_id == WIFI_MGR_EVENT_RETRY) {
            // Scanning disturbs AP clients, so go easy while the AP is in use
            if (s_ap_fallback && s_retry_deferrals < STA_RETRY_MAX_DEFERRALS && ap_has_clients()) {
                s_retry_deferrals++;
                schedule_retry();
            } else {
                s_retry_deferrals = 0;
                try_connect();
            }
        }
    }
}

static void timer_cb(void *arg)
{
    int32_t event_id = (int32_t)(intptr_t)arg;
    if (esp_event_post(WIFI_MGR_EVENT, event_id, NULL, 0, pdMS_TO_TICKS(100)) != ESP_OK) {
        // Event queue full: try again shortly
        esp_timer_handle_t timer = (event_id == WIFI_MGR_EVENT_RETRY) ? s_retry_timer : s_fallback_timer;
        esp_timer_start_once(timer, 1000 * 1000);
    }
}

esp_err_t wifi_manager_init(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    s_netif_ap = esp_netif_create_default_wifi_ap();
    s_netif_sta = esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                         wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                         wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_MGR_EVENT, ESP_EVENT_ANY_ID,
                                                         wifi_event_handler, NULL, NULL));

    const esp_timer_create_args_t retry_args = {
        .callback = timer_cb,
        .arg = (void *)(intptr_t)WIFI_MGR_EVENT_RETRY,
        .name = "wifi_retry",
    };
    const esp_timer_create_args_t fallback_args = {
        .callback = timer_cb,
        .arg = (void *)(intptr_t)WIFI_MGR_EVENT_FALLBACK,
        .name = "wifi_fallback",
    };
    ESP_ERROR_CHECK(esp_timer_create(&retry_args, &s_retry_timer));
    ESP_ERROR_CHECK(esp_timer_create(&fallback_args, &s_fallback_timer));

    ESP_LOGI(TAG, "WiFi manager initialized");
    return ESP_OK;
}

esp_err_t wifi_manager_start_ap(const char *ap_pass)
{
    set_ap_pass(ap_pass);
    s_sta_mode = false;
    s_ap_fallback = false;

    esp_netif_set_hostname(s_netif_ap, "treadlink"); // best-effort, may fail on AP
    esp_err_t err = esp_wifi_set_mode(WIFI_MODE_AP);
    if (err == ESP_OK) err = configure_ap();
    if (err == ESP_OK) err = esp_wifi_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "AP start failed: %s", esp_err_to_name(err));
        return err;
    }

    ESP_LOGI(TAG, "AP started: SSID=TreadLink, IP=192.168.4.1");
    return ESP_OK;
}

esp_err_t wifi_manager_start_sta(const char *ssid, const char *pass, const char *ap_pass)
{
    if (!ssid || ssid[0] == '\0') {
        ESP_LOGW(TAG, "No network name saved, starting the AP instead");
        return wifi_manager_start_ap(ap_pass);
    }

    // The driver fields are not NUL-terminated at full length (32 / 64)
    wifi_config_t wifi_config = {0};
    memcpy(wifi_config.sta.ssid, ssid, strnlen(ssid, sizeof(wifi_config.sta.ssid)));
    if (pass) {
        memcpy(wifi_config.sta.password, pass, strnlen(pass, sizeof(wifi_config.sta.password)));
    }

    set_ap_pass(ap_pass);
    s_sta_mode = true;
    s_ap_fallback = false;
    s_retry_ms = STA_RETRY_INITIAL_MS;
    s_retry_deferrals = 0;

    esp_netif_set_hostname(s_netif_sta, "treadlink"); // best-effort

    // Set up the fallback AP while the radio is still off, so switching it on
    // later never shows the driver's previous (or open default) AP settings
    if (esp_wifi_set_mode(WIFI_MODE_APSTA) == ESP_OK) {
        configure_ap();
    }

    esp_err_t err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err == ESP_OK) err = esp_wifi_set_config(WIFI_IF_STA, &wifi_config);
    if (err == ESP_OK) err = esp_timer_start_once(s_fallback_timer, STA_FALLBACK_MS * 1000ULL);
    if (err == ESP_OK) err = esp_wifi_start(); // connects on WIFI_EVENT_STA_START
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "STA start failed: %s, starting the AP instead", esp_err_to_name(err));
        esp_timer_stop(s_fallback_timer);
        s_sta_mode = false;
        esp_wifi_stop();
        return wifi_manager_start_ap(ap_pass);
    }

    ESP_LOGI(TAG, "STA connecting to: %s", ssid);
    return ESP_OK;
}

bool wifi_manager_is_connected(void)
{
    return s_sta_connected;
}

esp_err_t wifi_manager_get_ip(char *buf, size_t len)
{
    esp_netif_ip_info_t ip_info;
    esp_err_t err = esp_netif_get_ip_info(s_netif_sta, &ip_info);
    if (err == ESP_OK) {
        snprintf(buf, len, IPSTR, IP2STR(&ip_info.ip));
    }
    return err;
}

static const char *security_name(wifi_auth_mode_t mode)
{
    switch (mode) {
    case WIFI_AUTH_OPEN:          return "Open";
    case WIFI_AUTH_WEP:           return "WEP";
    case WIFI_AUTH_WPA_PSK:       return "WPA";
    case WIFI_AUTH_WPA2_PSK:      return "WPA2";
    case WIFI_AUTH_WPA_WPA2_PSK:  return "WPA/WPA2";
    case WIFI_AUTH_WPA3_PSK:      return "WPA3";
    case WIFI_AUTH_WPA2_WPA3_PSK: return "WPA2/WPA3";
    case WIFI_AUTH_OWE:           return "Enhanced Open";
    default:                      return "Other";
    }
}

static const char *standard_name(wifi_phy_mode_t mode)
{
    switch (mode) {
    case WIFI_PHY_MODE_LR:   return "Long range";
    case WIFI_PHY_MODE_11B:  return "802.11b";
    case WIFI_PHY_MODE_11G:  return "802.11g";
    case WIFI_PHY_MODE_HT20: return "802.11n, 20 MHz";
    case WIFI_PHY_MODE_HT40: return "802.11n, 40 MHz";
    case WIFI_PHY_MODE_HE20: return "802.11ax, 20 MHz";
    default:                 return "";
    }
}

static void format_ip(char *buf, size_t len, const esp_ip4_addr_t *ip)
{
    if (ip->addr != 0) snprintf(buf, len, IPSTR, IP2STR(ip));
}

void wifi_manager_get_info(wifi_manager_info_t *info)
{
    memset(info, 0, sizeof(*info));
    info->security = "";
    info->standard = "";
    info->station = s_sta_mode;

    wifi_mode_t mode = WIFI_MODE_NULL;
    esp_wifi_get_mode(&mode);
    esp_netif_ip_info_t ip;

    if (s_sta_mode) {
        const char *hostname = NULL;
        if (esp_netif_get_hostname(s_netif_sta, &hostname) == ESP_OK && hostname) {
            strlcpy(info->hostname, hostname, sizeof(info->hostname));
        }
        esp_wifi_get_mac(WIFI_IF_STA, info->mac);
    }

    // Succeeds only while associated
    wifi_ap_record_t ap;
    if (s_sta_mode && esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        info->connected = s_sta_connected;
        strlcpy(info->ssid, (const char *)ap.ssid, sizeof(info->ssid));
        memcpy(info->bssid, ap.bssid, sizeof(info->bssid));
        info->rssi = ap.rssi;
        info->channel = ap.primary;
        info->security = security_name(ap.authmode);

        wifi_phy_mode_t phy;
        if (esp_wifi_sta_get_negotiated_phymode(&phy) == ESP_OK) {
            info->standard = standard_name(phy);
        }
        if (esp_netif_get_ip_info(s_netif_sta, &ip) == ESP_OK) {
            format_ip(info->ip, sizeof(info->ip), &ip.ip);
            format_ip(info->netmask, sizeof(info->netmask), &ip.netmask);
            format_ip(info->gateway, sizeof(info->gateway), &ip.gw);
        }
        esp_netif_dns_info_t dns;
        if (esp_netif_get_dns_info(s_netif_sta, ESP_NETIF_DNS_MAIN, &dns) == ESP_OK) {
            format_ip(info->dns, sizeof(info->dns), &dns.ip.u_addr.ip4);
        }
    }

    if (mode == WIFI_MODE_AP || mode == WIFI_MODE_APSTA) {
        info->hotspot = true;
        esp_wifi_get_mac(WIFI_IF_AP, info->hotspot_mac);
        wifi_second_chan_t second;
        esp_wifi_get_channel(&info->hotspot_channel, &second); // shared with the station
        wifi_sta_list_t clients = {0};
        if (esp_wifi_ap_get_sta_list(&clients) == ESP_OK) {
            info->hotspot_clients = clients.num;
        }
        if (esp_netif_get_ip_info(s_netif_ap, &ip) == ESP_OK) {
            format_ip(info->hotspot_ip, sizeof(info->hotspot_ip), &ip.ip);
        }
    }
}
