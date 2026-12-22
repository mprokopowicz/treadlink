#include "ota_update.h"
#include <stdlib.h>
#include <string.h>
#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_ota_ops.h"
#include "sdkconfig.h"

#define CHUNK_SIZE 4096
// Consecutive receive timeouts before the upload is abandoned
#define MAX_TIMEOUTS 6
// Image header and first segment header, then the app description
#define DESC_OFFSET (sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t))
#define HEADER_SIZE (DESC_OFFSET + sizeof(esp_app_desc_t))

_Static_assert(HEADER_SIZE < CHUNK_SIZE, "header must fit in one chunk");

static int receive(httpd_req_t *req, uint8_t *buf, size_t size)
{
    int n = HTTPD_SOCK_ERR_TIMEOUT;
    for (int i = 0; i < MAX_TIMEOUTS && n == HTTPD_SOCK_ERR_TIMEOUT; i++) {
        n = httpd_req_recv(req, (char *)buf, size);
    }
    return n;
}

// Why the image cannot be used, or NULL
static const char *check_header(const uint8_t *data)
{
    esp_image_header_t image;
    esp_app_desc_t desc;
    memcpy(&image, data, sizeof(image));
    memcpy(&desc, data + DESC_OFFSET, sizeof(desc));

    if (image.magic != ESP_IMAGE_HEADER_MAGIC || desc.magic_word != ESP_APP_DESC_MAGIC_WORD) {
        return "Not a firmware image: choose firmware.bin";
    }
    if (image.chip_id != CONFIG_IDF_FIRMWARE_CHIP_ID) {
        return "Firmware is for a different chip";
    }
    if (strncmp(desc.project_name, esp_app_get_description()->project_name,
                sizeof(desc.project_name)) != 0) {
        return "Not a TreadLink firmware";
    }
    return NULL;
}

const char *ota_update_receive(httpd_req_t *req)
{
    const esp_partition_t *slot = esp_ota_get_next_update_partition(NULL);
    if (!slot) return "No update slot: flash once over USB first";
    if (req->content_len < HEADER_SIZE || req->content_len > slot->size) return "Wrong file size";

    uint8_t *buf = malloc(CHUNK_SIZE);
    if (!buf) return "Out of memory";

    const char *error = NULL;
    esp_ota_handle_t ota = 0;
    bool started = false;
    size_t received = 0, buffered = 0;

    while (received < req->content_len && !error) {
        size_t want = req->content_len - received;
        if (want > CHUNK_SIZE - buffered) want = CHUNK_SIZE - buffered;
        int n = receive(req, buf + buffered, want);
        if (n <= 0) {
            error = "Upload interrupted";
            break;
        }
        received += n;
        buffered += n;

        // Nothing is erased until the header has been checked
        if (!started) {
            if (buffered < HEADER_SIZE) continue;
            error = check_header(buf);
            if (error) break;
            // Refused while the running firmware is itself unconfirmed
            if (esp_ota_begin(slot, OTA_WITH_SEQUENTIAL_WRITES, &ota) != ESP_OK) {
                error = "Could not start: wait a minute and try again";
                break;
            }
            started = true;
        }
        if (esp_ota_write(ota, buf, buffered) != ESP_OK) error = "Flash write failed";
        buffered = 0;
    }
    free(buf);

    if (error) {
        if (started) esp_ota_abort(ota);
        return error;
    }
    // Verifies the image's checksum and hash
    if (esp_ota_end(ota) != ESP_OK) return "Firmware image is damaged";
    if (esp_ota_set_boot_partition(slot) != ESP_OK) return "Could not switch to the new firmware";
    return NULL;
}

bool ota_update_confirm(void)
{
    esp_ota_img_states_t state;
    return esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) == ESP_OK &&
           state == ESP_OTA_IMG_PENDING_VERIFY &&
           esp_ota_mark_app_valid_cancel_rollback() == ESP_OK;
}
