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
    memset(_held, 0, sizeof(_held));
}

// ─── Configuration ───────────────────────────────────────────

void OptaRuntime::loadSiteConfig(const SiteConfig& config) {
    _config = config;
    // The counts come from outside. What is kept is what there is room for.
    _config.device_count = _config.deviceCount();
    for (uint8_t d = 0; d < IAES_MAX_DEVICES; d++) {
        _config.devices[d].register_count = _config.devices[d].registerCount();
    }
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
    if (index >= _config.deviceCount()) return nullptr;
    return &_config.devices[index];
}

static bool outOfOrder(const RegisterMapping& reg) {
    if (isnan(reg.threshold_low) || isnan(reg.threshold_high)) return false;
    return !OptaDetector::thresholdsInOrder(reg);
}

uint8_t OptaRuntime::_deepest = 0;

uint16_t OptaRuntime::checkThresholds() {
    Entered entered(*this);
    // Every register can be out of order: IAES_MAX_DEVICES * IAES_MAX_REGISTERS
    // of them, which a byte does not count.
    uint16_t found = 0;
    for (uint8_t d = 0; d < _config.deviceCount(); d++) {
        const DeviceProfile& device = _config.devices[d];
        for (uint8_t r = 0; r < device.registerCount(); r++) {
            if (outOfOrder(device.registers[r])) found++;
        }
    }
    // Each is said on the way out, one at a time (noteOneThatWaits).
    if (found > 0) {
        _thresholds_d = 0;
        _thresholds_r = 0;
        _thresholds_waiting = true;
    }
    return found;
}

// ─── What onError is told, and when ──────────────────────────

bool OptaRuntime::say(const char* who, const char* text) {
    if (!_error_cb) return true;            // nobody to tell: nothing is owed
    if (_notice_count >= IAES_MAX_NOTICES) {
        _stats.notices_deferred++;
        return false;
    }
    Notice& n = _notices[_notice_count++];
    strncpy(n.who, who, sizeof(n.who) - 1);
    n.who[sizeof(n.who) - 1] = '\0';
    strncpy(n.text, text, sizeof(n.text) - 1);
    n.text[sizeof(n.text) - 1] = '\0';
    return true;
}

// Notes the next thing that is told one at a time, if there is one: a register
// whose thresholds are out of order, or an event the builder refused. Looked
// up when onError is about to be told, not before: by then the last onError
// may have changed the thresholds, or had the event sent.
void OptaRuntime::noteOneThatWaits() {
    while (_thresholds_waiting) {
        if (_thresholds_d >= _config.deviceCount()) { _thresholds_waiting = false; break; }
        const DeviceProfile& device = _config.devices[_thresholds_d];
        if (_thresholds_r >= device.registerCount()) { _thresholds_d++; _thresholds_r = 0; continue; }
        const RegisterMapping& reg = device.registers[_thresholds_r++];
        if (!outOfOrder(reg)) continue;
        char msg[IAES_NOTICE_LEN];
        snprintf(msg, sizeof(msg),
                 "THRESHOLDS_NOT_IN_ORDER: %s has threshold_low >= threshold_high",
                 reg.measurement_type);
        say(device.name, msg);
        return;
    }
    if (_refusals_waiting) {
        for (uint16_t i = 0; i < _pending_count; i++) {
            PendingEvent& pe = _pending[i];
            if (!pe.refused || pe.refusal_said) continue;
            pe.refusal_said = true;
            say(_config.devices[pe.device_index].name, iaesResultToString(pe.refusal));
            return;
        }
        _refusals_waiting = false;
    }
}

void OptaRuntime::tellNotices() {
    // onError may call back in, and that call ends by coming here: it finds
    // this at work and leaves what it noted to it.
    if (_telling) return;
    _telling = true;
    uint16_t left = IAES_MAX_NOTICES_PER_CALL;
    while (left > 0) {
        if (_notice_count == 0) noteOneThatWaits();
        if (_notice_count == 0) break;
        // Taken out before it is said: onError may note more.
        const Notice n = _notices[0];
        _notice_count--;
        if (_notice_count > 0) memmove(&_notices[0], &_notices[1], _notice_count * sizeof(Notice));
        left--;
        if (_error_cb) _error_cb(n.who, n.text);
    }
    _telling = false;
}

// ─── Lifecycle ───────────────────────────────────────────────

bool OptaRuntime::begin(byte* mac) {
    Entered entered(*this);
    debugPrint("iaes-opta-runtime v0.2.0 starting...");

    // An absolute clock is a precondition, not a nicety. IAES requires an
    // ISO 8601 timestamp and this runtime ships no clock of its own, so
    // without setEpoch() there is nothing conforming to emit -- and starting
    // anyway would mean discovering that one event at a time, in production.
    if (!IaesEvent::clockIsSet()) {
        debugPrint("No clock. Call setEpoch() before begin(): IAES needs a real timestamp.");
        say("clock", iaesResultToString(IaesResult::CLOCK_NOT_SET));
        return false;
    }

    // Seed PRNG for UUID generation
    IaesEvent::seedRandom();

    // Ethernet
    if (mac) {
        debugPrint("Ethernet DHCP...");
        if (Ethernet.begin(mac) == 0) {
            debugPrint("DHCP failed!");
            say("ethernet", "DHCP failed");
            return false;
        }
    }
    debugPrintf("IP: %d.%d.%d.%d",
                Ethernet.localIP()[0], Ethernet.localIP()[1],
                Ethernet.localIP()[2], Ethernet.localIP()[3]);

    // Which wires are actually in use. A repository configured for TCP used to
    // be read over RS485, because nothing consulted DeviceProfile::protocol.
    bool has_rtu = false, has_tcp = false;
    for (uint8_t i = 0; i < _config.deviceCount(); i++) {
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
            say("modbus", "RTU init failed");
            return false;
        }
    }

    if (has_tcp) {
        debugPrint("Modbus TCP...");
        if (!_modbus.beginTCP(_config.timing.modbus_timeout_ms)) {
            debugPrint("Modbus TCP init failed!");
            say("modbus", "TCP init failed");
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
    for (uint8_t i = 0; i < _config.deviceCount(); i++) {
        _detector.resetAll(_config.devices[i]);
    }
    memset(_open_alarms, 0, sizeof(_open_alarms));
    _open_alarms_full_reported = false;
    // Nor is anything that was waiting to be sent.
    _pending_count = 0;
    _dropping_reported = false;
    _deferring_reported = false;
    _no_destination_reported = false;
    memset(_held, 0, sizeof(_held));

    _initialized = true;
    debugPrintf("Ready. %d devices, poll=%lums, publish=%lums",
                _config.deviceCount(),
                (unsigned long)_config.timing.poll_interval_ms,
                (unsigned long)_config.timing.publish_interval_ms);
    return true;
}

// ─── Main Poll Loop (NON-BLOCKING) ──────────────────────────

void OptaRuntime::poll() {
    if (!_initialized) return;
    Entered entered(*this);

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
        _modbus.startCycle(_config.devices, _config.deviceCount(),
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
    Entered entered(*this);
    _modbus.startCycle(_config.devices, _config.deviceCount(),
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
    // What is waiting to be sent stays where it is. Until 2026-12-22 this
    // began with `_pending_count = 0`: every poll cycle threw away whatever the
    // last publish had not managed to send, so a broker that was down for a
    // minute lost that minute, alarms included, and nothing counted it.
    Entered entered(*this);
    uint16_t events = 0;

    for (uint8_t d = 0; d < _config.deviceCount(); d++) {
        DeviceProfile& device = _config.devices[d];
        if (!device.enabled) continue;

        for (uint8_t r = 0; r < device.registerCount(); r++) {
            events += evaluateReading(d, r, _readings[d][r]);
        }
    }

    return events;
}

uint16_t OptaRuntime::evaluateReading(uint8_t d, uint8_t r, float value) {
    if (d >= _config.deviceCount()) return 0;
    if (r >= _config.devices[d].registerCount()) return 0;
    Entered entered(*this);

    const uint32_t at = IaesEvent::now();
    HeldReading& held = _held[d][r];
    uint16_t queued = 0;

    // A reading of this register is waiting to be judged: it goes first. An
    // alarm that came while the queue had no room is told from when it began,
    // even if this reading says it is over.
    if (held.waiting) {
        const int8_t n = takeUpHeld(d, r);
        if (n < 0) {
            // Still no room. This reading is not judged, and is not kept
            // either: the one kept is the first.
            _stats.readings_deferred++;
            return 0;
        }
        queued += (uint16_t)n;
    }

    const int8_t n = judge(d, r, value, at);
    if (n < 0) {
        held.waiting = true;
        held.value = value;
        held.at = at;
        _stats.readings_deferred++;
        if (!_deferring_reported) {
            _deferring_reported = say(_config.devices[d].name,
                "QUEUE_FULL_OF_ALARMS: a reading that opens or closes an alarm is waiting for room");
        }
        return queued;
    }
    return queued + (uint16_t)n;
}

int8_t OptaRuntime::takeUpHeld(uint8_t d, uint8_t r) {
    HeldReading& held = _held[d][r];
    const int8_t n = judge(d, r, held.value, held.at);
    if (n >= 0) held.waiting = false;
    return n;
}

// A reading kept for want of room was only taken up by the next reading of
// its own register. A register that was not read again -- a device disabled,
// a sketch that gives readings by hand -- left its alarm unannounced with the
// queue empty. So every publish ends by looking at all of them.
//
// Nothing here calls out of the runtime: judge() only notes what it has to
// say. So no reading arrives, and no begin() runs, between one register and
// the next.
void OptaRuntime::takeUpHeldReadings() {
    for (uint8_t d = 0; d < _config.deviceCount(); d++) {
        for (uint8_t r = 0; r < _config.devices[d].registerCount(); r++) {
            if (_held[d][r].waiting) takeUpHeld(d, r);
        }
    }
}

int8_t OptaRuntime::judge(uint8_t d, uint8_t r, float value, uint32_t at) {
    DeviceProfile& device = _config.devices[d];

    // Judged on a copy. The detector changes state as it judges -- it opens
    // and closes the alarm -- and that state is only kept once what the
    // reading yielded has a place in the queue. An entry judged and then left
    // out would never be announced again: the whole alarm would pass in
    // silence.
    RegisterMapping judged = device.registers[r];
    DetectOutput outs[IAES_MAX_DETECT];
    const uint8_t n = _detector.detect(value, judged, outs);
    if (n == 0) {
        _stats.events_suppressed++;
        return 0;
    }

    // Room for all of it. A measurement gives way -- the oldest one first --
    // and an alarm event never does.
    const bool is_alarm = outs[0].result != DetectResult::MEASUREMENT_EVENT;
    uint16_t free_slots = IAES_MAX_PENDING - _pending_count;
    if (free_slots < n) {
        uint16_t measurements = 0;
        for (uint16_t i = 0; i < _pending_count; i++) {
            if (canGiveWay(i)) measurements++;
        }
        if (free_slots + measurements < n) {
            // Nothing in the queue but alarm events.
            if (!is_alarm) {
                // The reading is a measurement and it is the one that goes.
                // Its state is kept, so the next one is compared against it.
                device.registers[r] = judged;
                dropped(device.name);
                return 0;
            }
            // An alarm event with nowhere to go. Nothing was judged: the
            // caller keeps the reading.
            return -1;
        }
        // Nothing here calls out of the runtime: what dropped() has to say is
        // noted and said later. Until 2026-12-22 it was said on the spot, and
        // an onError that brought a reading took the place just made.
        while (free_slots < n) {
            bool made_room = false;
            for (uint16_t i = 0; i < _pending_count; i++) {
                if (canGiveWay(i)) {
                    removePending(i);
                    made_room = true;
                    break;
                }
            }
            if (!made_room) return -1;      // counted above: cannot happen
            dropped(device.name);
            free_slots = IAES_MAX_PENDING - _pending_count;
        }
    }
    _deferring_reported = false;
    device.registers[r] = judged;

    for (uint8_t i = 0; i < n; i++) {
        PendingEvent& pe = _pending[_pending_count++];
        pe.device_index = d;
        pe.register_index = r;
        pe.detection = outs[i];
        pe.asset = device.asset;
        strncpy(pe.source, _config.source, sizeof(pe.source) - 1);
        pe.source[sizeof(pe.source) - 1] = '\0';
        pe.detected_at = at;
        pe.tried = false;
        pe.heard = false;
        pe.refused = false;
        pe.refusal_said = false;
        pe.refusal = IaesResult::OK;
        pe.fresh = _publishing;
        pe.alarm_id[0] = '\0';
        // Its id is fixed here, not when it is built: it may be built more
        // than once before it is sent, and it has to be the same event each
        // time -- to onEvent, and to whoever deduplicates on the other side.
        IaesEvent::generateUUID(pe.event_id, sizeof(pe.event_id));

        // The id of the alarm is the event_id of its entry, kept so that the
        // recovery can name it later.
        if (outs[i].result == DetectResult::HEALTH_EVENT) {
            memcpy(pe.alarm_id, pe.event_id, sizeof(pe.alarm_id));
            OpenAlarm* slot = openAlarm(d, r);
            if (slot) {
                memcpy(slot->alarm_id, pe.event_id, sizeof(slot->alarm_id));
            } else if (!_open_alarms_full_reported) {
                _open_alarms_full_reported = say(device.name,
                    "OPEN_ALARMS_FULL: this alarm's recovery will not refer to its entry");
            }
        } else if (outs[i].result == DetectResult::RECOVERY_EVENT) {
            OpenAlarm* slot = findOpenAlarm(d, r);
            if (slot) {
                memcpy(pe.alarm_id, slot->alarm_id, sizeof(pe.alarm_id));
                slot->used = false;
                _open_alarms_full_reported = false;
            }
        }
    }
    return (int8_t)n;
}

bool OptaRuntime::canGiveWay(uint16_t index) const {
    const PendingEvent& pe = _pending[index];
    if (pe.detection.result != DetectResult::MEASUREMENT_EVENT) return false;
    // Not the one onEvent is hearing right now: it is still to be sent.
    return !(_in_flight && strcmp(pe.event_id, _in_flight) == 0);
}

void OptaRuntime::removePending(uint16_t index) {
    if (index >= _pending_count) return;
    const uint16_t after = _pending_count - index - 1;
    if (after > 0) {
        memmove(&_pending[index], &_pending[index + 1], after * sizeof(PendingEvent));
    }
    _pending_count--;
}

void OptaRuntime::dropped(const char* device_name) {
    _stats.events_dropped++;
    if (!_dropping_reported) {
        _dropping_reported = say(device_name,
            "QUEUE_FULL: measurements are being discarded, oldest first");
    }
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
    // onEvent may call back into the runtime. A publish inside a publish
    // would send, and remove, events the outer one is still walking.
    if (_publishing) return 0;
    Entered entered(*this);

    uint16_t published = 0;

    // With no broker configured, onEvent is where events go: an event is
    // delivered once it has been handed over. With one, it is delivered when
    // the broker took it, and until then it stays in the queue.
    const bool has_broker = strlen(_config.mqtt.broker) > 0;
    const bool link = has_broker && _mqtt.connected();

    // Neither: there is nobody to deliver to. Events wait -- handing them to
    // nobody and calling that delivered is how an alarm disappears.
    if (!has_broker && !_event_cb) {
        // Except those onEvent already heard, while there was one: with no
        // broker that was their delivery. Left here they would hold a place
        // for as long as nobody listens.
        uint16_t k = 0;
        while (k < _pending_count) {
            if (_pending[k].heard) removePending(k); else k++;
        }
        takeUpHeldReadings();
        if (_pending_count > 0 && !_no_destination_reported) {
            _no_destination_reported = say("publish",
                "NO_DESTINATION: no broker is configured and no onEvent is set; events are waiting");
        }
        return 0;
    }
    _no_destination_reported = false;
    _publishing = true;

    // Reuse one JsonDocument for all events (avoids repeated heap alloc/free)
    JsonDocument doc;

    // This call deals with what is waiting now. onEvent may give the runtime
    // readings, and what they yield is queued behind all of it -- the queue
    // only grows at its end, and what gives way leaves the rest in order --
    // marked as born during a publish. The first such event is where this
    // call ends. Until 2026-12-23 the walk went on to the end of the queue,
    // whatever was added to it meanwhile: an onEvent that answered every event
    // with a reading kept it walking for ever.
    for (uint16_t k = 0; k < _pending_count; k++) _pending[k].fresh = false;

    uint16_t i = 0;
    while (i < _pending_count) {
        PendingEvent* pep = &_pending[i];
        if (pep->fresh) break;

        // Already tried, and the broker is still away: nothing to do with it
        // on this pass. Only while there is a broker to wait for -- until
        // 2027-01-01 this did not ask, and an event tried while the broker was
        // away stayed for ever once the broker was taken out of the
        // configuration.
        if (pep->tried && has_broker && !link) { i++; continue; }

        // Detected with no clock: the first time there is one is its time,
        // from here on. Otherwise each pass would stamp it anew, and onEvent
        // and the broker would get one event_id with two times.
        if (pep->detected_at == 0) pep->detected_at = IaesEvent::now();

        PendingEvent& pe = *pep;
        const DeviceProfile& device = _config.devices[pe.device_index];
        doc.clear();

        IaesResult built = IaesResult::CLOCK_NOT_SET;
        // Empty means "this event starts its own flow": the builder then
        // correlates it to itself.
        const char* alarm_id = pe.alarm_id[0] ? pe.alarm_id : nullptr;
        if (pe.detection.result == DetectResult::RECOVERY_EVENT) {
            // What this runtime knows is that the reading is back inside a
            // threshold somebody configured, and nothing more. So: severity
            // "info"; no failure_mode, no status and no trend, which it has no
            // grounds to assert; and health_index 1.0 -- the schema requires a
            // number, and this is the conventional one the detector already
            // uses for "no alarm". It is not a measurement of health.
            //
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
            built = IaesEvent::buildHealth(doc, pe.asset,
                                           pe.detection.health_index,
                                           pe.detection.severity,
                                           nullptr, action, pe.source,
                                           alarm_id, pe.event_id, alarm_id,
                                           pe.detected_at);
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

            // The entry's event_id is the alarm's id, so it correlates to
            // itself, as any event that opens a flow does.
            built = IaesEvent::buildHealth(doc, pe.asset,
                                           pe.detection.health_index,
                                           pe.detection.severity,
                                           nullptr, action, pe.source,
                                           pe.event_id, pe.event_id, nullptr,
                                           pe.detected_at);
        } else {
            built = IaesEvent::buildMeasurement(doc, pe.asset,
                                                pe.detection.measurement_type,
                                                pe.detection.value,
                                                pe.detection.unit,
                                                pe.source,
                                                nullptr, pe.event_id,
                                                pe.detected_at);
        }

        if (built != IaesResult::OK) {
            // Say why, once for this event. A refusal that reaches nobody is
            // the same silence as an invalid event, only quieter. The event
            // stays: with a clock it can be built on a later pass.
            if (!pep->refused) {
                pep->refused = true;
                pep->refusal = built;
                pep->refusal_said = false;
                _refusals_waiting = true;
                debugPrintf("  !! %s: %s", device.name, iaesResultToString(built));
            }
            i++;
            continue;
        }

        pep->tried = true;

        // Once per event, however many passes it takes to send it -- and
        // marked only when there is somebody to hear it. Until 2027-01-01 an
        // event built with no onEvent set was marked as handed over all the
        // same.
        if (!pep->heard) {
            if (_event_cb) {
                pep->heard = true;
                const char* event_type = doc["event_type"] | "unknown";
                // onEvent may give the runtime another reading, and a full
                // queue then moves: so the event is found again afterwards by
                // its id, not assumed to be where it was. While onEvent hears
                // it, it is not one that may give way.
                char id[37];
                memcpy(id, pep->event_id, sizeof(id));
                _in_flight = id;
                _event_cb(doc, event_type);
                _in_flight = nullptr;

                uint16_t at = 0;
                while (at < _pending_count && strcmp(_pending[at].event_id, id) != 0) at++;
                if (at == _pending_count) break;    // begin() emptied the queue
                i = at;
                pep = &_pending[i];
            }
        }

        if (!has_broker) {
            removePending(i);
            continue;
        }

        if (link && _mqtt.publish(doc, pep->source)) {
            published++;
            _stats.events_emitted++;

            if (_debug) {
                const char* et = doc["event_type"] | "?";
                debugPrintf("  >> %s [%s] %.2f %s",
                            et, pep->detection.measurement_type,
                            pep->detection.value, pep->detection.unit);
            }
            // Sent: it leaves the queue, and what follows moves up into its
            // place -- so the index stays where it is.
            removePending(i);
            continue;
        }

        _stats.mqtt_errors++;
        i++;
    }
    _publishing = false;

    // Room again: the next time measurements are discarded, say so again.
    if (_pending_count < IAES_MAX_PENDING) _dropping_reported = false;

    // The pass is over, and it may have left room.
    takeUpHeldReadings();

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
