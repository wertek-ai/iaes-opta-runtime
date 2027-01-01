# iaes-opta-runtime

**Reference runtime for IAES 1.4 on Arduino Opta / Modbus.** It reads Modbus
registers from industrial equipment and publishes them as IAES events.

> **Not IAES 2.x.** The events this runtime emits declare `"spec_version": "1.4"`, and the specification's current
> validator rejects them (`$.spec_version: '1.4' does not match '^2\.[0-9]+$'`). This repository's own end-to-end
> check has failed on exactly that since 2026-11-08 (`master`, `bea07de`). Until the runtime emits IAES 2.x, read it as
> a reference for reading Modbus and publishing over MQTT, not as a conforming IAES 2.x producer.

This repository *implements* the standard; it does not define it. The
specification, its schemas and its DOI live in
[wertek-ai/iaes](https://github.com/wertek-ai/iaes). Nothing here is normative.

## What is exercised, and what is not

Stated up front, because a reference implementation is copied on trust and the
reader deserves to know which parts have been demonstrated:

| | |
|---|---|
| `asset.measurement` | **exercised end to end** by the automated gate: a Modbus slave, this runtime, MQTT, and the specification's own validator |
| `asset.health` | **illustrative.** The examples in this README are not exercised by the gate |
| firmware examples | **compiled in CI.** Execution on physical Opta hardware is not part of CI |

See [Trying it without an Opta](#trying-it-without-an-opta) to run the gate
yourself.

## What it does

- Reads Modbus RTU and Modbus TCP devices (VFDs, energy meters, compressors,
  capacitor banks)
- Detects meaningful changes using deadband and threshold logic
- Publishes IAES events over MQTT, in plaintext -- see
  [Transport security](#transport-security)
- Fully non-blocking -- no `delay()` calls, uses `millis()`-based state machine
- Refuses to start without an absolute clock, and refuses to emit an event that
  would not conform

## Supported Hardware

- **Arduino Opta** (WiFi or Lite) -- built-in RS485 + Ethernet
- Any Arduino-compatible board with RS485/Ethernet shield (architectures: `mbed_opta`, `mbed_portenta`)

## Installation

### PlatformIO (recommended)

```ini
[env:opta]
platform = ststm32
board = opta
framework = arduino
lib_deps = iaes-opta-runtime
```

### Arduino IDE

Download the ZIP from [Releases](https://github.com/wertek-ai/iaes-opta-runtime/releases), then go to **Sketch > Include Library > Add .ZIP Library**.

### Dependencies

Installed automatically by PlatformIO. For Arduino IDE, install these via Library Manager:

- ArduinoModbus
- ArduinoRS485
- ArduinoJson
- ArduinoMqttClient
- Ethernet

## Quick Start

```cpp
#include <OptaRuntime.h>

byte mac[] = { 0xDE, 0xAD, 0xBE, 0xEF, 0xFE, 0x01 };
OptaRuntime runtime;

void setup() {
    Serial.begin(115200);

    DeviceProfile vfd = {};
    strncpy(vfd.name, "ABB ACS580", sizeof(vfd.name) - 1);
    vfd.address = 1;
    vfd.baud_rate = 9600;
    vfd.byte_order = ModbusByteOrder::BIG_ENDIAN_BE;
    vfd.setIdentity("VFD-ACS580-001", "VFD Bomba P-101", "Planta Norte", "MCC-3");

    vfd.addRegister(1,  ModbusDataType::FLOAT32, "motor_current",   "A",   1.0f, 0.5f);
    vfd.addRegister(5,  ModbusDataType::UINT16,  "motor_speed",     "rpm", 1.0f, 10.0f);
    vfd.addRegister(3,  ModbusDataType::UINT16,  "frequency",       "Hz",  0.1f, 0.5f);
    vfd.addRegister(10, ModbusDataType::INT16,   "vfd_temperature", "C",   0.1f, 1.0f, 85.0f);

    runtime.setSource("opta.plant1.mcc3");
    runtime.setMqtt("mqtt.example.com", 1883);
    runtime.addDevice(vfd);
    runtime.begin(mac);
}

void loop() {
    runtime.poll();  // Non-blocking: read -> detect -> publish
}
```

## Device Profiles

Pre-built YAML/JSON profiles for common industrial devices. Each profile defines register addresses, data types, scaling, deadbands, and thresholds.

| Manufacturer | Model | Category | Registers | File |
|---|---|---|---|---|
| ABB | ACS580 | VFD | 7 | `profiles/vfd/abb/acs580.json` |
| Danfoss | FC Series | VFD | 15 | `profiles/vfd/danfoss/fc-series.json` |
| Eastron | SMART X835 | Energy Meter | 28 | `profiles/energy/eastron/x835.json` |
| Schneider | ION 8650 | Energy Meter | 18 | `profiles/energy/schneider/ion8650.json` |
| Ducati | R5/R8/R14 | Capacitor Bank | 28 | `profiles/capacitor-bank/ducati/r5-r8-r14.json` |
| Atlas Copco | GA55 | Compressor | 6 | `profiles/compressor/atlas-copco/ga55.json` |

Convert YAML to JSON for use on the Opta:

```bash
python tools/yaml2json.py profiles/vfd/abb/acs580.yaml
```

## API Reference

### OptaRuntime

Main orchestrator. Ties together Modbus reading, change detection, and event publishing.

```cpp
OptaRuntime runtime;

runtime.loadSiteConfig(config);       // Load full site configuration
runtime.addDevice(device);            // Add a single device profile
runtime.setSource("opta.plant1.mcc3");// Set IAES source identifier
runtime.setMqtt("broker", 1883);      // Configure MQTT broker
runtime.setTiming(timing);            // Override default timing
runtime.setEpoch(epoch_seconds);      // Set NTP epoch for real timestamps
runtime.setDebug(true);               // Enable serial debug output

runtime.begin(mac);                   // Initialize Ethernet + Modbus + MQTT
runtime.poll();                       // Non-blocking main loop

runtime.onEvent(callback);            // Register event callback
runtime.onError(callback);            // Register error callback
runtime.stats();                      // Get RuntimeStats (polls, events, errors)
runtime.forcePublish();               // Force immediate read + publish (blocking)
```

### OptaModbus

Non-blocking Modbus reader using a state machine. Reads one register per call to `step()`.

```cpp
OptaModbus modbus;
modbus.beginRTU(9600, SERIAL_8N1, 1000, 1000, 1000);  // RS485 devices
modbus.beginTCP(1000);                                 // Modbus TCP devices
modbus.startCycle(devices, count, readings, 50, 100);
while (modbus.busy()) { modbus.step(); }
```

Each `DeviceProfile` says which wire it is on. `OptaRuntime::begin()` starts
whichever are in use; call these directly only if you drive the reader
yourself. Until 2026-09-06 `protocol`, `ip` and `tcp_port` existed in the
configuration and nothing read them, so a device declared as TCP was read over
RS485.

States: `IDLE` -> `READ_REGISTER` -> `WAIT_GAP` -> `WAIT_DEVICE_GAP` -> `CYCLE_COMPLETE`

### OptaDetector

Deadband and threshold change detection. Prevents event spam by only emitting events when values change meaningfully.

```cpp
OptaDetector detector;
DetectOutput out[IAES_MAX_DETECT];
uint8_t n = detector.detect(value, reg, out);   // 0, 1 or 2 events, in order
// out[i].result: MEASUREMENT_EVENT, HEALTH_EVENT (entered an alarm)
//                or RECOVERY_EVENT (left it)
```

An alarm is a state, not a reading:
1. A failed read (NAN) yields nothing, and an open alarm stays open.
2. In an alarm, and the value is back inside the threshold by more than the
   hysteresis -> `RECOVERY_EVENT`, once. The alarm also closes when the value
   reaches the opposite threshold, whatever the hysteresis (when the two are
   in order, `threshold_low < threshold_high`), and when its
   threshold is no longer configured (`threshold_removed`: the event then says
   that, and does not claim the reading came back).
3. Not in an alarm, and value >= `threshold_high` or <= `threshold_low` ->
   `HEALTH_EVENT`, once. A jump across both thresholds yields 2 and 3 together.
4. Otherwise it is a measurement like any other: the first reading, and after
   that any change of `deadband` or more -> `MEASUREMENT_EVENT`.

The entry correlates to itself, like any event that opens a flow. The runtime
publishes the recovery as an `asset.health` event with severity `info`, the
entry's `event_id` as both its `correlation_id` and its `source_event_id`, and
`health_index` 1.0 -- a conventional value, because the schema requires a
number: this runtime does not measure health.

Thresholds configured with `threshold_low >= threshold_high` are a mistake:
every reading is past one of them. `begin()` reports each such register through
`onError` (`THRESHOLDS_NOT_IN_ORDER`) and runs all the same; the alarm that
opens first then stays open until the value comes back past its own threshold
by the hysteresis. The text of an alarm event names the threshold the reading
was judged against, even if the configuration changed before it was published.

### What happens to an event that could not be sent

It waits. Up to `IAES_MAX_PENDING` (64) events are held in RAM, in the order
they were detected (with one exception, below: what readings that were kept
waiting yield), and each one leaves the queue when the broker took it. One
that was not sent is tried again on the next publish, as the same event: its
`event_id`, its `timestamp`, its asset and its `source` were fixed when it was
detected. The timestamp says when the reading was taken, not when the broker
came back, and changing the configuration while an event waits does not change
whose event it is. (An event detected with no clock takes the time of the first
publish that has one, and keeps it.) `onEvent` hears each event once. With no
broker configured, `onEvent` is the delivery: an event it has heard leaves the
queue, and one it has not heard waits until there is an `onEvent` to hear it.
While events wait with neither a broker nor `onEvent`, `onError` says
`NO_DESTINATION` once.

If the broker is taken out of the configuration between two calls
(`setMqtt("", ...)`), events that were waiting for it are treated the same way
on the next publish: those `onEvent` already heard leave without being heard
again, and the others are heard first. This is the one change of broker that
takes effect without `begin()`; see [Limits](#limits).

`onEvent` may call `evaluateReading()`. A `publishIaes()` from inside `onEvent`
does nothing. One `publishIaes()` deals with what was waiting when it began:
**what `onEvent` causes to be queued meanwhile goes out in the next one.**

`onError` is never called in the middle of anything. What there is to say is
noted and said on the way out of the call that caused it (`begin()`, `poll()`,
`evaluateReading()`, `publishIaes()`...), when the queue is whole again -- so
`onError` may call anything in the runtime, like any other caller. Something
caused inside `onEvent` is said once the publish that called it is over. Eight
notices are noted at a time; one that finds no room is counted
(`stats().notices_deferred`) and not marked as said, so the next time the same
thing happens says it. An `onError` that causes an error every time it is
called is cut short, not followed for ever.

When the queue is full, the oldest **measurement** in it is discarded to make
room: `stats().events_dropped` counts them and `onError` says so
(`QUEUE_FULL`) once per time it fills. An alarm event -- an entry or a
recovery -- is never discarded. If the queue holds nothing but alarm events, a
new measurement is itself discarded and counted, and a reading that would open
or close an alarm is **kept**, with the time it was read
(`stats().readings_deferred`, `QUEUE_FULL_OF_ALARMS`). It is judged, before any
later reading of that register, when there is room for all it yields: by the
next reading of that register or at the end of a `publishIaes()`, whichever
comes first -- so a register that is not read again still has its alarm told.
An alarm that began while the queue was full is told from when it began, even
if it was over by the time there was room. What `publishIaes()` takes up as it
ends goes out on the next publish.

When readings of several registers were kept, `publishIaes()` takes them up in
the order of the tables, not in the order they were read. **Across registers,
the order of what kept readings yield is not the order of detection**; each
event carries the time its reading was taken. Within one register the order
holds.

One reading is kept per register. **While it waits, later readings of that
register are not judged** -- `readings_deferred` counts them too. If the value
went back inside the threshold and out again in the meantime, that is told as
one alarm, not two: the entry carries the time of the first excursion and the
recovery the time of the reading that closed it.

What is kept is the reading, not the verdict. **A reading that waited is judged
with the thresholds there are when it is taken up**: if a threshold was changed
while it waited, that is the one it is judged against.

This is **not** store-and-forward. The queue is in RAM: `begin()` empties it,
and nothing in it survives a restart or a power cut. An outage longer than the
queue can hold loses measurements, oldest first, and says how many. Delivery is
MQTT QoS 0: "the broker took it" means the client wrote it to the connection,
not that anybody received it.

### Limits

What the queue does is described above for a configuration that stays as
`begin()` found it. The runtime checks none of the following; they are
conditions of use. Each says whether a test in `test/test_logic` holds it.

- **Broker, topic prefix, and the number and order of devices and registers
  are the ones `begin()` saw.** To change them, call `begin()` again -- which
  empties the queue, alarm events included, and forgets open alarms and
  readings kept waiting (tested). The exception is taking the broker away,
  described above (tested). Threshold values can be edited in place
  (`getDevice()`) at any time (tested). What happens if one of the others is
  changed without `begin()` is not tested and not promised.
- **Set or clear `onEvent` and `onError` between calls to the runtime.** Doing
  it from inside a callback is not tested.
- **Names are expected to be printable and to hold no `"` or `\`** -- the
  source, the asset fields, the measurement type, the unit. Each such character
  takes two bytes in the message, and the message buffer holds 767. Measured in
  a test: a recovery with every name at its full length and its text full is
  758 bytes, and with ten `"` in its names the client refuses it on every
  publish (`stats().mqtt_errors`) and it keeps its place in the queue. Names
  are not checked when they are configured.
- **After a send fails, the publish goes on to the events behind it** (tested).
  So an event can reach the broker before one detected earlier -- a recovery
  before its entry. Each carries its own timestamp, and a recovery names its
  entry in `correlation_id`.
- **The same event can arrive twice**, with the same `event_id`: a send that
  failed is tried again, and the client cannot tell whether bytes had already
  left. Not tested: the test broker either takes a message or does not.
- `tools/check_callbacks.py`, which CI runs, reads source text line by line. It
  is a second net, not a proof: it does not understand string literals, and
  nothing tests the checker itself.

The clock is `setEpoch()` plus `millis()`, which goes back to zero every 49.7
days. The runtime carries it across that as long as it is polling; a sketch
that uses `IaesEvent` alone has to build an event, or call `IaesEvent::now()`,
at least once in 49 days, or call `setEpoch()` again.

What is **not** kept: alarm state lives in RAM. After a restart no alarm is
remembered; a reading still past its threshold enters again, with a new
`correlation_id`, and the earlier entry is never closed by this runtime. At most
`IAES_MAX_OPEN_ALARMS` (32) alarms can be open and still have their recovery
correlated; past that the entry is emitted all the same, its recovery correlates
to itself and names no source event, and `onError` says so.

Until 2026-12-22 there was no such state: every reading past a threshold was a
new `asset.health` event, one per poll cycle for as long as it lasted, and
nothing ever said the condition was over.

### IaesEvent

Static class that builds IAES v1.4 compliant JSON events. Generates pseudo-UUID v4 identifiers and the specification's SHA-256 content hashes.

```cpp
JsonDocument doc;
IaesEvent::buildMeasurement(doc, device.asset,
                            "vibration_velocity", 1.23, "mm/s",
                            "opta.plant1.mcc3");
IaesEvent::buildHealth(doc, device.asset,
                       0.4, IaesSeverity::HIGH,
                       nullptr,                    // no fault classification
                       "vibration_velocity read 12.4 mm/s, above the "
                       "configured threshold of 10.0 mm/s",
                       "opta.plant1.mcc3");
IaesEvent::setEpoch(epoch_seconds);  // Call once for real timestamps
```

It takes values, not a `DetectOutput`. Building a standard event must not
require running this runtime's judgment first -- see **The boundary** below.

### OptaMqtt

MQTT publisher with exponential backoff reconnection.

```cpp
OptaMqtt mqtt;
mqtt.begin(eth_client, mqtt_config);
mqtt.publish(doc, "opta.plant1.mcc3");
mqtt.loop();  // Call regularly for keepalive
```

Topic format: `{prefix}/{source}/{event_type}` (e.g. `iaes/opta.plant1.mcc3/asset.measurement`)

## The boundary

This repository holds two different things, and [`BOUNDARY.json`](BOUNDARY.json)
says which is which. CI fails if a directory that holds source is not
classified, and fails if anything in the IAES implementation layer includes a
file from outside it.

| | |
|---|---|
| `src/iaes/` | **the IAES implementation layer.** Expressing an IAES event: the published vocabulary, asset identity, the envelope, the canonical form, the content hash. Implementable without asking us anything. |
| `src/`, `profiles/`, `examples/` | **this product.** Deadbands, thresholds, when a reading deserves a severity, and how to talk to a device. `profiles/` is an equipment catalog, which IAES governance excludes by name. |
| `tools/`, `test/` | neither. |

Two things were wrong until 2026-09-06, and both looked ordinary:

- `IaesEvent.h` included `IaesDetector.h`, so producing a standard event
  required this product's judgment. Reversed: the builder now takes values.
- `buildHealth` reported a health index of **0.8 on every health event it ever
  emitted**, and synthesized a `failure_mode` from the measurement name. Both
  are the caller's now, and a threshold crossing no longer claims to be a fault
  classification.

The classes that do not implement the standard no longer carry its name: `IaesRuntime`,
`IaesDetector`, `IaesModbus`, `IaesMqtt` and `IaesConfig` became `Opta*`.

## Configuration

### DeviceProfile

```cpp
DeviceProfile device = {};
strncpy(device.name, "ABB ACS580", sizeof(device.name) - 1);
device.protocol     = ModbusProtocol::RTU;    // RTU or TCP
device.address      = 1;                      // Modbus slave address
device.baud_rate    = 9600;
device.byte_order   = ModbusByteOrder::BIG_ENDIAN_BE;
device.default_function = ModbusFunction::HOLDING_REGISTERS; // FC03

// For TCP devices (e.g. ION 8650):
device.protocol = ModbusProtocol::TCP;
device.ip = IPAddress(192, 168, 1, 100);
device.tcp_port = 502;
```

### RegisterMapping

```cpp
device.addRegister(
    1,                           // reg: Modbus register address
    ModbusDataType::FLOAT32,     // data_type: see table below
    "motor_current",             // measurement_type: IAES field name
    "A",                         // unit: engineering unit
    1.0f,                        // scale: raw * scale = value
    0.5f,                        // deadband: minimum change to trigger event
    85.0f,                       // threshold_high: above -> health event
    IaesSeverity::HIGH           // severity: for threshold events
);
```

Additional fields available on `RegisterMapping` directly:

| Field | Type | Default | Description |
|---|---|---|---|
| `offset` | `float` | 0.0 | Added after scaling: `(raw * scale) + offset` |
| `threshold_low` | `float` | NAN | Below this value -> health event |
| `hysteresis` | `float` | NAN | How far back inside a threshold the value must come before the alarm clears. NAN: use `deadband` |
| `function` | `ModbusFunction` | inherited | FC03 (holding) or FC04 (input) |
| `threshold_action` | `ThresholdAction` | `HEALTH_EVENT` | Action on threshold: `HEALTH_EVENT` or `MEASUREMENT_EVENT` |

### TimingConfig

```cpp
TimingConfig timing;
timing.register_gap_ms    = 50;    // Between individual register reads
timing.device_gap_ms      = 100;   // Between switching devices
timing.poll_interval_ms   = 1000;  // Full polling cycle interval
timing.publish_interval_ms = 5000; // MQTT publish interval
timing.modbus_timeout_ms  = 1000;  // Modbus response timeout
timing.modbus_retries     = 2;     // Retries per failed read
timing.rs485_pre_delay_us = 1000;  // RS485 pre-transmission delay (us)
timing.rs485_post_delay_us = 1000; // RS485 post-transmission delay (us)
```

### SiteConfig

Top-level configuration that holds all devices, the broker, and timing:

```cpp
SiteConfig config;
strncpy(config.source, "opta.plant1.mcc3", sizeof(config.source) - 1);
strncpy(config.mqtt.broker, "mqtt.example.com", sizeof(config.mqtt.broker) - 1);
config.mqtt.port = 1883;
config.timing = timing;
config.devices[0] = vfd;
config.device_count = 1;
runtime.loadSiteConfig(config);
```

## Data Types Supported

| Enum Value | Registers | Description |
|---|---|---|
| `UINT16` | 1 | Unsigned 16-bit integer |
| `INT16` | 1 | Signed 16-bit integer |
| `UINT32` | 2 | Unsigned 32-bit integer |
| `INT32` | 2 | Signed 32-bit (two's complement) |
| `INT32_SIGNMAG` | 2 | Sign-magnitude (Ducati: MSB = sign bit) |
| `INT32_M10K` | 2 | Schneider Modulus-10000: `hi * 10000 + lo` (signed) |
| `UINT32_M10K` | 2 | Schneider Modulus-10000: `hi * 10000 + lo` (unsigned) |
| `FLOAT32` | 2 | IEEE 754 single-precision float |
| `FLOAT64` | 4 | IEEE 754 double-precision float |
| `BITFIELD` | 1 | Individual bits (status words) |
| `BCD` | 1 | Binary-Coded Decimal |

## Byte Order

| Enum Value | Byte Pattern | Devices |
|---|---|---|
| `BIG_ENDIAN_BE` | AB CD | ABB, Danfoss, Siemens (most common) |
| `LITTLE_ENDIAN_LE` | CD AB | Some legacy devices |
| `WORD_SWAPPED` | CD AB | Schneider, Eastron |
| `BYTE_SWAPPED` | BA DC | Rare |

## IAES Event Output

This is not an illustration. `tools/e2e.py` captures what the runtime actually
publishes and compares it with the block below, so a README that drifts from
the code fails CI. Until 2026-09-06 there were three different shapes in this
repository -- the schema's, the code's, and this section's, which used `id`
instead of `event_id` and put the asset inside `data`.

### asset.measurement

<!-- e2e:example-event -->
```json
{
  "spec_version": "1.4",
  "event_type": "asset.measurement",
  "event_id": "676575dd-24d4-4699-91d5-803729b10d6e",
  "correlation_id": "676575dd-24d4-4699-91d5-803729b10d6e",
  "timestamp": "2026-09-06T20:38:58+00:00",
  "source": "opta.e2e.test",
  "asset": {
    "asset_id": "VFD-SIM-001",
    "asset_name": "Simulated pump drive",
    "plant": "Planta Norte",
    "area": "MCC-3"
  },
  "data": {
    "measurement_type": "motor_current",
    "value": 12.5,
    "unit": "A"
  },
  "content_hash": "dde76bb36dfe8e69"
}
```

`event_id`, `correlation_id`, `timestamp` and `content_hash` change every run;
everything else is fixed by the configuration and by the register the simulator
serves.

**`correlation_id` groups related events.** A root event correlates to itself,
so it repeats `event_id`. Anything derived from it carries that value forward.

### asset.health

Same envelope, with a different `data`:

```json
  "data": {
    "health_index": 0.32,
    "severity": "high",
    "recommended_action": "vfd_temperature read 87.30 C, above the configured threshold of 85.00 C"
  }
```

`failure_mode` is **absent on purpose**. A threshold crossing is not a fault
classification, and the field is nullable. This runtime used to synthesize
`"threshold_vfd_temperature"` and report a health index of 0.8 on every health
event it ever emitted.

## Trying it without an Opta

```
pip install "iaes[validate]" platformio
python tools/e2e.py
```

That starts a Modbus TCP slave and an MQTT sink -- both inside the script,
both standard library, so there is no broker to install -- runs the real
runtime against them on your machine, and validates what arrives with the
specification's own validator.

It is also the gate: nothing here gets published unless a stranger can do that
and get a valid IAES 1.4 event.

## Transport security

This runtime publishes **plaintext MQTT**. Securing the link is yours: a broker
that terminates TLS, a VPN, or a closed network.

Said plainly because the alternative was worse. There used to be a `use_tls`
flag that nothing read, so setting it to `true` told you the link was encrypted
while the password went out in the clear.

## Limits

| Constant | Value | Description |
|---|---|---|
| `IAES_MAX_DEVICES` | 8 | Max devices per Opta |
| `IAES_MAX_REGISTERS` | 32 | Max registers per device |
| `IAES_MAX_PENDING` | 64 | Events that can wait in RAM to be sent |

## License

MIT

## Links

- [IAES Standard](https://iaes.dev)
- [pip install iaes](https://pypi.org/project/iaes/) -- Python SDK
- [npm install @iaes/sdk](https://www.npmjs.com/package/@iaes/sdk) -- TypeScript SDK
- [GitHub](https://github.com/wertek-ai/iaes-opta-runtime)
