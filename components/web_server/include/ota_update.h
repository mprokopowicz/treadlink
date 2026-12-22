#pragma once

#include <stdbool.h>
#include "esp_http_server.h"

// Read a firmware image from the request body into the spare app slot and select
// it for the next boot. Returns NULL on success, or why it was refused. The
// caller checks authorisation before and restarts after.
const char *ota_update_receive(httpd_req_t *req);

// Keep the running firmware: cancels the pending rollback after an update.
// Returns true if there was one to cancel.
bool ota_update_confirm(void);
