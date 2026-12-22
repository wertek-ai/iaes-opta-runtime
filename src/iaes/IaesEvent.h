/**
 * iaes — Event builder
 *
 * Builds IAES v1.4 events from values the caller already has. It takes no
 * detector, no thresholds and no register map: the standard gives the field,
 * and the caller decides what goes in it.
 *
 * That separation is not stylistic. Until 2026-09-06 buildMeasurement took a
 * DetectOutput, so producing a standard event required running this product's
 * judgment first -- and buildHealth invented what it could not be given,
 * reporting a health index of 0.8 on every event it ever emitted.
 *
 * It builds a conforming event or it builds none. Until 2026-09-06 it did
 * neither: every event it produced was missing correlation_id, which the
 * envelope requires, so the standard's own validator rejected all of them.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef IAES_EVENT_H
#define IAES_EVENT_H

#include "IaesVocabulary.h"
#include <ArduinoJson.h>

#define IAES_SPEC_VERSION "1.4"

/** Why a build refused. Refusing is the point: a non-conforming event is worse
 *  than no event, because it travels and nothing rejects it until far away. */
enum class IaesResult : uint8_t {
    OK = 0,
    /** No absolute clock. IAES requires an ISO 8601 timestamp, and there is no
     *  honest way to write one from an uptime counter. Call setEpoch() first. */
    CLOCK_NOT_SET,
    /** The canonical form of the payload would not fit. Truncating it would
     *  give two different payloads the same content_hash. */
    PAYLOAD_TOO_LARGE,
};

const char* iaesResultToString(IaesResult r);

class IaesEvent {
public:
    /**
     * asset.measurement -- one reading, in engineering units.
     *
     * correlation_id groups related events. Passing nullptr means this event
     * starts its own flow, and it correlates to itself: correlation_id takes
     * the value of event_id. Anything derived from it carries that value
     * forward, which is what makes the flow traceable.
     *
     * event_id and at_epoch are for an event that is built later than the
     * thing it describes happened -- held in a queue, say, until there is
     * somewhere to send it. event_id: as in buildHealth, and with the same
     * warning. at_epoch: when it happened, in seconds since 1970 as now()
     * gives them; the timestamp says that, not when the event was built.
     * 0: now.
     */
    static IaesResult buildMeasurement(JsonDocument& doc,
                                       const IaesAsset& asset,
                                       const char* measurement_type,
                                       double value,
                                       const char* unit,
                                       const char* source,
                                       const char* correlation_id = nullptr,
                                       const char* event_id = nullptr,
                                       uint32_t at_epoch = 0);

    /**
     * asset.health -- a judgment about condition.
     *
     * Every field is the caller's. Passing nullptr for failure_mode or
     * recommended_action omits it, which is what the schema expects when there
     * is nothing to say; inventing a value would be worse than saying nothing.
     *
     * event_id: a UUID the caller generated beforehand (generateUUID), for
     * when it has to know the id before the event is built -- an event that
     * opens a flow others will refer to. nullptr: one is generated here.
     * It is written as given. That it is a UUID, and that no other event
     * carries it, is then the caller's to guarantee: nothing here checks, and
     * two events with one event_id are one event to whoever deduplicates.
     * source_event_id: the event this one follows from; omitted when nullptr.
     * at_epoch: when what the event describes happened (see buildMeasurement).
     */
    static IaesResult buildHealth(JsonDocument& doc,
                                  const IaesAsset& asset,
                                  double health_index,
                                  IaesSeverity severity,
                                  const char* failure_mode,
                                  const char* recommended_action,
                                  const char* source,
                                  const char* correlation_id = nullptr,
                                  const char* event_id = nullptr,
                                  const char* source_event_id = nullptr,
                                  uint32_t at_epoch = 0);

    /** Pseudo-UUID v4: xxxxxxxx-xxxx-4xxx-yxxx-xxxxxxxxxxxx. Needs 37 bytes. */
    static void generateUUID(char* buffer, size_t len);

    /**
     * ISO 8601 UTC, and only that.
     *
     * Returns false when no absolute clock has been set. It used to return a
     * string like "T+123.456" in that case, which is not a date and which the
     * envelope schema's `format: date-time` describes but does not enforce --
     * so it travelled, and nothing complained.
     */
    static bool getTimestamp(char* buffer, size_t len);

    /** The absolute time now, in seconds since 1970. 0 when no clock is set. */
    static uint32_t now();

    /** ISO 8601 UTC for a given time. False when it is 0: that is not a time. */
    static bool formatTimestamp(uint32_t epoch_seconds, char* buffer, size_t len);

    /** Supplies absolute time. Required before any event can be built. */
    static void setEpoch(uint32_t epoch_seconds);

    /** Whether an absolute clock is available. */
    static bool clockIsSet();

    /**
     * The specification's canonical form of a data payload: compact JSON,
     * keys sorted, whole numbers written without a decimal point. This is what
     * gets hashed, and it is what makes the digest agree with the Python and
     * TypeScript SDKs.
     *
     * Returns the length written, or 0 if the buffer was too small -- never a
     * truncated result, because a truncated canonical form hashes two
     * different events to the same value.
     */
    static size_t canonicalize(JsonObjectConst data, char* out, size_t len);

    /** content_hash of a data payload. Needs a 17-byte buffer. */
    static bool computeContentHash(JsonObjectConst data, char* out, size_t len);

    /** Seeds the UUID generator from whatever entropy the board has. */
    static void seedRandom();

private:
    static bool buildEnvelope(JsonDocument& doc,
                              const char* event_type,
                              const IaesAsset& asset,
                              const char* source,
                              const char* correlation_id,
                              const char* event_id = nullptr,
                              const char* source_event_id = nullptr,
                              uint32_t at_epoch = 0);

    static uint32_t      _epoch_base;
    static unsigned long _epoch_millis;
    static bool          _seeded;
};

#endif // IAES_EVENT_H
