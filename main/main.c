#include <string.h>
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "config_store.h"
#include "led_status.h"
#include "ble_common.h"
#include "ble_ftms_client.h"
#include "ble_rsc_server.h"
#include "data_bridge.h"
#include "wifi_manager.h"
#include "web_server.h"
#include "ota_update.h"

static const char *TAG = "treadlink";

// Silence after which the belt is reported as stopped
#define STALE_DATA_US (5 * 1000 * 1000)
// A freshly uploaded firmware is on probation: if it restarts before this much
// uptime, the bootloader goes back to the previous one
#define UPDATE_CONFIRM_US (30 * 1000 * 1000)

static treadlink_config_t s_config;

// Keeps updates to the watch and web UI in order: they come from the NimBLE
// host, HTTP server and watchdog tasks. Also guards the two variables below.
static SemaphoreHandle_t s_publish_lock;
static ftms_treadmill_data_t s_last_ftms;
static int64_t s_last_data_us;  // 0 until the first sample

// --- Callbacks ---

static void rsc_log_handler(char level, const char *msg)
{
    web_log(level, "%s", msg);
}

static void update_led_state(void)
{
    bool tm = ftms_client_is_connected();
    bool gm = rsc_server_is_connected();
    ftms_state_t ftms_state = ftms_client_get_state();

    if (tm && gm) {
        led_status_set(LED_STATE_BOTH_CONNECTED);
    } else if (tm) {
        led_status_set(LED_STATE_TREADMILL_ONLY);
    } else if (ftms_state == FTMS_STATE_SCANNING) {
        led_status_set(LED_STATE_SCANNING);
    } else if (ftms_state == FTMS_STATE_CONNECTING || ftms_state == FTMS_STATE_RECONNECTING) {
        led_status_set(LED_STATE_SCANNING); // fast blink while connecting
    } else {
        led_status_set(LED_STATE_NO_CONNECTION);
    }
}

// Call with s_publish_lock held
static void publish(const ftms_treadmill_data_t *ftms, const rsc_data_t *rsc)
{
    // The web UI keeps steps/min; only the watch may want one foot's cadence
    rsc_data_t watch = *rsc;
    if (data_bridge_cadence_per_foot()) {
        watch.cadence_spm /= 2;
    }
    rsc_server_notify(&watch);
    web_server_update_data(ftms, rsc,
                           ftms_client_is_connected(),
                           rsc_server_is_connected());
}

// Report zero speed and cadence, keeping the distance.
// Call with s_publish_lock held.
static void publish_stopped(void)
{
    s_last_ftms.speed_001kmh = 0;
    rsc_data_t rsc = data_bridge_stop();
    publish(&s_last_ftms, &rsc);
}

static void handle_data(const ftms_treadmill_data_t *ftms, bool apply_unit_quirk)
{
    xSemaphoreTake(s_publish_lock, portMAX_DELAY);
    s_last_ftms = *ftms;
    s_last_data_us = esp_timer_get_time();
    rsc_data_t rsc = data_bridge_convert(ftms, apply_unit_quirk);
    publish(ftms, &rsc);
    xSemaphoreGive(s_publish_lock);
}

static void on_treadmill_data(const ftms_treadmill_data_t *ftms)
{
    handle_data(ftms, true);
}

static void on_simulated_data(const ftms_treadmill_data_t *ftms)
{
    // Never mix simulated samples into a live treadmill session
    if (ftms_client_is_connected()) return;
    handle_data(ftms, false);
}

static void restart_rsc_adv_if_needed(void)
{
    // FTMS operations (scan, connect, reconnect) stop BLE advertising.
    // Restart RSC advertising so Garmin can still discover/connect.
    // Don't restart during active scan/connect — it would cancel the GAP procedure.
    ftms_state_t state = ftms_client_get_state();
    if (!rsc_server_is_connected() &&
        state != FTMS_STATE_SCANNING &&
        state != FTMS_STATE_CONNECTING) {
        rsc_server_start_advertising();
    }
}

static void on_treadmill_connection(bool connected)
{
    ESP_LOGI(TAG, "Treadmill %s", connected ? "connected" : "disconnected");
    web_log(connected ? 'I' : 'W', "Treadmill %s", connected ? "connected" : "disconnected");
    if (!connected) {
        // Don't leave the watch showing the last speed
        xSemaphoreTake(s_publish_lock, portMAX_DELAY);
        if (s_last_data_us > 0) {
            s_last_ftms = (ftms_treadmill_data_t){0};
            publish_stopped();
        }
        xSemaphoreGive(s_publish_lock);
    }
    update_led_state();
    web_server_set_connection_status(ftms_client_is_connected(), rsc_server_is_connected());
    restart_rsc_adv_if_needed();
}

static void on_garmin_connection(bool connected)
{
    update_led_state();
    web_server_set_connection_status(ftms_client_is_connected(), rsc_server_is_connected());
}

// --- Watchdog task ---
// Once a second: feeds the task watchdog, updates the LED, keeps RSC
// advertising and reports a stop when treadmill data goes stale.
// If this task stops running (including blocking on s_publish_lock) or an idle
// task is starved for the watchdog timeout, the device panics and reboots
// (CONFIG_ESP_TASK_WDT_PANIC). A hang in another task that affects neither is
// not detected.

static void watchdog_task(void *arg)
{
    esp_task_wdt_add(NULL);
    bool confirmed = false;

    while (1) {
        esp_task_wdt_reset();
        if (!confirmed && esp_timer_get_time() > UPDATE_CONFIRM_US) {
            if (ota_update_confirm()) web_log('I', "Firmware update confirmed");
            confirmed = true;
        }
        update_led_state();
        restart_rsc_adv_if_needed();

        // Repeated while stale, so a dropped notification is made up for
        xSemaphoreTake(s_publish_lock, portMAX_DELAY);
        if (s_last_data_us > 0 && esp_timer_get_time() - s_last_data_us > STALE_DATA_US) {
            publish_stopped();
        }
        xSemaphoreGive(s_publish_lock);

        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

// --- Main ---

void app_main(void)
{
    ESP_LOGI(TAG, "TreadLink starting...");

    // NVS + config
    ESP_ERROR_CHECK(config_store_init());
    config_store_load(&s_config);

    // Ready before the web server or BLE can deliver data or config changes
    s_publish_lock = xSemaphoreCreateMutex();
    ESP_ERROR_CHECK(s_publish_lock ? ESP_OK : ESP_ERR_NO_MEM);
    data_bridge_init(&s_config);

    // LED
    ESP_ERROR_CHECK(led_status_init());
    led_status_set(LED_STATE_NO_CONNECTION);

    // WiFi
    wifi_manager_init();
    if (s_config.wifi_mode == 0) {
        wifi_manager_start_ap(s_config.ap_pass);
    } else {
        wifi_manager_start_sta(s_config.wifi_ssid, s_config.wifi_pass, s_config.ap_pass);
    }
    vTaskDelay(pdMS_TO_TICKS(100)); // brief settle for WiFi AP

    // Web server
    ESP_ERROR_CHECK(web_server_init());
    web_server_set_simulate_callback(on_simulated_data);
    ESP_ERROR_CHECK(web_server_start());

    // BLE: configure stack, register all services, then start host
    ESP_ERROR_CHECK(ble_common_init());
    ESP_ERROR_CHECK(rsc_server_init(on_garmin_connection, rsc_log_handler));
    ESP_ERROR_CHECK(ftms_client_init(on_treadmill_data, on_treadmill_connection));
    ftms_client_set_log_cb(web_log);
    ble_common_start();
    vTaskDelay(pdMS_TO_TICKS(200)); // wait for NimBLE host sync
    rsc_server_start_advertising();

    // Auto-connect to saved treadmill
    if (s_config.auto_connect && s_config.treadmill_addr[0] != '\0') {
        uint8_t addr[6];
        unsigned int a[6];
        if (sscanf(s_config.treadmill_addr, "%02X:%02X:%02X:%02X:%02X:%02X",
                   &a[0], &a[1], &a[2], &a[3], &a[4], &a[5]) == 6) {
            for (int i = 0; i < 6; i++) addr[i] = (uint8_t)a[5 - i];
            web_log('I', "Auto-connecting to %s", s_config.treadmill_addr);
            ftms_client_connect(addr, s_config.treadmill_addr_type);
        }
    }

    if (esp_ota_get_last_invalid_partition() != NULL) {
        web_log('W', "A firmware update failed to start and was rolled back");
    }

    // Watchdog task — monitors system health
    xTaskCreate(watchdog_task, "watchdog", 4096, NULL, 1, NULL);

    web_log('I', "TreadLink ready");
    ESP_LOGI(TAG, "TreadLink ready!");
}
