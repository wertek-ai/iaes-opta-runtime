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
 * And a second rule, about what happens to an event between being detected
 * and being sent: it waits. Until 2026-12-22 every poll cycle began by
 * forgetting whatever the last publish had not managed to send.
 *
 * Runs on a host, with no network: the detector is driven directly, and the
 * runtime through evaluateReading(). With no broker configured, what it builds
 * is read from the onEvent callback. Where a test needs a broker -- one that
 * is away, comes back, or takes one message and not the next -- it is the
 * loopback in test/host/ArduinoMqttClient.h, which opens no socket.
 *
 * SPDX-License-Identifier: MIT
 */

#include <unity.h>

#include "OptaRuntime.h"

#include <math.h>
#include <string.h>
#include <string>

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

void test_a_reading_that_wavers_at_the_threshold_is_one_alarm(void) {
    RegisterMapping reg = aRegister(80.0f, NAN, 5.0f);
    const float values[] = {80, 79, 80, 75, 74.9f};
    char story[160];
    tell(reg, values, 5, story, sizeof(story));
    // 80 enters (the threshold itself is past it). 79 and the second 80 are
    // the same alarm. 75 is exactly threshold minus hysteresis, and the
    // comparison is strict: still open. 74.9 is out.
    TEST_ASSERT_EQUAL_STRING("entry measurement measurement measurement recovery", story);
}

void test_a_hysteresis_wider_than_the_gap_does_not_hide_the_opposite_alarm(void) {
    RegisterMapping reg = aRegister(80.0f, 10.0f, 100.0f);
    const float values[] = {85, 5, 95};
    char story[96];
    tell(reg, values, 3, story, sizeof(story));
    // By hysteresis alone the high alarm would only clear below -20.
    TEST_ASSERT_EQUAL_STRING("entry recovery+entry recovery+entry", story);
    TEST_ASSERT_TRUE(reg.alarm == AlarmState::HIGH);
}

void test_with_one_threshold_a_huge_hysteresis_just_holds_the_alarm(void) {
    // No opposite threshold to reach: the alarm stays open until the value is
    // back by the whole hysteresis, however large. That is what was asked for.
    RegisterMapping reg = aRegister(80.0f, NAN, 100.0f);
    const float values[] = {85, 5, -20, -20.5f};
    char story[96];
    tell(reg, values, 4, story, sizeof(story));
    TEST_ASSERT_EQUAL_STRING("entry measurement measurement recovery", story);
}

void test_equal_thresholds_are_one_alarm_not_one_per_reading(void) {
    // Every reading is past one of the two. Closing "because it reached the
    // opposite threshold" would then leave and re-enter on each cycle.
    RegisterMapping reg = aRegister(80.0f, 80.0f, 0.0f, 1.0f);
    TEST_ASSERT_FALSE(OptaDetector::thresholdsInOrder(reg));
    const float values[] = {80, 80, 80};
    char story[64];
    tell(reg, values, 3, story, sizeof(story));
    TEST_ASSERT_EQUAL_STRING("entry nothing nothing", story);
    TEST_ASSERT_TRUE(reg.alarm == AlarmState::HIGH);
}

void test_crossed_thresholds_are_one_alarm_not_one_per_reading(void) {
    RegisterMapping reg = aRegister(80.0f, 90.0f, 0.0f, 1.0f);
    TEST_ASSERT_FALSE(OptaDetector::thresholdsInOrder(reg));
    const float values[] = {85, 85, 85};
    char story[64];
    tell(reg, values, 3, story, sizeof(story));
    TEST_ASSERT_EQUAL_STRING("entry nothing nothing", story);
    TEST_ASSERT_TRUE(reg.alarm == AlarmState::HIGH);

    // The mirror: the low alarm opens first, and the high threshold does not
    // close it.
    RegisterMapping low_first = aRegister(80.0f, 90.0f, 0.0f, 1.0f);
    low_first.alarm = AlarmState::LOW;
    const float more[] = {85, 85};
    tell(low_first, more, 2, story, sizeof(story));
    TEST_ASSERT_EQUAL_STRING("measurement nothing", story);
    TEST_ASSERT_TRUE(low_first.alarm == AlarmState::LOW);

    // In order, or with one missing, nothing changed.
    RegisterMapping fine = aRegister(80.0f, 10.0f, 0.0f);
    TEST_ASSERT_TRUE(OptaDetector::thresholdsInOrder(fine));
    RegisterMapping one = aRegister(80.0f, NAN, 0.0f);
    TEST_ASSERT_FALSE(OptaDetector::thresholdsInOrder(one));
}

void test_a_threshold_taken_away_closes_its_alarm_and_says_so(void) {
    RegisterMapping reg = aRegister(80.0f, NAN, 5.0f);
    OptaDetector detector;
    DetectOutput out[IAES_MAX_DETECT];
    detector.detect(85.0f, reg, out);
    reg.threshold_high = NAN;
    TEST_ASSERT_EQUAL(1, detector.detect(90.0f, reg, out));
    TEST_ASSERT_TRUE(out[0].result == DetectResult::RECOVERY_EVENT);
    TEST_ASSERT_TRUE(out[0].threshold_removed);
    TEST_ASSERT_TRUE(reg.alarm == AlarmState::NONE);

    // An ordinary recovery does not carry the mark.
    RegisterMapping other = aRegister(80.0f, NAN, 5.0f);
    detector.detect(85.0f, other, out);
    detector.detect(60.0f, other, out);
    TEST_ASSERT_FALSE(out[0].threshold_removed);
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
    TEST_ASSERT_EQUAL_FLOAT(80.0f, out[0].threshold);

    TEST_ASSERT_EQUAL(1, detector.detect(60.0f, reg, out));
    TEST_ASSERT_TRUE(out[0].result == DetectResult::RECOVERY_EVENT);
    TEST_ASSERT_TRUE(out[0].threshold_high);
    TEST_ASSERT_TRUE(out[0].severity == IaesSeverity::INFO);
    TEST_ASSERT_EQUAL_FLOAT(1.0f, out[0].health_index);
    TEST_ASSERT_EQUAL_FLOAT(60.0f, out[0].value);
    TEST_ASSERT_EQUAL_FLOAT(80.0f, out[0].threshold);

    // A measurement was judged against no threshold.
    TEST_ASSERT_EQUAL(1, detector.detect(40.0f, reg, out));
    TEST_ASSERT_TRUE(out[0].result == DetectResult::MEASUREMENT_EVENT);
    TEST_ASSERT_TRUE(isnan(out[0].threshold));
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
    char   source_event_id[40];
    char   severity[12];
    char   action[160];
    double health_index;
    bool   has_health_index;
    bool   has_failure_mode;
    bool   has_status;
    bool   has_trend;
    char   timestamp[40];
    char   asset_id[40];
    char   source[52];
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
    strncpy(s.source_event_id, doc["source_event_id"] | "", sizeof(s.source_event_id) - 1);
    strncpy(s.severity, doc["data"]["severity"] | "", sizeof(s.severity) - 1);
    strncpy(s.action, doc["data"]["recommended_action"] | "", sizeof(s.action) - 1);
    s.has_health_index = doc["data"]["health_index"].is<double>();
    s.health_index = doc["data"]["health_index"] | -1.0;
    s.has_failure_mode = !doc["data"]["failure_mode"].isNull();
    s.has_status = !doc["data"]["iso_13374_status"].isNull();
    s.has_trend = !doc["data"]["condition_trend"].isNull();
    strncpy(s.timestamp, doc["timestamp"] | "", sizeof(s.timestamp) - 1);
    strncpy(s.asset_id, doc["asset"]["asset_id"] | "", sizeof(s.asset_id) - 1);
    strncpy(s.source, doc["source"] | "", sizeof(s.source) - 1);
}

static void rememberError(const char*, const char* error) {
    error_count++;
    strncpy(last_error, error, sizeof(last_error) - 1);
}

static void aRuntime(OptaRuntime& runtime, uint8_t devices, uint8_t registers_each) {
    seen_count = 0;
    error_count = 0;
    last_error[0] = '\0';
    HostMqttLoopback::reset();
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
        // Nothing is read over Modbus here; TCP only so that begin(), where a
        // test calls it, does not ask the host for an RS485 port.
        device.protocol = ModbusProtocol::TCP;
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

    // The entry opens the flow, so it correlates to itself like any root
    // event, and follows from nothing.
    TEST_ASSERT_EQUAL(36, strlen(entry.event_id));
    TEST_ASSERT_EQUAL_STRING(entry.event_id, entry.correlation_id);
    TEST_ASSERT_EQUAL_STRING("", entry.source_event_id);
    // The recovery is in that flow and follows from the entry.
    TEST_ASSERT_EQUAL_STRING(entry.event_id, recovery.correlation_id);
    TEST_ASSERT_EQUAL_STRING(entry.event_id, recovery.source_event_id);
    TEST_ASSERT_EQUAL_STRING("", between.source_event_id);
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

void test_a_threshold_taken_away_is_told_as_what_it_is(void) {
    static OptaRuntime runtime;
    aRuntime(runtime, 1, 1);
    runtime.evaluateReading(0, 0, 90.0f);
    runtime.getDevice(0)->registers[0].threshold_high = NAN;
    TEST_ASSERT_EQUAL(1, runtime.evaluateReading(0, 0, 95.0f));
    runtime.publishIaes();

    TEST_ASSERT_EQUAL(2, seen_count);
    const Seen& closing = seen[1];
    TEST_ASSERT_EQUAL_STRING("info", closing.severity);
    TEST_ASSERT_EQUAL_STRING(
        "motor_temperature alarm closed: its threshold is no longer configured (last reading 95.00 C)",
        closing.action);
    TEST_ASSERT_NULL(strstr(closing.action, "nan"));
    // Still the same flow: whoever holds the alarm open can close it.
    TEST_ASSERT_EQUAL_STRING(seen[0].event_id, closing.correlation_id);
    TEST_ASSERT_EQUAL_STRING(seen[0].event_id, closing.source_event_id);
}

void test_an_event_names_the_threshold_it_was_judged_against(void) {
    static OptaRuntime runtime;
    aRuntime(runtime, 1, 1);
    RegisterMapping& reg = runtime.getDevice(0)->registers[0];

    // Entered against 80. Before anything is published the threshold moves.
    TEST_ASSERT_EQUAL(1, runtime.evaluateReading(0, 0, 90.0f));
    reg.threshold_high = 85.0f;
    // Left against 85 (60 is under 85 - 5). And it moves again.
    TEST_ASSERT_EQUAL(1, runtime.evaluateReading(0, 0, 60.0f));
    reg.threshold_high = 20.0f;
    runtime.publishIaes();

    TEST_ASSERT_EQUAL(2, seen_count);
    TEST_ASSERT_EQUAL_STRING(
        "motor_temperature read 90.00 C, above the configured threshold of 80.00 C",
        seen[0].action);
    TEST_ASSERT_EQUAL_STRING(
        "motor_temperature read 60.00 C, back inside the configured threshold of 85.00 C",
        seen[1].action);
}

void test_thresholds_out_of_order_are_reported_not_refused(void) {
    static OptaRuntime runtime;
    aRuntime(runtime, 1, 3);
    TEST_ASSERT_EQUAL(0, runtime.checkThresholds());   // 80 and no low one
    TEST_ASSERT_EQUAL(0, error_count);

    runtime.getDevice(0)->registers[0].threshold_low = 10.0f;   // in order
    runtime.getDevice(0)->registers[1].threshold_low = 80.0f;   // equal
    runtime.getDevice(0)->registers[2].threshold_low = 90.0f;   // crossed over
    TEST_ASSERT_EQUAL(2, runtime.checkThresholds());
    TEST_ASSERT_EQUAL(2, error_count);
    TEST_ASSERT_NOT_NULL(strstr(last_error, "THRESHOLDS_NOT_IN_ORDER"));

    // Reported, and still judged.
    TEST_ASSERT_EQUAL(1, runtime.evaluateReading(0, 2, 85.0f));
    TEST_ASSERT_TRUE(runtime.getDevice(0)->registers[2].alarm == AlarmState::HIGH);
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

// ─── The queue ───────────────────────────────────────────────

// A runtime with a broker configured and connected. Take it away with
// HostMqttLoopback::link_up = false.
static void aRuntimeWithABroker(OptaRuntime& runtime, uint8_t devices, uint8_t registers_each) {
    aRuntime(runtime, devices, registers_each);
    HostMqttLoopback::enabled = true;
    runtime.setMqtt("127.0.0.1", 1883);
    TEST_ASSERT_TRUE(runtime.begin());
    TEST_ASSERT_EQUAL(0, error_count);
}

// What the broker was sent, in the order it was sent.
struct Sent {
    char   event_type[32];
    char   event_id[40];
    char   correlation_id[40];
    char   timestamp[40];
    char   severity[12];
    double value;
    char   asset_id[40];
    char   source[52];
};

static size_t sentCount() { return HostMqttLoopback::payloads.size(); }

static Sent sent(size_t i) {
    Sent s;
    memset(&s, 0, sizeof(s));
    TEST_ASSERT_TRUE_MESSAGE(i < sentCount(), "the broker was not sent that many");
    JsonDocument doc;
    TEST_ASSERT_TRUE(deserializeJson(doc, HostMqttLoopback::payloads[i].c_str()) == DeserializationError::Ok);
    strncpy(s.event_type, doc["event_type"] | "", sizeof(s.event_type) - 1);
    strncpy(s.event_id, doc["event_id"] | "", sizeof(s.event_id) - 1);
    strncpy(s.correlation_id, doc["correlation_id"] | "", sizeof(s.correlation_id) - 1);
    strncpy(s.timestamp, doc["timestamp"] | "", sizeof(s.timestamp) - 1);
    strncpy(s.severity, doc["data"]["severity"] | "", sizeof(s.severity) - 1);
    s.value = doc["data"]["value"] | -1.0;
    strncpy(s.asset_id, doc["asset"]["asset_id"] | "", sizeof(s.asset_id) - 1);
    strncpy(s.source, doc["source"] | "", sizeof(s.source) - 1);
    return s;
}

void test_what_was_not_sent_is_still_there_after_the_next_cycle(void) {
    static OptaRuntime runtime;
    aRuntimeWithABroker(runtime, 1, 1);
    // A wide deadband, so that the zero detectChanges() reads below (there is
    // no Modbus here) says nothing. Alarm events do not go through it.
    runtime.getDevice(0)->registers[0].deadband = 100.0f;
    HostMqttLoopback::link_up = false;

    TEST_ASSERT_EQUAL(1, runtime.evaluateReading(0, 0, 50.0f));   // the first reading
    TEST_ASSERT_EQUAL(1, runtime.evaluateReading(0, 0, 90.0f));   // entry
    TEST_ASSERT_EQUAL(1, runtime.evaluateReading(0, 0, 60.0f));   // recovery
    TEST_ASSERT_EQUAL(0, runtime.publishIaes());
    TEST_ASSERT_EQUAL(3, runtime.pendingCount());

    // The next poll cycle. This is where they used to be thrown away.
    TEST_ASSERT_EQUAL(0, runtime.detectChanges());
    TEST_ASSERT_EQUAL(3, runtime.pendingCount());

    HostMqttLoopback::link_up = true;
    TEST_ASSERT_EQUAL(3, runtime.publishIaes());
    TEST_ASSERT_EQUAL(0, runtime.pendingCount());
    TEST_ASSERT_EQUAL(3, sentCount());
    // In the order they were detected.
    TEST_ASSERT_EQUAL_STRING("asset.measurement", sent(0).event_type);
    TEST_ASSERT_EQUAL_STRING("high", sent(1).severity);
    TEST_ASSERT_EQUAL_STRING("info", sent(2).severity);
    TEST_ASSERT_EQUAL_STRING(sent(1).event_id, sent(2).correlation_id);
    TEST_ASSERT_EQUAL(3, runtime.stats().events_emitted);
    TEST_ASSERT_EQUAL(0, runtime.stats().events_dropped);

    // And nothing is sent twice.
    TEST_ASSERT_EQUAL(0, runtime.publishIaes());
    TEST_ASSERT_EQUAL(3, sentCount());
}

void test_the_callback_hears_each_event_once_and_the_broker_gets_that_same_event(void) {
    static OptaRuntime runtime;
    aRuntimeWithABroker(runtime, 1, 1);
    HostMqttLoopback::link_up = false;

    runtime.evaluateReading(0, 0, 90.0f);   // entry
    runtime.evaluateReading(0, 0, 91.0f);   // measurement
    runtime.publishIaes();
    runtime.publishIaes();
    runtime.publishIaes();
    TEST_ASSERT_EQUAL(2, seen_count);
    // Counted when it could not be sent, not once per pass after that.
    TEST_ASSERT_EQUAL(2, runtime.stats().mqtt_errors);

    HostMqttLoopback::link_up = true;
    TEST_ASSERT_EQUAL(2, runtime.publishIaes());
    TEST_ASSERT_EQUAL(2, seen_count);
    // Built again to be sent, and still the same event: its id was fixed when
    // it was detected.
    TEST_ASSERT_EQUAL(36, strlen(seen[0].event_id));
    TEST_ASSERT_EQUAL_STRING(seen[0].event_id, sent(0).event_id);
    TEST_ASSERT_EQUAL_STRING(seen[1].event_id, sent(1).event_id);
    TEST_ASSERT_TRUE(strcmp(sent(0).event_id, sent(1).event_id) != 0);
}

void test_an_event_carries_the_time_it_was_detected_not_the_time_it_was_sent(void) {
    static OptaRuntime runtime;
    aRuntimeWithABroker(runtime, 1, 1);     // the clock reads 2025-12-22T10:40:00Z
    HostMqttLoopback::link_up = false;

    runtime.evaluateReading(0, 0, 90.0f);
    IaesEvent::setEpoch(1766400000u + 3600u);   // an hour goes by
    runtime.evaluateReading(0, 0, 95.0f);
    IaesEvent::setEpoch(1766400000u + 7200u);   // and another, before the broker is back

    HostMqttLoopback::link_up = true;
    TEST_ASSERT_EQUAL(2, runtime.publishIaes());
    TEST_ASSERT_EQUAL_STRING("2025-12-22T10:40:00+00:00", sent(0).timestamp);
    TEST_ASSERT_EQUAL_STRING("2025-12-22T11:40:00+00:00", sent(1).timestamp);
}

void test_when_the_queue_is_full_the_oldest_measurement_gives_way_and_is_counted(void) {
    static OptaRuntime runtime;
    aRuntimeWithABroker(runtime, 1, 1);
    HostMqttLoopback::link_up = false;

    for (int v = 1; v <= IAES_MAX_PENDING; v++) {
        TEST_ASSERT_EQUAL(1, runtime.evaluateReading(0, 0, (float)v));
    }
    TEST_ASSERT_EQUAL(IAES_MAX_PENDING, runtime.pendingCount());
    TEST_ASSERT_EQUAL(0, runtime.stats().events_dropped);
    TEST_ASSERT_EQUAL(0, error_count);

    TEST_ASSERT_EQUAL(1, runtime.evaluateReading(0, 0, 65.0f));
    TEST_ASSERT_EQUAL(1, runtime.evaluateReading(0, 0, 66.0f));
    TEST_ASSERT_EQUAL(IAES_MAX_PENDING, runtime.pendingCount());
    TEST_ASSERT_EQUAL(2, runtime.stats().events_dropped);
    TEST_ASSERT_EQUAL(1, error_count);      // said once, not per event
    TEST_ASSERT_NOT_NULL(strstr(last_error, "QUEUE_FULL"));

    HostMqttLoopback::link_up = true;
    TEST_ASSERT_EQUAL(IAES_MAX_PENDING, runtime.publishIaes());
    // 1 and 2 are the ones that went; the rest arrive in order.
    TEST_ASSERT_EQUAL_FLOAT(3.0f, (float)sent(0).value);
    TEST_ASSERT_EQUAL_FLOAT(4.0f, (float)sent(1).value);
    TEST_ASSERT_EQUAL_FLOAT(66.0f, (float)sent(IAES_MAX_PENDING - 1).value);

    // Room again, and then full again: said again.
    for (int v = 1; v <= IAES_MAX_PENDING + 1; v++) runtime.evaluateReading(0, 0, (float)v);
    TEST_ASSERT_EQUAL(3, runtime.stats().events_dropped);
    TEST_ASSERT_EQUAL(2, error_count);
}

void test_an_alarm_event_is_never_the_one_that_gives_way(void) {
    static OptaRuntime runtime;
    aRuntimeWithABroker(runtime, 1, 2);
    HostMqttLoopback::link_up = false;

    TEST_ASSERT_EQUAL(1, runtime.evaluateReading(0, 0, 90.0f));           // entry
    for (int v = 1; v <= IAES_MAX_PENDING - 1; v++) {
        TEST_ASSERT_EQUAL(1, runtime.evaluateReading(0, 1, (float)v));    // fills the queue
    }
    TEST_ASSERT_EQUAL(IAES_MAX_PENDING, runtime.pendingCount());

    // The recovery arrives with the queue full: a measurement makes room.
    TEST_ASSERT_EQUAL(1, runtime.evaluateReading(0, 0, 60.0f));
    TEST_ASSERT_TRUE(runtime.getDevice(0)->registers[0].alarm == AlarmState::NONE);
    TEST_ASSERT_EQUAL(1, runtime.stats().events_dropped);

    // A hundred more measurements, far more than the queue holds.
    for (int i = 0; i < 100; i++) {
        TEST_ASSERT_EQUAL(1, runtime.evaluateReading(0, 1, (float)(i % 2 ? 20 : 30)));
    }
    TEST_ASSERT_EQUAL(IAES_MAX_PENDING, runtime.pendingCount());
    TEST_ASSERT_EQUAL(101, runtime.stats().events_dropped);
    TEST_ASSERT_EQUAL(0, runtime.stats().readings_deferred);

    HostMqttLoopback::link_up = true;
    TEST_ASSERT_EQUAL(IAES_MAX_PENDING, runtime.publishIaes());
    // Both events of the alarm are still there, and ahead of everything that
    // was detected after them.
    TEST_ASSERT_EQUAL_STRING("high", sent(0).severity);
    TEST_ASSERT_EQUAL_STRING("info", sent(1).severity);
    TEST_ASSERT_EQUAL_STRING(sent(0).event_id, sent(1).correlation_id);
    TEST_ASSERT_EQUAL_STRING("asset.measurement", sent(2).event_type);
}

void test_a_queue_of_nothing_but_alarm_events_leaves_the_reading_unjudged(void) {
    static OptaRuntime runtime;
    aRuntimeWithABroker(runtime, 2, 32);
    HostMqttLoopback::link_up = false;

    // 64 registers go past their threshold: 64 entries, and the queue is full
    // of events none of which may be discarded.
    for (uint8_t i = 0; i < 64; i++) {
        TEST_ASSERT_EQUAL(1, runtime.evaluateReading(i / 32, i % 32, 90.0f));
    }
    TEST_ASSERT_EQUAL(IAES_MAX_PENDING, runtime.pendingCount());
    const size_t errors_before = error_count;   // the table of open alarms said its piece

    // One of them comes back. Its recovery has nowhere to go.
    TEST_ASSERT_EQUAL(0, runtime.evaluateReading(0, 0, 60.0f));
    TEST_ASSERT_EQUAL(0, runtime.evaluateReading(0, 0, 61.0f));
    // Not judged: the alarm is still open, so the recovery is still to come.
    TEST_ASSERT_TRUE(runtime.getDevice(0)->registers[0].alarm == AlarmState::HIGH);
    TEST_ASSERT_EQUAL(2, runtime.stats().readings_deferred);
    TEST_ASSERT_EQUAL(errors_before + 1, error_count);   // said once, not per reading
    TEST_ASSERT_NOT_NULL(strstr(last_error, "QUEUE_FULL_OF_ALARMS"));

    // A measurement, with nothing older to give way: it is the one that goes,
    // and it is counted.
    TEST_ASSERT_EQUAL(0, runtime.evaluateReading(0, 1, 95.0f));
    TEST_ASSERT_EQUAL(1, runtime.stats().events_dropped);
    TEST_ASSERT_EQUAL_FLOAT(95.0f, runtime.getDevice(0)->registers[1].last_value);
    TEST_ASSERT_EQUAL(IAES_MAX_PENDING, runtime.pendingCount());

    // The broker comes back, the queue empties, and the reading is judged --
    // by the publish that made the room, before it returns.
    HostMqttLoopback::link_up = true;
    TEST_ASSERT_EQUAL(IAES_MAX_PENDING, runtime.publishIaes());
    TEST_ASSERT_TRUE(runtime.getDevice(0)->registers[0].alarm == AlarmState::NONE);
    TEST_ASSERT_EQUAL(1, runtime.pendingCount());          // the recovery
    // The reading that arrives now finds nothing waiting: with no deadband it
    // is a measurement like any other.
    TEST_ASSERT_EQUAL(1, runtime.evaluateReading(0, 0, 60.0f));
    TEST_ASSERT_EQUAL(2, runtime.publishIaes());
    TEST_ASSERT_EQUAL_STRING("info", sent(IAES_MAX_PENDING).severity);
    TEST_ASSERT_EQUAL_STRING(sent(0).event_id, sent(IAES_MAX_PENDING).correlation_id);
    TEST_ASSERT_EQUAL_STRING("asset.measurement", sent(IAES_MAX_PENDING + 1).event_type);
}

void test_a_message_the_broker_did_not_take_is_tried_again(void) {
    static OptaRuntime runtime;
    aRuntimeWithABroker(runtime, 1, 1);

    runtime.evaluateReading(0, 0, 10.0f);
    runtime.evaluateReading(0, 0, 20.0f);
    runtime.evaluateReading(0, 0, 30.0f);
    HostMqttLoopback::refuse_after = 1;     // connected, and it takes one
    TEST_ASSERT_EQUAL(1, runtime.publishIaes());
    TEST_ASSERT_EQUAL(2, runtime.pendingCount());
    TEST_ASSERT_EQUAL(2, runtime.stats().mqtt_errors);

    HostMqttLoopback::refuse_after = -1;
    TEST_ASSERT_EQUAL(2, runtime.publishIaes());
    TEST_ASSERT_EQUAL(0, runtime.pendingCount());
    TEST_ASSERT_EQUAL(3, sentCount());
    TEST_ASSERT_EQUAL_FLOAT(10.0f, (float)sent(0).value);
    TEST_ASSERT_EQUAL_FLOAT(20.0f, (float)sent(1).value);
    TEST_ASSERT_EQUAL_FLOAT(30.0f, (float)sent(2).value);
    TEST_ASSERT_EQUAL(3, seen_count);
}

void test_with_no_broker_configured_the_callback_is_the_delivery(void) {
    static OptaRuntime runtime;
    aRuntime(runtime, 1, 1);
    runtime.evaluateReading(0, 0, 50.0f);
    runtime.evaluateReading(0, 0, 90.0f);
    runtime.evaluateReading(0, 0, 60.0f);
    TEST_ASSERT_EQUAL(3, runtime.pendingCount());
    TEST_ASSERT_EQUAL(0, runtime.publishIaes());   // the broker took none: there is none
    TEST_ASSERT_EQUAL(3, seen_count);
    // Nothing is left waiting for a broker that will never be there.
    TEST_ASSERT_EQUAL(0, runtime.pendingCount());
    runtime.publishIaes();
    TEST_ASSERT_EQUAL(3, seen_count);
    TEST_ASSERT_EQUAL(0, runtime.stats().mqtt_errors);
}

void test_begin_starts_with_an_empty_queue(void) {
    static OptaRuntime runtime;
    aRuntimeWithABroker(runtime, 1, 1);
    HostMqttLoopback::link_up = false;
    runtime.evaluateReading(0, 0, 90.0f);
    TEST_ASSERT_EQUAL(1, runtime.pendingCount());
    // Nothing is kept across a start: this is a queue in RAM.
    HostMqttLoopback::link_up = true;
    TEST_ASSERT_TRUE(runtime.begin());
    TEST_ASSERT_EQUAL(0, runtime.pendingCount());
    TEST_ASSERT_EQUAL(0, runtime.publishIaes());
    TEST_ASSERT_EQUAL(0, sentCount());
}

// ─── What the second review of the queue found (2026-12-22) ──

static const uint32_t T0 = 1766400000u;   // 2025-12-22T10:40:00Z

// 64 entries waiting for a broker that is away -- none of them may give way --
// and a third device whose registers have said nothing yet.
static void aQueueFullOfAlarms(OptaRuntime& runtime) {
    aRuntimeWithABroker(runtime, 3, 32);
    HostMqttLoopback::link_up = false;
    for (uint8_t i = 0; i < 64; i++) {
        TEST_ASSERT_EQUAL(1, runtime.evaluateReading(i / 32, i % 32, 90.0f));
    }
    TEST_ASSERT_EQUAL(IAES_MAX_PENDING, runtime.pendingCount());
    // So that a reading equal to the last one says nothing.
    runtime.getDevice(2)->registers[0].deadband = 1.0f;
}

void test_an_alarm_that_came_and_went_while_the_queue_was_full_is_still_told(void) {
    static OptaRuntime runtime;
    aQueueFullOfAlarms(runtime);

    IaesEvent::setEpoch(T0 + 3600u);                                // 11:40
    TEST_ASSERT_EQUAL(0, runtime.evaluateReading(2, 0, 90.0f));     // past its threshold, and nowhere to go
    IaesEvent::setEpoch(T0 + 7200u);                                // 12:40
    TEST_ASSERT_EQUAL(0, runtime.evaluateReading(2, 0, 60.0f));     // back, before there was room
    TEST_ASSERT_EQUAL(0, runtime.evaluateReading(2, 0, 95.0f));     // and out again
    TEST_ASSERT_EQUAL(3, runtime.stats().readings_deferred);

    HostMqttLoopback::link_up = true;
    TEST_ASSERT_EQUAL(IAES_MAX_PENDING, runtime.publishIaes());
    // The reading that waited was judged as that publish ended: the alarm is
    // open, and its entry is waiting for the next one.
    TEST_ASSERT_TRUE(runtime.getDevice(2)->registers[0].alarm == AlarmState::HIGH);
    TEST_ASSERT_EQUAL(1, runtime.pendingCount());
    IaesEvent::setEpoch(T0 + 10800u);                               // 13:40
    TEST_ASSERT_EQUAL(1, runtime.evaluateReading(2, 0, 60.0f));
    TEST_ASSERT_TRUE(runtime.getDevice(2)->registers[0].alarm == AlarmState::NONE);
    TEST_ASSERT_EQUAL(2, runtime.publishIaes());

    // The entry, with the time of the first reading past the threshold.
    TEST_ASSERT_EQUAL_STRING("high", sent(IAES_MAX_PENDING).severity);
    TEST_ASSERT_EQUAL_STRING("2025-12-22T11:40:00+00:00", sent(IAES_MAX_PENDING).timestamp);
    // And its recovery, with the time of the reading that closed it. What
    // happened in between -- back, and out again -- is one alarm, not two.
    TEST_ASSERT_EQUAL_STRING("info", sent(IAES_MAX_PENDING + 1).severity);
    TEST_ASSERT_EQUAL_STRING("2025-12-22T13:40:00+00:00", sent(IAES_MAX_PENDING + 1).timestamp);
    TEST_ASSERT_EQUAL(IAES_MAX_PENDING + 2, sentCount());
}

void test_an_alarm_that_stays_while_the_queue_is_full_is_told_once_from_when_it_began(void) {
    static OptaRuntime runtime;
    aQueueFullOfAlarms(runtime);

    IaesEvent::setEpoch(T0 + 3600u);                                // 11:40
    TEST_ASSERT_EQUAL(0, runtime.evaluateReading(2, 0, 90.0f));
    IaesEvent::setEpoch(T0 + 7200u);                                // 12:40
    TEST_ASSERT_EQUAL(0, runtime.evaluateReading(2, 0, 90.0f));
    TEST_ASSERT_TRUE(runtime.getDevice(2)->registers[0].alarm == AlarmState::NONE);

    HostMqttLoopback::link_up = true;
    TEST_ASSERT_EQUAL(IAES_MAX_PENDING, runtime.publishIaes());
    // Judged as that publish ended.
    TEST_ASSERT_TRUE(runtime.getDevice(2)->registers[0].alarm == AlarmState::HIGH);
    TEST_ASSERT_EQUAL(1, runtime.pendingCount());
    IaesEvent::setEpoch(T0 + 10800u);                               // 13:40
    // Still past the threshold, and the alarm is already open: nothing new.
    TEST_ASSERT_EQUAL(0, runtime.evaluateReading(2, 0, 90.0f));
    TEST_ASSERT_TRUE(runtime.getDevice(2)->registers[0].alarm == AlarmState::HIGH);
    TEST_ASSERT_EQUAL(1, runtime.publishIaes());
    TEST_ASSERT_EQUAL_STRING("high", sent(IAES_MAX_PENDING).severity);
    TEST_ASSERT_EQUAL_STRING("2025-12-22T11:40:00+00:00", sent(IAES_MAX_PENDING).timestamp);

    // Nothing is waiting any more: the next reading is just the next reading.
    TEST_ASSERT_EQUAL(1, runtime.evaluateReading(2, 0, 60.0f));
    TEST_ASSERT_TRUE(runtime.getDevice(2)->registers[0].alarm == AlarmState::NONE);
}

void test_begin_forgets_a_reading_that_was_waiting(void) {
    static OptaRuntime runtime;
    aQueueFullOfAlarms(runtime);
    TEST_ASSERT_EQUAL(0, runtime.evaluateReading(2, 0, 90.0f));     // kept
    HostMqttLoopback::link_up = true;
    // A start remembers nothing: not the queue, not the alarms, not this.
    TEST_ASSERT_TRUE(runtime.begin());
    TEST_ASSERT_EQUAL(1, runtime.evaluateReading(2, 0, 60.0f));
    TEST_ASSERT_EQUAL(1, runtime.publishIaes());
    TEST_ASSERT_EQUAL(1, sentCount());
    TEST_ASSERT_EQUAL_STRING("asset.measurement", sent(0).event_type);
}

void test_the_last_register_is_judged_even_when_every_other_one_speaks_each_cycle(void) {
    static OptaRuntime runtime;
    aRuntimeWithABroker(runtime, 2, 32);

    // 64 registers, no deadband: every one of them yields an event on every
    // cycle. The rule this replaced kept room for two before judging, so the
    // 64th was never judged at all.
    for (int cycle = 0; cycle < 3; cycle++) {
        for (uint8_t i = 0; i < 63; i++) {
            TEST_ASSERT_EQUAL(1, runtime.evaluateReading(i / 32, i % 32, (float)(10 + cycle)));
        }
        const float last = cycle < 2 ? (float)(10 + cycle) : 90.0f;
        TEST_ASSERT_EQUAL(1, runtime.evaluateReading(1, 31, last));
        TEST_ASSERT_EQUAL(64, runtime.publishIaes());
    }
    TEST_ASSERT_TRUE(runtime.getDevice(1)->registers[31].alarm == AlarmState::HIGH);
    TEST_ASSERT_EQUAL_STRING("high", sent(3 * 64 - 1).severity);
    TEST_ASSERT_EQUAL(0, runtime.stats().readings_deferred);
    TEST_ASSERT_EQUAL(0, runtime.stats().events_dropped);
}

void test_an_event_detected_with_no_clock_keeps_the_first_time_it_is_given(void) {
    static OptaRuntime runtime;
    aRuntimeWithABroker(runtime, 1, 1);
    HostMqttLoopback::link_up = false;

    IaesEvent::setEpoch(0);                         // the clock is lost
    TEST_ASSERT_EQUAL(1, runtime.evaluateReading(0, 0, 90.0f));
    runtime.publishIaes();
    TEST_ASSERT_EQUAL(0, seen_count);               // nothing conforming to build
    TEST_ASSERT_EQUAL(1, error_count);
    TEST_ASSERT_EQUAL(1, runtime.pendingCount());

    IaesEvent::setEpoch(T0 + 3600u);                // 11:40, and it can be built
    runtime.publishIaes();
    TEST_ASSERT_EQUAL(1, seen_count);
    TEST_ASSERT_EQUAL_STRING("2025-12-22T11:40:00+00:00", seen[0].timestamp);

    IaesEvent::setEpoch(T0 + 7200u);                // 12:40, and the broker is back
    HostMqttLoopback::link_up = true;
    TEST_ASSERT_EQUAL(1, runtime.publishIaes());
    // One event_id, one time: what the callback heard is what the broker gets.
    TEST_ASSERT_EQUAL_STRING(seen[0].event_id, sent(0).event_id);
    TEST_ASSERT_EQUAL_STRING("2025-12-22T11:40:00+00:00", sent(0).timestamp);
}

void test_an_event_keeps_the_asset_and_the_source_it_was_detected_with(void) {
    static OptaRuntime runtime;
    aRuntimeWithABroker(runtime, 1, 1);
    HostMqttLoopback::link_up = false;

    TEST_ASSERT_EQUAL(1, runtime.evaluateReading(0, 0, 90.0f));
    runtime.publishIaes();
    TEST_ASSERT_EQUAL(1, seen_count);
    TEST_ASSERT_EQUAL_STRING("VFD-LOGIC-001", seen[0].asset_id);
    TEST_ASSERT_EQUAL_STRING("opta.logic.test", seen[0].source);

    // The configuration changes while the event waits.
    runtime.getDevice(0)->setIdentity("OTHER-ASSET-002", "Another machine", "Planta Sur", "MCC-9");
    runtime.setSource("somebody.else");

    HostMqttLoopback::link_up = true;
    TEST_ASSERT_EQUAL(1, runtime.publishIaes());
    TEST_ASSERT_EQUAL_STRING(seen[0].event_id, sent(0).event_id);
    TEST_ASSERT_EQUAL_STRING("VFD-LOGIC-001", sent(0).asset_id);
    TEST_ASSERT_EQUAL_STRING("opta.logic.test", sent(0).source);

    // What is detected from here on is the new asset's.
    TEST_ASSERT_EQUAL(1, runtime.evaluateReading(0, 0, 60.0f));
    TEST_ASSERT_EQUAL(1, runtime.publishIaes());
    TEST_ASSERT_EQUAL_STRING("OTHER-ASSET-002", sent(1).asset_id);
    TEST_ASSERT_EQUAL_STRING("somebody.else", sent(1).source);
}

void test_with_no_broker_and_no_callback_an_event_waits_and_says_so(void) {
    static OptaRuntime runtime;
    aRuntime(runtime, 1, 1);
    runtime.onEvent(nullptr);

    TEST_ASSERT_EQUAL(1, runtime.evaluateReading(0, 0, 90.0f));
    TEST_ASSERT_EQUAL(0, runtime.publishIaes());
    // Handed to nobody, so it is still there.
    TEST_ASSERT_EQUAL(1, runtime.pendingCount());
    TEST_ASSERT_EQUAL(1, error_count);
    TEST_ASSERT_NOT_NULL(strstr(last_error, "NO_DESTINATION"));
    runtime.publishIaes();
    TEST_ASSERT_EQUAL(1, error_count);              // said once

    // Somebody starts listening, and hears it.
    runtime.onEvent(remember);
    runtime.publishIaes();
    TEST_ASSERT_EQUAL(1, seen_count);
    TEST_ASSERT_EQUAL_STRING("high", seen[0].severity);
    TEST_ASSERT_EQUAL(0, runtime.pendingCount());
}

static OptaRuntime* runtime_to_call_back_into = nullptr;
static uint16_t     nested_publish_took = 99;

static void rememberAndReadAgain(const JsonDocument& doc, const char* event_type) {
    remember(doc, event_type);
    if (!runtime_to_call_back_into) return;
    OptaRuntime* runtime = runtime_to_call_back_into;
    runtime_to_call_back_into = nullptr;            // the first time only
    runtime->evaluateReading(0, 1, 70.0f);
    nested_publish_took = runtime->publishIaes();
}

void test_a_callback_that_reads_again_does_not_cost_an_alarm_its_place(void) {
    static OptaRuntime runtime;
    aRuntimeWithABroker(runtime, 1, 2);
    HostMqttLoopback::link_up = false;

    // The oldest event is a measurement, an entry is right behind it, and
    // measurements fill the rest of the queue.
    TEST_ASSERT_EQUAL(1, runtime.evaluateReading(0, 1, 1.0f));
    TEST_ASSERT_EQUAL(1, runtime.evaluateReading(0, 0, 90.0f));
    for (int v = 2; v <= IAES_MAX_PENDING - 1; v++) {
        TEST_ASSERT_EQUAL(1, runtime.evaluateReading(0, 1, (float)v));
    }
    TEST_ASSERT_EQUAL(IAES_MAX_PENDING, runtime.pendingCount());

    // onEvent, hearing the first one, gives the runtime another reading -- the
    // queue is full, so a measurement has to give way -- and asks it to publish.
    HostMqttLoopback::link_up = true;
    runtime.onEvent(rememberAndReadAgain);
    runtime_to_call_back_into = &runtime;
    nested_publish_took = 99;
    // One of the 64 gave way, and what the callback brought waits for the
    // next publish.
    TEST_ASSERT_EQUAL(IAES_MAX_PENDING - 1, runtime.publishIaes());

    TEST_ASSERT_EQUAL(0, nested_publish_took);      // a publish inside a publish does nothing
    TEST_ASSERT_EQUAL(1, runtime.pendingCount());
    TEST_ASSERT_EQUAL(1, runtime.stats().events_dropped);
    TEST_ASSERT_EQUAL(IAES_MAX_PENDING - 1, sentCount());
    // The one being published is the one that was sent...
    TEST_ASSERT_EQUAL_STRING(seen[0].event_id, sent(0).event_id);
    TEST_ASSERT_EQUAL_FLOAT(1.0f, (float)sent(0).value);
    // ...the entry behind it kept its place...
    TEST_ASSERT_EQUAL_STRING("high", sent(1).severity);
    // ...the measurement that gave way was the next oldest (2), and the
    // reading the callback brought goes out next time.
    TEST_ASSERT_EQUAL_FLOAT(3.0f, (float)sent(2).value);
    TEST_ASSERT_EQUAL(IAES_MAX_PENDING - 1, seen_count);
    TEST_ASSERT_EQUAL(1, runtime.publishIaes());
    TEST_ASSERT_EQUAL_FLOAT(70.0f, (float)sent(IAES_MAX_PENDING - 1).value);
    TEST_ASSERT_EQUAL(IAES_MAX_PENDING, seen_count);
}

void test_an_event_that_moved_while_onevent_heard_it_is_still_the_one_dealt_with(void) {
    static OptaRuntime runtime;
    aRuntimeWithABroker(runtime, 1, 2);
    HostMqttLoopback::link_up = false;

    // A measurement is heard, and waits for the broker at the head of the queue.
    TEST_ASSERT_EQUAL(1, runtime.evaluateReading(0, 1, 1.0f));
    TEST_ASSERT_EQUAL(0, runtime.publishIaes());
    TEST_ASSERT_EQUAL(1, seen_count);

    // An entry behind it, and measurements to fill the queue.
    TEST_ASSERT_EQUAL(1, runtime.evaluateReading(0, 0, 90.0f));
    for (int v = 2; v <= IAES_MAX_PENDING - 1; v++) {
        TEST_ASSERT_EQUAL(1, runtime.evaluateReading(0, 1, (float)v));
    }
    TEST_ASSERT_EQUAL(IAES_MAX_PENDING, runtime.pendingCount());

    // onEvent, hearing the entry, gives the runtime another reading. The
    // measurement at the head gives way, and the entry moves up one place
    // while it is being heard.
    runtime.onEvent(rememberAndReadAgain);
    runtime_to_call_back_into = &runtime;
    TEST_ASSERT_EQUAL(0, runtime.publishIaes());
    TEST_ASSERT_EQUAL(1, runtime.stats().events_dropped);
    TEST_ASSERT_EQUAL(IAES_MAX_PENDING, runtime.pendingCount());

    // The pass went on from where the entry now is: the event behind it was
    // heard in this same pass, not skipped. (All but the reading the callback
    // brought, which waits for the next.)
    TEST_ASSERT_EQUAL(IAES_MAX_PENDING, seen_count);
    TEST_ASSERT_EQUAL_STRING("high", seen[1].severity);

    HostMqttLoopback::link_up = true;
    TEST_ASSERT_EQUAL(IAES_MAX_PENDING, runtime.publishIaes());
    TEST_ASSERT_EQUAL_STRING(seen[1].event_id, sent(0).event_id);
    TEST_ASSERT_EQUAL_STRING(seen[2].event_id, sent(1).event_id);
    TEST_ASSERT_EQUAL_FLOAT(2.0f, (float)sent(1).value);
    TEST_ASSERT_EQUAL(1 + IAES_MAX_PENDING, seen_count);   // nobody heard twice
}

// ─── onError, and the runtime called from inside it ──────────
//
// onError is never called in the middle of anything: what there is to say is
// noted, and said on the way out of the call the user made, when the queue and
// the registers are whole again. So an onError that calls back into the
// runtime is an ordinary caller.

static OptaRuntime* err_runtime = nullptr;      // the runtime to call back into
static const char*  err_on = nullptr;           // ...the first time an error has this in it
static uint8_t      err_d = 0, err_r = 0;
static float        err_value = 0.0f;
static bool         err_publish = false;        // publish instead of giving a reading
static int          err_took = -1;              // what that call returned
static uint16_t     err_pending_then = 0;       // pendingCount() when the error was heard
static float        err_last_value_then = 0.0f; // registers[0][1].last_value at that moment
static bool         err_inside_onevent = false; // onEvent is running
static bool         err_heard_inside_onevent = false;
static size_t       err_matching = 0;           // errors that had `err_count_text` in them
static const char*  err_count_text = nullptr;
static bool         err_check_thresholds_every_time = false;

static void resetErr() {
    err_runtime = nullptr; err_on = nullptr; err_d = err_r = 0; err_value = 0.0f;
    err_publish = false; err_took = -1; err_pending_then = 0; err_last_value_then = 0.0f;
    err_inside_onevent = false; err_heard_inside_onevent = false;
    err_matching = 0; err_count_text = nullptr; err_check_thresholds_every_time = false;
}

static void rememberErrorAndCallBack(const char* who, const char* error) {
    rememberError(who, error);
    if (err_inside_onevent) err_heard_inside_onevent = true;
    if (err_count_text && strstr(error, err_count_text)) err_matching++;
    if (err_check_thresholds_every_time && err_runtime && error_count < 2000) {
        err_runtime->checkThresholds();
        return;
    }
    if (!err_runtime || !err_on || !strstr(error, err_on)) return;
    OptaRuntime* runtime = err_runtime;
    err_runtime = nullptr;                          // the first time only
    err_pending_then = runtime->pendingCount();
    err_last_value_then = runtime->getDevice(0)->registers[1].last_value;
    if (err_publish) {
        IaesEvent::setEpoch(T0);
        HostMqttLoopback::link_up = true;
        err_took = runtime->publishIaes();
    } else {
        err_took = runtime->evaluateReading(err_d, err_r, err_value);
    }
}

void test_onerror_hears_that_the_queue_is_full_once_the_reading_is_in_it(void) {
    static OptaRuntime runtime;
    aRuntimeWithABroker(runtime, 1, 2);
    HostMqttLoopback::link_up = false;
    for (int v = 1; v <= IAES_MAX_PENDING; v++) {
        TEST_ASSERT_EQUAL(1, runtime.evaluateReading(0, 1, (float)v));
    }

    // onError, told the queue is full, gives the runtime another reading.
    resetErr();
    runtime.onError(rememberErrorAndCallBack);
    err_runtime = &runtime; err_on = "QUEUE_FULL:"; err_d = 0; err_r = 1; err_value = 75.5f;
    TEST_ASSERT_EQUAL(1, runtime.evaluateReading(0, 1, 70.5f));

    // It was told after the reading that filled the queue had its place...
    TEST_ASSERT_EQUAL_FLOAT(70.5f, err_last_value_then);
    TEST_ASSERT_EQUAL(IAES_MAX_PENDING, err_pending_then);
    // ...so the reading it brought was an ordinary one, judged after it.
    TEST_ASSERT_EQUAL(1, err_took);
    TEST_ASSERT_EQUAL(IAES_MAX_PENDING, runtime.pendingCount());
    TEST_ASSERT_EQUAL(2, runtime.stats().events_dropped);
    TEST_ASSERT_EQUAL(1, error_count);

    HostMqttLoopback::link_up = true;
    TEST_ASSERT_EQUAL(IAES_MAX_PENDING, runtime.publishIaes());
    TEST_ASSERT_EQUAL_FLOAT(70.5f, (float)sent(IAES_MAX_PENDING - 2).value);
    TEST_ASSERT_EQUAL_FLOAT(75.5f, (float)sent(IAES_MAX_PENDING - 1).value);
}

void test_an_onerror_that_brings_an_alarm_cannot_take_the_place_being_made(void) {
    static OptaRuntime runtime;
    aRuntimeWithABroker(runtime, 3, 32);
    HostMqttLoopback::link_up = false;

    // 63 entries and one measurement: the only event that may give way.
    for (uint8_t i = 0; i < 63; i++) {
        TEST_ASSERT_EQUAL(1, runtime.evaluateReading(i / 32, i % 32, 90.0f));
    }
    TEST_ASSERT_EQUAL(1, runtime.evaluateReading(2, 0, 10.0f));
    TEST_ASSERT_EQUAL(IAES_MAX_PENDING, runtime.pendingCount());
    const size_t errors_before = error_count;       // the table of open alarms said its piece

    // An entry arrives: the measurement gives way to it. onError, told so,
    // brings an entry of its own. Until 2026-12-22 it was told while the place
    // was empty, its entry took it, and the first one looked for room for ever.
    resetErr();
    runtime.onError(rememberErrorAndCallBack);
    err_runtime = &runtime; err_on = "QUEUE_FULL:"; err_d = 2; err_r = 2; err_value = 95.0f;
    TEST_ASSERT_EQUAL(1, runtime.evaluateReading(2, 1, 90.0f));

    TEST_ASSERT_EQUAL(IAES_MAX_PENDING, runtime.pendingCount());
    TEST_ASSERT_EQUAL(1, runtime.stats().events_dropped);
    // The entry onError brought found a queue of nothing but alarm events:
    // it is kept, like any other.
    TEST_ASSERT_EQUAL(0, err_took);
    TEST_ASSERT_EQUAL(1, runtime.stats().readings_deferred);
    TEST_ASSERT_TRUE(runtime.getDevice(2)->registers[1].alarm == AlarmState::HIGH);
    TEST_ASSERT_TRUE(runtime.getDevice(2)->registers[2].alarm == AlarmState::NONE);
    TEST_ASSERT_EQUAL(errors_before + 2, error_count);      // QUEUE_FULL, then QUEUE_FULL_OF_ALARMS
    TEST_ASSERT_NOT_NULL(strstr(last_error, "QUEUE_FULL_OF_ALARMS"));
}

void test_an_onerror_that_publishes_is_an_ordinary_caller(void) {
    static OptaRuntime runtime;
    aRuntimeWithABroker(runtime, 1, 2);
    HostMqttLoopback::link_up = false;

    IaesEvent::setEpoch(0);                         // the clock is lost
    for (int v = 1; v <= 3; v++) runtime.evaluateReading(0, 1, (float)v);

    // The builder refuses all three. onError, told of the first, sets the
    // clock, finds the broker and publishes.
    resetErr();
    runtime.onError(rememberErrorAndCallBack);
    err_runtime = &runtime; err_on = "CLOCK_NOT_SET"; err_publish = true;
    TEST_ASSERT_EQUAL(0, runtime.publishIaes());

    // Not a publish inside a publish: the first one was over.
    TEST_ASSERT_EQUAL(3, err_took);
    TEST_ASSERT_EQUAL(0, runtime.pendingCount());
    TEST_ASSERT_EQUAL(3, sentCount());
    // The other two refusals are not news any more: those events were sent.
    TEST_ASSERT_EQUAL(1, error_count);
}

void test_every_refusal_and_every_threshold_out_of_order_is_said_once_however_many(void) {
    static OptaRuntime runtime;
    aRuntimeWithABroker(runtime, 1, 32);
    HostMqttLoopback::link_up = false;

    // Twelve registers with their thresholds out of order: more than the
    // runtime notes at a time.
    for (uint8_t r = 0; r < 12; r++) runtime.getDevice(0)->registers[r].threshold_low = 90.0f;
    TEST_ASSERT_EQUAL(12, runtime.checkThresholds());
    TEST_ASSERT_EQUAL(12, error_count);

    // And sixty-four events the builder refuses.
    for (uint8_t r = 12; r < 14; r++) runtime.getDevice(0)->registers[r].deadband = 0.0f;
    IaesEvent::setEpoch(0);
    for (int v = 1; v <= IAES_MAX_PENDING; v++) runtime.evaluateReading(0, 13, (float)v);
    error_count = 0;
    runtime.publishIaes();
    TEST_ASSERT_EQUAL(IAES_MAX_PENDING, error_count);
    runtime.publishIaes();
    TEST_ASSERT_EQUAL(IAES_MAX_PENDING, error_count);       // once each, not once per pass
    TEST_ASSERT_EQUAL(0, runtime.stats().notices_deferred);
}

void test_an_onerror_that_causes_an_error_every_time_does_not_go_on_for_ever(void) {
    static OptaRuntime runtime;
    aRuntimeWithABroker(runtime, 1, 2);
    runtime.getDevice(0)->registers[0].threshold_low = 90.0f;       // out of order

    // Told of it, onError checks again -- every time.
    resetErr();
    runtime.onError(rememberErrorAndCallBack);
    err_runtime = &runtime; err_check_thresholds_every_time = true;
    TEST_ASSERT_EQUAL(1, runtime.checkThresholds());
    TEST_ASSERT_EQUAL(IAES_MAX_NOTICES_PER_CALL, error_count);
    err_check_thresholds_every_time = false;
}

static void rememberAndCauseAnErrorMeanwhile(const JsonDocument& doc, const char* event_type) {
    remember(doc, event_type);
    if (!runtime_to_call_back_into) return;
    OptaRuntime* runtime = runtime_to_call_back_into;
    runtime_to_call_back_into = nullptr;
    err_inside_onevent = true;
    runtime->evaluateReading(0, 1, 70.0f);          // the queue is full: QUEUE_FULL
    err_inside_onevent = false;
}

void test_an_error_caused_inside_onevent_is_said_when_the_publish_is_over(void) {
    static OptaRuntime runtime;
    aRuntimeWithABroker(runtime, 1, 2);
    HostMqttLoopback::link_up = false;
    for (int v = 1; v <= IAES_MAX_PENDING; v++) {
        TEST_ASSERT_EQUAL(1, runtime.evaluateReading(0, 1, (float)v));
    }
    TEST_ASSERT_EQUAL(0, error_count);

    resetErr();
    runtime.onError(rememberErrorAndCallBack);
    runtime.onEvent(rememberAndCauseAnErrorMeanwhile);
    runtime_to_call_back_into = &runtime;
    HostMqttLoopback::link_up = true;
    TEST_ASSERT_EQUAL(IAES_MAX_PENDING - 1, runtime.publishIaes());    // one gave way

    TEST_ASSERT_EQUAL(1, error_count);
    TEST_ASSERT_NOT_NULL(strstr(last_error, "QUEUE_FULL"));
    TEST_ASSERT_FALSE(err_heard_inside_onevent);
}

static void rememberAndFillTheTableTenTimes(const JsonDocument& doc, const char* event_type) {
    remember(doc, event_type);
    if (!runtime_to_call_back_into) return;
    OptaRuntime* runtime = runtime_to_call_back_into;
    runtime_to_call_back_into = nullptr;
    // Ten times over: an alarm closes, leaving a place in the table of open
    // alarms; an entry takes it; and the next entry finds the table full.
    for (uint8_t k = 0; k < 10; k++) {
        runtime->evaluateReading(0, k, 60.0f);
        runtime->evaluateReading(1, k, 90.0f);
        runtime->evaluateReading(1, 11 + k, 90.0f);
    }
}

void test_more_notices_in_one_call_than_are_noted_are_counted_and_said_the_next_time(void) {
    static OptaRuntime runtime;
    aRuntime(runtime, 2, 32);                       // no broker: onEvent is the delivery
    TEST_ASSERT_TRUE(runtime.begin());
    for (uint8_t r = 0; r < 32; r++) runtime.evaluateReading(0, r, 90.0f);   // the table is full
    runtime.publishIaes();
    TEST_ASSERT_EQUAL(0, error_count);

    resetErr();
    err_count_text = "OPEN_ALARMS_FULL";
    runtime.onError(rememberErrorAndCallBack);
    runtime.onEvent(rememberAndFillTheTableTenTimes);
    runtime_to_call_back_into = &runtime;
    runtime.evaluateReading(1, 31, 10.0f);
    runtime.publishIaes();

    // Ten times the table filled inside one call. As many as are noted at a
    // time were said; the rest were counted, and not marked as said.
    TEST_ASSERT_EQUAL(IAES_MAX_NOTICES, err_matching);
    TEST_ASSERT_EQUAL(IAES_MAX_NOTICES, error_count);
    TEST_ASSERT_EQUAL(10 - IAES_MAX_NOTICES, runtime.stats().notices_deferred);

    // So the next entry that finds the table full says it.
    runtime.onEvent(remember);
    runtime.evaluateReading(1, 30, 90.0f);
    TEST_ASSERT_EQUAL(IAES_MAX_NOTICES + 1, err_matching);
}

void test_a_reading_that_waited_is_judged_with_the_thresholds_there_are_when_it_is_taken_up(void) {
    static OptaRuntime runtime;
    aQueueFullOfAlarms(runtime);

    TEST_ASSERT_EQUAL(0, runtime.evaluateReading(2, 0, 90.0f));     // past 80, and kept
    runtime.getDevice(2)->registers[0].threshold_high = 100.0f;     // the threshold is raised

    HostMqttLoopback::link_up = true;
    TEST_ASSERT_EQUAL(IAES_MAX_PENDING, runtime.publishIaes());
    // Declared limit: what is kept is the reading, not the verdict. Under the
    // threshold there is now, 90 is a measurement -- judged as the publish
    // ended.
    TEST_ASSERT_EQUAL(1, runtime.pendingCount());
    TEST_ASSERT_TRUE(runtime.getDevice(2)->registers[0].alarm == AlarmState::NONE);
    TEST_ASSERT_EQUAL(1, runtime.evaluateReading(2, 0, 60.0f));
    TEST_ASSERT_TRUE(runtime.getDevice(2)->registers[0].alarm == AlarmState::NONE);
    TEST_ASSERT_EQUAL(2, runtime.publishIaes());
    TEST_ASSERT_EQUAL_STRING("asset.measurement", sent(IAES_MAX_PENDING).event_type);
    TEST_ASSERT_EQUAL_STRING("asset.measurement", sent(IAES_MAX_PENDING + 1).event_type);
}

// ─── What a callback cannot do to a pass, a count or a name ──

static OptaRuntime* feeder_runtime = nullptr;
static int          feeder_calls = 0;

// Every event it hears, it answers with a reading that is another event.
static void rememberAndAlwaysReadAgain(const JsonDocument& doc, const char* event_type) {
    remember(doc, event_type);
    feeder_calls++;
    if (feeder_runtime && feeder_calls < 500) {     // 500: so that a test, at least, ends
        feeder_runtime->evaluateReading(0, 1, (float)(feeder_calls % 2 ? 71 : 72));
    }
}

void test_a_publish_deals_with_what_was_waiting_when_it_began_and_then_ends(void) {
    static OptaRuntime runtime;
    aRuntimeWithABroker(runtime, 1, 2);
    for (int v = 1; v <= 3; v++) runtime.evaluateReading(0, 1, (float)v);

    runtime.onEvent(rememberAndAlwaysReadAgain);
    feeder_runtime = &runtime; feeder_calls = 0;
    TEST_ASSERT_EQUAL(3, runtime.publishIaes());

    // The three that were there. What onEvent brought meanwhile waits for the
    // next publish: it has not been heard, and it has not been sent.
    TEST_ASSERT_EQUAL(3, feeder_calls);
    TEST_ASSERT_EQUAL(3, sentCount());
    TEST_ASSERT_EQUAL(3, runtime.pendingCount());
    TEST_ASSERT_EQUAL_FLOAT(3.0f, (float)sent(2).value);

    feeder_runtime = nullptr;
    TEST_ASSERT_EQUAL(3, runtime.publishIaes());
    TEST_ASSERT_EQUAL(0, runtime.pendingCount());
    TEST_ASSERT_EQUAL_FLOAT(71.0f, (float)sent(3).value);
}

void test_with_no_broker_a_publish_ends_too(void) {
    static OptaRuntime runtime;
    aRuntime(runtime, 1, 2);
    TEST_ASSERT_TRUE(runtime.begin());
    for (int v = 1; v <= 3; v++) runtime.evaluateReading(0, 1, (float)v);

    runtime.onEvent(rememberAndAlwaysReadAgain);
    feeder_runtime = &runtime; feeder_calls = 0;
    runtime.publishIaes();
    TEST_ASSERT_EQUAL(3, feeder_calls);
    TEST_ASSERT_EQUAL(3, runtime.pendingCount());
    feeder_runtime = nullptr;
}

void test_what_gives_way_during_a_publish_does_not_let_a_new_event_into_it(void) {
    static OptaRuntime runtime;
    aRuntimeWithABroker(runtime, 1, 2);
    HostMqttLoopback::link_up = false;
    for (int v = 1; v <= IAES_MAX_PENDING; v++) runtime.evaluateReading(0, 1, (float)v);

    // The queue is full: every reading onEvent brings makes the oldest
    // measurement still waiting give way. Fewer of the original ones are left
    // to deal with -- and none of the new ones takes their turn.
    HostMqttLoopback::link_up = true;
    runtime.onEvent(rememberAndAlwaysReadAgain);
    feeder_runtime = &runtime; feeder_calls = 0;
    const uint16_t took = runtime.publishIaes();
    feeder_runtime = nullptr;

    TEST_ASSERT_EQUAL(feeder_calls, took);
    TEST_ASSERT_TRUE(took < IAES_MAX_PENDING);
    for (uint16_t k = 0; k < took; k++) {
        const float v = (float)sent(k).value;
        TEST_ASSERT_TRUE_MESSAGE(v != 71.0f && v != 72.0f, "an event born during the publish was sent in it");
    }
    TEST_ASSERT_EQUAL(took, runtime.pendingCount());       // one brought per one heard
}

static OptaRuntime* once_runtime = nullptr;
static int          once_what = 0;      // 1: begin()   2: a reading that opens an alarm

static void rememberAndOnce(const JsonDocument& doc, const char* event_type) {
    remember(doc, event_type);
    if (!once_runtime) return;
    OptaRuntime* runtime = once_runtime;
    once_runtime = nullptr;
    if (once_what == 1) runtime->begin();
    if (once_what == 2) runtime->evaluateReading(0, 0, 90.0f);
}

void test_begin_from_inside_onevent_ends_the_publish_with_nothing_left(void) {
    static OptaRuntime runtime;
    aRuntimeWithABroker(runtime, 1, 2);
    for (int v = 1; v <= 3; v++) runtime.evaluateReading(0, 1, (float)v);

    runtime.onEvent(rememberAndOnce);
    once_runtime = &runtime; once_what = 1;
    TEST_ASSERT_EQUAL(0, runtime.publishIaes());    // begin() emptied the queue
    TEST_ASSERT_EQUAL(1, seen_count);
    TEST_ASSERT_EQUAL(0, runtime.pendingCount());
    TEST_ASSERT_EQUAL(0, sentCount());

    // And the runtime goes on as after any begin().
    TEST_ASSERT_EQUAL(1, runtime.evaluateReading(0, 1, 5.0f));
    TEST_ASSERT_EQUAL(1, runtime.publishIaes());
}

void test_an_alarm_born_during_a_publish_waits_behind_what_was_there(void) {
    static OptaRuntime runtime;
    aRuntimeWithABroker(runtime, 1, 2);
    for (int v = 1; v <= 3; v++) runtime.evaluateReading(0, 1, (float)v);

    runtime.onEvent(rememberAndOnce);
    once_runtime = &runtime; once_what = 2;
    TEST_ASSERT_EQUAL(3, runtime.publishIaes());
    // None of the three was passed over for it, and it was not sent ahead of
    // its turn: it is an event like any other, at the end of the queue.
    for (int k = 0; k < 3; k++) TEST_ASSERT_EQUAL_FLOAT((float)(k + 1), (float)sent(k).value);
    TEST_ASSERT_EQUAL(1, runtime.pendingCount());
    TEST_ASSERT_EQUAL(3, seen_count);

    TEST_ASSERT_EQUAL(1, runtime.publishIaes());
    TEST_ASSERT_EQUAL_STRING("high", sent(3).severity);
}

void test_no_call_went_deeper_than_three(void) {
    // Every test above has run: onEvent calling evaluateReading and begin,
    // onError calling whatever it liked. A public call inside a public call
    // inside a public call is as deep as the design goes.
    TEST_ASSERT_TRUE(OptaRuntime::deepestCall() >= 2);
    TEST_ASSERT_TRUE(OptaRuntime::deepestCall() <= 3);
}

void test_every_register_can_have_its_thresholds_out_of_order_and_each_is_said(void) {
    static OptaRuntime runtime;
    aRuntime(runtime, IAES_MAX_DEVICES, IAES_MAX_REGISTERS);
    for (uint8_t d = 0; d < IAES_MAX_DEVICES; d++) {
        for (uint8_t r = 0; r < IAES_MAX_REGISTERS; r++) {
            runtime.getDevice(d)->registers[r].threshold_low = 90.0f;
        }
    }
    // 256 of them: one more than a byte counts.
    TEST_ASSERT_EQUAL(IAES_MAX_DEVICES * IAES_MAX_REGISTERS, runtime.checkThresholds());
    TEST_ASSERT_EQUAL(IAES_MAX_DEVICES * IAES_MAX_REGISTERS, error_count);
}

static char   who_heard[4][40];
static size_t who_count = 0;
static OptaRuntime* renamer_runtime = nullptr;

static void rememberWhoAndRename(const char* who, const char* error) {
    rememberError(who, error);
    if (who_count < 4) strncpy(who_heard[who_count++], who, sizeof(who_heard[0]) - 1);
    if (renamer_runtime) {
        strcpy(renamer_runtime->getDevice(1)->name, "Renamed");
        renamer_runtime = nullptr;
    }
}

void test_a_notice_names_the_device_as_it_was_called_when_it_happened(void) {
    static OptaRuntime runtime;
    aRuntimeWithABroker(runtime, 2, 32);
    HostMqttLoopback::link_up = false;
    // The table of open alarms full, and the queue full.
    for (uint8_t r = 0; r < 32; r++) runtime.evaluateReading(0, r, 90.0f);
    for (uint8_t r = 0; r < 32; r++) runtime.evaluateReading(1, r, 10.0f);
    TEST_ASSERT_EQUAL(IAES_MAX_PENDING, runtime.pendingCount());
    TEST_ASSERT_EQUAL(0, error_count);

    // One entry more: a measurement gives way (QUEUE_FULL) and the table has
    // no room for it (OPEN_ALARMS_FULL). Two notices of one call; the onError
    // that hears the first renames the device.
    memset(who_heard, 0, sizeof(who_heard)); who_count = 0;
    runtime.onError(rememberWhoAndRename);
    renamer_runtime = &runtime;
    TEST_ASSERT_EQUAL(1, runtime.evaluateReading(1, 0, 90.0f));
    TEST_ASSERT_EQUAL(2, who_count);
    TEST_ASSERT_EQUAL_STRING("Simulated drive", who_heard[0]);
    TEST_ASSERT_EQUAL_STRING("Simulated drive", who_heard[1]);
}

// ─── Counts a configuration can get wrong ────────────────────

static OptaRuntime* stretch_runtime = nullptr;
static int          stretch_took = -1;

// Says, from inside onEvent, that a device has one register more than there is
// room for, and gives a reading for it.
static void rememberAndStretch(const JsonDocument& doc, const char* event_type) {
    remember(doc, event_type);
    if (!stretch_runtime) return;
    OptaRuntime* runtime = stretch_runtime;
    stretch_runtime = nullptr;
    runtime->getDevice(0)->register_count = IAES_MAX_REGISTERS + 1;
    stretch_took = runtime->evaluateReading(0, IAES_MAX_REGISTERS, 90.0f);
}

void test_counts_beyond_what_the_tables_hold_are_not_believed(void) {
    static OptaRuntime runtime;
    aRuntime(runtime, 2, 2);
    TEST_ASSERT_TRUE(runtime.begin());

    // A device said to have 33 registers has room for IAES_MAX_REGISTERS.
    // Until 2026-12-23 the 33rd was judged, in memory that is not a register.
    runtime.onEvent(rememberAndStretch);
    stretch_runtime = &runtime; stretch_took = -1;
    runtime.evaluateReading(0, 1, 10.0f);
    runtime.publishIaes();
    TEST_ASSERT_EQUAL(0, stretch_took);
    TEST_ASSERT_EQUAL(0, runtime.evaluateReading(0, 100, 90.0f));
    TEST_ASSERT_EQUAL(0, runtime.pendingCount());

    // The same from a configuration loaded whole: 200 devices are
    // IAES_MAX_DEVICES, and 33 registers are IAES_MAX_REGISTERS.
    static SiteConfig site;
    site = SiteConfig();
    site.device_count = 200;
    site.devices[0].register_count = IAES_MAX_REGISTERS + 1;
    runtime.loadSiteConfig(site);
    TEST_ASSERT_EQUAL(IAES_MAX_DEVICES, runtime.deviceCount());
    TEST_ASSERT_NULL(runtime.getDevice(IAES_MAX_DEVICES));
    TEST_ASSERT_EQUAL(IAES_MAX_REGISTERS, runtime.getDevice(0)->register_count);
    TEST_ASSERT_EQUAL(0, runtime.evaluateReading(IAES_MAX_DEVICES, 0, 90.0f));
    TEST_ASSERT_EQUAL(0, runtime.evaluateReading(0, IAES_MAX_REGISTERS, 90.0f));
}

void test_the_clock_keeps_going_past_the_49_days_a_millisecond_counter_holds(void) {
    const unsigned long long day_ms = 86400000ull;
    HostClock::offset_ms = 0;
    IaesEvent::setEpoch(T0);

    HostClock::offset_ms += 30 * day_ms;
    TEST_ASSERT_UINT32_WITHIN(2, T0 + 30u * 86400u, IaesEvent::now());
    // 60 days after the clock was set: millis() has gone round once.
    HostClock::offset_ms += 30 * day_ms;
    TEST_ASSERT_UINT32_WITHIN(2, T0 + 60u * 86400u, IaesEvent::now());
    HostClock::offset_ms += 30 * day_ms;
    TEST_ASSERT_UINT32_WITHIN(2, T0 + 90u * 86400u, IaesEvent::now());

    HostClock::offset_ms = 0;
    IaesEvent::setEpoch(T0);
}

// ─── What the fifth review of the queue found (2027-01-01) ───
//
// Two ways an alarm stayed where nobody would ever come for it: an event
// already dealt with while the broker was away, once the broker was taken out
// of the configuration; and a reading kept for want of room, when its register
// was not read again.

void test_an_event_heard_while_the_broker_was_away_leaves_when_the_broker_is_removed(void) {
    static OptaRuntime runtime;
    aRuntimeWithABroker(runtime, 1, 1);
    HostMqttLoopback::link_up = false;

    TEST_ASSERT_EQUAL(1, runtime.evaluateReading(0, 0, 90.0f));   // entry
    TEST_ASSERT_EQUAL(0, runtime.publishIaes());
    TEST_ASSERT_EQUAL(1, seen_count);
    TEST_ASSERT_EQUAL(1, runtime.pendingCount());   // heard, and waiting for the broker

    // The broker is taken out of the configuration. onEvent is now the
    // delivery, and it has already had this one.
    runtime.setMqtt("", 1883);
    TEST_ASSERT_EQUAL(0, runtime.publishIaes());
    TEST_ASSERT_EQUAL(0, runtime.pendingCount());
    TEST_ASSERT_EQUAL(1, seen_count);               // not heard again
    TEST_ASSERT_EQUAL(0, sentCount());
    TEST_ASSERT_EQUAL(1, runtime.stats().mqtt_errors);
    TEST_ASSERT_EQUAL(0, error_count);
}

void test_an_event_nobody_heard_is_heard_before_it_leaves_when_the_broker_is_removed(void) {
    static OptaRuntime runtime;
    aRuntimeWithABroker(runtime, 1, 1);
    runtime.onEvent(nullptr);                       // a broker, and nobody listening
    HostMqttLoopback::link_up = false;

    TEST_ASSERT_EQUAL(1, runtime.evaluateReading(0, 0, 90.0f));   // entry
    TEST_ASSERT_EQUAL(0, runtime.publishIaes());    // built, and not sent
    TEST_ASSERT_EQUAL(0, runtime.publishIaes());
    TEST_ASSERT_EQUAL(1, runtime.pendingCount());
    TEST_ASSERT_EQUAL(1, runtime.stats().mqtt_errors);   // counted once, not per pass

    // No broker any more, and somebody listening. The event was built before
    // and heard by nobody: it is heard now, and only then does it leave.
    runtime.setMqtt("", 1883);
    runtime.onEvent(remember);
    TEST_ASSERT_EQUAL(0, runtime.publishIaes());
    TEST_ASSERT_EQUAL(1, seen_count);
    TEST_ASSERT_EQUAL_STRING("high", seen[0].severity);
    TEST_ASSERT_EQUAL(0, runtime.pendingCount());
    runtime.publishIaes();
    TEST_ASSERT_EQUAL(1, seen_count);
}

void test_with_no_broker_and_no_callback_left_what_was_heard_leaves_and_the_rest_waits(void) {
    static OptaRuntime runtime;
    aRuntimeWithABroker(runtime, 1, 2);
    HostMqttLoopback::link_up = false;

    TEST_ASSERT_EQUAL(1, runtime.evaluateReading(0, 0, 90.0f));   // entry, heard below
    TEST_ASSERT_EQUAL(0, runtime.publishIaes());
    TEST_ASSERT_EQUAL(1, seen_count);
    runtime.onEvent(nullptr);
    TEST_ASSERT_EQUAL(1, runtime.evaluateReading(0, 1, 90.0f));   // entry, heard by nobody
    TEST_ASSERT_EQUAL(0, runtime.publishIaes());
    TEST_ASSERT_EQUAL(2, runtime.pendingCount());
    TEST_ASSERT_EQUAL(0, error_count);

    // Neither a broker nor a callback.
    runtime.setMqtt("", 1883);
    TEST_ASSERT_EQUAL(0, runtime.publishIaes());
    TEST_ASSERT_EQUAL(1, runtime.pendingCount());   // the one that was heard is gone
    TEST_ASSERT_EQUAL(1, seen_count);
    TEST_ASSERT_EQUAL(1, error_count);
    TEST_ASSERT_NOT_NULL(strstr(last_error, "NO_DESTINATION"));
    runtime.publishIaes();
    TEST_ASSERT_EQUAL(1, runtime.pendingCount());
    TEST_ASSERT_EQUAL(1, error_count);              // said once

    // The one that stayed is the one nobody had heard.
    runtime.onEvent(remember);
    runtime.publishIaes();
    TEST_ASSERT_EQUAL(2, seen_count);
    TEST_ASSERT_TRUE(strcmp(seen[0].event_id, seen[1].event_id) != 0);
    TEST_ASSERT_EQUAL(0, runtime.pendingCount());
}

void test_a_reading_that_waited_is_judged_when_there_is_room_even_if_its_register_is_not_read_again(void) {
    static OptaRuntime runtime;
    aQueueFullOfAlarms(runtime);

    IaesEvent::setEpoch(T0 + 3600u);                                // 11:40
    TEST_ASSERT_EQUAL(0, runtime.evaluateReading(2, 0, 90.0f));     // past its threshold, and kept
    TEST_ASSERT_EQUAL(1, runtime.stats().readings_deferred);

    IaesEvent::setEpoch(T0 + 7200u);                                // 12:40
    HostMqttLoopback::link_up = true;
    TEST_ASSERT_EQUAL(IAES_MAX_PENDING, runtime.publishIaes());
    // That register is never read again. Its alarm is open all the same, and
    // its entry is in the queue.
    TEST_ASSERT_TRUE(runtime.getDevice(2)->registers[0].alarm == AlarmState::HIGH);
    TEST_ASSERT_EQUAL(1, runtime.pendingCount());
    TEST_ASSERT_EQUAL(1, runtime.stats().readings_deferred);

    IaesEvent::setEpoch(T0 + 10800u);                               // 13:40
    TEST_ASSERT_EQUAL(1, runtime.publishIaes());
    TEST_ASSERT_EQUAL(IAES_MAX_PENDING + 1, sentCount());
    TEST_ASSERT_EQUAL_STRING("high", sent(IAES_MAX_PENDING).severity);
    // With the time the reading was taken.
    TEST_ASSERT_EQUAL_STRING("2025-12-22T11:40:00+00:00", sent(IAES_MAX_PENDING).timestamp);
    TEST_ASSERT_EQUAL(0, runtime.pendingCount());
}

void test_a_reading_that_waited_stays_until_there_is_room_for_all_it_yields(void) {
    static OptaRuntime runtime;
    aRuntimeWithABroker(runtime, 3, 32);
    runtime.getDevice(2)->registers[0].threshold_low = 20.0f;
    HostMqttLoopback::link_up = false;
    // The alarm this is about, first in the queue...
    TEST_ASSERT_EQUAL(1, runtime.evaluateReading(2, 0, 90.0f));
    // ...and 63 alarm events behind it: 31 alarms that came and went, and one
    // that stays. (Not 64 open alarms: the table of open alarms holds 32, and
    // a recovery whose entry is not in it cannot name it.)
    for (uint8_t r = 0; r < 31; r++) {
        TEST_ASSERT_EQUAL(1, runtime.evaluateReading(0, r, 90.0f));
        TEST_ASSERT_EQUAL(1, runtime.evaluateReading(0, r, 60.0f));
    }
    TEST_ASSERT_EQUAL(1, runtime.evaluateReading(0, 31, 90.0f));
    TEST_ASSERT_EQUAL(IAES_MAX_PENDING, runtime.pendingCount());
    TEST_ASSERT_EQUAL(0, error_count);

    // Straight from above one threshold to below the other: a recovery and an
    // entry, and room for neither.
    TEST_ASSERT_EQUAL(0, runtime.evaluateReading(2, 0, 10.0f));

    // The broker takes one message and no more: one place, and two are needed.
    HostMqttLoopback::link_up = true;
    HostMqttLoopback::refuse_after = 1;
    TEST_ASSERT_EQUAL(1, runtime.publishIaes());
    TEST_ASSERT_EQUAL(IAES_MAX_PENDING - 1, runtime.pendingCount());   // nothing was queued
    TEST_ASSERT_TRUE(runtime.getDevice(2)->registers[0].alarm == AlarmState::HIGH);

    // Now it takes them all. The reading is judged as that publish ends...
    HostMqttLoopback::refuse_after = -1;
    TEST_ASSERT_EQUAL(IAES_MAX_PENDING - 1, runtime.publishIaes());
    TEST_ASSERT_EQUAL(2, runtime.pendingCount());
    TEST_ASSERT_TRUE(runtime.getDevice(2)->registers[0].alarm == AlarmState::LOW);

    // ...and what it yielded goes out on the next, the recovery first.
    TEST_ASSERT_EQUAL(2, runtime.publishIaes());
    TEST_ASSERT_EQUAL(IAES_MAX_PENDING + 2, sentCount());
    TEST_ASSERT_EQUAL_STRING("info", sent(IAES_MAX_PENDING).severity);
    TEST_ASSERT_EQUAL_STRING(sent(0).event_id, sent(IAES_MAX_PENDING).correlation_id);
    TEST_ASSERT_EQUAL_STRING("high", sent(IAES_MAX_PENDING + 1).severity);
    TEST_ASSERT_EQUAL_STRING(sent(IAES_MAX_PENDING + 1).event_id, sent(IAES_MAX_PENDING + 1).correlation_id);
}

void test_a_reading_that_waited_and_yields_nothing_stops_waiting(void) {
    static OptaRuntime runtime;
    aQueueFullOfAlarms(runtime);
    RegisterMapping& reg = runtime.getDevice(2)->registers[0];

    // A first reading, so that the next is compared against something. It is a
    // measurement with nothing to give way to it: it goes, and is remembered.
    TEST_ASSERT_EQUAL(0, runtime.evaluateReading(2, 0, 50.0f));
    TEST_ASSERT_EQUAL(0, runtime.evaluateReading(2, 0, 90.0f));     // past 80, and kept

    // While it waits the threshold is raised and the deadband widened: under
    // what there is now, 90 after 50 says nothing at all.
    reg.threshold_high = 200.0f;
    reg.deadband = 100.0f;
    HostMqttLoopback::link_up = true;
    TEST_ASSERT_EQUAL(IAES_MAX_PENDING, runtime.publishIaes());
    TEST_ASSERT_EQUAL(0, runtime.pendingCount());
    TEST_ASSERT_TRUE(reg.alarm == AlarmState::NONE);

    // And it is not waiting any more. Were it still, putting the threshold
    // back would bring its alarm out at the end of the next publish.
    reg.threshold_high = 80.0f;
    reg.deadband = 1.0f;
    TEST_ASSERT_EQUAL(0, runtime.publishIaes());
    TEST_ASSERT_EQUAL(0, runtime.pendingCount());
    TEST_ASSERT_TRUE(reg.alarm == AlarmState::NONE);

    // The next reading of that register is judged like any other.
    TEST_ASSERT_EQUAL(1, runtime.evaluateReading(2, 0, 90.0f));
    TEST_ASSERT_TRUE(reg.alarm == AlarmState::HIGH);
}

void test_one_publish_takes_up_every_reading_that_waited_before_onerror_hears_of_it(void) {
    static OptaRuntime runtime;
    aQueueFullOfAlarms(runtime);
    TEST_ASSERT_EQUAL(0, runtime.publishIaes());                    // all 64 heard; the broker is away
    TEST_ASSERT_EQUAL(IAES_MAX_PENDING, seen_count);

    // Two registers past their threshold with nowhere to go -- the second one
    // in the table read first.
    TEST_ASSERT_EQUAL(0, runtime.evaluateReading(2, 1, 95.0f));
    TEST_ASSERT_EQUAL(0, runtime.evaluateReading(2, 0, 90.0f));

    // Broker and callback are both taken away. What was heard leaves, and
    // that is room for both readings.
    resetErr();
    runtime.onError(rememberErrorAndCallBack);
    err_runtime = &runtime; err_on = "NO_DESTINATION"; err_publish = true;
    runtime.setMqtt("", 1883);
    runtime.onEvent(nullptr);
    TEST_ASSERT_EQUAL(0, runtime.publishIaes());

    // onError heard that events are waiting with both already in the queue:
    // nothing is said between one register and the next.
    TEST_ASSERT_EQUAL(2, err_pending_then);
    TEST_ASSERT_EQUAL(0, err_took);
    TEST_ASSERT_EQUAL(2, runtime.pendingCount());
    TEST_ASSERT_TRUE(runtime.getDevice(2)->registers[0].alarm == AlarmState::HIGH);
    TEST_ASSERT_TRUE(runtime.getDevice(2)->registers[1].alarm == AlarmState::HIGH);

    // They were queued in the order of the table, not in the order read.
    runtime.onEvent(remember);
    runtime.publishIaes();
    TEST_ASSERT_EQUAL(IAES_MAX_PENDING + 2, seen_count);
    TEST_ASSERT_NOT_NULL(strstr(seen[IAES_MAX_PENDING].action, "read 90.00"));
    TEST_ASSERT_NOT_NULL(strstr(seen[IAES_MAX_PENDING + 1].action, "read 95.00"));
    TEST_ASSERT_EQUAL(0, runtime.pendingCount());
}

// ─── How large an event can be ───────────────────────────────

// A runtime with one register and every name as long as its field holds. The
// first `marks` characters of asset name, plant and area are `"`, which the
// message writes as two bytes each.
static void aRuntimeWithTheLongestNames(OptaRuntime& runtime, size_t marks) {
    seen_count = 0;
    error_count = 0;
    HostMqttLoopback::reset();
    HostMqttLoopback::enabled = true;
    IaesEvent::setEpoch(T0);
    runtime.setSource(std::string(IAES_MAX_SOURCE_LEN - 1, 's').c_str());
    runtime.onEvent(remember);
    runtime.onError(rememberError);
    runtime.setMqtt("127.0.0.1", 1883);

    std::string three(3 * (IAES_MAX_NAME_LEN - 1), 'n');
    TEST_ASSERT_TRUE(marks <= three.size());
    for (size_t i = 0; i < marks; i++) three[i] = '"';
    static DeviceProfile device;
    device = DeviceProfile();
    strcpy(device.name, "Simulated drive");
    device.setIdentity(std::string(IAES_MAX_ASSET_LEN - 1, 'a').c_str(),
                       three.substr(0, IAES_MAX_NAME_LEN - 1).c_str(),
                       three.substr(IAES_MAX_NAME_LEN - 1, IAES_MAX_NAME_LEN - 1).c_str(),
                       three.substr(2 * (IAES_MAX_NAME_LEN - 1)).c_str());
    device.protocol = ModbusProtocol::TCP;
    // A threshold and readings that take as many digits as a float prints, so
    // that the text of the alarm is as long as it is allowed to be.
    device.addRegister(0, ModbusDataType::UINT16,
                       std::string(IAES_MAX_NAME_LEN - 1, 'm').c_str(),
                       std::string(IAES_MAX_UNIT_LEN - 1, 'u').c_str(),
                       1.0f, 0.0f, 1e30f, IaesSeverity::CRITICAL);
    TEST_ASSERT_TRUE(runtime.addDevice(device));
    TEST_ASSERT_TRUE(runtime.begin());
    TEST_ASSERT_EQUAL(1, runtime.evaluateReading(0, 0, 2e30f));     // entry
    TEST_ASSERT_EQUAL(1, runtime.evaluateReading(0, 0, -2e30f));    // recovery
}

void test_the_largest_alarm_events_with_plain_names_fit_the_message_and_a_few_quotes_more_do_not(void) {
    static OptaRuntime plain;
    aRuntimeWithTheLongestNames(plain, 0);
    TEST_ASSERT_EQUAL(2, plain.publishIaes());
    TEST_ASSERT_EQUAL(0, plain.stats().mqtt_errors);
    TEST_ASSERT_EQUAL(0, error_count);
    const size_t entry = HostMqttLoopback::payloads[0].size();
    const size_t recovery = HostMqttLoopback::payloads[1].size();
    TEST_ASSERT_EQUAL_STRING("info", sent(1).severity);
    TEST_ASSERT_EQUAL(159, strlen(seen[1].action));                 // the text is full
    char sizes[80];
    snprintf(sizes, sizeof(sizes), "entry %u bytes, recovery %u bytes, of 767",
             (unsigned)entry, (unsigned)recovery);
    TEST_MESSAGE(sizes);
    TEST_ASSERT_TRUE(entry <= 767);
    TEST_ASSERT_TRUE(recovery <= 767);
    TEST_ASSERT_TRUE(recovery >= entry);

    // One byte too many, made of quotes in the names: the client refuses the
    // recovery on every publish, it is counted, and it keeps its place.
    static OptaRuntime marked;
    aRuntimeWithTheLongestNames(marked, 767 - recovery + 1);
    marked.publishIaes();
    marked.publishIaes();
    TEST_ASSERT_TRUE(marked.pendingCount() >= 1);
    TEST_ASSERT_TRUE(marked.stats().mqtt_errors >= 2);
    for (size_t i = 0; i < sentCount(); i++) {
        TEST_ASSERT_TRUE(strcmp(sent(i).severity, "info") != 0);
    }
    TEST_ASSERT_EQUAL(2, seen_count);                               // onEvent heard both all the same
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
    RUN_TEST(test_a_reading_that_wavers_at_the_threshold_is_one_alarm);
    RUN_TEST(test_a_hysteresis_wider_than_the_gap_does_not_hide_the_opposite_alarm);
    RUN_TEST(test_with_one_threshold_a_huge_hysteresis_just_holds_the_alarm);
    RUN_TEST(test_equal_thresholds_are_one_alarm_not_one_per_reading);
    RUN_TEST(test_crossed_thresholds_are_one_alarm_not_one_per_reading);
    RUN_TEST(test_a_threshold_taken_away_closes_its_alarm_and_says_so);
    RUN_TEST(test_what_each_event_carries);
    RUN_TEST(test_a_reset_forgets_the_alarm);
    RUN_TEST(test_the_recovery_closes_what_the_entry_opened);
    RUN_TEST(test_a_second_alarm_on_the_same_register_gets_its_own_correlation);
    RUN_TEST(test_a_threshold_taken_away_is_told_as_what_it_is);
    RUN_TEST(test_an_event_names_the_threshold_it_was_judged_against);
    RUN_TEST(test_thresholds_out_of_order_are_reported_not_refused);
    RUN_TEST(test_more_open_alarms_than_the_table_holds);
    RUN_TEST(test_what_was_not_sent_is_still_there_after_the_next_cycle);
    RUN_TEST(test_the_callback_hears_each_event_once_and_the_broker_gets_that_same_event);
    RUN_TEST(test_an_event_carries_the_time_it_was_detected_not_the_time_it_was_sent);
    RUN_TEST(test_when_the_queue_is_full_the_oldest_measurement_gives_way_and_is_counted);
    RUN_TEST(test_an_alarm_event_is_never_the_one_that_gives_way);
    RUN_TEST(test_a_queue_of_nothing_but_alarm_events_leaves_the_reading_unjudged);
    RUN_TEST(test_a_message_the_broker_did_not_take_is_tried_again);
    RUN_TEST(test_with_no_broker_configured_the_callback_is_the_delivery);
    RUN_TEST(test_begin_starts_with_an_empty_queue);
    RUN_TEST(test_an_alarm_that_came_and_went_while_the_queue_was_full_is_still_told);
    RUN_TEST(test_an_alarm_that_stays_while_the_queue_is_full_is_told_once_from_when_it_began);
    RUN_TEST(test_begin_forgets_a_reading_that_was_waiting);
    RUN_TEST(test_the_last_register_is_judged_even_when_every_other_one_speaks_each_cycle);
    RUN_TEST(test_an_event_detected_with_no_clock_keeps_the_first_time_it_is_given);
    RUN_TEST(test_an_event_keeps_the_asset_and_the_source_it_was_detected_with);
    RUN_TEST(test_with_no_broker_and_no_callback_an_event_waits_and_says_so);
    RUN_TEST(test_a_callback_that_reads_again_does_not_cost_an_alarm_its_place);
    RUN_TEST(test_an_event_that_moved_while_onevent_heard_it_is_still_the_one_dealt_with);
    RUN_TEST(test_the_clock_keeps_going_past_the_49_days_a_millisecond_counter_holds);
    RUN_TEST(test_counts_beyond_what_the_tables_hold_are_not_believed);
    RUN_TEST(test_onerror_hears_that_the_queue_is_full_once_the_reading_is_in_it);
    RUN_TEST(test_an_onerror_that_publishes_is_an_ordinary_caller);
    RUN_TEST(test_every_refusal_and_every_threshold_out_of_order_is_said_once_however_many);
    RUN_TEST(test_an_onerror_that_causes_an_error_every_time_does_not_go_on_for_ever);
    RUN_TEST(test_an_error_caused_inside_onevent_is_said_when_the_publish_is_over);
    RUN_TEST(test_more_notices_in_one_call_than_are_noted_are_counted_and_said_the_next_time);
    RUN_TEST(test_a_reading_that_waited_is_judged_with_the_thresholds_there_are_when_it_is_taken_up);
    RUN_TEST(test_an_onerror_that_brings_an_alarm_cannot_take_the_place_being_made);
    RUN_TEST(test_a_publish_deals_with_what_was_waiting_when_it_began_and_then_ends);
    RUN_TEST(test_with_no_broker_a_publish_ends_too);
    RUN_TEST(test_what_gives_way_during_a_publish_does_not_let_a_new_event_into_it);
    RUN_TEST(test_begin_from_inside_onevent_ends_the_publish_with_nothing_left);
    RUN_TEST(test_an_alarm_born_during_a_publish_waits_behind_what_was_there);
    RUN_TEST(test_every_register_can_have_its_thresholds_out_of_order_and_each_is_said);
    RUN_TEST(test_a_notice_names_the_device_as_it_was_called_when_it_happened);
    RUN_TEST(test_no_call_went_deeper_than_three);
    RUN_TEST(test_an_event_heard_while_the_broker_was_away_leaves_when_the_broker_is_removed);
    RUN_TEST(test_an_event_nobody_heard_is_heard_before_it_leaves_when_the_broker_is_removed);
    RUN_TEST(test_with_no_broker_and_no_callback_left_what_was_heard_leaves_and_the_rest_waits);
    RUN_TEST(test_a_reading_that_waited_is_judged_when_there_is_room_even_if_its_register_is_not_read_again);
    RUN_TEST(test_a_reading_that_waited_stays_until_there_is_room_for_all_it_yields);
    RUN_TEST(test_a_reading_that_waited_and_yields_nothing_stops_waiting);
    RUN_TEST(test_one_publish_takes_up_every_reading_that_waited_before_onerror_hears_of_it);
    RUN_TEST(test_the_largest_alarm_events_with_plain_names_fit_the_message_and_a_few_quotes_more_do_not);
    return UNITY_END();
}
