#include "config_store.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_log.h"
#include <string.h>
#include <math.h>

static const char *TAG = "config_store";
static const char *NVS_NAMESPACE = "treadlink";
static const char *NVS_KEY = "config";
// Settings added after v1.0.0 have their own keys, so the blob above keeps its
// layout and saved settings survive firmware updates (and downgrades).
static const char *NVS_KEY_SENDS_MPH = "sends_mph";
static const char *NVS_KEY_CAD_FOOT = "cad_foot";
static const char *NVS_KEY_AP_PASS = "ap_pass";
static const char *NVS_KEY_WEB_PIN = "web_pin";

// Layout of the "config" blob. Do not change it.
typedef struct {
    char treadmill_addr[18];
    uint8_t treadmill_addr_type;
    char treadmill_name[32];
    bool auto_connect;
    float cadence_factor;
    float cadence_offset;
    bool speed_is_mph;
    uint8_t wifi_mode;
    char wifi_ssid[33];
    char wifi_pass[65];
} config_blob_t;

// Fields that exist in both the blob and treadlink_config_t
#define COPY_BLOB_FIELDS(dst, src) do { \
    memcpy((dst)->treadmill_addr, (src)->treadmill_addr, sizeof((dst)->treadmill_addr)); \
    (dst)->treadmill_addr_type = (src)->treadmill_addr_type; \
    memcpy((dst)->treadmill_name, (src)->treadmill_name, sizeof((dst)->treadmill_name)); \
    (dst)->auto_connect = (src)->auto_connect; \
    (dst)->cadence_factor = (src)->cadence_factor; \
    (dst)->cadence_offset = (src)->cadence_offset; \
    (dst)->speed_is_mph = (src)->speed_is_mph; \
    (dst)->wifi_mode = (src)->wifi_mode; \
    memcpy((dst)->wifi_ssid, (src)->wifi_ssid, sizeof((dst)->wifi_ssid)); \
    memcpy((dst)->wifi_pass, (src)->wifi_pass, sizeof((dst)->wifi_pass)); \
} while (0)

esp_err_t config_store_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS partition issue, erasing...");
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    return err;
}

void config_store_defaults(treadlink_config_t *config)
{
    memset(config, 0, sizeof(*config));
    config->auto_connect = true;
    config->cadence_factor = 1.4f;
    config->cadence_offset = 120.0f;
    config->wifi_mode = 0; // AP
    strcpy(config->ap_pass, CONFIG_AP_PASS_DEFAULT);
}

static void load_blob(nvs_handle_t handle, treadlink_config_t *config)
{
    config_blob_t blob;
    size_t len = sizeof(blob);
    esp_err_t err = nvs_get_blob(handle, NVS_KEY, &blob, &len);
    if (err != ESP_OK || len != sizeof(blob)) {
        ESP_LOGW(TAG, "Config read failed or size mismatch, using defaults");
        return;
    }
    COPY_BLOB_FIELDS(config, &blob);

    // Make sure the strings are terminated
    config->treadmill_addr[sizeof(config->treadmill_addr) - 1] = '\0';
    config->treadmill_name[sizeof(config->treadmill_name) - 1] = '\0';
    config->wifi_ssid[sizeof(config->wifi_ssid) - 1] = '\0';
    config->wifi_pass[sizeof(config->wifi_pass) - 1] = '\0';
    if (config->wifi_mode != 0) config->wifi_mode = 1;

    // Validate loaded float values
    if (!isfinite(config->cadence_factor) || config->cadence_factor < 0.0f || config->cadence_factor > 10.0f)
        config->cadence_factor = 1.4f;
    if (!isfinite(config->cadence_offset) || config->cadence_offset < 0.0f || config->cadence_offset > 250.0f)
        config->cadence_offset = 120.0f;
}

esp_err_t config_store_load(treadlink_config_t *config)
{
    config_store_defaults(config);

    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "No saved config, using defaults");
        return ESP_OK;
    }

    load_blob(handle, config);

    // Before this key existed, speed_is_mph also meant "treadmill sends mph"
    uint8_t flag;
    config->treadmill_sends_mph = config->speed_is_mph;
    if (nvs_get_u8(handle, NVS_KEY_SENDS_MPH, &flag) == ESP_OK) {
        config->treadmill_sends_mph = (flag != 0);
    }
    if (nvs_get_u8(handle, NVS_KEY_CAD_FOOT, &flag) == ESP_OK) {
        config->cadence_per_foot = (flag != 0);
    }

    size_t len = sizeof(config->ap_pass);
    err = nvs_get_str(handle, NVS_KEY_AP_PASS, config->ap_pass, &len);
    if (err != ESP_OK || len < 8 + 1 || len > 63 + 1) { // len includes the NUL
        strcpy(config->ap_pass, CONFIG_AP_PASS_DEFAULT);
    }
    len = sizeof(config->web_pin);
    if (nvs_get_str(handle, NVS_KEY_WEB_PIN, config->web_pin, &len) != ESP_OK) {
        config->web_pin[0] = '\0';
    }

    nvs_close(handle);
    return ESP_OK;
}

esp_err_t config_store_save(const treadlink_config_t *config)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "NVS open failed: %s", esp_err_to_name(err));
        return err;
    }

    config_blob_t blob;
    memset(&blob, 0, sizeof(blob)); // padding too: unchanged data is not rewritten
    COPY_BLOB_FIELDS(&blob, config);

    err = nvs_set_blob(handle, NVS_KEY, &blob, sizeof(blob));
    if (err == ESP_OK) err = nvs_set_u8(handle, NVS_KEY_SENDS_MPH, config->treadmill_sends_mph);
    if (err == ESP_OK) err = nvs_set_u8(handle, NVS_KEY_CAD_FOOT, config->cadence_per_foot);
    if (err == ESP_OK) err = nvs_set_str(handle, NVS_KEY_AP_PASS, config->ap_pass);
    if (err == ESP_OK) err = nvs_set_str(handle, NVS_KEY_WEB_PIN, config->web_pin);
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);

    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Config saved");
    } else {
        ESP_LOGE(TAG, "Config save failed: %s", esp_err_to_name(err));
    }
    return err;
}
