#pragma once

// FTMS Treadmill Data (0x2ACD) parser. Plain C with no ESP-IDF dependencies,
// so it can be tested on a host.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint16_t speed_001kmh;       // Instantaneous speed in 0.01 km/h
    int16_t  incline_01pct;      // Incline in 0.1% (signed)
    uint32_t total_distance_m;   // Total distance in meters
    bool     has_incline;
    bool     has_distance;
} ftms_record_t;

// A record may be split over several notifications; this holds the fields
// received so far.
typedef struct {
    ftms_record_t partial;
} ftms_parser_t;

void ftms_parser_reset(ftms_parser_t *parser);

// Feed one notification. Returns true and fills *out when it completes a record
// (More Data flag clear). Returns false for partial or truncated packets.
bool ftms_parser_feed(ftms_parser_t *parser, const uint8_t *data, size_t len,
                      ftms_record_t *out);
