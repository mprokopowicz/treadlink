#include "ftms_parser.h"
#include <string.h>

// Treadmill Data flags
#define FLAG_MORE_DATA       (1 << 0)   // set: no Instantaneous Speed, record continues
#define FLAG_AVERAGE_SPEED   (1 << 1)
#define FLAG_TOTAL_DISTANCE  (1 << 2)
#define FLAG_INCLINATION     (1 << 3)

void ftms_parser_reset(ftms_parser_t *parser)
{
    memset(parser, 0, sizeof(*parser));
}

bool ftms_parser_feed(ftms_parser_t *parser, const uint8_t *data, size_t len,
                      ftms_record_t *out)
{
    if (len < 2) goto truncated;

    ftms_record_t rec = parser->partial;
    uint16_t flags = data[0] | (data[1] << 8);
    size_t offset = 2;

    // Instantaneous Speed (0.01 km/h), present when More Data is clear
    if (!(flags & FLAG_MORE_DATA)) {
        if (offset + 2 > len) goto truncated;
        rec.speed_001kmh = data[offset] | (data[offset + 1] << 8);
        offset += 2;
    }

    if (flags & FLAG_AVERAGE_SPEED) {
        if (offset + 2 > len) goto truncated;
        offset += 2;
    }

    // Total Distance - 3 bytes uint24
    if (flags & FLAG_TOTAL_DISTANCE) {
        if (offset + 3 > len) goto truncated;
        rec.total_distance_m = (uint32_t)data[offset] |
                               ((uint32_t)data[offset + 1] << 8) |
                               ((uint32_t)data[offset + 2] << 16);
        rec.has_distance = true;
        offset += 3;
    }

    // Inclination + Ramp Angle - sint16 + sint16
    if (flags & FLAG_INCLINATION) {
        if (offset + 4 > len) goto truncated;
        rec.incline_01pct = (int16_t)(data[offset] | (data[offset + 1] << 8));
        rec.has_incline = true;
        offset += 4;
    }

    // Later fields (pace, energy, heart rate, ...) are not used

    if (flags & FLAG_MORE_DATA) {
        parser->partial = rec;
        return false;
    }

    *out = rec;
    ftms_parser_reset(parser);
    return true;

truncated:
    ftms_parser_reset(parser);
    return false;
}
