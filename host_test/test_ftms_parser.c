// Host tests for the FTMS Treadmill Data parser. Build and run:
//   cc -Wall -Wextra -Werror -Icomponents/ble_ftms_client/include \
//      host_test/test_ftms_parser.c components/ble_ftms_client/ftms_parser.c

#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ftms_parser.h"

#define MORE_DATA   0x0001
#define AVG_SPEED   0x0002
#define DISTANCE    0x0004
#define INCLINE     0x0008
#define HEART_RATE  0x0100
#define ELAPSED     0x0400

#define SPEED       1234
#define METERS      0x012345
#define GRADE       (-25)

static void put16(uint8_t *buf, size_t *len, uint16_t v)
{
    buf[(*len)++] = v & 0xFF;
    buf[(*len)++] = v >> 8;
}

// A packet laid out as the flags say, with the values above
static size_t build(uint8_t *buf, uint16_t flags)
{
    size_t len = 0;
    put16(buf, &len, flags);
    if (!(flags & MORE_DATA)) put16(buf, &len, SPEED);
    if (flags & AVG_SPEED) put16(buf, &len, 999);
    if (flags & DISTANCE) {
        put16(buf, &len, METERS & 0xFFFF);
        buf[len++] = METERS >> 16;
    }
    if (flags & INCLINE) {
        put16(buf, &len, (uint16_t)GRADE);
        put16(buf, &len, 7); // ramp angle
    }
    if (flags & HEART_RATE) buf[len++] = 150;
    if (flags & ELAPSED) put16(buf, &len, 300);
    return len;
}

// Feed from a buffer of exactly len bytes, so a sanitizer catches over-reads
static bool feed(ftms_parser_t *p, const uint8_t *data, size_t len, ftms_record_t *out)
{
    uint8_t *copy = malloc(len ? len : 1);
    assert(copy);
    memcpy(copy, data, len);
    bool done = ftms_parser_feed(p, copy, len, out);
    free(copy);
    return done;
}

static void check(const ftms_record_t *r, uint16_t flags)
{
    assert(r->speed_001kmh == SPEED);
    assert(r->has_distance == !!(flags & DISTANCE));
    assert(r->total_distance_m == ((flags & DISTANCE) ? METERS : 0));
    assert(r->has_incline == !!(flags & INCLINE));
    assert(r->incline_01pct == ((flags & INCLINE) ? GRADE : 0));
}

static void test_flag_combinations(void)
{
    const uint16_t bits[] = {AVG_SPEED, DISTANCE, INCLINE, HEART_RATE, ELAPSED};
    const unsigned count = sizeof(bits) / sizeof(bits[0]);

    for (unsigned mask = 0; mask < (1u << count); mask++) {
        uint16_t flags = 0;
        for (unsigned i = 0; i < count; i++) {
            if (mask & (1u << i)) flags |= bits[i];
        }

        ftms_parser_t p;
        ftms_parser_reset(&p);
        uint8_t buf[32];
        ftms_record_t r;
        assert(feed(&p, buf, build(buf, flags), &r));
        check(&r, flags);
    }
}

static void test_split_records(void)
{
    ftms_parser_t p;
    ftms_parser_reset(&p);
    uint8_t buf[32];
    ftms_record_t r;
    memset(&r, 0xAA, sizeof(r));
    ftms_record_t untouched = r;

    // Fields spread over three packets; speed comes with the last one
    assert(!feed(&p, buf, build(buf, MORE_DATA | DISTANCE), &r));
    assert(!feed(&p, buf, build(buf, MORE_DATA | INCLINE | HEART_RATE), &r));
    assert(memcmp(&r, &untouched, sizeof(r)) == 0);
    assert(feed(&p, buf, build(buf, ELAPSED), &r));
    check(&r, DISTANCE | INCLINE);

    // Nothing carries over into the next record
    assert(feed(&p, buf, build(buf, 0), &r));
    check(&r, 0);

    // A partial packet with no fields at all is only the two flag bytes
    assert(!feed(&p, buf, build(buf, MORE_DATA), &r));
    assert(feed(&p, buf, build(buf, DISTANCE), &r));
    check(&r, DISTANCE);

    // Reset drops a half-received record
    assert(!feed(&p, buf, build(buf, MORE_DATA | DISTANCE), &r));
    ftms_parser_reset(&p);
    assert(feed(&p, buf, build(buf, 0), &r));
    check(&r, 0);

    // A More Data packet without speed must not be read as speed
    const uint8_t hr_and_time[] = {0x01, 0x05, 150, 0x2C, 0x01};
    assert(!feed(&p, hr_and_time, sizeof(hr_and_time), &r));
}

static void test_short_packets(void)
{
    const uint16_t all = AVG_SPEED | DISTANCE | INCLINE;
    const uint16_t variants[] = {all, all | MORE_DATA};

    for (unsigned v = 0; v < 2; v++) {
        uint8_t buf[32];
        size_t full = build(buf, variants[v]);

        for (size_t len = 0; len < full; len++) {
            ftms_parser_t p;
            ftms_parser_reset(&p);
            uint8_t first[32];
            ftms_record_t r;
            // A truncated packet also discards what was collected before it
            assert(!feed(&p, first, build(first, MORE_DATA | DISTANCE), &r));
            assert(!feed(&p, buf, len, &r));
            assert(feed(&p, first, build(first, 0), &r));
            check(&r, 0);
        }
    }
}

int main(void)
{
    test_flag_combinations();
    test_split_records();
    test_short_packets();
    printf("ftms_parser: all tests passed\n");
    return 0;
}
