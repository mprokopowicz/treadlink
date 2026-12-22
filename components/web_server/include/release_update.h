// Updates from the GitHub releases of this fork
#pragma once

#include <stdbool.h>

typedef enum {
    RELEASE_IDLE,
    RELEASE_CHECKING,
    RELEASE_UP_TO_DATE,
    RELEASE_AVAILABLE,
    RELEASE_DOWNLOADING,
    RELEASE_INSTALLED,      // about to restart
    RELEASE_FAILED,
} release_state_t;

typedef struct {
    release_state_t state;
    char latest[24];        // tag of the latest release, "" until checked
    int progress;           // percent downloaded
    const char *error;      // "" unless state is RELEASE_FAILED
} release_status_t;

// Both run in the background: follow them with release_update_get_status().
// They return false if one is already running, or, for install, if no newer
// release has been found. The device restarts after a successful install.
bool release_update_check(void);
bool release_update_install(void);

void release_update_get_status(release_status_t *out);
