#include "ble_ftms_client.h"
#include "ftms_parser.h"
#include "esp_log.h"
#include "host/ble_hs.h"
#include "host/ble_gap.h"
#include "host/ble_gatt.h"
#include "nimble/nimble_npl.h"
#include "nimble/nimble_port.h"
#include "freertos/FreeRTOS.h"
#include "freertos/timers.h"
#include "freertos/task.h"
#include <string.h>

static const char *TAG = "ftms_client";

// FTMS UUIDs
static const ble_uuid16_t FTMS_SVC_UUID = BLE_UUID16_INIT(0x1826);
static const ble_uuid16_t TREADMILL_DATA_CHR_UUID = BLE_UUID16_INIT(0x2ACD);
static const ble_uuid16_t FTMS_CONTROL_POINT_UUID = BLE_UUID16_INIT(0x2AD9);
static const ble_uuid16_t CCCD_UUID = BLE_UUID16_INIT(0x2902);

// FTMS Control Point op codes
#define FTMS_CP_REQUEST_CONTROL   0x00
#define FTMS_CP_RESET             0x01
#define FTMS_CP_SET_TARGET_SPEED  0x02
#define FTMS_CP_SET_TARGET_INCLINE 0x03
#define FTMS_CP_START_RESUME      0x07
#define FTMS_CP_STOP_PAUSE        0x08
#define FTMS_CP_RESPONSE          0x80

// FTMS Control Point result codes
#define FTMS_CP_SUCCESS               0x01
#define FTMS_CP_CONTROL_NOT_PERMITTED 0x05

#define CONTROL_MAX_RETRIES       3
#define CONTROL_RETRY_MS          1000
#define CONTROL_RESPONSE_TMO_MS   5000

// State machine
static volatile ftms_state_t s_state = FTMS_STATE_IDLE;

// Callbacks
static ftms_data_cb_t s_data_cb;
static ftms_conn_cb_t s_conn_cb;
static ftms_scan_cb_t s_scan_cb;

// Optional web log function (set externally)
static void (*s_web_log_fn)(char level, const char *fmt, ...);

void ftms_client_set_log_cb(void (*fn)(char, const char *, ...))
{
    s_web_log_fn = fn;
}

// Connection
static uint16_t s_conn_handle;
static uint16_t s_treadmill_data_val_handle;
static uint16_t s_control_point_val_handle;
static bool s_control_acquired;

// Discovery: handle ranges, needed to find each characteristic's CCCD
static uint16_t s_svc_start_handle;
static uint16_t s_svc_end_handle;
static uint16_t s_treadmill_data_end_handle;
static uint16_t s_control_point_end_handle;
static uint8_t s_control_point_props;
static uint16_t s_cccd_handle;

// Control command tracking
static volatile ftms_ctrl_result_t s_control_result;
static uint8_t s_pending_opcode;
static TickType_t s_pending_since;
static uint8_t s_control_retries;
static struct ble_npl_callout s_control_retry_callout;

static ftms_parser_t s_parser;
static TimerHandle_t s_reconnect_timer;
static TimerHandle_t s_discovery_timer;
static uint8_t s_saved_addr[6];
static uint8_t s_saved_addr_type;
static bool s_should_reconnect;
static uint32_t s_reconnect_delay_ms;
static uint16_t s_reconnect_attempts;
#define RECONNECT_FAST_MS     2000    // first attempt after real disconnect
#define RECONNECT_INITIAL_MS  5000    // first attempt after failed connect
#define RECONNECT_MAX_MS      60000
#define DISCOVERY_TIMEOUT_MS  10000

// Scan results
static ftms_scan_result_t s_scan_results[FTMS_MAX_SCAN_RESULTS];
static uint8_t s_scan_count;

// Forward declarations
static int ftms_gap_event(struct ble_gap_event *event, void *arg);
static int ftms_on_subscribe(uint16_t conn_handle, const struct ble_gatt_error *error,
                             struct ble_gatt_attr *attr, void *arg);
static int ftms_on_cp_subscribe(uint16_t conn_handle, const struct ble_gatt_error *error,
                                struct ble_gatt_attr *attr, void *arg);
static int ftms_on_cp_write(uint16_t conn_handle, const struct ble_gatt_error *error,
                            struct ble_gatt_attr *attr, void *arg);

static void set_state(ftms_state_t new_state)
{
    if (s_state != new_state) {
        ESP_LOGI(TAG, "State: %d -> %d", s_state, new_state);
        s_state = new_state;
    }
}

// Drop a link we cannot use; the disconnect event schedules the retry
static void abort_link(uint16_t conn_handle, const char *reason)
{
    ESP_LOGW(TAG, "%s, disconnecting", reason);
    if (s_web_log_fn) {
        s_web_log_fn('W', "%s, disconnecting", reason);
    }
    ble_gap_terminate(conn_handle, BLE_ERR_REM_USER_CONN_TERM);
}

// GATT notification callback
static void ftms_on_notify(struct os_mbuf *om)
{
    uint16_t len = OS_MBUF_PKTLEN(om);
    uint8_t buf[64];
    if (len > sizeof(buf)) len = sizeof(buf);

    ftms_record_t rec;
    if (ble_hs_mbuf_to_flat(om, buf, len, NULL) != 0 ||
        !ftms_parser_feed(&s_parser, buf, len, &rec)) {
        return;
    }

    ftms_treadmill_data_t td = {
        .speed_001kmh = rec.speed_001kmh,
        .incline_01pct = rec.incline_01pct,
        .total_distance_m = rec.total_distance_m,
        .has_incline = rec.has_incline,
        .has_distance = rec.has_distance,
    };
    if (s_data_cb) {
        s_data_cb(&td);
    }
}

static int write_control_point(const uint8_t *cmd, uint16_t len)
{
    // The opcode travels as the callback argument
    return ble_gattc_write_flat(s_conn_handle, s_control_point_val_handle, cmd, len,
                                ftms_on_cp_write, (void *)(uintptr_t)cmd[0]);
}

// cause and code say how the last attempt failed
static void retry_request_control(const char *cause, int code)
{
    if (s_control_retries >= CONTROL_MAX_RETRIES) {
        ESP_LOGW(TAG, "Treadmill refused control (%s %d), giving up", cause, code);
        if (s_web_log_fn) {
            s_web_log_fn('E', "Treadmill refused control (%s %d, properties 0x%02X)",
                         cause, code, s_control_point_props);
        }
        return;
    }
    s_control_retries++;
    ble_npl_callout_reset(&s_control_retry_callout,
                          ble_npl_time_ms_to_ticks32(CONTROL_RETRY_MS));
}

static void request_control(void)
{
    if (s_control_point_val_handle == 0 || !ftms_client_is_connected()) return;

    uint8_t cmd = FTMS_CP_REQUEST_CONTROL;
    int rc = write_control_point(&cmd, 1);
    if (rc != 0) {
        ESP_LOGW(TAG, "Request control write failed: %d", rc);
        retry_request_control("local error", rc);
    }
}

// Runs on the NimBLE host task
static void control_retry_cb(struct ble_npl_event *ev)
{
    request_control();
}

static void write_cccd(uint16_t conn_handle, uint16_t val_handle, bool is_control_point)
{
    // Fall back to the usual position if no CCCD was listed
    uint16_t handle = s_cccd_handle ? s_cccd_handle : val_handle + 1;
    uint8_t value[2] = {is_control_point ? 2 : 1, 0}; // indications : notifications
    int rc = ble_gattc_write_flat(conn_handle, handle, value, sizeof(value),
                                  is_control_point ? ftms_on_cp_subscribe : ftms_on_subscribe,
                                  NULL);
    if (rc != 0) {
        if (is_control_point) {
            ESP_LOGW(TAG, "CP indication subscribe failed: %d", rc);
        } else {
            ESP_LOGE(TAG, "Subscribe write failed: %d", rc);
            abort_link(conn_handle, "Could not subscribe to treadmill data");
        }
    }
}

static int ftms_on_dsc_discovered(uint16_t conn_handle, const struct ble_gatt_error *error,
                                  uint16_t chr_val_handle, const struct ble_gatt_dsc *dsc,
                                  void *arg)
{
    if (error->status == 0) {
        if (s_cccd_handle == 0 && ble_uuid_cmp(&dsc->uuid.u, &CCCD_UUID.u) == 0) {
            s_cccd_handle = dsc->handle;
        }
    } else if (error->status != BLE_HS_ENOTCONN) {
        // Done (or failed): subscribe with what we found
        write_cccd(conn_handle, chr_val_handle, arg != NULL);
    }
    return 0;
}

// Find the CCCD of a characteristic and subscribe to it
static void discover_cccd(uint16_t conn_handle, uint16_t val_handle, uint16_t end_handle,
                          bool is_control_point)
{
    s_cccd_handle = 0;
    if (end_handle <= val_handle ||
        ble_gattc_disc_all_dscs(conn_handle, val_handle, end_handle, ftms_on_dsc_discovered,
                                (void *)(uintptr_t)is_control_point) != 0) {
        write_cccd(conn_handle, val_handle, is_control_point);
    }
}

static int ftms_on_subscribe(uint16_t conn_handle, const struct ble_gatt_error *error,
                             struct ble_gatt_attr *attr, void *arg)
{
    if (s_state != FTMS_STATE_SUBSCRIBING) return 0;

    if (error->status == 0) {
        ESP_LOGI(TAG, "Subscribed to treadmill data notifications");
        set_state(FTMS_STATE_STREAMING);
        xTimerStop(s_discovery_timer, 0);
        s_reconnect_delay_ms = RECONNECT_INITIAL_MS;
        s_reconnect_attempts = 0;

        // Also subscribe to Control Point indications if available
        if (s_control_point_val_handle != 0) {
            discover_cccd(conn_handle, s_control_point_val_handle,
                          s_control_point_end_handle, true);
        }
    } else if (error->status != BLE_HS_ENOTCONN) {
        ESP_LOGE(TAG, "Subscribe failed: %d", error->status);
        abort_link(conn_handle, "Could not subscribe to treadmill data");
    }
    return 0;
}

static int ftms_on_cp_subscribe(uint16_t conn_handle, const struct ble_gatt_error *error,
                                struct ble_gatt_attr *attr, void *arg)
{
    if (error->status == 0) {
        ESP_LOGI(TAG, "Subscribed to FTMS Control Point indications");
        // Request control of the treadmill
        request_control();
    } else {
        ESP_LOGW(TAG, "CP indication subscribe failed: %d", error->status);
    }
    return 0;
}

static int ftms_on_cp_write(uint16_t conn_handle, const struct ble_gatt_error *error,
                            struct ble_gatt_attr *attr, void *arg)
{
    uint8_t opcode = (uint8_t)(uintptr_t)arg;

    if (error->status == 0) {
        ESP_LOGI(TAG, "FTMS Control Point write OK");
        return 0;
    }

    ESP_LOGW(TAG, "FTMS Control Point write failed: %d", error->status);
    if (error->status == BLE_HS_ENOTCONN) return 0;

    if (opcode == FTMS_CP_REQUEST_CONTROL) {
        retry_request_control("write error", error->status);
    } else if (opcode == s_pending_opcode && s_control_result == FTMS_CTRL_PENDING) {
        s_control_result = FTMS_CTRL_FAILED;
        if (s_web_log_fn) {
            s_web_log_fn('E', "Treadmill command failed (error %d)", error->status);
        }
    }
    return 0;
}

// Control Point indication: 0x80, request opcode, result
static void handle_control_response(uint8_t opcode, uint8_t result)
{
    if (result == FTMS_CP_SUCCESS) {
        ESP_LOGI(TAG, "CP response: op=0x%02X success", opcode);
    } else {
        ESP_LOGW(TAG, "CP response: op=0x%02X result=0x%02X", opcode, result);
    }

    if (opcode == FTMS_CP_REQUEST_CONTROL) {
        if (result == FTMS_CP_SUCCESS) {
            s_control_acquired = true;
            s_control_retries = 0;
            ESP_LOGI(TAG, "Treadmill control acquired");
        } else {
            retry_request_control("result", result);
        }
        return;
    }

    if (opcode == s_pending_opcode && s_control_result == FTMS_CTRL_PENDING) {
        s_control_result = result == FTMS_CP_SUCCESS ? FTMS_CTRL_OK : FTMS_CTRL_FAILED;
    }
    if (result != FTMS_CP_SUCCESS && s_web_log_fn) {
        s_web_log_fn('E', "Treadmill rejected command 0x%02X (result 0x%02X)", opcode, result);
    }
    if (result == FTMS_CP_CONTROL_NOT_PERMITTED) {
        // The console took control back: ask for it again. s_control_acquired
        // stays set so that the web UI keeps its stop button. Each refused
        // command gets a fresh set of attempts.
        s_control_retries = 0;
        retry_request_control("result", result);
    }
}

// Characteristic discovery callback
static int ftms_on_chr_discovered(uint16_t conn_handle, const struct ble_gatt_error *error,
                                  const struct ble_gatt_chr *chr, void *arg)
{
    if (error->status == 0) {
        // Each characteristic ends where the next one is declared
        if (s_treadmill_data_val_handle != 0 && s_treadmill_data_end_handle == 0) {
            s_treadmill_data_end_handle = chr->def_handle - 1;
        }
        if (s_control_point_val_handle != 0 && s_control_point_end_handle == 0) {
            s_control_point_end_handle = chr->def_handle - 1;
        }

        if (ble_uuid_cmp(&chr->uuid.u, &TREADMILL_DATA_CHR_UUID.u) == 0) {
            s_treadmill_data_val_handle = chr->val_handle;
        } else if (ble_uuid_cmp(&chr->uuid.u, &FTMS_CONTROL_POINT_UUID.u) == 0) {
            s_control_point_val_handle = chr->val_handle;
            s_control_point_props = chr->properties;
            ESP_LOGI(TAG, "Found FTMS Control Point, handle=%d", s_control_point_val_handle);
        }
        return 0;
    }

    if (error->status == BLE_HS_ENOTCONN) return 0;
    // A disconnect, scan or new connect may have been requested meanwhile;
    // moving to SUBSCRIBING now would overwrite it
    if (s_state != FTMS_STATE_DISCOVERING) return 0;
    if (error->status != BLE_HS_EDONE) {
        ESP_LOGE(TAG, "Characteristic discovery error: %d", error->status);
    }

    if (s_treadmill_data_val_handle == 0) {
        abort_link(conn_handle, "Treadmill Data characteristic not found");
        return 0;
    }

    // The last characteristic runs to the end of the service
    if (s_treadmill_data_end_handle == 0) s_treadmill_data_end_handle = s_svc_end_handle;
    if (s_control_point_end_handle == 0) s_control_point_end_handle = s_svc_end_handle;

    ESP_LOGI(TAG, "Found Treadmill Data char, handle=%d", s_treadmill_data_val_handle);
    set_state(FTMS_STATE_SUBSCRIBING);
    discover_cccd(conn_handle, s_treadmill_data_val_handle, s_treadmill_data_end_handle, false);
    return 0;
}

// Service discovery callback
static int ftms_on_svc_discovered(uint16_t conn_handle, const struct ble_gatt_error *error,
                                  const struct ble_gatt_svc *service, void *arg)
{
    if (error->status == 0) {
        s_svc_start_handle = service->start_handle;
        s_svc_end_handle = service->end_handle;
        return 0;
    }

    if (error->status == BLE_HS_ENOTCONN) return 0;
    if (error->status != BLE_HS_EDONE) {
        ESP_LOGE(TAG, "Service discovery error: %d", error->status);
    }

    if (s_svc_end_handle == 0) {
        abort_link(conn_handle, "FTMS service not found");
        return 0;
    }

    ESP_LOGI(TAG, "FTMS service found, discovering characteristics...");
    int rc = ble_gattc_disc_all_chrs(conn_handle, s_svc_start_handle, s_svc_end_handle,
                                     ftms_on_chr_discovered, NULL);
    if (rc != 0) {
        ESP_LOGE(TAG, "Char discovery start failed: %d", rc);
        abort_link(conn_handle, "Characteristic discovery failed");
    }
    return 0;
}

static void discover_service(uint16_t conn_handle)
{
    int rc = ble_gattc_disc_svc_by_uuid(conn_handle, &FTMS_SVC_UUID.u,
                                        ftms_on_svc_discovered, NULL);
    if (rc != 0) {
        ESP_LOGE(TAG, "Service discovery failed: %d", rc);
        abort_link(conn_handle, "Service discovery failed");
    }
}

// A larger MTU keeps the treadmill from splitting its data records
static int ftms_on_mtu(uint16_t conn_handle, const struct ble_gatt_error *error,
                       uint16_t mtu, void *arg)
{
    if (error->status == 0) {
        ESP_LOGI(TAG, "MTU: %d", mtu);
    } else if (error->status == BLE_HS_ENOTCONN) {
        return 0;
    }
    // Carry on with the default MTU if the exchange failed
    discover_service(conn_handle);
    return 0;
}

// Reconnect task — runs BLE GAP calls on its own stack (not timer service task)
static TaskHandle_t s_reconnect_task_handle;

static void reconnect_task(void *arg)
{
    while (1) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if (s_should_reconnect && s_state == FTMS_STATE_RECONNECTING) {
            ESP_LOGI(TAG, "Attempting reconnection (attempt %d)...", s_reconnect_attempts + 1);
            if (s_web_log_fn) {
                s_web_log_fn('I', "Reconnecting to treadmill (attempt %d)...", s_reconnect_attempts + 1);
            }
            ftms_client_connect(s_saved_addr, s_saved_addr_type);
        }
    }
}

// Discovery timeout — disconnect if stuck in discovery/subscribe
static void discovery_timeout_cb(TimerHandle_t timer)
{
    if (s_state >= FTMS_STATE_DISCOVERING && s_state <= FTMS_STATE_SUBSCRIBING) {
        ESP_LOGW(TAG, "GATT discovery timed out, disconnecting");
        ble_gap_terminate(s_conn_handle, BLE_ERR_REM_USER_CONN_TERM);
    }
}

// Reconnect timer callback — just wakes the reconnect task
static void reconnect_timer_cb(TimerHandle_t timer)
{
    if (s_reconnect_task_handle) {
        xTaskNotifyGive(s_reconnect_task_handle);
    }
}

static void schedule_reconnect(uint32_t delay_ms)
{
    set_state(FTMS_STATE_RECONNECTING);
    // Changing the period also starts the timer
    xTimerChangePeriod(s_reconnect_timer, pdMS_TO_TICKS(delay_ms), 0);
    ESP_LOGI(TAG, "Reconnect in %lums (attempt %d)", (unsigned long)delay_ms,
             s_reconnect_attempts + 1);
}

// Exponential backoff: 5s -> 10s -> 20s -> 40s -> 60s max
static void schedule_reconnect_backoff(void)
{
    uint32_t delay_ms = s_reconnect_delay_ms;
    s_reconnect_delay_ms *= 2;
    if (s_reconnect_delay_ms > RECONNECT_MAX_MS) {
        s_reconnect_delay_ms = RECONNECT_MAX_MS;
    }
    schedule_reconnect(delay_ms);
}

static int find_scan_result(const uint8_t *addr)
{
    for (int i = 0; i < s_scan_count; i++) {
        if (memcmp(s_scan_results[i].addr, addr, 6) == 0) return i;
    }
    return -1;
}

// Advertised as a 16-bit service UUID, or only as FTMS Service Data
static bool advertises_ftms(const struct ble_hs_adv_fields *fields)
{
    for (int i = 0; i < fields->num_uuids16; i++) {
        if (ble_uuid_u16(&fields->uuids16[i].u) == 0x1826) return true;
    }
    return fields->svc_data_uuid16_len >= 2 &&
           fields->svc_data_uuid16[0] == 0x26 && fields->svc_data_uuid16[1] == 0x18;
}

static void set_scan_name(ftms_scan_result_t *r, const struct ble_hs_adv_fields *fields)
{
    if (fields->name == NULL || fields->name_len == 0) return;
    if (r->name[0] != '\0' && !fields->name_is_complete) return;

    size_t copy_len = fields->name_len < sizeof(r->name) - 1 ?
                      fields->name_len : sizeof(r->name) - 1;
    memcpy(r->name, fields->name, copy_len);
    r->name[copy_len] = '\0';
}

// GAP event handler
static int ftms_gap_event(struct ble_gap_event *event, void *arg)
{
    switch (event->type) {
    case BLE_GAP_EVENT_DISC: {
        struct ble_hs_adv_fields fields;
        int rc = ble_hs_adv_parse_fields(&fields, event->disc.data,
                                          event->disc.length_data);
        if (rc != 0) break;

        // Scan responses often carry only the name, so merge by address first
        int idx = find_scan_result(event->disc.addr.val);
        if (idx >= 0) {
            set_scan_name(&s_scan_results[idx], &fields);
            if (event->disc.rssi > s_scan_results[idx].rssi) {
                s_scan_results[idx].rssi = event->disc.rssi;
            }
            break;
        }

        // Add new result
        if (advertises_ftms(&fields) && s_scan_count < FTMS_MAX_SCAN_RESULTS) {
            ftms_scan_result_t *r = &s_scan_results[s_scan_count];
            // Zeroing keeps the name terminated while a later scan response
            // rewrites it under a reader
            memset(r, 0, sizeof(*r));
            memcpy(r->addr, event->disc.addr.val, 6);
            r->addr_type = event->disc.addr.type;
            r->rssi = event->disc.rssi;
            set_scan_name(r, &fields);

            ESP_LOGI(TAG, "Found FTMS device: %s (RSSI: %d)", r->name, r->rssi);
            s_scan_count++;

            if (s_scan_cb) {
                s_scan_cb(r);
            }
        }
        break;
    }

    case BLE_GAP_EVENT_DISC_COMPLETE:
        ESP_LOGI(TAG, "Scan complete, found %d devices", s_scan_count);
        if (s_state == FTMS_STATE_SCANNING) {
            set_state(FTMS_STATE_IDLE);
        }
        break;

    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status == 0) {
            s_conn_handle = event->connect.conn_handle;
            if (!s_should_reconnect) {
                // Disconnect was requested while the link was coming up
                ble_gap_terminate(s_conn_handle, BLE_ERR_REM_USER_CONN_TERM);
                set_state(FTMS_STATE_IDLE);
                break;
            }
            s_treadmill_data_val_handle = 0;
            s_control_point_val_handle = 0;
            s_svc_start_handle = 0;
            s_svc_end_handle = 0;
            s_treadmill_data_end_handle = 0;
            s_control_point_end_handle = 0;
            s_control_acquired = false;
            s_control_retries = 0;
            s_control_result = FTMS_CTRL_NONE;
            ftms_parser_reset(&s_parser);
            set_state(FTMS_STATE_DISCOVERING);
            xTimerStart(s_discovery_timer, 0);
            ESP_LOGI(TAG, "Connected to treadmill (handle=%d)", s_conn_handle);

            // Request faster supervision timeout (4s) for quicker dropout detection
            struct ble_gap_upd_params conn_params = {
                .itvl_min = 24,             // 30ms
                .itvl_max = 40,             // 50ms
                .latency = 0,
                .supervision_timeout = 400, // 4 seconds (vs default ~20s)
                .min_ce_len = 0,
                .max_ce_len = 0,
            };
            ble_gap_update_params(s_conn_handle, &conn_params);

            // Service discovery follows the MTU exchange
            int rc = ble_gattc_exchange_mtu(s_conn_handle, ftms_on_mtu, NULL);
            if (rc != 0) {
                ESP_LOGW(TAG, "MTU exchange failed: %d", rc);
                discover_service(s_conn_handle);
            }

            if (s_conn_cb) s_conn_cb(true);
        } else if (event->connect.status != BLE_HS_EAPP) {
            // (EAPP: we cancelled it ourselves, the canceller owns the state)
            s_reconnect_attempts++;
            ESP_LOGE(TAG, "Connection failed: %d (attempt %d)", event->connect.status, s_reconnect_attempts);
            if (s_should_reconnect) {
                schedule_reconnect_backoff();
            } else {
                set_state(FTMS_STATE_IDLE);
            }
        }
        break;

    case BLE_GAP_EVENT_DISCONNECT: {
        // Ignore an old link that ends after a newer one is up
        if (event->disconnect.conn.conn_handle != s_conn_handle) break;

        ESP_LOGW(TAG, "Disconnected from treadmill (reason=%d)", event->disconnect.reason);
        xTimerStop(s_discovery_timer, 0);
        ble_npl_callout_stop(&s_control_retry_callout);
        bool had_working_connection = (s_state == FTMS_STATE_STREAMING);
        s_treadmill_data_val_handle = 0;
        s_control_point_val_handle = 0;
        s_control_acquired = false;
        if (s_control_result == FTMS_CTRL_PENDING) {
            s_control_result = FTMS_CTRL_FAILED;
        }

        // A newer scan or connect request already owns the state
        if (s_state != FTMS_STATE_SCANNING && s_state != FTMS_STATE_CONNECTING) {
            if (!s_should_reconnect) {
                set_state(FTMS_STATE_IDLE);
            } else if (had_working_connection) {
                // Fast first reconnect after a working connection dropped
                schedule_reconnect(RECONNECT_FAST_MS);
            } else {
                s_reconnect_attempts++;
                schedule_reconnect_backoff();
            }
        }

        if (s_conn_cb) s_conn_cb(false);
        break;
    }

    case BLE_GAP_EVENT_NOTIFY_RX:
        if (event->notify_rx.conn_handle != s_conn_handle) break;

        if (s_control_point_val_handle != 0 &&
            event->notify_rx.attr_handle == s_control_point_val_handle) {
            // Control Point indication response
            uint16_t len = OS_MBUF_PKTLEN(event->notify_rx.om);
            uint8_t resp[8];
            if (len > sizeof(resp)) len = sizeof(resp);
            if (ble_hs_mbuf_to_flat(event->notify_rx.om, resp, len, NULL) == 0 &&
                len >= 3 && resp[0] == FTMS_CP_RESPONSE) {
                handle_control_response(resp[1], resp[2]);
            }
        } else if (s_treadmill_data_val_handle != 0 &&
                   event->notify_rx.attr_handle == s_treadmill_data_val_handle) {
            ftms_on_notify(event->notify_rx.om);
        }
        break;

    default:
        break;
    }

    return 0;
}

esp_err_t ftms_client_init(ftms_data_cb_t data_cb, ftms_conn_cb_t conn_cb)
{
    s_data_cb = data_cb;
    s_conn_cb = conn_cb;
    s_scan_count = 0;
    s_state = FTMS_STATE_IDLE;
    s_should_reconnect = false;
    s_treadmill_data_val_handle = 0;
    s_control_point_val_handle = 0;
    s_control_acquired = false;
    s_reconnect_delay_ms = RECONNECT_INITIAL_MS;
    s_reconnect_attempts = 0;
    s_control_result = FTMS_CTRL_NONE;
    ftms_parser_reset(&s_parser);
    ble_npl_callout_init(&s_control_retry_callout, nimble_port_get_dflt_eventq(),
                         control_retry_cb, NULL);

    s_reconnect_timer = xTimerCreate("ftms_recon", pdMS_TO_TICKS(RECONNECT_INITIAL_MS),
                                      pdFALSE, NULL, reconnect_timer_cb);
    s_discovery_timer = xTimerCreate("ftms_disc", pdMS_TO_TICKS(DISCOVERY_TIMEOUT_MS),
                                      pdFALSE, NULL, discovery_timeout_cb);

    xTaskCreate(reconnect_task, "ftms_recon", 3072, NULL, 5, &s_reconnect_task_handle);

    ESP_LOGI(TAG, "FTMS client initialized");
    return ESP_OK;
}

void ftms_client_set_scan_cb(ftms_scan_cb_t cb)
{
    s_scan_cb = cb;
}

uint16_t ftms_client_get_reconnect_attempts(void)
{
    return s_reconnect_attempts;
}

// Cancel a connection attempt and wait for it to finish. Returns false if the
// link came up instead. Must not be called from the NimBLE host task.
static bool cancel_pending_connect(void)
{
    ble_gap_conn_cancel();
    for (int i = 0; i < 50 && ble_gap_conn_active(); i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    vTaskDelay(pdMS_TO_TICKS(10)); // let the host task deliver the event
    return !ble_gap_conn_active() && !ftms_client_is_connected();
}

esp_err_t ftms_client_scan_start(void)
{
    if (ftms_client_is_connected()) return ESP_ERR_INVALID_STATE;
    if (ble_gap_conn_active() && !cancel_pending_connect()) return ESP_ERR_INVALID_STATE;
    if (s_state == FTMS_STATE_SCANNING) ble_gap_disc_cancel(); // restart it

    // Stop any active reconnect before scanning
    xTimerStop(s_reconnect_timer, 0);
    s_scan_count = 0;
    set_state(FTMS_STATE_SCANNING);

    struct ble_gap_disc_params disc_params = {
        .itvl = 0,
        .window = 0,
        .filter_policy = BLE_HCI_CONN_FILT_NO_WL,
        .limited = 0,
        .passive = 0,
        .filter_duplicates = 0,
    };

    int rc = ble_gap_disc(BLE_OWN_ADDR_PUBLIC, 10000, &disc_params,
                           ftms_gap_event, NULL);
    if (rc != 0) {
        ESP_LOGE(TAG, "Scan start failed: %d", rc);
        if (s_should_reconnect) {
            schedule_reconnect_backoff(); // keep auto-reconnect alive
        } else {
            set_state(FTMS_STATE_IDLE);
        }
        return ESP_FAIL;
    }

    s_should_reconnect = false;
    s_reconnect_delay_ms = RECONNECT_INITIAL_MS;
    s_reconnect_attempts = 0;

    ESP_LOGI(TAG, "Scanning for FTMS devices (10s)...");
    return ESP_OK;
}

esp_err_t ftms_client_scan_stop(void)
{
    ble_gap_disc_cancel();
    if (s_state == FTMS_STATE_SCANNING) {
        set_state(FTMS_STATE_IDLE);
    }
    return ESP_OK;
}

esp_err_t ftms_client_connect(const uint8_t addr[6], uint8_t addr_type)
{
    if (ftms_client_is_connected()) return ESP_ERR_INVALID_STATE;
    // A newer request replaces an attempt that is still pending
    if (ble_gap_conn_active() && !cancel_pending_connect()) return ESP_ERR_INVALID_STATE;

    ble_gap_disc_cancel();
    xTimerStop(s_reconnect_timer, 0);

    ble_addr_t peer_addr;
    peer_addr.type = addr_type;
    memcpy(peer_addr.val, addr, 6);

    memcpy(s_saved_addr, addr, 6);
    s_saved_addr_type = addr_type;
    s_should_reconnect = true;
    // Set before the call: the connect event may arrive before it returns
    set_state(FTMS_STATE_CONNECTING);

    int rc = ble_gap_connect(BLE_OWN_ADDR_PUBLIC, &peer_addr, 3000,
                              NULL, ftms_gap_event, NULL);
    if (rc != 0) {
        ESP_LOGE(TAG, "Connect failed: %d", rc);
        schedule_reconnect_backoff();
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "Connecting to %02X:%02X:%02X:%02X:%02X:%02X...",
             addr[5], addr[4], addr[3], addr[2], addr[1], addr[0]);
    return ESP_OK;
}

esp_err_t ftms_client_disconnect(void)
{
    s_should_reconnect = false;
    s_reconnect_delay_ms = RECONNECT_INITIAL_MS;
    s_reconnect_attempts = 0;
    xTimerStop(s_reconnect_timer, 0);
    xTimerStop(s_discovery_timer, 0);

    if (s_state == FTMS_STATE_CONNECTING) {
        // No conn_handle yet — cancel the pending connect
        ble_gap_conn_cancel();
    } else if (s_state >= FTMS_STATE_DISCOVERING && s_state <= FTMS_STATE_STREAMING) {
        int rc = ble_gap_terminate(s_conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        if (rc != 0) {
            ESP_LOGE(TAG, "Disconnect failed: %d", rc);
            return ESP_FAIL;
        }
    }
    set_state(FTMS_STATE_IDLE);
    return ESP_OK;
}

bool ftms_client_is_connected(void)
{
    return s_state >= FTMS_STATE_DISCOVERING && s_state <= FTMS_STATE_STREAMING;
}

ftms_state_t ftms_client_get_state(void)
{
    return s_state;
}

const ftms_scan_result_t *ftms_client_get_scan_results(uint8_t *count)
{
    *count = s_scan_count;
    return s_scan_results;
}

void ftms_client_clear_scan_results(void)
{
    s_scan_count = 0;
}

bool ftms_client_has_control(void)
{
    return s_control_acquired;
}

ftms_ctrl_result_t ftms_client_get_control_result(void)
{
    if (s_control_result == FTMS_CTRL_PENDING &&
        xTaskGetTickCount() - s_pending_since > pdMS_TO_TICKS(CONTROL_RESPONSE_TMO_MS)) {
        return FTMS_CTRL_FAILED;
    }
    return s_control_result;
}

static esp_err_t send_command(const uint8_t *cmd, uint16_t len)
{
    if (!s_control_acquired || s_control_point_val_handle == 0) {
        ESP_LOGW(TAG, "Cannot send command 0x%02X: no control", cmd[0]);
        return ESP_ERR_INVALID_STATE;
    }

    // Set before writing: the response may arrive before the call returns
    s_pending_opcode = cmd[0];
    s_pending_since = xTaskGetTickCount();
    s_control_result = FTMS_CTRL_PENDING;

    int rc = write_control_point(cmd, len);
    if (rc != 0) {
        ESP_LOGE(TAG, "Command 0x%02X write failed: %d", cmd[0], rc);
        s_control_result = FTMS_CTRL_FAILED;
        return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t ftms_client_set_target_speed(uint16_t speed_001kmh)
{
    uint8_t cmd[3];
    cmd[0] = FTMS_CP_SET_TARGET_SPEED;
    cmd[1] = speed_001kmh & 0xFF;
    cmd[2] = (speed_001kmh >> 8) & 0xFF;

    esp_err_t err = send_command(cmd, sizeof(cmd));
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Set target speed: %d (0.01 km/h)", speed_001kmh);
    }
    return err;
}

esp_err_t ftms_client_set_target_incline(int16_t incline_01pct)
{
    uint8_t cmd[3];
    cmd[0] = FTMS_CP_SET_TARGET_INCLINE;
    cmd[1] = incline_01pct & 0xFF;
    cmd[2] = (incline_01pct >> 8) & 0xFF;

    esp_err_t err = send_command(cmd, sizeof(cmd));
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Set target incline: %d (0.1%%)", incline_01pct);
    }
    return err;
}

esp_err_t ftms_client_start_treadmill(void)
{
    uint8_t cmd = FTMS_CP_START_RESUME;
    return send_command(&cmd, 1);
}

esp_err_t ftms_client_stop_treadmill(void)
{
    uint8_t cmd[2] = {FTMS_CP_STOP_PAUSE, 0x01}; // 0x01 = Stop
    return send_command(cmd, sizeof(cmd));
}
