/**
 * iaes-opta-runtime — Change Detector Implementation
 * SPDX-License-Identifier: MIT
 */

#include "OptaDetector.h"
#include <math.h>
#include <string.h>

namespace {

DetectOutput describe(float value, const RegisterMapping& reg) {
    DetectOutput out;
    out.result = DetectResult::NO_CHANGE;
    out.value = value;
    // Copy strings to avoid dangling pointers if profile is moved
    strncpy(out.measurement_type, reg.measurement_type, IAES_MAX_NAME_LEN - 1);
    out.measurement_type[IAES_MAX_NAME_LEN - 1] = '\0';
    strncpy(out.unit, reg.unit, IAES_MAX_UNIT_LEN - 1);
    out.unit[IAES_MAX_UNIT_LEN - 1] = '\0';
    out.threshold_high = false;
    out.threshold_removed = false;
    out.threshold = NAN;
    out.severity = reg.severity;
    out.delta = isnan(reg.last_value) ? 0.0f : (value - reg.last_value);
    out.health_index = 1.0f;
    return out;
}

}  // namespace

float OptaDetector::hysteresisOf(const RegisterMapping& reg) {
    const float h = isnan(reg.hysteresis) ? reg.deadband : reg.hysteresis;
    return (isnan(h) || h < 0.0f) ? 0.0f : h;
}

bool OptaDetector::thresholdsInOrder(const RegisterMapping& reg) {
    // False with either one missing: a NAN compares false.
    return reg.threshold_low < reg.threshold_high;
}

uint8_t OptaDetector::detect(float value, RegisterMapping& reg, DetectOutput out[IAES_MAX_DETECT]) {
    // A failed read says nothing -- in particular it does not say the alarm is
    // over, so an open alarm stays open.
    if (isnan(value)) return 0;

    uint8_t n = 0;
    const float hysteresis = hysteresisOf(reg);

    // 1. Leaving an alarm. Three ways out: the value came back inside the
    //    threshold by more than the hysteresis; it reached the opposite
    //    threshold (with a hysteresis wider than the gap between the two, the
    //    first way would never happen); or the threshold is no longer
    //    configured, which closes the alarm without claiming a recovery.
    //
    //    The opposite threshold only counts when the two are in order. With
    //    low >= high every reading is past one of them, and "reached the
    //    opposite one" would close and reopen the alarm on each cycle.
    const bool high_gone = isnan(reg.threshold_high);
    const bool low_gone  = isnan(reg.threshold_low);
    const bool ordered   = thresholdsInOrder(reg);
    if (reg.alarm == AlarmState::HIGH &&
        (high_gone || value < reg.threshold_high - hysteresis ||
         (ordered && value <= reg.threshold_low))) {
        out[n] = describe(value, reg);
        out[n].result = DetectResult::RECOVERY_EVENT;
        out[n].threshold_high = true;
        out[n].threshold_removed = high_gone;
        out[n].threshold = reg.threshold_high;
        out[n].severity = IaesSeverity::INFO;
        n++;
        reg.alarm = AlarmState::NONE;
    } else if (reg.alarm == AlarmState::LOW &&
               (low_gone || value > reg.threshold_low + hysteresis ||
                (ordered && value >= reg.threshold_high))) {
        out[n] = describe(value, reg);
        out[n].result = DetectResult::RECOVERY_EVENT;
        out[n].threshold_high = false;
        out[n].threshold_removed = low_gone;
        out[n].threshold = reg.threshold_low;
        out[n].severity = IaesSeverity::INFO;
        n++;
        reg.alarm = AlarmState::NONE;
    }

    // 2. Entering one. Only from no alarm: while an alarm lasts it is not
    //    announced again.
    if (reg.alarm == AlarmState::NONE) {
        const bool high = !isnan(reg.threshold_high) && value >= reg.threshold_high;
        const bool low  = !high && !isnan(reg.threshold_low) && value <= reg.threshold_low;
        if (high || low) {
            out[n] = describe(value, reg);
            out[n].result = DetectResult::HEALTH_EVENT;
            out[n].threshold_high = high;
            out[n].threshold = high ? reg.threshold_high : reg.threshold_low;
            out[n].health_index = healthIndex(value, reg, high);
            n++;
            reg.alarm = high ? AlarmState::HIGH : AlarmState::LOW;
        }
    }

    // An alarm event carries the reading, so the reading has been told.
    if (n > 0) {
        reg.last_value = value;
        reg.last_event_ms = millis();
        return n;
    }

    // 3. A measurement like any other, alarm or not. The first is always told.
    if (!isnan(reg.last_value)) {
        const float abs_delta = fabsf(value - reg.last_value);
        if (reg.deadband > 0.0f && abs_delta < reg.deadband) return 0;
    }

    out[0] = describe(value, reg);
    out[0].result = DetectResult::MEASUREMENT_EVENT;
    reg.last_value = value;
    reg.last_event_ms = millis();
    return 1;
}

void OptaDetector::reset(RegisterMapping& reg) {
    reg.last_value = NAN;
    reg.last_event_ms = 0;
    reg.alarm = AlarmState::NONE;
}

void OptaDetector::resetAll(DeviceProfile& device) {
    for (uint8_t i = 0; i < device.registerCount(); i++) {
        reset(device.registers[i]);
    }
}

// ─── Health index ────────────────────────────────────────────

float OptaDetector::healthIndex(float value, const RegisterMapping& reg, bool high) {
    const float threshold = high ? reg.threshold_high : reg.threshold_low;
    if (isnan(threshold)) return 0.5f;

    // Distance past the threshold, as a fraction of the threshold itself. The
    // span is what makes the number mean anything: at the threshold the reading
    // is borderline (0.5), and half again beyond it this runtime has nothing
    // left to say (0.0).
    const float span = fabsf(threshold) * 0.5f;
    if (span <= 0.0f) return 0.5f;

    const float past = high ? (value - threshold) : (threshold - value);
    float h = 0.5f - 0.5f * (past / span);
    if (h < 0.0f) h = 0.0f;
    if (h > 0.5f) h = 0.5f;
    return h;
}
