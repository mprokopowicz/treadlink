// Host tests for components/data_bridge. Run with host_test/run.sh.
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "data_bridge.h"
#include "esp_timer.h"

int64_t stub_time_us = 1000000;

static int s_failures;

#define CHECK(cond) do { \
    if (!(cond)) { \
        printf("%s:%d: check failed: %s\n", __FILE__, __LINE__, #cond); \
        s_failures++; \
    } \
} while (0)

#define CHECK_NEAR(actual, expected, tolerance) do { \
    double a_ = (actual), e_ = (expected); \
    if (fabs(a_ - e_) > (tolerance)) { \
        printf("%s:%d: %s = %g, expected %g\n", __FILE__, __LINE__, #actual, a_, e_); \
        s_failures++; \
    } \
} while (0)

static treadlink_config_t default_config(void)
{
    treadlink_config_t config;
    memset(&config, 0, sizeof(config));
    config.cadence_factor = 1.4f;
    config.cadence_offset = 120.0f;
    return config;
}

static void reset(void)
{
    treadlink_config_t config = default_config();
    data_bridge_init(&config);
}

static void advance_ms(int ms)
{
    stub_time_us += (int64_t)ms * 1000;
}

// A sample from a treadmill without an odometer
static rsc_data_t speed_sample(uint16_t speed)
{
    ftms_treadmill_data_t ftms = { .speed_001kmh = speed };
    return data_bridge_convert(&ftms, true);
}

static rsc_data_t odometer_sample(uint16_t speed, uint32_t distance_m)
{
    ftms_treadmill_data_t ftms = {
        .speed_001kmh = speed,
        .total_distance_m = distance_m,
        .has_distance = true,
    };
    return data_bridge_convert(&ftms, true);
}

// Distance in dm after running at a constant speed, sampled every period_ms
static uint32_t run_for(uint16_t speed, int seconds, int period_ms)
{
    rsc_data_t rsc = speed_sample(speed);
    for (int i = 0; i < seconds * 1000 / period_ms; i++) {
        advance_ms(period_ms);
        rsc = speed_sample(speed);
    }
    return rsc.total_distance_dm;
}

static void test_conversion(void)
{
    reset();
    rsc_data_t rsc = speed_sample(1000); // 10 km/h
    CHECK(rsc.speed_256ths_mps == 711);
    CHECK(rsc.cadence_spm == 134);
    CHECK(rsc.stride_length_cm == 124);
    CHECK(rsc.is_running);
    CHECK_NEAR(data_bridge_get_display_speed_kmh(), 10.0, 0.001);

    rsc = speed_sample(500);
    CHECK(!rsc.is_running);

    rsc = speed_sample(0);
    CHECK(rsc.speed_256ths_mps == 0);
    CHECK(rsc.cadence_spm == 0);
    CHECK(rsc.stride_length_cm == 0);
}

static void test_cadence_limits(void)
{
    treadlink_config_t config = default_config();
    config.cadence_factor = 10.0f;
    config.cadence_offset = 250.0f;
    data_bridge_init(&config);
    CHECK(speed_sample(2000).cadence_spm == 254);

    // Halving for the watch is main's job: the bridge keeps steps/min
    config = default_config();
    config.cadence_per_foot = true;
    data_bridge_init(&config);
    CHECK(data_bridge_cadence_per_foot());
    CHECK(speed_sample(1000).cadence_spm == 134);

    reset();
    CHECK(!data_bridge_cadence_per_foot());
}

// Fractions of a decimeter must not be lost between samples
static void test_distance_rounding(void)
{
    reset();
    CHECK_NEAR(run_for(500, 1800, 1000), 25000, 2);
    reset();
    CHECK_NEAR(run_for(500, 1800, 500), 25000, 2);
    reset();
    CHECK_NEAR(run_for(1000, 1800, 250), 50000, 2);
    reset();
    CHECK_NEAR(run_for(80, 600, 250), 1333, 2); // 0.8 km/h
}

static void test_gaps(void)
{
    reset();
    speed_sample(360); // 1 m/s
    advance_ms(1000);
    CHECK_NEAR(speed_sample(360).total_distance_dm, 10, 1);

    // Nothing is made up for a long silence
    advance_ms(60000);
    CHECK_NEAR(speed_sample(360).total_distance_dm, 10, 1);

    // Nor for the time the belt was stopped
    speed_sample(0);
    advance_ms(3000);
    CHECK_NEAR(speed_sample(360).total_distance_dm, 10, 1);
}

static void test_stop(void)
{
    reset();
    run_for(360, 100, 1000);
    rsc_data_t rsc = data_bridge_stop();
    CHECK(rsc.speed_256ths_mps == 0);
    CHECK(rsc.cadence_spm == 0);
    CHECK(rsc.stride_length_cm == 0);
    CHECK(!rsc.is_running);
    CHECK_NEAR(rsc.total_distance_dm, 1000, 1);
    CHECK_NEAR(data_bridge_get_display_speed_kmh(), 0.0, 0.0);

    advance_ms(2000);
    CHECK_NEAR(speed_sample(360).total_distance_dm, 1000, 1);
}

static void test_odometer(void)
{
    reset();
    CHECK(odometer_sample(1000, 100).total_distance_dm == 1000);
    advance_ms(1000);
    CHECK(odometer_sample(1000, 103).total_distance_dm == 1030);
}

// A new session on the treadmill while the bridge stays on
static void test_odometer_reset(void)
{
    reset();
    CHECK(odometer_sample(1000, 5000).total_distance_dm == 50000);
    for (int i = 0; i < 4; i++) {
        advance_ms(1000);
        CHECK(odometer_sample(1000, 0).total_distance_dm == 50000);
    }
    advance_ms(1000);
    CHECK(odometer_sample(1000, 3).total_distance_dm == 50030);
    advance_ms(1000);
    CHECK(odometer_sample(1000, 6).total_distance_dm == 50060);

    // Restart without a 0 reading in between
    reset();
    odometer_sample(1000, 5000);
    CHECK(odometer_sample(1000, 3).total_distance_dm == 50000);
    CHECK(odometer_sample(1000, 13).total_distance_dm == 50100);
}

static void test_odometer_stray_zero(void)
{
    reset();
    odometer_sample(1000, 1000);
    CHECK(odometer_sample(0, 0).total_distance_dm == 10000);
    CHECK(odometer_sample(1000, 1001).total_distance_dm == 10010);
}

// Some treadmills send the field but never count
static void test_odometer_stuck_at_zero(void)
{
    reset();
    rsc_data_t rsc = odometer_sample(360, 0);
    for (int i = 0; i < 100; i++) {
        advance_ms(1000);
        rsc = odometer_sample(360, 0);
    }
    CHECK_NEAR(rsc.total_distance_dm, 1000, 1);

    // A first reading behind the integrated distance does not step back
    CHECK_NEAR(odometer_sample(360, 90).total_distance_dm, 1000, 1);
    CHECK_NEAR(odometer_sample(360, 95).total_distance_dm, 1050, 1);
}

// Speed and distance of treadmills that report mph
static void test_mph_quirk(void)
{
    treadlink_config_t config = default_config();
    config.treadmill_sends_mph = true;
    data_bridge_init(&config);
    CHECK(data_bridge_treadmill_sends_mph());

    rsc_data_t rsc = speed_sample(600); // 6.0 mph = 9.656 km/h
    CHECK_NEAR(data_bridge_get_display_speed_kmh(), 9.656, 0.001);
    CHECK(rsc.speed_256ths_mps == 686);
    CHECK(rsc.is_running);
    CHECK_NEAR(run_for(600, 600, 1000), 16093, 3);

    // The display unit alone must not rescale anything
    config = default_config();
    config.speed_is_mph = true;
    data_bridge_init(&config);
    CHECK(!data_bridge_treadmill_sends_mph());
    speed_sample(600);
    CHECK_NEAR(data_bridge_get_display_speed_kmh(), 6.0, 0.001);
}

// Simulated samples are metric whatever the treadmill setting says
static void test_simulate(void)
{
    treadlink_config_t config = default_config();
    config.treadmill_sends_mph = true;
    data_bridge_init(&config);

    ftms_treadmill_data_t ftms = { .speed_001kmh = 600 };
    rsc_data_t rsc = data_bridge_convert(&ftms, false);
    CHECK_NEAR(data_bridge_get_display_speed_kmh(), 6.0, 0.001);
    CHECK(rsc.speed_256ths_mps == 426);
    CHECK(!rsc.is_running);

    for (int i = 0; i < 600; i++) {
        advance_ms(1000);
        rsc = data_bridge_convert(&ftms, false);
    }
    CHECK_NEAR(rsc.total_distance_dm, 10000, 2);
}

// Treadmill, then simulation, then the treadmill again
static void test_simulate_between_treadmill_samples(void)
{
    reset();
    odometer_sample(360, 100);
    data_bridge_stop();

    ftms_treadmill_data_t ftms = { .speed_001kmh = 360 };
    data_bridge_convert(&ftms, false);
    for (int i = 0; i < 100; i++) {
        advance_ms(1000);
        data_bridge_convert(&ftms, false);
    }
    data_bridge_stop();

    CHECK_NEAR(odometer_sample(360, 100).total_distance_dm, 2000, 2);
    CHECK_NEAR(odometer_sample(360, 110).total_distance_dm, 2100, 2);
}

// Saving settings mid-run keeps the distance
static void test_update_config(void)
{
    reset();
    run_for(360, 100, 1000);

    treadlink_config_t config = default_config();
    config.treadmill_sends_mph = true;
    config.cadence_per_foot = true;
    data_bridge_update_config(&config);

    CHECK(data_bridge_treadmill_sends_mph());
    CHECK(data_bridge_cadence_per_foot());
    CHECK_NEAR(data_bridge_stop().total_distance_dm, 1000, 1);
}

// Whatever the treadmill does, the watch never sees the distance go down
static void test_distance_never_decreases(void)
{
    reset();
    uint32_t seed = 1, odometer = 0, previous = 0;
    for (int i = 0; i < 20000; i++) {
        seed = seed * 1103515245u + 12345u;
        uint32_t pick = (seed >> 16) % 100;
        uint16_t speed = (seed >> 8) % 2000;
        advance_ms(1000);

        if (pick == 0) odometer = 0;
        else if (pick == 1) odometer /= 2;
        else odometer += pick % 4;

        rsc_data_t rsc;
        if (pick == 2) rsc = data_bridge_stop();
        else if (pick < 20) rsc = speed_sample(speed);
        else rsc = odometer_sample(speed, odometer);

        CHECK(rsc.total_distance_dm >= previous);
        if (rsc.total_distance_dm < previous) return;
        previous = rsc.total_distance_dm;
    }
}

int main(void)
{
    test_conversion();
    test_cadence_limits();
    test_distance_rounding();
    test_gaps();
    test_stop();
    test_odometer();
    test_odometer_reset();
    test_odometer_stray_zero();
    test_odometer_stuck_at_zero();
    test_mph_quirk();
    test_simulate();
    test_simulate_between_treadmill_samples();
    test_update_config();
    test_distance_never_decreases();

    if (s_failures) {
        printf("%d check(s) failed\n", s_failures);
        return 1;
    }
    return 0;
}
