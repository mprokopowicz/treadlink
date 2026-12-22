#include "web_server.h"
#include "web_util.h"
#include "ota_update.h"
#include "release_update.h"
#include "wifi_manager.h"
#include "esp_app_desc.h"
#include "config_store.h"
#include "data_bridge.h"
#include "ble_ftms_client.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_random.h"
#include "cJSON.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <math.h>

static const char *TAG = "web_server";

#include "index_html.h"

_Static_assert(CJSON_NESTING_LIMIT <= 8, "set CONFIG_CJSON_NESTING_LIMIT=8 (delete old sdkconfig.<env>)");

// --- Log ring buffer ---
#define LOG_MAX_ENTRIES 50
#define LOG_MAX_LEN 128

// Speed limit for control and simulation, in real km/h
#define MAX_SPEED_KMH 25.0
#define MPH_TO_KMH 1.60934

// How long a control request waits for the treadmill's answer
#define CONTROL_WAIT_MS 1000
// Wrong PINs in a row before all PINs are refused for a while
#define PIN_MAX_FAILURES 5
#define PIN_LOCKOUT_MS 60000
// Our requests are flat objects
#define JSON_MAX_DEPTH 4

typedef struct {
    uint32_t id;
    char level;
    char text[LOG_MAX_LEN];
} log_entry_t;

static log_entry_t s_log_ring[LOG_MAX_ENTRIES];
static uint32_t s_log_write_idx;
static uint32_t s_log_next_id = 1;

// Simulate callback
static web_simulate_cb_t s_simulate_cb;

// Settings the handlers need on every request (only touched by the httpd task
// after web_server_init)
static bool s_speed_is_mph;     // display unit of the web UI
static char s_web_pin[17];      // empty = no PIN
static uint32_t s_boot_id;      // lets the page notice a restart
static uint8_t s_pin_failures;
static TickType_t s_pin_locked_at;

// Shared state protected by mutex
static SemaphoreHandle_t s_mutex;
static struct {
    float speed_kmh;
    uint8_t cadence_spm;
    uint32_t distance_m;
    float incline_pct;
    bool treadmill_connected;
    bool garmin_connected;
    char treadmill_name[32];
    char treadmill_addr[18];
} s_live_data;

// --- Log API ---

void web_log(char level, const char *fmt, ...)
{
    if (!s_mutex) return;
    xSemaphoreTake(s_mutex, portMAX_DELAY);

    log_entry_t *e = &s_log_ring[s_log_write_idx % LOG_MAX_ENTRIES];
    e->id = s_log_next_id++;
    e->level = level;

    va_list args;
    va_start(args, fmt);
    vsnprintf(e->text, LOG_MAX_LEN, fmt, args);
    va_end(args);

    s_log_write_idx++;
    xSemaphoreGive(s_mutex);
}

// --- Request helpers ---

static esp_err_t send_json(httpd_req_t *req, const char *status, const char *body)
{
    if (status) {
        httpd_resp_set_status(req, status);
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, body);
    return ESP_OK;
}

// False if the header is missing or does not fit
static bool get_header(httpd_req_t *req, const char *name, char *buf, size_t size)
{
    return httpd_req_get_hdr_value_str(req, name, buf, size) == ESP_OK;
}

// Reject requests addressed to another name (DNS rebinding). Sends the response
// and returns false on failure.
static bool check_host(httpd_req_t *req, char *host, size_t size)
{
    if (get_header(req, "Host", host, size) && web_util_host_allowed(host)) {
        return true;
    }
    send_json(req, "403 Forbidden",
              "{\"error\":\"bad_host\",\"msg\":\"Open TreadLink by its IP address\"}");
    return false;
}

static bool check_get(httpd_req_t *req)
{
    char host[72];
    return check_host(req, host, sizeof(host));
}

static bool pin_matches(const char *pin)
{
    size_t len = strlen(s_web_pin);
    if (strlen(pin) != len) return false;
    unsigned char diff = 0;
    for (size_t i = 0; i < len; i++) {
        diff |= (unsigned char)(pin[i] ^ s_web_pin[i]);
    }
    return diff == 0;
}

// Checks for every state-changing request. The Content-Type requirement forces
// a CORS preflight, which we never answer, on cross-site requests.
static bool check_write(httpd_req_t *req, bool (*type_ok)(const char *))
{
    char host[72];
    if (!check_host(req, host, sizeof(host))) return false;

    if (httpd_req_get_hdr_value_len(req, "Origin") > 0) {
        char origin[80];
        if (!get_header(req, "Origin", origin, sizeof(origin)) ||
            !web_util_origin_matches(origin, host)) {
            send_json(req, "403 Forbidden", "{\"error\":\"bad_origin\"}");
            return false;
        }
    }

    char type[64];
    if (!get_header(req, "Content-Type", type, sizeof(type)) || !type_ok(type)) {
        send_json(req, "415 Unsupported Media Type", "{\"error\":\"wrong_content_type\"}");
        return false;
    }

    if (s_web_pin[0] != '\0') {
        char pin[32];
        bool given = httpd_req_get_hdr_value_len(req, "X-TreadLink-PIN") > 0;
        if (given && s_pin_failures >= PIN_MAX_FAILURES) {
            if (xTaskGetTickCount() - s_pin_locked_at < pdMS_TO_TICKS(PIN_LOCKOUT_MS)) {
                send_json(req, "429 Too Many Requests",
                          "{\"error\":\"locked\",\"msg\":\"Too many wrong PINs, wait a minute\"}");
                return false;
            }
            s_pin_failures = 0;
        }
        if (!given || !get_header(req, "X-TreadLink-PIN", pin, sizeof(pin)) || !pin_matches(pin)) {
            if (given) {
                web_log('W', "Wrong web PIN");
                if (++s_pin_failures >= PIN_MAX_FAILURES) s_pin_locked_at = xTaskGetTickCount();
                vTaskDelay(pdMS_TO_TICKS(250)); // slow down guessing
            }
            send_json(req, "401 Unauthorized", "{\"error\":\"bad_pin\",\"msg\":\"PIN required\"}");
            return false;
        }
        s_pin_failures = 0;
    }
    return true;
}

static bool check_post(httpd_req_t *req)
{
    return check_write(req, web_util_is_json_type);
}

// Read and parse the whole body. Sends the error response and returns NULL on failure.
static cJSON *read_json_body(httpd_req_t *req)
{
    static char buf[1024]; // handlers all run in the single httpd task

    if (req->content_len == 0) {
        send_json(req, "400 Bad Request", "{\"error\":\"no_body\"}");
        return NULL;
    }
    if (req->content_len >= sizeof(buf)) {
        send_json(req, "413 Content Too Large", "{\"error\":\"too_large\"}");
        return NULL;
    }

    size_t got = 0;
    int timeouts = 0;
    while (got < req->content_len) {
        int n = httpd_req_recv(req, buf + got, req->content_len - got);
        if (n == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts < 3) continue;
        if (n <= 0) {
            send_json(req, "400 Bad Request", "{\"error\":\"incomplete_body\"}");
            return NULL;
        }
        got += n;
    }
    buf[got] = '\0';

    cJSON *json = web_util_json_depth_ok(buf, JSON_MAX_DEPTH) ? cJSON_Parse(buf) : NULL;
    if (!json) {
        send_json(req, "400 Bad Request", "{\"error\":\"invalid_json\"}");
    }
    return json;
}

static const char *control_result_str(ftms_ctrl_result_t result)
{
    switch (result) {
    case FTMS_CTRL_PENDING: return "pending";
    case FTMS_CTRL_OK:      return "ok";
    case FTMS_CTRL_FAILED:  return "failed";
    default:                return "none";
    }
}

static double clamp(double v, double min, double max)
{
    return v < min ? min : (v > max ? max : v);
}

// --- Handlers ---

static esp_err_t handler_index(httpd_req_t *req)
{
    if (!check_get(req)) return ESP_OK;

    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    httpd_resp_send(req, (const char *)INDEX_HTML_GZ, INDEX_HTML_GZ_LEN);
    return ESP_OK;
}

static esp_err_t handler_status(httpd_req_t *req)
{
    if (!check_get(req)) return ESP_OK;

    static char buf[768];
    char name_esc[sizeof(s_live_data.treadmill_name) * 6];
    char addr_esc[sizeof(s_live_data.treadmill_addr) * 6];
    ftms_state_t ftms_state = ftms_client_get_state();
    bool reconnecting = (ftms_state == FTMS_STATE_RECONNECTING);
    uint16_t recon_attempts = ftms_client_get_reconnect_attempts();

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    // Return zeroed data fields when treadmill not connected (avoids stale sim data)
    float speed = s_live_data.treadmill_connected ? s_live_data.speed_kmh : 0;
    uint8_t cadence = s_live_data.treadmill_connected ? s_live_data.cadence_spm : 0;
    uint32_t distance = s_live_data.treadmill_connected ? s_live_data.distance_m : 0;
    float incline = s_live_data.treadmill_connected ? s_live_data.incline_pct : 0;
    web_util_json_escape(name_esc, sizeof(name_esc), s_live_data.treadmill_name);
    web_util_json_escape(addr_esc, sizeof(addr_esc), s_live_data.treadmill_addr);
    int len = snprintf(buf, sizeof(buf),
        "{\"treadmill_connected\":%s,\"garmin_connected\":%s,"
        "\"speed_kmh\":%.2f,\"cadence_spm\":%u,\"distance_m\":%lu,"
        "\"incline_pct\":%.1f,\"speed_is_mph\":%s,"
        "\"treadmill_name\":\"%s\",\"treadmill_addr\":\"%s\","
        "\"has_control\":%s,\"control_result\":\"%s\","
        "\"reconnecting\":%s,\"reconnect_attempts\":%u,\"boot_id\":%lu}",
        s_live_data.treadmill_connected ? "true" : "false",
        s_live_data.garmin_connected ? "true" : "false",
        (double)speed,
        (unsigned)cadence,
        (unsigned long)distance,
        (double)incline,
        s_speed_is_mph ? "true" : "false",
        name_esc,
        addr_esc,
        ftms_client_has_control() ? "true" : "false",
        control_result_str(ftms_client_get_control_result()),
        reconnecting ? "true" : "false",
        (unsigned)recon_attempts,
        (unsigned long)s_boot_id);
    xSemaphoreGive(s_mutex);

    if (len < 0 || len >= (int)sizeof(buf)) {
        return send_json(req, "500 Internal Server Error", "{\"error\":\"too_large\"}");
    }
    return send_json(req, NULL, buf);
}

static esp_err_t handler_log(httpd_req_t *req)
{
    if (!check_get(req)) return ESP_OK;

    uint32_t after_id = 0;
    char query[32];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char val[16];
        if (httpd_query_key_value(query, "after", val, sizeof(val)) == ESP_OK) {
            after_id = (uint32_t)atoi(val);
        }
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    uint32_t next_id = s_log_next_id;
    xSemaphoreGive(s_mutex);

    // An id we never issued is from before a restart: send everything
    if (after_id >= next_id) after_id = 0;

    uint32_t id = next_id > LOG_MAX_ENTRIES ? next_id - LOG_MAX_ENTRIES : 1;
    if (id <= after_id) id = after_id + 1;

    // Sent one entry at a time, so no buffer for the whole log is needed
    static char escaped[LOG_MAX_LEN * 6];
    static char line[sizeof(escaped) + 64];
    bool first = true;

    httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_sendstr_chunk(req, "[");
    for (; id < next_id && err == ESP_OK; id++) {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        const log_entry_t *e = &s_log_ring[(id - 1) % LOG_MAX_ENTRIES];
        bool present = (e->id == id); // may have been overwritten meanwhile
        char level = e->level;
        if (present) {
            web_util_json_escape(escaped, sizeof(escaped), e->text);
        }
        xSemaphoreGive(s_mutex);

        if (!present) continue;
        snprintf(line, sizeof(line), "%s{\"id\":%lu,\"level\":\"%c\",\"text\":\"%s\"}",
                 first ? "" : ",", (unsigned long)id, level, escaped);
        err = httpd_resp_sendstr_chunk(req, line);
        first = false;
    }
    if (err == ESP_OK) err = httpd_resp_sendstr_chunk(req, "]");
    if (err == ESP_OK) err = httpd_resp_sendstr_chunk(req, NULL);
    return err;
}

static esp_err_t send_treadmill_busy(httpd_req_t *req)
{
    return send_json(req, "409 Conflict",
                     "{\"error\":\"treadmill_connected\",\"msg\":\"Disconnect the treadmill first\"}");
}

static esp_err_t handler_scan(httpd_req_t *req)
{
    if (!check_post(req)) return ESP_OK;
    if (ftms_client_is_connected()) return send_treadmill_busy(req);

    ftms_client_clear_scan_results();
    esp_err_t err = ftms_client_scan_start();
    if (err == ESP_OK) {
        web_log('I', "Scanning for FTMS treadmills...");
        return send_json(req, NULL, "{\"status\":\"scanning\"}");
    }
    if (err == ESP_ERR_INVALID_STATE) return send_treadmill_busy(req);
    web_log('E', "Scan start failed");
    return send_json(req, "500 Internal Server Error", "{\"error\":\"scan_failed\"}");
}

static esp_err_t handler_scan_results(httpd_req_t *req)
{
    if (!check_get(req)) return ESP_OK;

    uint8_t count = 0;
    const ftms_scan_result_t *results = ftms_client_get_scan_results(&count);

    httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_sendstr_chunk(req, "[");
    for (int i = 0; i < count && err == ESP_OK; i++) {
        char name_esc[sizeof(results[i].name) * 6];
        web_util_json_escape(name_esc, sizeof(name_esc), results[i].name);
        char line[sizeof(name_esc) + 96];
        snprintf(line, sizeof(line),
            "%s{\"addr\":\"%02X:%02X:%02X:%02X:%02X:%02X\","
            "\"addr_type\":%u,\"name\":\"%s\",\"rssi\":%d}",
            i ? "," : "",
            results[i].addr[5], results[i].addr[4], results[i].addr[3],
            results[i].addr[2], results[i].addr[1], results[i].addr[0],
            (unsigned)results[i].addr_type, name_esc, results[i].rssi);
        err = httpd_resp_sendstr_chunk(req, line);
    }
    if (err == ESP_OK) err = httpd_resp_sendstr_chunk(req, "]");
    if (err == ESP_OK) err = httpd_resp_sendstr_chunk(req, NULL);
    return err;
}

static bool parse_addr(const char *str, uint8_t addr[6])
{
    unsigned int a[6];
    if (sscanf(str, "%02X:%02X:%02X:%02X:%02X:%02X",
               &a[0], &a[1], &a[2], &a[3], &a[4], &a[5]) != 6) {
        return false;
    }
    for (int i = 0; i < 6; i++) {
        addr[i] = (uint8_t)a[5 - i];
    }
    return true;
}

static esp_err_t handler_connect(httpd_req_t *req)
{
    if (!check_post(req)) return ESP_OK;
    if (ftms_client_is_connected()) return send_treadmill_busy(req);

    cJSON *json = read_json_body(req);
    if (!json) return ESP_OK;

    const cJSON *addr_item = cJSON_GetObjectItem(json, "addr");
    const cJSON *type_item = cJSON_GetObjectItem(json, "addr_type");

    if (!cJSON_IsString(addr_item)) {
        cJSON_Delete(json);
        return send_json(req, "400 Bad Request", "{\"error\":\"missing_addr\"}");
    }

    uint8_t addr[6];
    if (!parse_addr(addr_item->valuestring, addr)) {
        cJSON_Delete(json);
        return send_json(req, "400 Bad Request", "{\"error\":\"bad_addr\"}");
    }

    uint8_t addr_type = cJSON_IsNumber(type_item) ? (uint8_t)clamp(type_item->valuedouble, 0, 3) : 0;
    const cJSON *name_item = cJSON_GetObjectItem(json, "name");
    char treadmill_name[32] = {0};
    if (cJSON_IsString(name_item) && name_item->valuestring[0] != '\0') {
        strncpy(treadmill_name, name_item->valuestring, sizeof(treadmill_name) - 1);
        // The name comes from the air: drop control characters
        for (char *p = treadmill_name; *p; p++) {
            if ((unsigned char)*p < 0x20 || *p == 0x7F) *p = ' ';
        }
    }
    cJSON_Delete(json);

    web_log('I', "Connecting to %s...", treadmill_name[0] ? treadmill_name : "treadmill");
    esp_err_t err = ftms_client_connect(addr, addr_type);
    if (err == ESP_ERR_INVALID_STATE) return send_treadmill_busy(req);
    if (err != ESP_OK) {
        // The client keeps retrying this address, so save it all the same
        web_log('W', "Connect attempt failed, retrying");
    }

    // Save treadmill address + name for auto-connect and UI display
    treadlink_config_t cfg;
    config_store_load(&cfg);
    snprintf(cfg.treadmill_addr, sizeof(cfg.treadmill_addr),
             "%02X:%02X:%02X:%02X:%02X:%02X",
             addr[5], addr[4], addr[3], addr[2], addr[1], addr[0]);
    cfg.treadmill_addr_type = addr_type;
    memcpy(cfg.treadmill_name, treadmill_name, sizeof(cfg.treadmill_name));
    if (config_store_save(&cfg) != ESP_OK) {
        web_log('E', "Could not save the treadmill for auto-connect");
    }

    // Update cached display info
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    memcpy(s_live_data.treadmill_name, treadmill_name, sizeof(s_live_data.treadmill_name));
    memcpy(s_live_data.treadmill_addr, cfg.treadmill_addr, sizeof(s_live_data.treadmill_addr));
    xSemaphoreGive(s_mutex);

    return send_json(req, NULL, "{\"status\":\"connecting\"}");
}

static esp_err_t handler_disconnect(httpd_req_t *req)
{
    if (!check_post(req)) return ESP_OK;

    ftms_client_disconnect();
    web_log('I', "Disconnecting from treadmill");
    return send_json(req, NULL, "{\"status\":\"disconnecting\"}");
}

static esp_err_t handler_config_get(httpd_req_t *req)
{
    if (!check_get(req)) return ESP_OK;

    treadlink_config_t config;
    config_store_load(&config);

    char name_esc[sizeof(config.treadmill_name) * 6];
    char addr_esc[sizeof(config.treadmill_addr) * 6];
    char ssid_esc[sizeof(config.wifi_ssid) * 6];
    web_util_json_escape(name_esc, sizeof(name_esc), config.treadmill_name);
    web_util_json_escape(addr_esc, sizeof(addr_esc), config.treadmill_addr);
    web_util_json_escape(ssid_esc, sizeof(ssid_esc), config.wifi_ssid);

    const esp_app_desc_t *app = esp_app_get_description();
    char version_esc[sizeof(app->version) * 6];
    web_util_json_escape(version_esc, sizeof(version_esc), app->version);
    // Differs for every build, unlike the version of a modified checkout
    char build_id[9];
    esp_app_get_elf_sha256(build_id, sizeof(build_id));

    // Passwords and the PIN are never sent back
    static char buf[1024];
    int len = snprintf(buf, sizeof(buf),
        "{\"treadmill_addr\":\"%s\",\"treadmill_name\":\"%s\","
        "\"auto_connect\":%s,\"cadence_factor\":%.2f,"
        "\"cadence_offset\":%.1f,\"speed_is_mph\":%s,"
        "\"treadmill_sends_mph\":%s,\"cadence_per_foot\":%s,"
        "\"wifi_mode\":%u,\"wifi_ssid\":\"%s\",\"pin_set\":%s,"
        "\"firmware\":\"%s, build %s\"}",
        addr_esc, name_esc,
        config.auto_connect ? "true" : "false",
        (double)config.cadence_factor,
        (double)config.cadence_offset,
        config.speed_is_mph ? "true" : "false",
        config.treadmill_sends_mph ? "true" : "false",
        config.cadence_per_foot ? "true" : "false",
        (unsigned)config.wifi_mode, ssid_esc,
        config.web_pin[0] ? "true" : "false",
        version_esc, build_id);

    if (len < 0 || len >= (int)sizeof(buf)) {
        return send_json(req, "500 Internal Server Error", "{\"error\":\"too_large\"}");
    }
    return send_json(req, NULL, buf);
}

static bool is_printable_ascii(const char *s, char lowest)
{
    for (; *s; s++) {
        if (*s < lowest || *s > 0x7E) return false;
    }
    return true;
}

// Merge the posted fields into config. Returns NULL, or why they are refused.
static const char *apply_config(const cJSON *json, treadlink_config_t *config)
{
    const cJSON *item;
    if ((item = cJSON_GetObjectItem(json, "cadence_factor")) && cJSON_IsNumber(item))
        config->cadence_factor = (float)item->valuedouble;
    if ((item = cJSON_GetObjectItem(json, "cadence_offset")) && cJSON_IsNumber(item))
        config->cadence_offset = (float)item->valuedouble;
    if ((item = cJSON_GetObjectItem(json, "auto_connect")) && cJSON_IsBool(item))
        config->auto_connect = cJSON_IsTrue(item);
    if ((item = cJSON_GetObjectItem(json, "speed_is_mph")) && cJSON_IsBool(item))
        config->speed_is_mph = cJSON_IsTrue(item);
    if ((item = cJSON_GetObjectItem(json, "treadmill_sends_mph")) && cJSON_IsBool(item))
        config->treadmill_sends_mph = cJSON_IsTrue(item);
    if ((item = cJSON_GetObjectItem(json, "cadence_per_foot")) && cJSON_IsBool(item))
        config->cadence_per_foot = cJSON_IsTrue(item);

    if ((item = cJSON_GetObjectItem(json, "wifi_mode")) && cJSON_IsNumber(item)) {
        if (item->valuedouble != 0 && item->valuedouble != 1) return "Unknown WiFi mode";
        config->wifi_mode = (uint8_t)item->valuedouble;
    }

    bool ssid_changed = false;
    if ((item = cJSON_GetObjectItem(json, "wifi_ssid")) && cJSON_IsString(item)) {
        if (strlen(item->valuestring) >= sizeof(config->wifi_ssid)) return "Network name is too long";
        ssid_changed = strcmp(config->wifi_ssid, item->valuestring) != 0;
        strcpy(config->wifi_ssid, item->valuestring);
    }
    // An empty password keeps the saved one, but never for another network
    const cJSON *pass = cJSON_GetObjectItem(json, "wifi_pass");
    if (cJSON_IsString(pass) && pass->valuestring[0] != '\0') {
        size_t len = strlen(pass->valuestring);
        if (len < 8 || len > 64) return "WiFi password must be 8-64 characters";
        strcpy(config->wifi_pass, pass->valuestring);
    } else if (ssid_changed) {
        config->wifi_pass[0] = '\0';
    }

    if ((item = cJSON_GetObjectItem(json, "ap_pass")) && cJSON_IsString(item) &&
        item->valuestring[0] != '\0') {
        size_t len = strlen(item->valuestring);
        if (len < 8 || len > 63 || !is_printable_ascii(item->valuestring, ' ')) {
            return "Hotspot password must be 8-63 characters";
        }
        strcpy(config->ap_pass, item->valuestring);
    }
    // An empty PIN removes it
    if ((item = cJSON_GetObjectItem(json, "web_pin")) && cJSON_IsString(item)) {
        size_t len = strlen(item->valuestring);
        if (len != 0 && (len < 4 || len >= sizeof(config->web_pin) ||
                         !is_printable_ascii(item->valuestring, '!'))) {
            return "PIN must be 4-16 characters without spaces";
        }
        strcpy(config->web_pin, item->valuestring);
    }

    if (config->wifi_mode == 1 && config->wifi_ssid[0] == '\0') return "Enter a network name";

    // Validate config bounds
    if (config->cadence_factor < 0.0f || config->cadence_factor > 10.0f) config->cadence_factor = 1.4f;
    if (config->cadence_offset < 0.0f || config->cadence_offset > 250.0f) config->cadence_offset = 120.0f;
    return NULL;
}

static esp_err_t handler_config_post(httpd_req_t *req)
{
    if (!check_post(req)) return ESP_OK;

    cJSON *json = read_json_body(req);
    if (!json) return ESP_OK;

    // Single NVS load — use as both old (for diff) and base (for merge)
    treadlink_config_t old_config, config;
    config_store_load(&old_config);
    config = old_config;

    const char *refused = apply_config(json, &config);
    cJSON_Delete(json);
    if (refused) {
        char body[128];
        snprintf(body, sizeof(body), "{\"error\":\"invalid_config\",\"msg\":\"%s\"}", refused);
        return send_json(req, "400 Bad Request", body);
    }

    bool wifi_changed = (old_config.wifi_mode != config.wifi_mode ||
                         strcmp(old_config.wifi_ssid, config.wifi_ssid) != 0 ||
                         strcmp(old_config.wifi_pass, config.wifi_pass) != 0 ||
                         strcmp(old_config.ap_pass, config.ap_pass) != 0);

    if (config_store_save(&config) != ESP_OK) {
        return send_json(req, "500 Internal Server Error", "{\"error\":\"save_failed\"}");
    }
    data_bridge_update_config(&config);
    s_speed_is_mph = config.speed_is_mph;
    memcpy(s_web_pin, config.web_pin, sizeof(s_web_pin));

    if (wifi_changed) {
        web_log('I', "WiFi config changed, restarting...");
        httpd_resp_set_hdr(req, "Connection", "close");
        send_json(req, NULL, "{\"status\":\"saved\",\"restart\":true}");
        vTaskDelay(pdMS_TO_TICKS(1500));
        ota_update_confirm(); // a restart we ask for must not undo an update
        esp_restart();
    }
    web_log('I', "Config saved");
    return send_json(req, NULL, "{\"status\":\"saved\"}");
}

static void format_mac(char *buf, size_t len, const uint8_t mac[6])
{
    static const uint8_t none[6];
    buf[0] = '\0';
    if (memcmp(mac, none, sizeof(none)) != 0) {
        snprintf(buf, len, "%02X:%02X:%02X:%02X:%02X:%02X",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    }
}

static esp_err_t handler_wifi(httpd_req_t *req)
{
    if (!check_get(req)) return ESP_OK;

    wifi_manager_info_t info;
    wifi_manager_get_info(&info);

    char ssid_esc[sizeof(info.ssid) * 6];
    char host_esc[sizeof(info.hostname) * 6];
    web_util_json_escape(ssid_esc, sizeof(ssid_esc), info.ssid);
    web_util_json_escape(host_esc, sizeof(host_esc), info.hostname);
    char mac[18], bssid[18], hotspot_mac[18];
    format_mac(mac, sizeof(mac), info.mac);
    format_mac(bssid, sizeof(bssid), info.bssid);
    format_mac(hotspot_mac, sizeof(hotspot_mac), info.hotspot_mac);

    static char buf[1024];
    int len = snprintf(buf, sizeof(buf),
        "{\"station\":%s,\"connected\":%s,\"hostname\":\"%s\",\"mac\":\"%s\","
        "\"ssid\":\"%s\",\"bssid\":\"%s\",\"rssi\":%d,\"channel\":%u,"
        "\"security\":\"%s\",\"standard\":\"%s\",\"ip\":\"%s\",\"netmask\":\"%s\","
        "\"gateway\":\"%s\",\"dns\":\"%s\",\"hotspot\":%s,\"hotspot_mac\":\"%s\","
        "\"hotspot_channel\":%u,\"hotspot_clients\":%u,\"hotspot_ip\":\"%s\"}",
        info.station ? "true" : "false", info.connected ? "true" : "false", host_esc, mac,
        ssid_esc, bssid, info.rssi, (unsigned)info.channel,
        info.security, info.standard, info.ip, info.netmask,
        info.gateway, info.dns, info.hotspot ? "true" : "false", hotspot_mac,
        (unsigned)info.hotspot_channel, (unsigned)info.hotspot_clients, info.hotspot_ip);

    if (len < 0 || len >= (int)sizeof(buf)) {
        return send_json(req, "500 Internal Server Error", "{\"error\":\"too_large\"}");
    }
    return send_json(req, NULL, buf);
}

// --- Treadmill Control ---

// Answer a queued command with what the treadmill said about it
static esp_err_t send_control_result(httpd_req_t *req, const char *action)
{
    ftms_ctrl_result_t result = ftms_client_get_control_result();
    for (int ms = 0; ms < CONTROL_WAIT_MS && result == FTMS_CTRL_PENDING; ms += 50) {
        vTaskDelay(pdMS_TO_TICKS(50));
        result = ftms_client_get_control_result();
    }

    if (result == FTMS_CTRL_OK) {
        return send_json(req, NULL, "{\"status\":\"ok\"}");
    }
    if (result == FTMS_CTRL_FAILED) {
        web_log('E', "Treadmill rejected %s", action);
        return send_json(req, NULL, "{\"error\":\"rejected\"}");
    }
    // No answer yet: the page follows control_result in /api/status
    return send_json(req, NULL, "{\"status\":\"sent\"}");
}

static esp_err_t handler_control(httpd_req_t *req)
{
    if (!check_post(req)) return ESP_OK;

    cJSON *json = read_json_body(req);
    if (!json) return ESP_OK;

    enum { CMD_INVALID, CMD_SPEED, CMD_INCLINE, CMD_START, CMD_STOP } cmd = CMD_INVALID;
    double value = 0;
    const cJSON *action = cJSON_GetObjectItem(json, "action");
    if (cJSON_IsString(action)) {
        const cJSON *val = NULL;
        if (strcmp(action->valuestring, "set_speed") == 0) {
            val = cJSON_GetObjectItem(json, "speed_kmh");
            if (cJSON_IsNumber(val)) cmd = CMD_SPEED;
        } else if (strcmp(action->valuestring, "set_incline") == 0) {
            val = cJSON_GetObjectItem(json, "incline_pct");
            if (cJSON_IsNumber(val)) cmd = CMD_INCLINE;
        } else if (strcmp(action->valuestring, "start") == 0) {
            cmd = CMD_START;
        } else if (strcmp(action->valuestring, "stop") == 0) {
            cmd = CMD_STOP;
        }
        if (cJSON_IsNumber(val)) value = val->valuedouble;
    }
    cJSON_Delete(json);

    if (cmd == CMD_INVALID) {
        return send_json(req, "400 Bad Request", "{\"error\":\"bad_command\"}");
    }
    if (!ftms_client_has_control()) {
        return send_json(req, NULL,
                         "{\"error\":\"no_control\",\"msg\":\"Treadmill control not available\"}");
    }

    esp_err_t err = ESP_FAIL;
    const char *name = "";
    switch (cmd) {
    case CMD_SPEED: {
        // Requests are in real km/h; the treadmill may expect mph
        double speed = clamp(value, 0, MAX_SPEED_KMH);
        if (data_bridge_treadmill_sends_mph()) speed /= MPH_TO_KMH;
        err = ftms_client_set_target_speed((uint16_t)lround(speed * 100.0));
        name = "the target speed";
        break;
    }
    case CMD_INCLINE:
        err = ftms_client_set_target_incline((int16_t)lround(clamp(value, -5.0, 15.0) * 10.0));
        name = "the target incline";
        break;
    case CMD_START:
        err = ftms_client_start_treadmill();
        web_log('I', "Treadmill start");
        name = "start";
        break;
    case CMD_STOP:
        err = ftms_client_stop_treadmill();
        web_log('I', "Treadmill stop");
        name = "stop";
        break;
    default:
        break;
    }

    if (err != ESP_OK) {
        web_log('E', "Could not send %s", name);
        return send_json(req, NULL, "{\"error\":\"command_failed\"}");
    }
    return send_control_result(req, name);
}

static esp_err_t handler_control_status(httpd_req_t *req)
{
    if (!check_get(req)) return ESP_OK;

    char buf[64];
    snprintf(buf, sizeof(buf),
        "{\"has_control\":%s,\"connected\":%s}",
        ftms_client_has_control() ? "true" : "false",
        ftms_client_is_connected() ? "true" : "false");
    return send_json(req, NULL, buf);
}

// --- Simulate ---

void web_server_set_simulate_callback(web_simulate_cb_t cb)
{
    s_simulate_cb = cb;
}

static esp_err_t handler_simulate(httpd_req_t *req)
{
    if (!check_post(req)) return ESP_OK;
    // Never mix simulated data with a real treadmill
    if (ftms_client_is_connected()) return send_treadmill_busy(req);

    cJSON *json = read_json_body(req);
    if (!json) return ESP_OK;

    if (!s_simulate_cb) {
        cJSON_Delete(json);
        return send_json(req, NULL, "{\"error\":\"no_callback\"}");
    }

    const cJSON *speed_item = cJSON_GetObjectItem(json, "speed_kmh");
    const cJSON *incline_item = cJSON_GetObjectItem(json, "incline_pct");

    ftms_treadmill_data_t ftms = {0};
    if (cJSON_IsNumber(speed_item)) {
        ftms.speed_001kmh = (uint16_t)lround(clamp(speed_item->valuedouble, 0, MAX_SPEED_KMH) * 100.0);
    }
    if (cJSON_IsNumber(incline_item)) {
        ftms.incline_01pct = (int16_t)lround(clamp(incline_item->valuedouble, -5.0, 15.0) * 10.0);
        ftms.has_incline = true;
    }

    cJSON_Delete(json);
    s_simulate_cb(&ftms);

    // Report what was computed, so the page shows what the watch gets
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    unsigned cadence = s_live_data.cadence_spm;
    unsigned long distance = s_live_data.distance_m;
    xSemaphoreGive(s_mutex);

    char buf[80];
    snprintf(buf, sizeof(buf), "{\"status\":\"ok\",\"cadence_spm\":%u,\"distance_m\":%lu}",
             cadence, distance);
    return send_json(req, NULL, buf);
}

// --- Firmware update ---

static esp_err_t handler_update(httpd_req_t *req)
{
    // Whoever can upload firmware owns the device, so a PIN is mandatory
    if (s_web_pin[0] == '\0') {
        return send_json(req, "403 Forbidden",
                         "{\"error\":\"no_pin\",\"msg\":\"Set a web PIN to enable updates\"}");
    }
    if (!check_write(req, web_util_is_binary_type)) return ESP_OK;

    web_log('I', "Firmware update started");
    const char *error = ota_update_receive(req);
    if (error) {
        web_log('E', "Firmware update failed: %s", error);
        char body[128];
        snprintf(body, sizeof(body), "{\"error\":\"update_failed\",\"msg\":\"%s\"}", error);
        return send_json(req, "400 Bad Request", body);
    }

    web_log('I', "Firmware updated, restarting...");
    httpd_resp_set_hdr(req, "Connection", "close");
    send_json(req, NULL, "{\"status\":\"updated\"}");
    vTaskDelay(pdMS_TO_TICKS(1500));
    esp_restart();
    return ESP_OK;
}

// --- Updates from GitHub releases ---

static const char *release_state_str(release_state_t state)
{
    switch (state) {
    case RELEASE_CHECKING:    return "checking";
    case RELEASE_UP_TO_DATE:  return "up_to_date";
    case RELEASE_AVAILABLE:   return "available";
    case RELEASE_DOWNLOADING: return "downloading";
    case RELEASE_INSTALLED:   return "installed";
    case RELEASE_FAILED:      return "failed";
    default:                  return "idle";
    }
}

static esp_err_t handler_release_get(httpd_req_t *req)
{
    if (!check_get(req)) return ESP_OK;

    release_status_t status;
    release_update_get_status(&status);
    const esp_app_desc_t *app = esp_app_get_description();
    char version_esc[sizeof(app->version) * 6];
    web_util_json_escape(version_esc, sizeof(version_esc), app->version);

    // latest is a validated version number and error one of our own strings
    char buf[512];
    snprintf(buf, sizeof(buf),
        "{\"state\":\"%s\",\"current\":\"%s\",\"latest\":\"%s\",\"progress\":%d,\"error\":\"%s\"}",
        release_state_str(status.state), version_esc, status.latest, status.progress, status.error);
    return send_json(req, NULL, buf);
}

static esp_err_t handler_release_post(httpd_req_t *req)
{
    if (!check_post(req)) return ESP_OK;

    cJSON *json = read_json_body(req);
    if (!json) return ESP_OK;
    const cJSON *action = cJSON_GetObjectItem(json, "action");
    bool check = cJSON_IsString(action) && strcmp(action->valuestring, "check") == 0;
    bool install = cJSON_IsString(action) && strcmp(action->valuestring, "install") == 0;
    cJSON_Delete(json);

    if (!check && !install) {
        return send_json(req, "400 Bad Request", "{\"error\":\"bad_command\"}");
    }
    // Same rule as an upload
    if (install && s_web_pin[0] == '\0') {
        return send_json(req, "403 Forbidden",
                         "{\"error\":\"no_pin\",\"msg\":\"Set a web PIN to enable updates\"}");
    }
    if (!(check ? release_update_check() : release_update_install())) {
        return send_json(req, "409 Conflict",
                         "{\"error\":\"busy\",\"msg\":\"Check for updates again in a moment\"}");
    }
    return send_json(req, NULL, "{\"status\":\"started\"}");
}

// --- URI registration ---

static const httpd_uri_t uri_index = {
    .uri = "/", .method = HTTP_GET, .handler = handler_index
};
static const httpd_uri_t uri_status = {
    .uri = "/api/status", .method = HTTP_GET, .handler = handler_status
};
static const httpd_uri_t uri_log = {
    .uri = "/api/log", .method = HTTP_GET, .handler = handler_log
};
static const httpd_uri_t uri_scan = {
    .uri = "/api/scan", .method = HTTP_POST, .handler = handler_scan
};
static const httpd_uri_t uri_scan_results = {
    .uri = "/api/scan/results", .method = HTTP_GET, .handler = handler_scan_results
};
static const httpd_uri_t uri_connect = {
    .uri = "/api/connect", .method = HTTP_POST, .handler = handler_connect
};
static const httpd_uri_t uri_disconnect = {
    .uri = "/api/disconnect", .method = HTTP_POST, .handler = handler_disconnect
};
static const httpd_uri_t uri_config_get = {
    .uri = "/api/config", .method = HTTP_GET, .handler = handler_config_get
};
static const httpd_uri_t uri_config_post = {
    .uri = "/api/config", .method = HTTP_POST, .handler = handler_config_post
};
static const httpd_uri_t uri_control = {
    .uri = "/api/control", .method = HTTP_POST, .handler = handler_control
};
static const httpd_uri_t uri_simulate = {
    .uri = "/api/simulate", .method = HTTP_POST, .handler = handler_simulate
};
static const httpd_uri_t uri_wifi = {
    .uri = "/api/wifi", .method = HTTP_GET, .handler = handler_wifi
};
static const httpd_uri_t uri_release_get = {
    .uri = "/api/release", .method = HTTP_GET, .handler = handler_release_get
};
static const httpd_uri_t uri_release_post = {
    .uri = "/api/release", .method = HTTP_POST, .handler = handler_release_post
};
static const httpd_uri_t uri_update = {
    .uri = "/api/update", .method = HTTP_POST, .handler = handler_update
};
static const httpd_uri_t uri_control_status = {
    .uri = "/api/control/status", .method = HTTP_GET, .handler = handler_control_status
};

esp_err_t web_server_init(void)
{
    s_mutex = xSemaphoreCreateMutex();
    if (s_mutex == NULL) {
        return ESP_ERR_NO_MEM;
    }
    memset(&s_live_data, 0, sizeof(s_live_data));
    memset(s_log_ring, 0, sizeof(s_log_ring));
    s_log_write_idx = 0;
    s_log_next_id = 1;
    s_boot_id = esp_random();

    // Pre-load settings and cached treadmill info from NVS
    treadlink_config_t cfg;
    config_store_load(&cfg);
    s_speed_is_mph = cfg.speed_is_mph;
    memcpy(s_web_pin, cfg.web_pin, sizeof(s_web_pin));
    strncpy(s_live_data.treadmill_name, cfg.treadmill_name, sizeof(s_live_data.treadmill_name) - 1);
    strncpy(s_live_data.treadmill_addr, cfg.treadmill_addr, sizeof(s_live_data.treadmill_addr) - 1);

    return ESP_OK;
}

esp_err_t web_server_start(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.max_uri_handlers = 20;
    // Of lwIP's 10 sockets the server takes 3 for itself. Leave some free for
    // the connection to GitHub when browsers hold all of theirs.
    config.max_open_sockets = 5;
    config.uri_match_fn = httpd_uri_match_wildcard;
    config.stack_size = 8192;
    // Phones that sleep or walk away leave sockets open: reclaim them
    config.lru_purge_enable = true;
    config.keep_alive_enable = true;

    httpd_handle_t server = NULL;
    esp_err_t err = httpd_start(&server, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "HTTP server start failed: %s", esp_err_to_name(err));
        return err;
    }

    httpd_register_uri_handler(server, &uri_index);
    httpd_register_uri_handler(server, &uri_status);
    httpd_register_uri_handler(server, &uri_log);
    httpd_register_uri_handler(server, &uri_scan);
    httpd_register_uri_handler(server, &uri_scan_results);
    httpd_register_uri_handler(server, &uri_connect);
    httpd_register_uri_handler(server, &uri_disconnect);
    httpd_register_uri_handler(server, &uri_config_get);
    httpd_register_uri_handler(server, &uri_config_post);
    httpd_register_uri_handler(server, &uri_control);
    httpd_register_uri_handler(server, &uri_control_status);
    httpd_register_uri_handler(server, &uri_simulate);
    httpd_register_uri_handler(server, &uri_update);
    httpd_register_uri_handler(server, &uri_wifi);
    httpd_register_uri_handler(server, &uri_release_get);
    httpd_register_uri_handler(server, &uri_release_post);

    ESP_LOGI(TAG, "Web server started");
    web_log('I', "TreadLink started");
    return ESP_OK;
}

void web_server_update_data(const ftms_treadmill_data_t *ftms, const rsc_data_t *rsc,
                            bool treadmill_connected, bool garmin_connected)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_live_data.speed_kmh = data_bridge_get_display_speed_kmh();
    s_live_data.cadence_spm = rsc->cadence_spm;
    s_live_data.distance_m = rsc->session_distance_dm / 10;
    s_live_data.incline_pct = ftms->has_incline ? ftms->incline_01pct / 10.0f : 0.0f;
    s_live_data.treadmill_connected = treadmill_connected;
    s_live_data.garmin_connected = garmin_connected;
    xSemaphoreGive(s_mutex);
}

void web_server_set_connection_status(bool treadmill_connected, bool garmin_connected)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    // Clear stale data when the treadmill comes or goes (e.g. left over from a simulation)
    if (treadmill_connected != s_live_data.treadmill_connected) {
        s_live_data.speed_kmh = 0;
        s_live_data.cadence_spm = 0;
        s_live_data.distance_m = 0;
        s_live_data.incline_pct = 0;
    }
    s_live_data.treadmill_connected = treadmill_connected;
    s_live_data.garmin_connected = garmin_connected;
    xSemaphoreGive(s_mutex);
}
