#include "data_bridge.h"
#include <stddef.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "data_bridge";

// Data arrives from the NimBLE host and HTTP server tasks, config from the
// latter, so all state below is guarded by this lock
static SemaphoreHandle_t s_lock;

static float s_cadence_factor = 1.4f;
static float s_cadence_offset = 120.0f;
static bool s_treadmill_sends_mph = false;
static bool s_cadence_per_foot = false;

// Distance sent to the watch, integrated from speed. It never decreases. Kept as
// a double so that the fractions added by each sample are not lost.
static double s_total_distance_dm;
static int64_t s_last_update_us;      // For speed integration, 0 when stopped

// The web UI shows the distance of the treadmill's current session. The
// treadmill's own distance counter is only used to see a new session start:
// its unit cannot be trusted (some count in steps of 10 m, not 1 m).
static double s_session_start_dm;
static uint32_t s_counter_last;       // Last non-zero reading
static double s_counter_zero_dm;      // Total when it dropped to 0, or < 0

// Last converted speed for UI
static float s_display_speed_kmh;

#define RUNNING_THRESHOLD_KMH 6.0f
#define MPH_TO_KMH 1.60934f
// Moved this far while the counter read 0: not just a stray reading
#define NEW_SESSION_DM 50.0

static void lock(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
}

static void unlock(void)
{
    xSemaphoreGive(s_lock);
}

// Call with s_lock held
static void apply_config(const treadlink_config_t *config)
{
    s_cadence_factor = config->cadence_factor;
    s_cadence_offset = config->cadence_offset;
    s_treadmill_sends_mph = config->treadmill_sends_mph;
    s_cadence_per_foot = config->cadence_per_foot;
}

static void log_config(const char *what, const treadlink_config_t *config)
{
    ESP_LOGI(TAG, "%s: factor=%.2f offset=%.1f treadmill_mph=%d per_foot=%d",
             what, config->cadence_factor, config->cadence_offset,
             config->treadmill_sends_mph, config->cadence_per_foot);
}

// Call with s_lock held
static void track_session(uint32_t counter)
{
    if (counter == 0) {
        // A new session, or a stray 0 (e.g. while paused): the next reading
        // tells which
        if (s_counter_last > 0 && s_counter_zero_dm < 0) {
            s_counter_zero_dm = s_total_distance_dm;
        }
        return;
    }
    // A counter in coarse steps can restart on the same value as the last short
    // walk ended on. A stray 0 covers no distance, a new session does.
    bool restarted_at_same = s_counter_zero_dm >= 0 && counter == s_counter_last &&
                             s_total_distance_dm - s_counter_zero_dm > NEW_SESSION_DM;
    if (counter < s_counter_last || restarted_at_same) {
        s_session_start_dm = s_counter_zero_dm >= 0 ? s_counter_zero_dm : s_total_distance_dm;
    }
    s_counter_last = counter;
    s_counter_zero_dm = -1.0;
}

// Call with s_lock held
static void fill_distance(rsc_data_t *rsc)
{
    rsc->total_distance_dm = (uint32_t)s_total_distance_dm;
    rsc->session_distance_dm = (uint32_t)(s_total_distance_dm - s_session_start_dm);
}

void data_bridge_init(const treadlink_config_t *config)
{
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
    }

    lock();
    apply_config(config);
    s_total_distance_dm = 0.0;
    s_last_update_us = 0;
    s_session_start_dm = 0.0;
    s_counter_last = 0;
    s_counter_zero_dm = -1.0;
    s_display_speed_kmh = 0.0f;
    unlock();

    log_config("Data bridge", config);
}

void data_bridge_update_config(const treadlink_config_t *config)
{
    lock();
    apply_config(config);
    unlock();

    log_config("Config updated", config);
}

rsc_data_t data_bridge_convert(const ftms_treadmill_data_t *ftms, bool apply_unit_quirk)
{
    rsc_data_t rsc = {0};

    lock();

    // Convert speed, correcting treadmills that report mph
    float speed_kmh = ftms->speed_001kmh / 100.0f;
    if (apply_unit_quirk && s_treadmill_sends_mph) {
        speed_kmh *= MPH_TO_KMH;
    }
    s_display_speed_kmh = speed_kmh;

    float speed_mps = speed_kmh / 3.6f;
    rsc.speed_256ths_mps = (uint16_t)(speed_mps * 256.0f + 0.5f);

    // Walking vs running (use corrected speed)
    rsc.is_running = (speed_kmh > RUNNING_THRESHOLD_KMH);

    // Cadence estimation from corrected speed
    if (speed_kmh > 0.1f) {
        float cadence = speed_kmh * s_cadence_factor + s_cadence_offset;
        if (cadence < 0) cadence = 0;
        if (cadence > 254) cadence = 254;
        rsc.cadence_spm = (uint8_t)cadence;
    } else {
        rsc.cadence_spm = 0;
    }

    // Stride length from speed and cadence
    if (rsc.cadence_spm > 0) {
        float stride_m = speed_mps / ((float)rsc.cadence_spm / 60.0f);
        rsc.stride_length_cm = (uint16_t)(stride_m * 100.0f);
    }

    // Time since the previous moving sample
    int64_t now_us = esp_timer_get_time();
    float dt_s = s_last_update_us > 0 ? (now_us - s_last_update_us) / 1000000.0f : 0.0f;
    s_last_update_us = speed_mps > 0.01f ? now_us : 0; // reset timer when stopped

    if (speed_mps > 0.01f && dt_s > 0.0f && dt_s < 5.0f) {
        s_total_distance_dm += (double)speed_mps * dt_s * 10.0;
    }
    if (ftms->has_distance) {
        track_session(ftms->total_distance_m);
    }
    fill_distance(&rsc);

    unlock();
    return rsc;
}

rsc_data_t data_bridge_stop(void)
{
    rsc_data_t rsc = {0};

    lock();
    s_display_speed_kmh = 0.0f;
    s_last_update_us = 0;
    fill_distance(&rsc);
    unlock();

    return rsc;
}

float data_bridge_get_display_speed_kmh(void)
{
    lock();
    float speed_kmh = s_display_speed_kmh;
    unlock();
    return speed_kmh;
}

bool data_bridge_treadmill_sends_mph(void)
{
    lock();
    bool sends_mph = s_treadmill_sends_mph;
    unlock();
    return sends_mph;
}

bool data_bridge_cadence_per_foot(void)
{
    lock();
    bool per_foot = s_cadence_per_foot;
    unlock();
    return per_foot;
}
