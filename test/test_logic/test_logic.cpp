/**
 * Logic: an alarm is a state, not a reading.
 *
 * Until 2026-12-22 the detector had no memory of being in an alarm. Every
 * reading past a threshold was a new asset.health event -- one per poll cycle,
 * for as long as the condition lasted -- and when the value came back nothing
 * said so. A consumer got a stream of identical alarms and no way to close any
 * of them.
 *
 * These tests state the rule instead: one event entering, none while it
 * lasts, one leaving; and a hysteresis so that a reading sitting on the
 * threshold does not open and close an alarm on every cycle.
 *
 * Runs on a host, with no network: the detector is driven directly, and the
 * runtime through evaluateReading() with no broker configured, so what it
 * builds is read from the onEvent callback. Each runtime here publishes once:
 * with no broker nothing is ever marked as sent, and a second publishIaes()
 * would hand the same events to the callback again.
 *
 * SPDX-License-Identifier: MIT
 */

#include <unity.h>

#include "OptaRuntime.h"

#include <math.h>
#include <string.h>

// The Arduino globals the runtime expects (see test_e2e.cpp).
HostSerial            Serial;
HostEthernet          Ethernet;
HostRS485             RS485;
HostModbusRTUClient   ModbusRTUClient;

// ─── The detector ────────────────────────────────────────────

static RegisterMapping aRegister(float high, float low, float hysteresis, float deadband = 0.0f) {
    RegisterMapping r = {};
    r.reg = 1;
    strcpy(r.measurement_type, "motor_temperature");
    strcpy(r.unit, "C");
    r.scale = 1.0f;
    r.offset = 0.0f;
    r.deadband = deadband;
    r.threshold_high = high;
    r.threshold_low = low;
    r.hysteresis = hysteresis;
    r.threshold_action = ThresholdAction::HEALTH_EVENT;
    r.severity = IaesSeverity::HIGH;
    r.last_value = NAN;
    r.last_event_ms = 0;
    r.alarm = AlarmState::NONE;
    return r;
}

static const char* nameOf(DetectResult r) {
    switch (r) {
        case DetectResult::NO_CHANGE:         return "nothing";
        case DetectResult::MEASUREMENT_EVENT: return "measurement";
        case DetectResult::HEALTH_EVENT:      return "entry";
        case DetectResult::RECOVERY_EVENT:    return "recovery";
    }
    return "?";
}

// What a run of readings yields, as one string: "measurement entry recovery".
// A reading that yields nothing writes "nothing", and one that yields two
// events joins them with '+', so the order within a reading is checked too.
static void tell(RegisterMapping& reg, const float* values, size_t count, char* story, size_t len) {
    OptaDetector detector;
    story[0] = '\0';
    for (size_t i = 0; i < count; i++) {
        DetectOutput out[IAES_MAX_DETECT];
        const uint8_t n = detector.detect(values[i], reg, out);
        if (i) strncat(story, " ", len - strlen(story) - 1);
        if (n == 0) strncat(story, "nothing", len - strlen(story) - 1);
        for (uint8_t k = 0; k < n; k++) {
            if (k) strncat(story, "+", len - strlen(story) - 1);
            strncat(story, nameOf(out[k].result), len - strlen(story) - 1);
        }
    }
}

void test_an_alarm_is_told_once_entering_and_once_leaving(void) {
    RegisterMapping reg = aRegister(80.0f, NAN, 5.0f);
    const float values[] = {70, 85, 90, 88, 79, 74};
    char story[160];
    tell(reg, values, 6, story, sizeof(story));
    // 79 is below the threshold and still inside the hysteresis: the alarm
    // holds until the value is under 75.
    TEST_ASSERT_EQUAL_STRING(
        "measurement entry measurement measurement measurement recovery", story);
    TEST_ASSERT_TRUE(reg.alarm == AlarmState::NONE);
}

void test_without_hysteresis_it_clears_on_the_way_back(void) {
    RegisterMapping reg = aRegister(80.0f, NAN, 0.0f);
    const float values[] = {85, 79};
    char story[64];
    tell(reg, values, 2, story, sizeof(story));
    TEST_ASSERT_EQUAL_STRING("entry recovery", story);
}

void test_the_low_threshold_mirrors_the_high_one(void) {
    RegisterMapping reg = aRegister(NAN, 10.0f, 2.0f);
    const float values[] = {15, 9, 11, 12.5f};
    char story[96];
    tell(reg, values, 4, story, sizeof(story));
    // 11 is above the threshold and not yet above 12.
    TEST_ASSERT_EQUAL_STRING("measurement entry measurement recovery", story);
}

void test_a_jump_across_both_thresholds_leaves_one_alarm_and_enters_the_other(void) {
    RegisterMapping reg = aRegister(80.0f, 10.0f, 1.0f);
    const float values[] = {85, 5};
    char story[64];
    tell(reg, values, 2, story, sizeof(story));
    TEST_ASSERT_EQUAL_STRING("entry recovery+entry", story);
    TEST_ASSERT_TRUE(reg.alarm == AlarmState::LOW);
}

void test_a_failed_read_is_not_a_recovery(void) {
    RegisterMapping reg = aRegister(80.0f, NAN, 5.0f);
    const float values[] = {85, NAN, 60};
    char story[64];
    tell(reg, values, 2, story, sizeof(story));
    TEST_ASSERT_EQUAL_STRING("entry nothing", story);
    TEST_ASSERT_TRUE_MESSAGE(reg.alarm == AlarmState::HIGH, "a NAN closed the alarm");
    tell(reg, values + 2, 1, story, sizeof(story));
    TEST_ASSERT_EQUAL_STRING("recovery", story);
}

void test_the_deadband_is_the_hysteresis_when_none_is_configured(void) {
    RegisterMapping reg = aRegister(80.0f, NAN, NAN, 3.0f);
    TEST_ASSERT_EQUAL_FLOAT(3.0f, OptaDetector::hysteresisOf(reg));
    const float values[] = {85, 78, 76.5f};
    char story[64];
    tell(reg, values, 3, story, sizeof(story));
    // 78 moved by the deadband, so it is told as a measurement; it has not
    // come back past 77, so the alarm holds. 76.5 has.
    TEST_ASSERT_EQUAL_STRING("entry measurement recovery", story);

    RegisterMapping negative = aRegister(80.0f, NAN, -4.0f);
    TEST_ASSERT_EQUAL_FLOAT(0.0f, OptaDetector::hysteresisOf(negative));
}

void test_what_each_event_carries(void) {
    RegisterMapping reg = aRegister(80.0f, NAN, 5.0f);
    OptaDetector detector;
    DetectOutput out[IAES_MAX_DETECT];

    TEST_ASSERT_EQUAL(1, detector.detect(100.0f, reg, out));
    TEST_ASSERT_TRUE(out[0].result == DetectResult::HEALTH_EVENT);
    TEST_ASSERT_TRUE(out[0].threshold_high);
    TEST_ASSERT_TRUE(out[0].severity == IaesSeverity::HIGH);
    // Unchanged: 0.5 at the threshold, falling to 0.0 at half again beyond it.
    TEST_ASSERT_EQUAL_FLOAT(0.25f, out[0].health_index);

    TEST_ASSERT_EQUAL(1, detector.detect(60.0f, reg, out));
    TEST_ASSERT_TRUE(out[0].result == DetectResult::RECOVERY_EVENT);
    TEST_ASSERT_TRUE(out[0].threshold_high);
    TEST_ASSERT_TRUE(out[0].severity == IaesSeverity::INFO);
    TEST_ASSERT_EQUAL_FLOAT(1.0f, out[0].health_index);
    TEST_ASSERT_EQUAL_FLOAT(60.0f, out[0].value);
}

void test_a_reset_forgets_the_alarm(void) {
    RegisterMapping reg = aRegister(80.0f, NAN, 5.0f);
    OptaDetector detector;
    DetectOutput out[IAES_MAX_DETECT];
    detector.detect(85.0f, reg, out);
    TEST_ASSERT_TRUE(reg.alarm == AlarmState::HIGH);
    detector.reset(reg);
    TEST_ASSERT_TRUE(reg.alarm == AlarmState::NONE);
    // Still past the threshold after a restart: it enters again.
    TEST_ASSERT_EQUAL(1, detector.detect(85.0f, reg, out));
    TEST_ASSERT_TRUE(out[0].result == DetectResult::HEALTH_EVENT);
}

// ─── The runtime ─────────────────────────────────────────────

struct Seen {
    char   event_type[32];
    char   event_id[40];
    char   correlation_id[40];
    char   severity[12];
    char   action[160];
    double health_index;
    bool   has_health_index;
    bool   has_failure_mode;
    bool   has_status;
    bool   has_trend;
};

static Seen   seen[80];
static size_t seen_count = 0;
static size_t error_count = 0;
static char   last_error[120];

static void remember(const JsonDocument& doc, const char* event_type) {
    if (seen_count >= sizeof(seen) / sizeof(seen[0])) return;
    Seen& s = seen[seen_count++];
    memset(&s, 0, sizeof(s));
    strncpy(s.event_type, event_type, sizeof(s.event_type) - 1);
    strncpy(s.event_id, doc["event_id"] | "", sizeof(s.event_id) - 1);
    strncpy(s.correlation_id, doc["correlation_id"] | "", sizeof(s.correlation_id) - 1);
    strncpy(s.severity, doc["data"]["severity"] | "", sizeof(s.severity) - 1);
    strncpy(s.action, doc["data"]["recommended_action"] | "", sizeof(s.action) - 1);
    s.has_health_index = doc["data"]["health_index"].is<double>();
    s.health_index = doc["data"]["health_index"] | -1.0;
    s.has_failure_mode = !doc["data"]["failure_mode"].isNull();
    s.has_status = !doc["data"]["iso_13374_status"].isNull();
    s.has_trend = !doc["data"]["condition_trend"].isNull();
}

static void rememberError(const char*, const char* error) {
    error_count++;
    strncpy(last_error, error, sizeof(last_error) - 1);
}

static void aRuntime(OptaRuntime& runtime, uint8_t devices, uint8_t registers_each) {
    seen_count = 0;
    error_count = 0;
    last_error[0] = '\0';
    IaesEvent::setEpoch(1766400000u);  // 2025-12-22T10:40:00Z; any absolute time will do
    runtime.setSource("opta.logic.test");
    runtime.onEvent(remember);
    runtime.onError(rememberError);
    for (uint8_t d = 0; d < devices; d++) {
        // static: a DeviceProfile is ~2.7 kB and the stack of a test is not
        // where eight of them belong.
        static DeviceProfile device;
        device = DeviceProfile();
        strcpy(device.name, "Simulated drive");
        device.setIdentity("VFD-LOGIC-001", "Simulated pump drive", "Planta Norte", "MCC-3");
        for (uint8_t r = 0; r < registers_each; r++) {
            device.addRegister(r, ModbusDataType::UINT16, "motor_temperature", "C",
                               1.0f, 0.0f, 80.0f, IaesSeverity::HIGH);
            device.registers[r].hysteresis = 5.0f;
        }
        TEST_ASSERT_TRUE(runtime.addDevice(device));
    }
}

void test_the_recovery_closes_what_the_entry_opened(void) {
    static OptaRuntime runtime;
    aRuntime(runtime, 1, 1);

    TEST_ASSERT_EQUAL(1, runtime.evaluateReading(0, 0, 90.0f));
    TEST_ASSERT_EQUAL(1, runtime.evaluateReading(0, 0, 91.0f));  // a measurement: the alarm is not repeated
    TEST_ASSERT_EQUAL(1, runtime.evaluateReading(0, 0, 60.0f));
    runtime.publishIaes();

    TEST_ASSERT_EQUAL(3, seen_count);
    const Seen& entry = seen[0];
    const Seen& between = seen[1];
    const Seen& recovery = seen[2];

    TEST_ASSERT_EQUAL_STRING("asset.health", entry.event_type);
    TEST_ASSERT_EQUAL_STRING("high", entry.severity);
    TEST_ASSERT_EQUAL_FLOAT(0.375f, (float)entry.health_index);
    TEST_ASSERT_EQUAL_STRING("asset.measurement", between.event_type);

    TEST_ASSERT_EQUAL_STRING("asset.health", recovery.event_type);
    TEST_ASSERT_EQUAL_STRING("info", recovery.severity);
    TEST_ASSERT_TRUE(recovery.has_health_index);
    TEST_ASSERT_EQUAL_FLOAT(1.0f, (float)recovery.health_index);
    TEST_ASSERT_EQUAL_STRING(
        "motor_temperature read 60.00 C, back inside the configured threshold of 80.00 C",
        recovery.action);
    // Nothing it has no grounds to assert.
    TEST_ASSERT_FALSE(recovery.has_failure_mode);
    TEST_ASSERT_FALSE(recovery.has_status);
    TEST_ASSERT_FALSE(recovery.has_trend);

    // The two share a correlation_id, and are still two events.
    TEST_ASSERT_EQUAL(36, strlen(entry.correlation_id));
    TEST_ASSERT_EQUAL_STRING(entry.correlation_id, recovery.correlation_id);
    TEST_ASSERT_TRUE(strcmp(entry.event_id, recovery.event_id) != 0);
    // A measurement starts its own flow, as before.
    TEST_ASSERT_EQUAL_STRING(between.event_id, between.correlation_id);
    TEST_ASSERT_TRUE(strcmp(between.correlation_id, entry.correlation_id) != 0);
    TEST_ASSERT_EQUAL(0, error_count);
}

void test_a_second_alarm_on_the_same_register_gets_its_own_correlation(void) {
    static OptaRuntime runtime;
    aRuntime(runtime, 1, 1);

    const float values[] = {90, 60, 95, 50};
    for (float v : values) runtime.evaluateReading(0, 0, v);
    runtime.publishIaes();
    TEST_ASSERT_EQUAL(4, seen_count);
    TEST_ASSERT_EQUAL_STRING(seen[0].correlation_id, seen[1].correlation_id);
    TEST_ASSERT_EQUAL_STRING(seen[2].correlation_id, seen[3].correlation_id);
    TEST_ASSERT_TRUE(strcmp(seen[0].correlation_id, seen[2].correlation_id) != 0);
}

void test_more_open_alarms_than_the_table_holds(void) {
    static OptaRuntime runtime;
    aRuntime(runtime, 2, 32);
    const uint8_t total = IAES_MAX_OPEN_ALARMS + 1;  // 33 registers in alarm at once

    for (uint8_t i = 0; i < total; i++) {
        TEST_ASSERT_EQUAL(1, runtime.evaluateReading(i / 32, i % 32, 90.0f));
    }
    // Then two recoveries: the one that found no room, and one that did.
    TEST_ASSERT_EQUAL(1, runtime.evaluateReading(1, 0, 60.0f));
    TEST_ASSERT_EQUAL(1, runtime.evaluateReading(0, 0, 60.0f));
    runtime.publishIaes();

    // Every entry is emitted, table or no table.
    TEST_ASSERT_EQUAL(total + 2, seen_count);
    for (uint8_t i = 0; i < total; i++) TEST_ASSERT_EQUAL_STRING("high", seen[i].severity);
    // Said once, not once per alarm.
    TEST_ASSERT_EQUAL(1, error_count);
    TEST_ASSERT_NOT_NULL(strstr(last_error, "OPEN_ALARMS_FULL"));

    // The one that found no room: its entry correlated to itself, and so does
    // its recovery -- two unrelated flows, which is what onError announced.
    const Seen& overflow_entry = seen[total - 1];
    const Seen& overflow_recovery = seen[total];
    TEST_ASSERT_EQUAL_STRING(overflow_entry.event_id, overflow_entry.correlation_id);
    TEST_ASSERT_EQUAL_STRING("info", overflow_recovery.severity);
    TEST_ASSERT_EQUAL_STRING(overflow_recovery.event_id, overflow_recovery.correlation_id);
    TEST_ASSERT_TRUE(strcmp(overflow_recovery.correlation_id, overflow_entry.correlation_id) != 0);

    // One that did find room still closes what it opened.
    const Seen& first_entry = seen[0];
    const Seen& first_recovery = seen[total + 1];
    TEST_ASSERT_EQUAL_STRING("info", first_recovery.severity);
    TEST_ASSERT_EQUAL_STRING(first_entry.correlation_id, first_recovery.correlation_id);
}

void setUp(void) {}
void tearDown(void) {}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_an_alarm_is_told_once_entering_and_once_leaving);
    RUN_TEST(test_without_hysteresis_it_clears_on_the_way_back);
    RUN_TEST(test_the_low_threshold_mirrors_the_high_one);
    RUN_TEST(test_a_jump_across_both_thresholds_leaves_one_alarm_and_enters_the_other);
    RUN_TEST(test_a_failed_read_is_not_a_recovery);
    RUN_TEST(test_the_deadband_is_the_hysteresis_when_none_is_configured);
    RUN_TEST(test_what_each_event_carries);
    RUN_TEST(test_a_reset_forgets_the_alarm);
    RUN_TEST(test_the_recovery_closes_what_the_entry_opened);
    RUN_TEST(test_a_second_alarm_on_the_same_register_gets_its_own_correlation);
    RUN_TEST(test_more_open_alarms_than_the_table_holds);
    return UNITY_END();
}
