/**
 * iaes-opta-runtime — Main Runtime Implementation
 *
 * NON-BLOCKING: No delay() calls anywhere.
 * Uses millis()-based timing and Modbus state machine.
 *
 * SPDX-License-Identifier: MIT
 */

#include "OptaRuntime.h"
#include <stdarg.h>

OptaRuntime::OptaRuntime() {
    memset(&_stats, 0, sizeof(_stats));
    memset(_readings, 0, sizeof(_readings));
    memset(_pending, 0, sizeof(_pending));
    memset(_open_alarms, 0, sizeof(_open_alarms));
}

// ─── Configuration ───────────────────────────────────────────

void OptaRuntime::loadSiteConfig(const SiteConfig& config) {
    _config = config;
}

bool OptaRuntime::addDevice(const DeviceProfile& device) {
    if (_config.device_count >= IAES_MAX_DEVICES) return false;
    _config.devices[_config.device_count++] = device;
    return true;
}

void OptaRuntime::setSource(const char* source) {
    strncpy(_config.source, source, IAES_MAX_SOURCE_LEN - 1);
    _config.source[IAES_MAX_SOURCE_LEN - 1] = '\0';
}

void OptaRuntime::setMqtt(const char* broker, uint16_t port,
                           const char* user, const char* password) {
    strncpy(_config.mqtt.broker, broker, sizeof(_config.mqtt.broker) - 1);
    _config.mqtt.broker[sizeof(_config.mqtt.broker) - 1] = '\0';
    _config.mqtt.port = port;
    strncpy(_config.mqtt.user, user, sizeof(_config.mqtt.user) - 1);
    _config.mqtt.user[sizeof(_config.mqtt.user) - 1] = '\0';
    strncpy(_config.mqtt.password, password, sizeof(_config.mqtt.password) - 1);
    _config.mqtt.password[sizeof(_config.mqtt.password) - 1] = '\0';
}

void OptaRuntime::setTopicPrefix(const char* prefix) {
    strncpy(_config.mqtt.topic_prefix, prefix, IAES_MAX_TOPIC_LEN - 1);
    _config.mqtt.topic_prefix[IAES_MAX_TOPIC_LEN - 1] = '\0';
}

void OptaRuntime::setTiming(const TimingConfig& timing) {
    _config.timing = timing;
}

void OptaRuntime::setEpoch(uint32_t epoch_seconds) {
    IaesEvent::setEpoch(epoch_seconds);
}

DeviceProfile* OptaRuntime::getDevice(uint8_t index) {
    if (index >= _config.device_count) return nullptr;
    return &_config.devices[index];
}

uint8_t OptaRuntime::checkThresholds() {
    uint8_t found = 0;
    for (uint8_t d = 0; d < _config.device_count; d++) {
        const DeviceProfile& device = _config.devices[d];
        for (uint8_t r = 0; r < device.register_count; r++) {
            const RegisterMapping& reg = device.registers[r];
            if (isnan(reg.threshold_low) || isnan(reg.threshold_high)) continue;
            if (OptaDetector::thresholdsInOrder(reg)) continue;
            found++;
            if (_error_cb) {
                char msg[120];
                snprintf(msg, sizeof(msg),
                         "THRESHOLDS_NOT_IN_ORDER: %s has threshold_low >= threshold_high",
                         reg.measurement_type);
                _error_cb(device.name, msg);
            }
        }
    }
    return found;
}

// ─── Lifecycle ───────────────────────────────────────────────

bool OptaRuntime::begin(byte* mac) {
    debugPrint("iaes-opta-runtime v0.2.0 starting...");

    // An absolute clock is a precondition, not a nicety. IAES requires an
    // ISO 8601 timestamp and this runtime ships no clock of its own, so
    // without setEpoch() there is nothing conforming to emit -- and starting
    // anyway would mean discovering that one event at a time, in production.
    if (!IaesEvent::clockIsSet()) {
        debugPrint("No clock. Call setEpoch() before begin(): IAES needs a real timestamp.");
        if (_error_cb) _error_cb("clock", iaesResultToString(IaesResult::CLOCK_NOT_SET));
        return false;
    }

    // Seed PRNG for UUID generation
    IaesEvent::seedRandom();

    // Ethernet
    if (mac) {
        debugPrint("Ethernet DHCP...");
        if (Ethernet.begin(mac) == 0) {
            debugPrint("DHCP failed!");
            if (_error_cb) _error_cb("ethernet", "DHCP failed");
            return false;
        }
    }
    debugPrintf("IP: %d.%d.%d.%d",
                Ethernet.localIP()[0], Ethernet.localIP()[1],
                Ethernet.localIP()[2], Ethernet.localIP()[3]);

    // Which wires are actually in use. A repository configured for TCP used to
    // be read over RS485, because nothing consulted DeviceProfile::protocol.
    bool has_rtu = false, has_tcp = false;
    for (uint8_t i = 0; i < _config.device_count; i++) {
        if (_config.devices[i].protocol == ModbusProtocol::TCP) has_tcp = true;
        else                                                    has_rtu = true;
    }

    if (has_rtu) {
        uint32_t baud = _config.devices[0].baud_rate;
        uint16_t serial_cfg = _config.devices[0].serial_config;

        debugPrintf("Modbus RTU at %lu baud...", (unsigned long)baud);
        if (!_modbus.beginRTU(baud, serial_cfg,
                              _config.timing.rs485_pre_delay_us,
                              _config.timing.rs485_post_delay_us,
                              _config.timing.modbus_timeout_ms)) {
            debugPrint("Modbus RTU init failed!");
            if (_error_cb) _error_cb("modbus", "RTU init failed");
            return false;
        }
    }

    if (has_tcp) {
        debugPrint("Modbus TCP...");
        if (!_modbus.beginTCP(_config.timing.modbus_timeout_ms)) {
            debugPrint("Modbus TCP init failed!");
            if (_error_cb) _error_cb("modbus", "TCP init failed");
            return false;
        }
    }

    // MQTT
    if (strlen(_config.mqtt.broker) > 0) {
        debugPrintf("MQTT %s:%d...", _config.mqtt.broker, _config.mqtt.port);
        if (!_mqtt.begin(_eth_client, _config.mqtt)) {
            debugPrint("MQTT connect failed (will retry)");
        }
    }

    // Said, not refused: the runtime still runs, and what it does with such a
    // register is in OptaDetector::thresholdsInOrder().
    checkThresholds();

    // Reset detector states. No alarm is remembered across a start: a reading
    // still past its threshold enters again, with a new correlation_id.
    for (uint8_t i = 0; i < _config.device_count; i++) {
        _detector.resetAll(_config.devices[i]);
    }
    memset(_open_alarms, 0, sizeof(_open_alarms));
    _open_alarms_full_reported = false;

    _initialized = true;
    debugPrintf("Ready. %d devices, poll=%lums, publish=%lums",
                _config.device_count,
                (unsigned long)_config.timing.poll_interval_ms,
                (unsigned long)_config.timing.publish_interval_ms);
    return true;
}

// ─── Main Poll Loop (NON-BLOCKING) ──────────────────────────

void OptaRuntime::poll() {
    if (!_initialized) return;

    unsigned long now = millis();
    _stats.uptime_ms = now;

    // Maintain Ethernet
    Ethernet.maintain();

    // Maintain MQTT (non-blocking)
    if (!_mqtt.loop()) {
        _mqtt.reconnect();
    }

    // If Modbus cycle is in progress, advance it
    if (_modbus.busy()) {
        ModbusState ms = _modbus.step();

        if (ms == ModbusState::CYCLE_COMPLETE) {
            detectChanges();
            _stats.polls_total++;
        }
        return;
    }

    // Start a new read cycle when poll interval elapses
    if (now - _last_poll >= _config.timing.poll_interval_ms) {
        _modbus.startCycle(_config.devices, _config.device_count,
                           _readings,
                           _config.timing.register_gap_ms,
                           _config.timing.device_gap_ms);
        _last_poll = now;
    }

    // Publish cycle (independent of read cycle)
    if (now - _last_publish >= _config.timing.publish_interval_ms) {
        publishIaes();
        _last_publish = now;
    }
}

void OptaRuntime::forcePublish() {
    _modbus.startCycle(_config.devices, _config.device_count,
                       _readings,
                       _config.timing.register_gap_ms,
                       _config.timing.device_gap_ms);
    while (_modbus.busy()) {
        _modbus.step();
        yield(); // Prevent watchdog reset during blocking wait
    }
    detectChanges();
    publishIaes();
}

// ─── Detect Changes ──────────────────────────────────────────

uint16_t OptaRuntime::detectChanges() {
    _pending_count = 0;
    uint16_t events = 0;

    for (uint8_t d = 0; d < _config.device_count; d++) {
        DeviceProfile& device = _config.devices[d];
        if (!device.enabled) continue;

        for (uint8_t r = 0; r < device.register_count; r++) {
            events += evaluateReading(d, r, _readings[d][r]);
        }
    }

    return events;
}

uint16_t OptaRuntime::evaluateReading(uint8_t d, uint8_t r, float value) {
    if (d >= _config.device_count) return 0;
    DeviceProfile& device = _config.devices[d];
    if (r >= device.register_count) return 0;

    // A reading is only judged when everything it might yield has somewhere
    // to go. The detector changes state as it judges -- it opens the alarm --
    // so an entry judged and then dropped would never be announced again: the
    // whole alarm would pass in silence. Left unjudged, the same reading (or
    // the next one) is judged on a later cycle, and still enters.
    if (_pending_count + IAES_MAX_DETECT > IAES_MAX_PENDING) {
        _stats.readings_deferred++;
        if (!_pending_full_reported) {
            _pending_full_reported = true;
            if (_error_cb) _error_cb(device.name,
                "PENDING_FULL: readings are not being evaluated until events are published");
        }
        return 0;
    }
    _pending_full_reported = false;

    DetectOutput outs[IAES_MAX_DETECT];
    const uint8_t n = _detector.detect(value, device.registers[r], outs);
    if (n == 0) {
        _stats.events_suppressed++;
        return 0;
    }

    uint16_t queued = 0;
    for (uint8_t i = 0; i < n; i++) {
        // The id of the alarm is the event_id of its entry, generated here so
        // that the recovery can name it later.
        char alarm_id[37] = "";
        if (outs[i].result == DetectResult::HEALTH_EVENT) {
            OpenAlarm* slot = openAlarm(d, r);
            if (slot) {
                IaesEvent::generateUUID(slot->alarm_id, sizeof(slot->alarm_id));
                memcpy(alarm_id, slot->alarm_id, sizeof(alarm_id));
            } else if (!_open_alarms_full_reported) {
                _open_alarms_full_reported = true;
                if (_error_cb) _error_cb(device.name,
                    "OPEN_ALARMS_FULL: this alarm's recovery will not refer to its entry");
            }
        } else if (outs[i].result == DetectResult::RECOVERY_EVENT) {
            OpenAlarm* slot = findOpenAlarm(d, r);
            if (slot) {
                memcpy(alarm_id, slot->alarm_id, sizeof(alarm_id));
                slot->used = false;
                _open_alarms_full_reported = false;
            }
        }

        // Room was checked above, before the detector was asked.
        PendingEvent& pe = _pending[_pending_count++];
        pe.device_index = d;
        pe.register_index = r;
        pe.detection = outs[i];
        pe.pending = true;
        memcpy(pe.alarm_id, alarm_id, sizeof(pe.alarm_id));
        queued++;
    }
    return queued;
}

OpenAlarm* OptaRuntime::findOpenAlarm(uint8_t d, uint8_t r) {
    for (OpenAlarm& a : _open_alarms) {
        if (a.used && a.device_index == d && a.register_index == r) return &a;
    }
    return nullptr;
}

OpenAlarm* OptaRuntime::openAlarm(uint8_t d, uint8_t r) {
    OpenAlarm* slot = findOpenAlarm(d, r);
    if (!slot) {
        for (OpenAlarm& a : _open_alarms) {
            if (!a.used) { slot = &a; break; }
        }
    }
    if (!slot) return nullptr;
    slot->used = true;
    slot->device_index = d;
    slot->register_index = r;
    slot->alarm_id[0] = '\0';
    return slot;
}

// ─── Publish Events ──────────────────────────────────────────

uint16_t OptaRuntime::publishIaes() {
    uint16_t published = 0;

    // Reuse one JsonDocument for all events (avoids repeated heap alloc/free)
    JsonDocument doc;

    for (uint16_t i = 0; i < _pending_count; i++) {
        PendingEvent& pe = _pending[i];
        if (!pe.pending) continue;

        const DeviceProfile& device = _config.devices[pe.device_index];
        doc.clear();

        IaesResult built = IaesResult::CLOCK_NOT_SET;
        // Empty means "this event starts its own flow": the builder then
        // generates its id and correlates it to itself.
        const char* alarm_id = pe.alarm_id[0] ? pe.alarm_id : nullptr;
        if (pe.detection.result == DetectResult::RECOVERY_EVENT) {
            // What this runtime knows is that the reading is back inside a
            // threshold somebody configured, and nothing more. So: severity
            // "info"; no failure_mode, no status and no trend, which it has no
            // grounds to assert; and health_index 1.0 -- the schema requires a
            // number, and this is the conventional one the detector already
            // uses for "no alarm". It is not a measurement of health.
            // The threshold named is the one the reading was judged against,
            // carried in the detection: the configured one may have changed
            // between the judging and this.
            const float threshold = pe.detection.threshold;
            char action[160];
            if (pe.detection.threshold_removed) {
                // The alarm is closed so that nobody is left holding an open
                // one, but nothing came back inside anything: say what
                // happened. The schema has no field for this, only the text.
                snprintf(action, sizeof(action),
                         "%s alarm closed: its threshold is no longer configured (last reading %.2f %s)",
                         pe.detection.measurement_type, pe.detection.value,
                         pe.detection.unit);
            } else {
                snprintf(action, sizeof(action),
                         "%s read %.2f %s, back inside the configured threshold of %.2f %s",
                         pe.detection.measurement_type, pe.detection.value,
                         pe.detection.unit, threshold, pe.detection.unit);
            }

            // Same flow as the entry, and following from it.
            built = IaesEvent::buildHealth(doc, device.asset,
                                           pe.detection.health_index,
                                           pe.detection.severity,
                                           nullptr, action, _config.source,
                                           alarm_id, nullptr, alarm_id);
        } else if (pe.detection.result == DetectResult::HEALTH_EVENT) {
            // What this runtime knows is that a configured threshold was
            // crossed. That is not a fault classification, so failure_mode
            // stays empty rather than carrying a synthesized one; the
            // description names the threshold so an operator can check it.
            const float threshold = pe.detection.threshold;
            char action[160];
            snprintf(action, sizeof(action),
                     "%s read %.2f %s, %s the configured threshold of %.2f %s",
                     pe.detection.measurement_type, pe.detection.value,
                     pe.detection.unit,
                     pe.detection.threshold_high ? "above" : "below",
                     threshold, pe.detection.unit);

            built = IaesEvent::buildHealth(doc, device.asset,
                                           pe.detection.health_index,
                                           pe.detection.severity,
                                           nullptr, action, _config.source,
                                           alarm_id, alarm_id);
        } else {
            built = IaesEvent::buildMeasurement(doc, device.asset,
                                                pe.detection.measurement_type,
                                                pe.detection.value,
                                                pe.detection.unit,
                                                _config.source);
        }

        if (built != IaesResult::OK) {
            // Say why. A refusal that reaches nobody is the same silence as an
            // invalid event, only quieter.
            if (_error_cb) _error_cb(device.name, iaesResultToString(built));
            debugPrintf("  !! %s: %s", device.name, iaesResultToString(built));
            continue;
        }

        if (_event_cb) {
            const char* event_type = doc["event_type"] | "unknown";
            _event_cb(doc, event_type);
        }

        if (_mqtt.publish(doc, _config.source)) {
            published++;
            _stats.events_emitted++;
            pe.pending = false;

            if (_debug) {
                const char* et = doc["event_type"] | "?";
                debugPrintf("  >> %s [%s] %.2f %s",
                            et, pe.detection.measurement_type,
                            pe.detection.value, pe.detection.unit);
            }
        } else {
            _stats.mqtt_errors++;
        }
    }

    return published;
}

// ─── Debug Helpers ───────────────────────────────────────────

void OptaRuntime::debugPrint(const char* msg) {
    if (_debug) {
        Serial.print("[IAES] ");
        Serial.println(msg);
    }
}

void OptaRuntime::debugPrintf(const char* fmt, ...) {
    if (!_debug) return;

    char buf[128];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);

    Serial.print("[IAES] ");
    Serial.println(buf);
}
