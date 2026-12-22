#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_http_server.h"

// Returns the bytes read into buf, or <= 0 if the source failed
typedef int (*ota_read_fn)(void *ctx, uint8_t *buf, size_t size);
typedef void (*ota_progress_fn)(size_t written, size_t total);

// Write a firmware image of length bytes into the spare app slot and select it
// for the next boot. Returns NULL on success, or why it was refused. Only one
// update runs at a time. The caller checks authorisation before and restarts
// after. progress may be NULL.
const char *ota_update_write(ota_read_fn read, void *ctx, size_t length,
                             ota_progress_fn progress);

// ota_update_write() from the body of an upload request
const char *ota_update_receive(httpd_req_t *req);

// Keep the running firmware: cancels the pending rollback after an update.
// Returns true if there was one to cancel.
bool ota_update_confirm(void);
