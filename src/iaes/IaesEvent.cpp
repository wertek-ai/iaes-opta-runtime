/**
 * iaes — Event builder implementation
 * SPDX-License-Identifier: MIT
 */

#include "IaesEvent.h"

#include "IaesCanonical.h"
#include "IaesHash.h"

#include <Arduino.h>
#include <string.h>

uint32_t IaesEvent::_epoch_base = 0;
uint32_t IaesEvent::_epoch_millis = 0;
bool IaesEvent::_seeded = false;

const char* iaesResultToString(IaesResult r) {
    switch (r) {
        case IaesResult::OK:                return "ok";
        case IaesResult::CLOCK_NOT_SET:     return "CLOCK_NOT_SET: call setEpoch() before emitting";
        case IaesResult::PAYLOAD_TOO_LARGE: return "PAYLOAD_TOO_LARGE: canonical form does not fit";
        default:                            return "unknown";
    }
}

// ─── Envelope ────────────────────────────────────────────────

bool IaesEvent::buildEnvelope(JsonDocument& doc,
                              const char* event_type,
                              const IaesAsset& asset_id,
                              const char* source,
                              const char* correlation_id,
                              const char* event_id,
                              const char* source_event_id,
                              uint32_t at_epoch) {
    char ts[30];
    // Before anything else: without absolute time there is no conforming
    // event to build, and half an envelope is worse than none.
    if (!formatTimestamp(at_epoch ? at_epoch : now(), ts, sizeof(ts))) return false;

    doc["spec_version"] = IAES_SPEC_VERSION;
    doc["event_type"] = event_type;

    char uuid[37];
    if (event_id && *event_id) {
        strncpy(uuid, event_id, sizeof(uuid) - 1);
        uuid[sizeof(uuid) - 1] = 0;
    } else {
        generateUUID(uuid, sizeof(uuid));
    }
    doc["event_id"] = uuid;

    // A root event correlates to itself. The alternative -- a second random
    // UUID -- would satisfy the schema while meaning nothing, and would make
    // two events of the same flow look unrelated.
    doc["correlation_id"] = (correlation_id && *correlation_id) ? correlation_id : uuid;
    if (source_event_id && *source_event_id) doc["source_event_id"] = source_event_id;

    doc["timestamp"] = ts;
    doc["source"] = source;

    JsonObject a = doc["asset"].to<JsonObject>();
    a["asset_id"] = asset_id.asset_id;
    if (strlen(asset_id.asset_name) > 0) a["asset_name"] = asset_id.asset_name;
    if (strlen(asset_id.plant) > 0)      a["plant"] = asset_id.plant;
    if (strlen(asset_id.area) > 0)       a["area"] = asset_id.area;
    return true;
}

// ─── asset.measurement ───────────────────────────────────────

IaesResult IaesEvent::buildMeasurement(JsonDocument& doc,
                                       const IaesAsset& asset,
                                       const char* measurement_type,
                                       double value,
                                       const char* unit,
                                       const char* source,
                                       const char* correlation_id,
                                       const char* event_id,
                                       uint32_t at_epoch) {
    if (!buildEnvelope(doc, "asset.measurement", asset, source, correlation_id,
                       event_id, nullptr, at_epoch)) {
        doc.clear();
        return IaesResult::CLOCK_NOT_SET;
    }

    JsonObject data = doc["data"].to<JsonObject>();
    data["measurement_type"] = measurement_type;
    data["value"] = value;
    data["unit"] = unit;

    char hash[17];
    if (!computeContentHash(data.operator JsonObjectConst(), hash, sizeof(hash))) {
        doc.clear();
        return IaesResult::PAYLOAD_TOO_LARGE;
    }
    doc["content_hash"] = hash;
    return IaesResult::OK;
}

// ─── asset.health ────────────────────────────────────────────

IaesResult IaesEvent::buildHealth(JsonDocument& doc,
                                  const IaesAsset& asset,
                                  double health_index,
                                  IaesSeverity severity,
                                  const char* failure_mode,
                                  const char* recommended_action,
                                  const char* source,
                                  const char* correlation_id,
                                  const char* event_id,
                                  const char* source_event_id,
                                  uint32_t at_epoch) {
    if (!buildEnvelope(doc, "asset.health", asset, source, correlation_id,
                       event_id, source_event_id, at_epoch)) {
        doc.clear();
        return IaesResult::CLOCK_NOT_SET;
    }

    JsonObject data = doc["data"].to<JsonObject>();
    data["health_index"] = health_index;
    data["severity"] = severityToString(severity);
    // Omitted rather than invented. The previous implementation synthesized a
    // failure mode from the measurement name and wrote its own prose.
    if (failure_mode && *failure_mode)             data["failure_mode"] = failure_mode;
    if (recommended_action && *recommended_action) data["recommended_action"] = recommended_action;

    char hash[17];
    if (!computeContentHash(data.operator JsonObjectConst(), hash, sizeof(hash))) {
        doc.clear();
        return IaesResult::PAYLOAD_TOO_LARGE;
    }
    doc["content_hash"] = hash;
    return IaesResult::OK;
}

// ─── Canonical form and content hash ─────────────────────────

size_t IaesEvent::canonicalize(JsonObjectConst data, char* out, size_t len) {
    return iaes::canonicalize(data, out, len);
}

bool IaesEvent::computeContentHash(JsonObjectConst data, char* out, size_t len) {
    if (len < 17) return false;
    char canonical[512];
    // Refuses rather than truncates: a truncated canonical form gives two
    // different payloads the same digest, which defeats the only thing the
    // hash is for.
    if (iaes::canonicalize(data, canonical, sizeof(canonical)) == 0) return false;
    IaesHash::contentHash(canonical, out, len);
    return true;
}

// ─── Identifiers and time ────────────────────────────────────

void IaesEvent::seedRandom() {
    if (!_seeded) {
        randomSeed(analogRead(A0) ^ micros());
        _seeded = true;
    }
}

void IaesEvent::generateUUID(char* buffer, size_t len) {
    if (len < 37) return;
    seedRandom();

    const char hex[] = "0123456789abcdef";

    // Generate 16 random bytes worth of hex
    // UUID v4 format: xxxxxxxx-xxxx-4xxx-yxxx-xxxxxxxxxxxx
    // Positions (of hex chars): 0-7, 9-12, 14-17, 19-22, 24-35
    // Dashes at positions: 8, 13, 18, 23
    // '4' at position 14, variant bits at position 19

    int pos = 0;
    for (int hex_idx = 0; hex_idx < 32; hex_idx++) {
        // Insert dashes at the right positions
        if (hex_idx == 8 || hex_idx == 12 || hex_idx == 16 || hex_idx == 20) {
            buffer[pos++] = '-';
        }

        if (hex_idx == 12) {
            // Version 4
            buffer[pos++] = '4';
        } else if (hex_idx == 16) {
            // Variant 1: 10xx
            buffer[pos++] = hex[(random(0, 16) & 0x3) | 0x8];
        } else {
            buffer[pos++] = hex[random(0, 16)];
        }
    }
    buffer[pos] = '\0';
}

// ─── Timestamp ───────────────────────────────────────────────

void IaesEvent::setEpoch(uint32_t epoch_seconds) {
    _epoch_base = epoch_seconds;
    _epoch_millis = (uint32_t)millis();
    seedRandom();
}

bool IaesEvent::clockIsSet() {
    return _epoch_base > 0;
}

uint32_t IaesEvent::now() {
    if (_epoch_base == 0) return 0;
    // millis() is a 32-bit counter of milliseconds: it goes back to zero every
    // 49.7 days. The subtraction below is right across ONE such turn and no
    // more, so the whole seconds that have gone by are moved into the base on
    // every call and the difference never grows that large -- as long as this
    // is called at least once every 49 days, which the runtime does on every
    // reading. Until 2026-12-22 the base stayed where setEpoch() left it, and
    // 49.7 days later the clock went back to that moment.
    const uint32_t elapsed_ms = (uint32_t)millis() - _epoch_millis;
    const uint32_t whole_s = elapsed_ms / 1000u;
    _epoch_base += whole_s;
    _epoch_millis += whole_s * 1000u;
    return _epoch_base;
}

bool IaesEvent::getTimestamp(char* buffer, size_t len) {
    return formatTimestamp(now(), buffer, len);
}

bool IaesEvent::formatTimestamp(uint32_t now, char* buffer, size_t len) {
    if (len < 25) return false;
    // No absolute clock, no timestamp. This used to fall through to a string
    // like "T+123.456", which is not a date -- and because the envelope
    // schema's `format: date-time` is an annotation rather than an assertion,
    // nothing downstream complained.
    if (now == 0) { buffer[0] = '\0'; return false; }

    {

        uint32_t remaining = now % 86400;
        uint8_t hours = remaining / 3600;
        uint8_t minutes = (remaining % 3600) / 60;
        uint8_t seconds = remaining % 60;

        // Epoch days to Y-M-D (start from 2000 to reduce iterations)
        uint32_t days = now / 86400;
        // Days from 1970-01-01 to 2000-01-01 = 10957
        uint32_t y;
        if (days >= 10957) {
            y = 2000;
            days -= 10957;
        } else {
            y = 1970;
        }

        while (true) {
            bool leap = (y % 4 == 0 && (y % 100 != 0 || y % 400 == 0));
            uint16_t days_in_year = leap ? 366 : 365;
            if (days < days_in_year) break;
            days -= days_in_year;
            y++;
        }

        static const uint8_t days_in_month[] = {31,28,31,30,31,30,31,31,30,31,30,31};
        bool leap = (y % 4 == 0 && (y % 100 != 0 || y % 400 == 0));
        uint8_t m = 0;
        while (m < 12) {
            uint8_t dim = days_in_month[m];
            if (m == 1 && leap) dim = 29;
            if (days < dim) break;
            days -= dim;
            m++;
        }

        snprintf(buffer, len, "%04lu-%02u-%02uT%02u:%02u:%02u+00:00",
                 (unsigned long)y, m + 1, (uint8_t)(days + 1),
                 hours, minutes, seconds);
    }
    return true;
}
