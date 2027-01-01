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
    uint32_t readings_deferred;   // not judged when they were read: the queue held nothing
                                  // but alarm events. The first such reading of a register
                                  // is kept and judged later; the ones that come while it
                                  // waits are not judged at all, and are counted here too
    uint32_t notices_deferred;    // onError notices that found no room to be noted: not marked
                                  // as said, so the next time the same thing happens says it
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
    // Whose event it is and who says so, as they were when it was detected.
    // Copied, not looked up when the event is built: the configuration can
    // change while the event waits, and the same event_id must not arrive
    // under another asset.
    IaesAsset    asset;
    char         source[IAES_MAX_SOURCE_LEN];
    // When it was detected, in seconds since 1970 (IaesEvent::now()): the
    // timestamp of the event, however much later it is sent. 0: there was no
    // clock then; it takes the time of the first pass that has one, and keeps
    // it.
    uint32_t     detected_at;
    bool         tried;     // a pass has built it and tried to deliver it: what that finds is counted once
    bool         heard;     // onEvent was called with it: that happens once. Not the same as
                            // `tried` -- there may have been no onEvent to call
    bool         refused;   // the builder refused it...
    bool         refusal_said;  // ...and onError has been told
    bool         fresh;     // queued while a publish was at work: it waits for the next
    IaesResult   refusal;   // ...for this reason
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

// ─── Held Reading ────────────────────────────────────────────
// A reading that would have opened or closed an alarm when the queue had no
// room for the event. It is kept, with the time it was read, and judged before
// any later reading of the same register. One per register: while it waits,
// later readings of that register are not judged (see evaluateReading). It is
// taken up by the next reading of its register or at the end of a
// publishIaes(), whichever comes first and finds room.
//
// What is kept is the reading, not the verdict: when it is taken up it is
// judged with the thresholds, the hysteresis and the alarm state there are
// then. A threshold changed while it waited is the one it is judged against.
struct HeldReading {
    bool     waiting;
    float    value;
    uint32_t at;        // IaesEvent::now() when it was read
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

// What onError is to be told is noted, and said on the way out of the call
// that caused it. This many are noted at a time...
#define IAES_MAX_NOTICES  8
#define IAES_NOTICE_LEN   120
// ...and this many are said on the way out of one call, at most: an onError
// that causes an error every time it is called stops there.
#define IAES_MAX_NOTICES_PER_CALL  (IAES_MAX_DEVICES * IAES_MAX_REGISTERS + IAES_MAX_PENDING + IAES_MAX_NOTICES)

// What counts these, and how far it counts.
static_assert(IAES_MAX_PENDING < 65536, "the queue is counted in a uint16_t");
static_assert(IAES_MAX_NOTICES_PER_CALL < 65536, "notices per call are counted in a uint16_t");
static_assert(IAES_MAX_DEVICES * IAES_MAX_REGISTERS < 65536, "registers out of order are counted in a uint16_t");
static_assert(IAES_MAX_NOTICES < 256, "notices noted are counted in a uint8_t");
static_assert(IAES_MAX_DETECT < 128, "what one reading yields is returned in an int8_t");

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
     * yield an alarm event is KEPT, with the time it was read, and judged
     * when there is room for all it yields: on the next call for that register
     * -- before the reading that call brings -- or as a publishIaes() ends,
     * whichever comes first. So an alarm that came while there was no room is still
     * told, from when it began, even if it had gone by the time there was.
     *
     * One reading is kept per register. Those that come for that register
     * while it waits are not judged (stats().readings_deferred counts them
     * and the one kept): if the value went back and out again meanwhile, that
     * is told as one alarm, not two.
     *
     * May be called from inside onEvent.
     */
    uint16_t evaluateReading(uint8_t device_index, uint8_t register_index, float value);

    /**
     * Builds what is waiting and sends it, oldest first. An event leaves the
     * queue when the broker took it; one that was not sent stays, and is tried
     * again on the next call with the same event_id and the time it was
     * detected. onEvent hears each event once.
     * With no broker configured, onEvent is the delivery: an event it has
     * heard leaves the queue, on this call or -- if the broker was taken away
     * after it was heard -- on the next, without being heard again. One it has
     * not heard waits until there is an onEvent to hear it; while events wait
     * with neither a broker nor onEvent, onError says NO_DESTINATION once.
     * Returns how many the broker took. Called from inside onEvent it does
     * nothing and returns 0.
     *
     * Before it returns, every reading that was kept waiting for room (see
     * evaluateReading) is judged if there is room for what it yields, in the
     * order of the tables. What that queues goes out on the next call.
     *
     * One call deals with what was waiting when it began, and ends. What is
     * queued while it is at work -- by an onEvent that gives a reading --
     * waits for the next call: it is neither heard nor sent in this one.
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
    uint16_t checkThresholds();

    // ── Statistics & Access ──────────────────────────────────

    const RuntimeStats& stats() const { return _stats; }
    // The most public calls there have been one inside another, in any
    // runtime, since the program started. For tests: by design it is 3 at most.
    static uint8_t deepestCall() { return _deepest; }
    DeviceProfile* getDevice(uint8_t index);
    uint8_t deviceCount() const { return _config.deviceCount(); }
    void setDebug(bool enabled) { _debug = enabled; }

    // ── Callbacks ────────────────────────────────────────────

    // onEvent is called while publishIaes() is at work, once per event. It may
    // call evaluateReading(); a publishIaes() from inside it does nothing.
    //
    // onError is never called in the middle of anything. What there is to say
    // is noted, and said on the way out of the call that caused it -- begin(),
    // poll(), evaluateReading(), publishIaes(), ... -- when the queue and the
    // registers are whole again. So onError may call anything: it is an
    // ordinary caller. Something caused inside onEvent is said when the
    // publishIaes() that called onEvent is over. At most
    // IAES_MAX_NOTICES_PER_CALL are said on the way out of one call.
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

    bool         _no_destination_reported = false;
    bool         _publishing = false;       // inside publishIaes()
    // The event_id of the event onEvent is hearing right now, or nullptr. That
    // event is not one that may give way.
    const char*  _in_flight = nullptr;

    // Readings waiting to be judged, one per register
    HeldReading  _held[IAES_MAX_DEVICES][IAES_MAX_REGISTERS];

    // Judges one reading and queues what it yields, stamped `at`. Returns the
    // number of events queued, or -1 when it yields an alarm event and the
    // queue has no room for it: nothing was judged, and no state changed.
    int8_t judge(uint8_t device_index, uint8_t register_index, float value, uint32_t at);
    // Judges the reading kept for this register. Returns what judge() returns;
    // at -1 the reading is still kept.
    int8_t takeUpHeld(uint8_t device_index, uint8_t register_index);
    // Every register with a reading kept, in the order of the tables, once
    // each. Calls nothing outside the runtime.
    void takeUpHeldReadings();
    bool canGiveWay(uint16_t index) const;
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

    // What onError is to be told, in the order it happened. The text is
    // copied: not all of it is static.
    struct Notice {
        // Both copied. The text is not always static, and the name is the
        // device's as it was when this happened: onError may rename it.
        char        who[IAES_MAX_NAME_LEN];
        char        text[IAES_NOTICE_LEN];
    };
    Notice   _notices[IAES_MAX_NOTICES];
    uint8_t  _notice_count = 0;
    uint8_t  _depth = 0;                // public calls in progress, one inside another
    static uint8_t _deepest;
    bool     _telling = false;          // tellNotices() is at work
    // Told one at a time, as onError gets to them, rather than noted all at
    // once: registers whose thresholds are out of order, from this one on...
    bool     _thresholds_waiting = false;
    uint8_t  _thresholds_d = 0, _thresholds_r = 0;
    // ...and events in the queue the builder refused.
    bool     _refusals_waiting = false;

    // The one way anything reaches onError. Notes it, to be said on the way
    // out; false when there was no room to note it (counted in
    // stats().notices_deferred), so that the caller does not mark it as said.
    bool say(const char* who, const char* text);
    void noteOneThatWaits();
    void tellNotices();

    // Every public call that can have something to say holds one of these. The
    // last one out says it.
    struct Entered {
        OptaRuntime& runtime;
        explicit Entered(OptaRuntime& r) : runtime(r) {
            if (++runtime._depth > _deepest) _deepest = runtime._depth;
        }
        ~Entered() { if (--runtime._depth == 0) runtime.tellNotices(); }
    };

    // Timing (single source of truth — no redundant _last_poll/_last_publish)
    unsigned long _last_poll = 0;
    unsigned long _last_publish = 0;

    void debugPrint(const char* msg);
    void debugPrintf(const char* fmt, ...);
};

#endif // IAES_RUNTIME_H
