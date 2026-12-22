#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "config_store.h"

// Input from FTMS treadmill
typedef struct {
    uint16_t speed_001kmh;       // Speed in 0.01 km/h (0.01 mph from some treadmills)
    int16_t  incline_01pct;      // Incline in 0.1% (signed)
    uint32_t total_distance_m;   // Treadmill's distance counter, nominally meters
    bool     has_incline;
    bool     has_distance;
} ftms_treadmill_data_t;

// Output for RSC (footpod)
typedef struct {
    uint16_t speed_256ths_mps;   // Speed in m/s * 256
    uint8_t  cadence_spm;        // Cadence in steps/min (both feet)
    uint16_t stride_length_cm;   // Stride length in cm
    uint32_t total_distance_dm;  // Distance since boot in decimeters, never decreases
    uint32_t session_distance_dm; // Distance in the treadmill's current session
    bool     is_running;         // Walking vs running flag
} rsc_data_t;

// Call before any other data_bridge function. All functions are thread safe.
void data_bridge_init(const treadlink_config_t *config);
void data_bridge_update_config(const treadlink_config_t *config);

// apply_unit_quirk: the sample comes from the treadmill, so convert it from mph
// if treadmill_sends_mph is set. Pass false for simulated data (already metric).
rsc_data_t data_bridge_convert(const ftms_treadmill_data_t *ftms, bool apply_unit_quirk);

// No current data (treadmill gone or silent): returns zero speed and cadence
// with the distance so far
rsc_data_t data_bridge_stop(void);

// Get the last converted speed in real km/h for UI display
float data_bridge_get_display_speed_kmh(void);
bool data_bridge_treadmill_sends_mph(void);
bool data_bridge_cadence_per_foot(void);
