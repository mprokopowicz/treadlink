#include "release_update.h"
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "ota_update.h"
#include "sdkconfig.h"
#include "web_server.h"
#include "web_util.h"

// Whoever can publish a release here can install firmware on the device
#define RELEASES_URL "https://github.com/mprokopowicz/treadlink/releases"
// Written by the release workflow; its "version" is the release's tag
#define MANIFEST_URL RELEASES_URL "/latest/download/manifest.json"

#define MANIFEST_MAX 2048
#define MAX_REDIRECTS 5
#define TASK_STACK 10240
#define RESTART_DELAY_MS 3000

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static release_status_t s_status = { .state = RELEASE_IDLE, .error = "" };

static void set_state(release_state_t state, const char *error)
{
    taskENTER_CRITICAL(&s_lock);
    s_status.state = state;
    s_status.error = error;
    taskEXIT_CRITICAL(&s_lock);
}

void release_update_get_status(release_status_t *out)
{
    taskENTER_CRITICAL(&s_lock);
    *out = s_status;
    taskEXIT_CRITICAL(&s_lock);
}

// GET url, following redirects (only to other https addresses). On success the
// body is ready to read and NULL is returned. The caller cleans up *client.
static const char *open_url(const char *url, esp_http_client_handle_t *client, int64_t *length)
{
    const esp_http_client_config_t config = {
        .url = url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 20000,
        // GitHub redirects to long signed addresses
        .buffer_size = 4096,
        .buffer_size_tx = 4096,
    };
    *client = esp_http_client_init(&config);
    if (!*client) return "Out of memory";

    for (int i = 0; i <= MAX_REDIRECTS; i++) {
        if (esp_http_client_open(*client, 0) != ESP_OK) return "Could not connect to GitHub";
        *length = esp_http_client_fetch_headers(*client);
        if (*length < 0) return "No answer from GitHub";

        int status = esp_http_client_get_status_code(*client);
        if (status == 200) return NULL;
        if (status == 404) return "The latest release has no firmware (yet)";
        if (status != 301 && status != 302 && status != 303 && status != 307 && status != 308) {
            return "GitHub refused the request";
        }
        if (esp_http_client_set_redirection(*client) != ESP_OK ||
            esp_http_client_get_transport_type(*client) != HTTP_TRANSPORT_OVER_SSL) {
            return "Bad redirect from GitHub";
        }
        esp_http_client_close(*client);
    }
    return "Too many redirects";
}

// Read the latest release's tag into s_status.latest
static const char *fetch_latest(void)
{
    static char body[MANIFEST_MAX]; // one release task at a time
    esp_http_client_handle_t client = NULL;
    int64_t length = 0;
    const char *error = open_url(MANIFEST_URL, &client, &length);

    size_t got = 0;
    while (!error) {
        int n = esp_http_client_read(client, body + got, sizeof(body) - 1 - got);
        if (n < 0) error = "Download interrupted";
        if (n <= 0) break;
        got += n;
        if (got == sizeof(body) - 1) error = "Release information is too large";
    }
    if (client) esp_http_client_cleanup(client);
    if (error) return error;
    body[got] = '\0';

    cJSON *json = cJSON_Parse(body);
    const cJSON *version = cJSON_GetObjectItem(json, "version");
    if (!cJSON_IsString(version) || strlen(version->valuestring) >= sizeof(s_status.latest) ||
        // Also rejects anything that does not belong in the download URL
        !web_util_version_newer(version->valuestring, "0.0.0")) {
        error = "Release information is not understood";
    } else {
        taskENTER_CRITICAL(&s_lock);
        strcpy(s_status.latest, version->valuestring);
        taskEXIT_CRITICAL(&s_lock);
    }
    cJSON_Delete(json);
    return error;
}

static void check_task(void *arg)
{
    web_log('I', "Checking for updates (%u KB memory free)",
            (unsigned)(esp_get_free_heap_size() / 1024));
    const char *error = fetch_latest();
    if (error) {
        web_log('E', "Update check failed: %s", error);
        set_state(RELEASE_FAILED, error);
    } else {
        release_status_t status;
        release_update_get_status(&status);
        bool newer = web_util_version_newer(status.latest, esp_app_get_description()->version);
        web_log('I', "Latest release is %s", status.latest);
        set_state(newer ? RELEASE_AVAILABLE : RELEASE_UP_TO_DATE, "");
    }
    vTaskDelete(NULL);
}

static int read_download(void *ctx, uint8_t *buf, size_t size)
{
    return esp_http_client_read(ctx, (char *)buf, size);
}

static void on_progress(size_t written, size_t total)
{
    taskENTER_CRITICAL(&s_lock);
    s_status.progress = (int)((uint64_t)written * 100 / total);
    taskEXIT_CRITICAL(&s_lock);
}

static void install_task(void *arg)
{
    release_status_t status;
    release_update_get_status(&status);
    char url[160];
    snprintf(url, sizeof(url), RELEASES_URL "/download/%s/treadlink-" CONFIG_IDF_TARGET "-firmware.bin",
             status.latest);
    web_log('I', "Downloading %s (%u KB memory free)", status.latest,
            (unsigned)(esp_get_free_heap_size() / 1024));

    esp_http_client_handle_t client = NULL;
    int64_t length = 0;
    const char *error = open_url(url, &client, &length);
    if (!error && length == 0) error = "GitHub did not give the file size";
    if (!error) error = ota_update_write(read_download, client, (size_t)length, on_progress);
    if (client) esp_http_client_cleanup(client);

    if (error) {
        web_log('E', "Update failed: %s", error);
        set_state(RELEASE_FAILED, error);
        vTaskDelete(NULL);
    }
    web_log('I', "Firmware updated, restarting...");
    set_state(RELEASE_INSTALLED, "");
    vTaskDelay(pdMS_TO_TICKS(RESTART_DELAY_MS));
    esp_restart();
}

static bool start(release_state_t state, TaskFunction_t task)
{
    taskENTER_CRITICAL(&s_lock);
    bool busy = s_status.state == RELEASE_CHECKING || s_status.state == RELEASE_DOWNLOADING ||
                s_status.state == RELEASE_INSTALLED;
    // Installing needs a newer version from a check, perhaps after a failed try
    bool known = web_util_version_newer(s_status.latest, esp_app_get_description()->version);
    bool allowed = !busy && (state != RELEASE_DOWNLOADING || known);
    if (allowed) {
        s_status.state = state;
        s_status.error = "";
        s_status.progress = 0;
    }
    taskEXIT_CRITICAL(&s_lock);
    if (!allowed) return false;

    // Below the web server's priority, so the page can follow the progress
    if (xTaskCreate(task, "release", TASK_STACK, NULL, 4, NULL) != pdPASS) {
        set_state(RELEASE_FAILED, "Out of memory");
        return false;
    }
    return true;
}

bool release_update_check(void)
{
    return start(RELEASE_CHECKING, check_task);
}

bool release_update_install(void)
{
    return start(RELEASE_DOWNLOADING, install_task);
}
