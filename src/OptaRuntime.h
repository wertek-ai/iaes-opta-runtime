/**
 * iaes-opta-runtime — Main Runtime Orchestrator
 *
 * The top-level class that ties everything together:
 *   read_modbus() → detect_changes() → publish_iaes()
 *
 * Usage:
 *   #include <OptaRuntime.h>
 *
 *   OptaRuntime runtime;
 *   runtime.loadSiteConfig(config);
 *   runtime.begin();
 *
 *   void loop() {
 *     runtime.poll();  // Handles everything (non-blocking)
 *   }
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef IAES_RUNTIME_H
#define IAES_RUNTIME_H

#include "OptaConfig.h"
#include "OptaModbus.h"
#include "OptaDetector.h"
#include "iaes/IaesEvent.h"
#include "OptaMqtt.h"
#include <Ethernet.h>

// ─── Runtime Statistics ──────────────────────────────────────
struct RuntimeStats {
    uint32_t polls_total;
    uint32_t events_emitted;
    uint32_t events_suppressed;
    uint32_t events_dropped;      // measurements discarded because the queue was full
    uint32_t readings_deferred;   // not evaluated: the queue held nothing but alarm events
    uint32_t modbus_errors;
    uint32_t mqtt_errors;
    unsigned long uptime_ms;
};

// ─── Callback Types ──────────────────────────────────────────
typedef void (*IaesEventCallback)(const JsonDocument& event, const char* event_type);
typedef void (*IaesErrorCallback)(const char* device_name, const char* error);

// ─── Pending Event (compact) ─────────────────────────────────
// An event detected and not yet sent. It waits here, in RAM, in the order it
// was detected.
struct PendingEvent {
    uint8_t      device_index;
    uint8_t      register_index;
    DetectOutput detection;
    // When it was detected, in seconds since 1970 (IaesEvent::now()): the
    // timestamp of the event, however much later it is sent. 0: there was no
    // clock then, and the event takes the time it is built.
    uint32_t     detected_at;
    bool         told;      // already handed to onEvent: that happens once
    bool         refused;   // the builder refused it, and onError already said so
    // Fixed at detection, so that the event is the same event every time it
    // is built.
    char         event_id[37];
    // The event_id of the entry that opened the alarm, set on the two events
    // of an alarm so that a consumer can close what it opened: on the entry
    // it is its own event_id (so it correlates to itself, as any root event
    // does); the recovery carries it as its correlation_id and its
    // source_event_id. Empty on everything else, and on a recovery whose
    // entry the table below had no room for.
    char         alarm_id[37];
};

// ─── Open Alarm ──────────────────────────────────────────────
// What an alarm's recovery needs from its entry: the entry's event_id, which
// is the correlation_id they share. Kept until the recovery, in RAM only.
struct OpenAlarm {
    bool    used;
    uint8_t device_index;
    uint8_t register_index;
    char    alarm_id[37];
};

// Alarms that can be open at once and still have their recovery correlated.
// Past this the entry is still emitted; its recovery correlates to itself and
// onError says so, once per time the table fills.
#define IAES_MAX_OPEN_ALARMS  32

// Events that can wait to be sent. In RAM: none of them survives a restart.
// When it is full the oldest measurement gives way to what comes next; an
// alarm event never does (see evaluateReading).
#define IAES_MAX_PENDING  64

// ─── Runtime ─────────────────────────────────────────────────
class OptaRuntime {
public:
    OptaRuntime();

    // ── Configuration ────────────────────────────────────────

    void loadSiteConfig(const SiteConfig& config);
    bool addDevice(const DeviceProfile& device);
    void setSource(const char* source);
    void setMqtt(const char* broker, uint16_t port = 1883,
                 const char* user = "", const char* password = "");
    void setTopicPrefix(const char* prefix);
    void setTiming(const TimingConfig& timing);
    void setEpoch(uint32_t epoch_seconds);

    // ── Lifecycle ────────────────────────────────────────────

    bool begin(byte* mac = nullptr);

    /**
     * Main polling loop. NON-BLOCKING — call in loop().
     * Handles read → detect → publish cycle with millis() timing.
     */
    void poll();

    /**
     * Force an immediate read + publish cycle.
     * WARNING: Blocking — waits for all register reads to complete.
     */
    void forcePublish();

    // ── Manual Control ───────────────────────────────────────

    uint16_t detectChanges();

    /**
     * Run the detector on one reading and queue what it yields. detectChanges()
     * is this, once per register, over the readings of the last Modbus cycle.
     * Public so that a value obtained some other way can be given to the same
     * logic. Returns the number of events queued.
     *
     * What it queues waits until it is sent. With the queue full, the oldest
     * MEASUREMENT in it is discarded to make room (stats().events_dropped,
     * and onError once per time it fills); an alarm event -- an entry or a
     * recovery -- is never discarded. If the queue holds nothing but alarm
     * events, a measurement is itself discarded, and a reading that would
     * yield an alarm event is left unjudged (stats().readings_deferred) so
     * that it is judged, and told, once there is room.
     */
    uint16_t evaluateReading(uint8_t device_index, uint8_t register_index, float value);

    /**
     * Builds what is waiting and sends it, oldest first. An event leaves the
     * queue when the broker took it; one that was not sent stays, and is tried
     * again on the next call with the same event_id and the time it was
     * detected. onEvent hears each event once, the first time it is built.
     * With no broker configured, onEvent is the delivery and the event leaves
     * the queue there. Returns how many the broker took.
     *
     * This is a queue in RAM, not store-and-forward: begin() empties it, and
     * nothing in it survives a restart or a power cut.
     */
    uint16_t publishIaes();

    /** Events detected and not yet sent. */
    uint16_t pendingCount() const { return _pending_count; }

    /**
     * Reports, through onError, every register whose two thresholds are both
     * configured with threshold_low >= threshold_high, and returns how many.
     * It reports and nothing else: such a register is still read and judged
     * (see OptaDetector::thresholdsInOrder for how). begin() calls this; call
     * it again after changing thresholds on a running runtime.
     */
    uint8_t checkThresholds();

    // ── Statistics & Access ──────────────────────────────────

    const RuntimeStats& stats() const { return _stats; }
    DeviceProfile* getDevice(uint8_t index);
    uint8_t deviceCount() const { return _config.device_count; }
    void setDebug(bool enabled) { _debug = enabled; }

    // ── Callbacks ────────────────────────────────────────────

    void onEvent(IaesEventCallback callback) { _event_cb = callback; }
    void onError(IaesErrorCallback callback) { _error_cb = callback; }

private:
    SiteConfig     _config;
    OptaModbus     _modbus;
    OptaDetector   _detector;
    OptaMqtt       _mqtt;
    EthernetClient _eth_client;
    RuntimeStats   _stats;

    bool _initialized = false;
    bool _debug = false;

    // Latest readings buffer
    float _readings[IAES_MAX_DEVICES][IAES_MAX_REGISTERS];

    // Events waiting to be sent, oldest first
    PendingEvent _pending[IAES_MAX_PENDING];
    uint16_t     _pending_count = 0;
    bool         _dropping_reported = false;
    bool         _deferring_reported = false;

    void removePending(uint16_t index);
    void dropped(const char* device_name);

    // Alarms entered and not yet recovered from
    OpenAlarm    _open_alarms[IAES_MAX_OPEN_ALARMS];
    bool         _open_alarms_full_reported = false;

    OpenAlarm* findOpenAlarm(uint8_t device_index, uint8_t register_index);
    OpenAlarm* openAlarm(uint8_t device_index, uint8_t register_index);

    // Callbacks
    IaesEventCallback _event_cb = nullptr;
    IaesErrorCallback _error_cb = nullptr;

    // Timing (single source of truth — no redundant _last_poll/_last_publish)
    unsigned long _last_poll = 0;
    unsigned long _last_publish = 0;

    void debugPrint(const char* msg);
    void debugPrintf(const char* fmt, ...);
};

#endif // IAES_RUNTIME_H
