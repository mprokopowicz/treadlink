#include "esp_app_desc.h"
#include "ble_rsc_server.h"
#include "esp_log.h"
#include "host/ble_hs.h"
#include "host/ble_gap.h"
#include "host/ble_gatt.h"
#include "host/ble_store.h"
#include "host/ble_sm.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"
#include "nimble/nimble_npl.h"
#include "nimble/nimble_port.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string.h>
#include <stdio.h>
#include <stdarg.h>

static const char *TAG = "rsc_server";

static rsc_conn_cb_t s_conn_cb;
static rsc_log_cb_t s_log_cb;
static uint16_t s_conn_handle;
static bool s_connected;
static bool s_notifications_enabled;
static uint16_t s_rsc_measurement_handle;
static bool s_first_notify_logged;

// Last measurement from the bridge, to send zeros when the data stops
#define STALE_CHECK_MS   1000
#define STALE_DATA_MS    5000
static rsc_data_t s_last_data;
static TickType_t s_last_data_tick;
static bool s_have_data;
static portMUX_TYPE s_data_lock = portMUX_INITIALIZER_UNLOCKED;
static struct ble_npl_callout s_stale_callout;

// SC Control Point (0x2A55)
#define SC_CP_SET_CUMULATIVE_VALUE  0x01
#define SC_CP_RESPONSE_CODE         0x10
#define SC_CP_SUCCESS               0x01
#define SC_CP_NOT_SUPPORTED         0x02
#define SC_CP_INVALID_PARAMETER     0x03
#define ATT_ERR_CCCD_IMPROPER       0xFD
#define ATT_ERR_PROCEDURE_BUSY      0xFE
static uint16_t s_sc_cp_handle;
static bool s_sc_cp_indications_enabled;
static bool s_sc_cp_busy;                   // waiting for the indication to be confirmed
static uint8_t s_sc_cp_response[3];
static struct ble_npl_event s_sc_cp_event;  // sends the response after the write reply
static uint32_t s_distance_offset_dm;       // moved by Set Cumulative Value

static void rsc_log(char level, const char *fmt, ...)
{
    if (!s_log_cb) return;
    char buf[128];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    s_log_cb(level, buf);
}

// RSC Feature: total distance (bit 1) + walk/run status (bit 2)
static const uint16_t RSC_FEATURE_FLAGS = 0x0006;

// Sensor location: Top of shoe
static const uint8_t SENSOR_LOCATION = 0x01;

// Set Cumulative Value and friends. The result goes out as an indication.
static int sc_cp_write(struct os_mbuf *om)
{
    uint8_t req[5] = {0};
    uint16_t len = OS_MBUF_PKTLEN(om);
    if (len < 1) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    if (!s_sc_cp_indications_enabled) return ATT_ERR_CCCD_IMPROPER;
    if (s_sc_cp_busy) return ATT_ERR_PROCEDURE_BUSY;
    // Longer requests still get a proper response, so copy only what fits
    if (os_mbuf_copydata(om, 0, len < sizeof(req) ? len : sizeof(req), req) != 0) {
        return BLE_ATT_ERR_UNLIKELY;
    }

    uint8_t result = SC_CP_NOT_SUPPORTED;
    if (req[0] == SC_CP_SET_CUMULATIVE_VALUE) {
        if (len != 5) {
            result = SC_CP_INVALID_PARAMETER;
        } else {
            // New total distance in decimeters; later values count on from it
            uint32_t value = (uint32_t)req[1] | ((uint32_t)req[2] << 8) |
                             ((uint32_t)req[3] << 16) | ((uint32_t)req[4] << 24);
            portENTER_CRITICAL(&s_data_lock);
            s_distance_offset_dm = value - s_last_data.total_distance_dm;
            portEXIT_CRITICAL(&s_data_lock);
            result = SC_CP_SUCCESS;
        }
    }

    s_sc_cp_response[0] = SC_CP_RESPONSE_CODE;
    s_sc_cp_response[1] = req[0];
    s_sc_cp_response[2] = result;
    s_sc_cp_busy = true;
    ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &s_sc_cp_event);
    return 0;
}

static void sc_cp_indicate(struct ble_npl_event *ev)
{
    struct os_mbuf *om = s_connected ?
        ble_hs_mbuf_from_flat(s_sc_cp_response, sizeof(s_sc_cp_response)) : NULL;
    // indicate_custom consumes the mbuf whether or not it succeeds
    if (om == NULL || ble_gatts_indicate_custom(s_conn_handle, s_sc_cp_handle, om) != 0) {
        s_sc_cp_busy = false;
    }
}

// GATT access callback for RSC characteristics
static int rsc_chr_access(uint16_t conn_handle, uint16_t attr_handle,
                          struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    uint16_t uuid16 = ble_uuid_u16(ctxt->chr->uuid);

    if (uuid16 == 0x2A55 && ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return sc_cp_write(ctxt->om);
    }
    if (ctxt->op != BLE_GATT_ACCESS_OP_READ_CHR) return 0;

    switch (uuid16) {
    case 0x2A54: // RSC Feature
        os_mbuf_append(ctxt->om, &RSC_FEATURE_FLAGS, sizeof(RSC_FEATURE_FLAGS));
        break;
    case 0x2A5D: // Sensor Location
        os_mbuf_append(ctxt->om, &SENSOR_LOCATION, sizeof(SENSOR_LOCATION));
        break;
    }

    return 0;
}

// Device Information Service
static const char *DIS_MANUFACTURER = "TreadLink";
static const char *DIS_MODEL = "TL-1";

static int dis_chr_access(uint16_t conn_handle, uint16_t attr_handle,
                          struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    uint16_t uuid16 = ble_uuid_u16(ctxt->chr->uuid);
    const char *val = NULL;

    switch (uuid16) {
    case 0x2A29: val = DIS_MANUFACTURER; break;
    case 0x2A24: val = DIS_MODEL; break;
    case 0x2A26: val = esp_app_get_description()->version; break;
    }

    if (val && ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        os_mbuf_append(ctxt->om, val, strlen(val));
    }
    return 0;
}

// GATT service definitions
static const struct ble_gatt_svc_def rsc_svcs[] = {
    {
        // Device Information Service (0x180A)
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = BLE_UUID16_DECLARE(0x180A),
        .characteristics = (struct ble_gatt_chr_def[]) {
            {
                .uuid = BLE_UUID16_DECLARE(0x2A29), // Manufacturer Name
                .access_cb = dis_chr_access,
                .flags = BLE_GATT_CHR_F_READ,
            },
            {
                .uuid = BLE_UUID16_DECLARE(0x2A24), // Model Number
                .access_cb = dis_chr_access,
                .flags = BLE_GATT_CHR_F_READ,
            },
            {
                .uuid = BLE_UUID16_DECLARE(0x2A26), // Firmware Revision
                .access_cb = dis_chr_access,
                .flags = BLE_GATT_CHR_F_READ,
            },
            {0},
        },
    },
    {
        // RSC Service (0x1814)
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = BLE_UUID16_DECLARE(0x1814),
        .characteristics = (struct ble_gatt_chr_def[]) {
            {
                .uuid = BLE_UUID16_DECLARE(0x2A53), // RSC Measurement
                .access_cb = rsc_chr_access,
                .val_handle = &s_rsc_measurement_handle,
                .flags = BLE_GATT_CHR_F_NOTIFY,
            },
            {
                .uuid = BLE_UUID16_DECLARE(0x2A54), // RSC Feature
                .access_cb = rsc_chr_access,
                .flags = BLE_GATT_CHR_F_READ,
            },
            {
                .uuid = BLE_UUID16_DECLARE(0x2A5D), // Sensor Location
                .access_cb = rsc_chr_access,
                .flags = BLE_GATT_CHR_F_READ,
            },
            {
                // Mandatory with Total Distance support. Kept last so the
                // other handles do not move for watches that cached them.
                .uuid = BLE_UUID16_DECLARE(0x2A55), // SC Control Point
                .access_cb = rsc_chr_access,
                .val_handle = &s_sc_cp_handle,
                .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_INDICATE,
            },
            {0},
        },
    },
    {0},
};

// GAP event handler
static int rsc_gap_event(struct ble_gap_event *event, void *arg)
{
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status == 0) {
            s_conn_handle = event->connect.conn_handle;
            s_connected = true;
            s_notifications_enabled = false;
            s_sc_cp_indications_enabled = false;
            s_sc_cp_busy = false;
            rsc_log('I', "Garmin connected");
            if (s_conn_cb) s_conn_cb(true);
        } else {
            rsc_server_start_advertising();
        }
        break;

    case BLE_GAP_EVENT_DISCONNECT: {
        uint8_t reason = event->disconnect.reason;
        const char *reason_str = "unknown";
        switch (reason) {
            case 0x13: reason_str = "remote terminated"; break;
            case 0x16: reason_str = "local terminated"; break;
            case 0x08: reason_str = "timeout"; break;
            case 0x05: reason_str = "auth failure"; break;
            case 0x06: reason_str = "key missing"; break;
            case 0x22: reason_str = "LL timeout"; break;
        }
        rsc_log('W', "Garmin disconnected (0x%02X: %s)", reason, reason_str);
        s_connected = false;
        s_notifications_enabled = false;
        s_sc_cp_indications_enabled = false;
        s_sc_cp_busy = false;
        s_first_notify_logged = false;
        if (s_conn_cb) s_conn_cb(false);
        rsc_server_start_advertising();
        break;
    }

    case BLE_GAP_EVENT_SUBSCRIBE:
        if (event->subscribe.attr_handle == s_rsc_measurement_handle) {
            s_notifications_enabled = event->subscribe.cur_notify;
            rsc_log('I', "Garmin %s RSC notifications",
                    event->subscribe.cur_notify ? "enabled" : "disabled");
        } else if (event->subscribe.attr_handle == s_sc_cp_handle) {
            s_sc_cp_indications_enabled = event->subscribe.cur_indicate;
        }
        break;

    case BLE_GAP_EVENT_NOTIFY_TX:
        // Status 0 means sent; anything else ends the procedure (confirmed or failed)
        if (event->notify_tx.indication && event->notify_tx.status != 0 &&
            event->notify_tx.attr_handle == s_sc_cp_handle) {
            s_sc_cp_busy = false;
        }
        break;

    case BLE_GAP_EVENT_ENC_CHANGE:
        if (event->enc_change.status != 0) {
            rsc_log('E', "Encryption failed (status=%d)", event->enc_change.status);
        }
        break;

    case BLE_GAP_EVENT_PASSKEY_ACTION:
        if (event->passkey.params.action == BLE_SM_IOACT_NUMCMP) {
            struct ble_sm_io pk = {0};
            pk.action = BLE_SM_IOACT_NUMCMP;
            pk.numcmp_accept = 1;
            ble_sm_inject_io(event->passkey.conn_handle, &pk);
        }
        break;

    case BLE_GAP_EVENT_REPEAT_PAIRING: {
        struct ble_gap_conn_desc desc;
        int rc = ble_gap_conn_find(event->repeat_pairing.conn_handle, &desc);
        if (rc == 0) {
            ble_store_util_delete_peer(&desc.peer_id_addr);
        }
        return BLE_GAP_REPEAT_PAIRING_RETRY;
    }

    case BLE_GAP_EVENT_ADV_COMPLETE:
        rsc_server_start_advertising();
        break;

    default:
        break;
    }

    return 0;
}

static esp_err_t send_measurement(const rsc_data_t *data);

// Runs on the NimBLE host task. A dropped or silent treadmill must not leave
// the watch showing the last pace: send zeros, keeping the total distance.
static void stale_data_cb(struct ble_npl_event *ev)
{
    portENTER_CRITICAL(&s_data_lock);
    rsc_data_t data = s_last_data;
    bool stale = s_have_data &&
                 xTaskGetTickCount() - s_last_data_tick >= pdMS_TO_TICKS(STALE_DATA_MS);
    portEXIT_CRITICAL(&s_data_lock);

    if (stale) {
        data.speed_256ths_mps = 0;
        data.cadence_spm = 0;
        data.stride_length_cm = 0;
        data.is_running = false;
        send_measurement(&data);
    }

    ble_npl_callout_reset(&s_stale_callout, ble_npl_time_ms_to_ticks32(STALE_CHECK_MS));
}

esp_err_t rsc_server_init(rsc_conn_cb_t conn_cb, rsc_log_cb_t log_cb)
{
    s_conn_cb = conn_cb;
    s_log_cb = log_cb;
    s_connected = false;
    s_notifications_enabled = false;

    int rc = ble_gatts_count_cfg(rsc_svcs);
    if (rc != 0) {
        ESP_LOGE(TAG, "GATT count_cfg failed: %d", rc);
        return ESP_FAIL;
    }

    rc = ble_gatts_add_svcs(rsc_svcs);
    if (rc != 0) {
        ESP_LOGE(TAG, "GATT add_svcs failed: %d", rc);
        return ESP_FAIL;
    }

    ble_npl_event_init(&s_sc_cp_event, sc_cp_indicate, NULL);
    ble_npl_callout_init(&s_stale_callout, nimble_port_get_dflt_eventq(), stale_data_cb, NULL);
    ble_npl_callout_reset(&s_stale_callout, ble_npl_time_ms_to_ticks32(STALE_CHECK_MS));

    ESP_LOGI(TAG, "RSC server initialized");
    return ESP_OK;
}

esp_err_t rsc_server_start_advertising(void)
{
    struct ble_gap_adv_params adv_params = {
        .conn_mode = BLE_GAP_CONN_MODE_UND,
        .disc_mode = BLE_GAP_DISC_MODE_GEN,
        .itvl_min = 0x00A0,
        .itvl_max = 0x0190,
    };

    struct ble_hs_adv_fields adv_fields = {0};
    adv_fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    adv_fields.uuids16 = (ble_uuid16_t[]){BLE_UUID16_INIT(0x1814)};
    adv_fields.num_uuids16 = 1;
    adv_fields.uuids16_is_complete = 1;
    adv_fields.appearance = 0x0441;
    adv_fields.appearance_is_present = 1;

    int rc = ble_gap_adv_set_fields(&adv_fields);
    if (rc != 0) {
        ESP_LOGE(TAG, "Set adv fields failed: %d", rc);
        return ESP_FAIL;
    }

    struct ble_hs_adv_fields rsp_fields = {0};
    rsp_fields.name = (uint8_t *)ble_svc_gap_device_name();
    rsp_fields.name_len = strlen(ble_svc_gap_device_name());
    rsp_fields.name_is_complete = 1;

    rc = ble_gap_adv_rsp_set_fields(&rsp_fields);
    if (rc != 0) {
        ESP_LOGE(TAG, "Set scan rsp fields failed: %d", rc);
        return ESP_FAIL;
    }

    rc = ble_gap_adv_start(BLE_OWN_ADDR_PUBLIC, NULL, BLE_HS_FOREVER,
                            &adv_params, rsc_gap_event, NULL);
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        ESP_LOGE(TAG, "Advertising start failed: %d", rc);
        return ESP_FAIL;
    }

    return ESP_OK;
}

esp_err_t rsc_server_notify(const rsc_data_t *data)
{
    portENTER_CRITICAL(&s_data_lock);
    s_last_data = *data;
    s_last_data_tick = xTaskGetTickCount();
    s_have_data = true;
    portEXIT_CRITICAL(&s_data_lock);

    return send_measurement(data);
}

static esp_err_t send_measurement(const rsc_data_t *data)
{
    if (!s_connected || !s_notifications_enabled) {
        ESP_LOGD(TAG, "Notify skip: conn=%d notif=%d", s_connected, s_notifications_enabled);
        return ESP_OK;
    }

    uint8_t buf[10];
    uint8_t offset = 0;

    uint8_t flags = (1 << 1); // total distance present
    if (data->is_running) flags |= (1 << 2);
    buf[offset++] = flags;

    buf[offset++] = data->speed_256ths_mps & 0xFF;
    buf[offset++] = (data->speed_256ths_mps >> 8) & 0xFF;

    buf[offset++] = data->cadence_spm;

    uint32_t distance_dm = data->total_distance_dm + s_distance_offset_dm;
    buf[offset++] = distance_dm & 0xFF;
    buf[offset++] = (distance_dm >> 8) & 0xFF;
    buf[offset++] = (distance_dm >> 16) & 0xFF;
    buf[offset++] = (distance_dm >> 24) & 0xFF;

    struct os_mbuf *om = ble_hs_mbuf_from_flat(buf, offset);
    if (om == NULL) {
        ESP_LOGD(TAG, "mbuf alloc failed, skipping notify");
        return ESP_ERR_NO_MEM;
    }

    int rc = ble_gatts_notify_custom(s_conn_handle, s_rsc_measurement_handle, om);
    if (rc == 0) {
        if (!s_first_notify_logged) {
            s_first_notify_logged = true;
            rsc_log('I', "RSC data flowing (spd=%d cad=%d)",
                    data->speed_256ths_mps, data->cadence_spm);
        }
    } else if (rc == BLE_HS_ENOMEM) {
        ESP_LOGD(TAG, "Notify backpressure, will retry next cycle");
    } else {
        rsc_log('E', "RSC notify failed: %d", rc);
    }

    return rc == 0 ? ESP_OK : ESP_FAIL;
}

bool rsc_server_is_connected(void)
{
    return s_connected;
}
