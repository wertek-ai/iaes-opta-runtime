/**
 * iaes-opta-runtime — Change Detector
 *
 * Deadband and threshold logic to avoid event spam.
 * Only emits events when values change meaningfully.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef IAES_DETECTOR_H
#define IAES_DETECTOR_H

#include "OptaConfig.h"

// ─── Detection Result ────────────────────────────────────────
enum class DetectResult : uint8_t {
    NO_CHANGE = 0,        // Value within deadband — no event
    MEASUREMENT_EVENT,    // Value changed beyond deadband
    HEALTH_EVENT,         // Entered an alarm: a threshold was crossed
    RECOVERY_EVENT,       // Left an alarm: back inside the threshold, past the hysteresis
};

// One reading can leave one alarm and enter the other (a jump from above the
// high threshold to below the low one), so a reading yields up to two events.
#define IAES_MAX_DETECT  2

struct DetectOutput {
    DetectResult    result;
    float           value;              // Current engineering value
    float           delta;              // Absolute change from last
    // Copied values (not pointers) to avoid dangling references
    char            measurement_type[IAES_MAX_NAME_LEN];
    char            unit[IAES_MAX_UNIT_LEN];
    IaesSeverity    severity;
    bool            threshold_high;     // Which threshold was crossed, or recovered from
    bool            threshold_removed;  // RECOVERY_EVENT only: the alarm closed because its
                                        // threshold is no longer configured, not because
                                        // the reading came back inside it
    float           threshold;          // HEALTH_EVENT and RECOVERY_EVENT: the threshold
                                        // this reading was judged against, as it was
                                        // then. NAN when it had been removed, and on a
                                        // measurement. Whoever describes the event reads
                                        // it from here: the configured one may have
                                        // changed since.
    float           health_index;       // See healthIndex() -- this runtime's
                                        // own crude reading, not a health model
};

// ─── Change Detector ─────────────────────────────────────────
class OptaDetector {
public:
    /**
     * Evaluate a new reading against the register's thresholds and deadband.
     * Writes the events it yields to `out`, in the order they happened, and
     * returns how many: 0 (nothing to say), 1, or 2.
     *
     * An alarm is a state, not a reading:
     * 1. NAN (a failed read) → nothing, and an open alarm stays open: a read
     *    that failed is not a recovery.
     * 2. In an alarm, and the value is back inside the threshold by more than
     *    the hysteresis → RECOVERY_EVENT, once, and the alarm closes. It also
     *    closes when the value reaches the OPPOSITE threshold, whatever the
     *    hysteresis: a reading at or below the low threshold is no longer
     *    above the high one, and a hysteresis wider than the gap between the
     *    two must not hide that -- provided the two are in order (low < high);
     *    see thresholdsInOrder(). And it closes, saying so (threshold_removed),
     *    when its threshold is no longer configured.
     * 3. Not in an alarm, and value >= threshold_high or <= threshold_low →
     *    HEALTH_EVENT, once, and the alarm opens. (2 and 3 can both happen on
     *    one reading: recovery from one threshold, entry into the other.)
     * 4. Otherwise the reading is a measurement like any other, alarm or not:
     *    the first one is always emitted, and after that one is emitted when
     *    it moves by the deadband or more. While an alarm lasts, how the value
     *    evolves is told by measurements, not by repeating the alarm.
     *
     * Until 2026-12-22 step 3 had no state: every reading past a threshold was
     * a new HEALTH_EVENT, one per poll cycle for as long as it lasted, and
     * nothing ever said the condition was over.
     *
     * Updates reg.last_value and reg.alarm.
     */
    uint8_t detect(float value, RegisterMapping& reg, DetectOutput out[IAES_MAX_DETECT]);

    /** The hysteresis in effect: the configured one, or the deadband when
     *  none was configured. Never negative. */
    static float hysteresisOf(const RegisterMapping& reg);

    /**
     * Whether both thresholds are configured and low < high. When they are
     * configured and it is false (equal, or crossed over) every reading is
     * past one of them: the alarm that opens first stays open until the value
     * comes back past ITS threshold by the hysteresis, and the opposite
     * threshold does not close it. That configuration is a mistake, and
     * OptaRuntime::begin() reports it through onError.
     */
    static bool thresholdsInOrder(const RegisterMapping& reg);

    /**
     * What this runtime can honestly say about condition.
     *
     * It has no health model: all it knows is that a reading passed a
     * threshold somebody configured. So health_index is 0.5 at the threshold
     * and falls linearly to 0.0 at half again beyond it. A real assessment
     * belongs to whoever has one, and the field exists so they can put it
     * there -- IAES gives the field and never the value.
     *
     * Until 2026-09-06 the event builder wrote 0.8 here, on every health event
     * it ever emitted, regardless of the reading.
     */
    static float healthIndex(float value, const RegisterMapping& reg, bool high);

    void reset(RegisterMapping& reg);
    void resetAll(DeviceProfile& device);
};

#endif // IAES_DETECTOR_H
