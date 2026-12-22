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

// Distance sent to the watch. It never decreases. Kept as a double so that the
// fractions added by each sample are not lost.
static double s_total_distance_dm;
static int64_t s_last_update_us;      // For speed integration, 0 when stopped

// Treadmill odometer tracking
static bool s_odometer_seen;          // Has reported a non-zero distance
static bool s_odometer_zeroed;        // Has read 0 since s_odometer_last_m
static uint32_t s_odometer_last_m;
static double s_odometer_offset_dm;   // Added to the odometer reading

// Last converted speed for UI
static float s_display_speed_kmh;

#define RUNNING_THRESHOLD_KMH 6.0f
#define MPH_TO_KMH 1.60934f
// How far the total may run ahead of the odometer before the odometer is
// re-based onto it
#define ODOMETER_REBASE_DM 100.0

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
static void apply_odometer(uint32_t odometer_m)
{
    double odometer_dm = odometer_m * 10.0;

    if (!s_odometer_seen) {
        s_odometer_seen = true;
        s_odometer_offset_dm = s_total_distance_dm > odometer_dm
                                   ? s_total_distance_dm - odometer_dm : 0.0;
    } else if (odometer_m == 0) {
        // A new session, or a stray 0 (e.g. while paused): hold the total until
        // the next reading tells which. Re-basing on 0 here would count the
        // whole distance twice if the old value came back.
        s_odometer_zeroed = true;
        return;
    } else if (odometer_m < s_odometer_last_m) {
        // The treadmill restarted its odometer: carry on from the current
        // total. If it was seen at 0, this reading is all new distance.
        s_odometer_offset_dm = s_total_distance_dm - (s_odometer_zeroed ? 0.0 : odometer_dm);
    } else if (s_total_distance_dm - (s_odometer_offset_dm + odometer_dm) > ODOMETER_REBASE_DM) {
        // Distance was integrated without the odometer (e.g. a simulation)
        s_odometer_offset_dm = s_total_distance_dm - odometer_dm;
    }
    s_odometer_zeroed = false;
    s_odometer_last_m = odometer_m;

    if (s_odometer_offset_dm + odometer_dm > s_total_distance_dm) {
        s_total_distance_dm = s_odometer_offset_dm + odometer_dm;
    }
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
    s_odometer_seen = false;
    s_odometer_zeroed = false;
    s_odometer_last_m = 0;
    s_odometer_offset_dm = 0.0;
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
    rsc.speed_256ths_mps = (uint16_t)(speed_mps * 256.0f);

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

    // Distance: prefer the treadmill odometer, fall back to speed integration.
    // An odometer that has only ever read 0 is treated as absent; after that,
    // 0 is a real reading (the treadmill started a new session).
    if (ftms->has_distance && (s_odometer_seen || ftms->total_distance_m > 0)) {
        apply_odometer(ftms->total_distance_m);
    } else if (speed_mps > 0.01f && dt_s > 0.0f && dt_s < 5.0f) {
        s_total_distance_dm += (double)speed_mps * dt_s * 10.0;
    }
    rsc.total_distance_dm = (uint32_t)s_total_distance_dm;

    unlock();
    return rsc;
}

rsc_data_t data_bridge_stop(void)
{
    rsc_data_t rsc = {0};

    lock();
    s_display_speed_kmh = 0.0f;
    s_last_update_us = 0;
    rsc.total_distance_dm = (uint32_t)s_total_distance_dm;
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
