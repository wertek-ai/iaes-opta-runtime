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
    uint32_t readings_deferred;   // not evaluated: no room to queue what they might yield
    uint32_t modbus_errors;
    uint32_t mqtt_errors;
    unsigned long uptime_ms;
};

// ─── Callback Types ──────────────────────────────────────────
typedef void (*IaesEventCallback)(const JsonDocument& event, const char* event_type);
typedef void (*IaesErrorCallback)(const char* device_name, const char* error);

// ─── Pending Event (compact) ─────────────────────────────────
struct PendingEvent {
    uint8_t      device_index;
    uint8_t      register_index;
    DetectOutput detection;
    bool         pending;
    // The event_id of the entry that opened the alarm, set on the two events
    // of an alarm so that a consumer can close what it opened: the entry uses
    // it as its event_id (and so correlates to itself, as any root event
    // does); the recovery, as its correlation_id and its source_event_id.
    // Empty on everything else, and on an alarm the table below had no room
    // for.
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

// Max pending events — sized for typical use, not worst case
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
     */
    uint16_t evaluateReading(uint8_t device_index, uint8_t register_index, float value);
    uint16_t publishIaes();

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

    // Pending events (sized for typical use: 64, not worst-case 256)
    PendingEvent _pending[IAES_MAX_PENDING];
    uint16_t     _pending_count = 0;

    // Alarms entered and not yet recovered from
    OpenAlarm    _open_alarms[IAES_MAX_OPEN_ALARMS];
    bool         _open_alarms_full_reported = false;
    bool         _pending_full_reported = false;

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
