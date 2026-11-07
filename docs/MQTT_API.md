# Century Connect MQTT API

The full set of MQTT topics published and subscribed by the `esp32-century-connect` firmware, which drives a Century VGreen Evo pool pump motor over RS-485 and exposes it to the network as an autonomous, schedule-driven controller. Written for building a Home Assistant integration on top of it.

- **Topic prefix**: `century-connect/`
- **Payloads**: JSON or plain text, per topic (noted below)
- **Broker**: your own (e.g. Home Assistant's Mosquitto add-on)

Generated from the firmware source as of 2026-08-20. Topic names and payload shapes are the source of truth in [`src/main.cpp`](../src/main.cpp) — if this drifts from the running firmware, the code wins.

## Conventions used below

- **command** topics are ones *you publish to* — the device subscribes and acts on them.
- **state** topics are ones *the device publishes to* — subscribe to these from Home Assistant to read pump state.
- **Retained**, where noted, means the broker holds the last value and hands it to any new subscriber immediately, even one that connects hours later. Non-retained topics only reach subscribers already connected at publish time.
- The device's own connectivity is reported on `century-connect/status` via MQTT's Last Will and Testament — it flips to `offline` automatically if the device drops off the network, no polling required.
- Numeric plain-text payloads (RPM, seconds) are sent as bare ASCII numbers — `2200`, not `"2200"` or `{"value":2200}`.

> [!NOTE]
> **Telemetry is best-effort, not guaranteed-fresh.** Status, RPM, and watts readings only update when the device gets a real reply from the motor over RS-485. If the motor is unreachable, these topics simply stop updating rather than publishing a zero or an error — worth accounting for with an HA *availability* timeout if you want to detect a stale reading, rather than trusting the last value indefinitely.

## Status & readings

Everything here is read-only from Home Assistant's side — no commands, just state to subscribe to.

| Topic | Direction | Payload | Retained | Notes |
|---|---|---|---|---|
| `century-connect/status` | state | `online` / `offline` | yes (LWT) | Device connectivity itself, not pump state. Goes `offline` automatically on disconnect. |
| `century-connect/pump/status` | state | `running` / `stopped` | no | From the motor's own confirmed status reply, polled every ~3s. |
| `century-connect/pump/rpm` | state | plain integer, e.g. `2200` | no | Confirmed RPM from the motor's reply. Publishes `0` unconditionally whenever a stop is commanded, but a nonzero value only when the motor actually confirms it. |
| `century-connect/pump/watts` | state | plain integer, e.g. `1309` | no | Confirmed power draw from the motor's reply. |

## Schedule engine

The persistent, offline-resilient heart of the controller. A schedule is a list of time-of-day breakpoints — *"from this time until the next entry, run at this RPM"* — stored in the device's flash (NVS), so it survives a reboot or power loss and keeps running even if Wi-Fi or Home Assistant is unreachable.

| Topic | Direction | Payload | Retained | Notes |
|---|---|---|---|---|
| `century-connect/pump/schedule/set` | command | JSON array of `{time, rpm}` | no | Replaces the whole schedule. Rejected outright (silently, from HA's perspective) if malformed. |
| `century-connect/pump/schedule` | state | same JSON, echoed back | yes | Republished on every reconnect, so a fresh HA session sees the current schedule immediately. |

### Format rules

- `time` is 24-hour `"HH:MM"`, e.g. `"06:30"`.
- `rpm` is an integer, `0` meaning stopped, up to 3450 (the motor's max — see [Limits](#limits--ranges)).
- Entries don't need to be sent in order — the firmware sorts them by time on receipt.
- The last entry wraps through midnight: with breakpoints at `06:00` and `22:00`, the `22:00` entry's RPM applies from 10pm all the way through to 6am.
- Up to 16 entries. An empty array `[]` is rejected — to force the pump stopped, send a single all-day entry instead (see examples).
- Whenever the pump would start from a confirmed-stopped state, a priming cycle runs first automatically — see [Priming](#priming). You don't need to account for this in the schedule itself.

> [!NOTE]
> **No schedule ever set = stopped.** That's the safe default on a brand new device, and it's also what an update to `schedule/set` reverts to if the JSON fails validation.

The actual schedule currently running on the pump is checked into [`docs/schedule.json`](schedule.json) — useful as a real-world example, and as a restore point if the device's NVS ever gets cleared.

### Examples

A simple day/night schedule:

```sh
mosquitto_pub -t century-connect/pump/schedule/set -m '[
  {"time": "00:00", "rpm": 0},
  {"time": "08:00", "rpm": 2200},
  {"time": "17:00", "rpm": 1200},
  {"time": "22:00", "rpm": 0}
]'
```

Force the pump stopped (the "empty schedule" workaround):

```sh
mosquitto_pub -t century-connect/pump/schedule/set -m '[{"time": "00:00", "rpm": 0}]'
```

Home Assistant script — publish a schedule from a JSON helper:

```yaml
# configuration.yaml (or via the UI: Settings -> Devices & services -> Helpers)
text:
  pump_schedule_draft:
    name: Pump schedule (draft)
    mode: text
    initial: '[{"time":"00:00","rpm":0},{"time":"08:00","rpm":2200},{"time":"22:00","rpm":0}]'

script:
  publish_pump_schedule:
    alias: Publish pump schedule
    sequence:
      - action: mqtt.publish
        data:
          topic: century-connect/pump/schedule/set
          payload: "{{ states('text.pump_schedule_draft') }}"
```

## Manual override

A temporary, timed pin to a specific RPM — for "run it hard for the next 20 minutes to vacuum," not for changing the standing schedule. It is **not** persisted: a device reboot clears any active override and falls back to whatever the schedule says for the current time.

| Topic | Direction | Payload | Retained | Notes |
|---|---|---|---|---|
| `century-connect/pump/override/set` | command | JSON `{rpm, duration_s}` | no | `duration_s <= 0` cancels an active override immediately. |
| `century-connect/pump/override` | state | JSON `{active, rpm, remaining_s}` | no | `rpm`/`remaining_s` are only present when `active` is `true`. Published every ~3s, active or not. |

`rpm: 0` with a positive `duration_s` holds the pump **stopped** for that long (sent to the motor as the dedicated Stop command), even if the schedule says run. The firmware clamps `rpm` to at most 3450 but does **not** enforce the motor's 600 RPM minimum (Evo range is 600-3450 per the install manual) — callers should avoid 1-599.

When the timer runs out, control falls straight through to a normal schedule lookup *for whatever time it is at that moment* — not wherever the schedule happened to be when the override started. There's no separate "resume" step to account for.

### Examples

Run at 3000 RPM for 20 minutes:

```sh
mosquitto_pub -t century-connect/pump/override/set -m '{"rpm": 3000, "duration_s": 1200}'
```

Cancel an override early, resume the schedule now:

```sh
mosquitto_pub -t century-connect/pump/override/set -m '{"rpm": 0, "duration_s": 0}'
```

Stop the pump for 30 minutes (e.g. to clean the basket), then resume the schedule:

```sh
mosquitto_pub -t century-connect/pump/override/set -m '{"rpm": 0, "duration_s": 1800}'
```

### Home Assistant

A ready-to-install HA package lives at [`homeassistant/packages/century_connect_override.yaml`](../homeassistant/packages/century_connect_override.yaml), with a matching dashboard card at [`homeassistant/dashboard/pump_override_card.yaml`](../homeassistant/dashboard/pump_override_card.yaml). No firmware changes needed. It provides:

- `input_number.pump_override_rpm` (0-3450, 0 = stop) and `input_number.pump_override_minutes` sliders
- `script.pump_override` (fields `rpm`, `minutes`; clamps 1-599 up to 600), plus `script.start_pump_override` (uses the sliders), `script.cancel_pump_override`, and two one-tap presets (boost 3000 RPM / 20 min, stop / 30 min)
- `binary_sensor.pump_override_active` and `sensor.pump_override_remaining`, marked unavailable when the device's LWT reports offline

Minimal version, if you'd rather paste it into `configuration.yaml` directly:

```yaml
input_number:
  pump_override_rpm:
    name: Override RPM
    min: 0          # 0 = hold stopped; avoid 1-599 (below motor minimum)
    max: 3450
    step: 50
  pump_override_minutes:
    name: Override duration (minutes)
    min: 1
    max: 180
    step: 1

script:
  start_pump_override:
    alias: Start pump override
    sequence:
      - action: mqtt.publish
        data:
          topic: century-connect/pump/override/set
          payload: >
            {"rpm": {{ states('input_number.pump_override_rpm') | int }},
             "duration_s": {{ (states('input_number.pump_override_minutes') | int) * 60 }}}

  cancel_pump_override:
    alias: Cancel pump override
    sequence:
      - action: mqtt.publish
        data:
          topic: century-connect/pump/override/set
          payload: '{"rpm": 0, "duration_s": 0}'
```

## Priming

Whenever the pump is confirmed stopped and is about to be commanded to run, the firmware automatically runs a brief cycle at maximum RPM first — clearing trapped air from the pump basket and suction line, exactly like the motor's own built-in schedules do. This happens on its own; there's no topic to trigger it directly, only to configure how long it lasts.

| Topic | Direction | Payload | Retained | Notes |
|---|---|---|---|---|
| `century-connect/pump/priming` | state | JSON `{active, remaining_s}` | no | `remaining_s` only present when `active` is `true`. |
| `century-connect/pump/priming/duration/set` | command | plain integer seconds | no | Clamped 0-600. Only affects the *next* priming cycle, not one already in progress. |
| `century-connect/pump/priming/duration` | state | plain integer seconds, echoed back | yes | Persisted in NVS — survives reboot. Defaults to 60s. |

> [!NOTE]
> Priming always runs at the motor's max RPM (3450), regardless of what the schedule or override actually wants — that target takes over automatically once priming finishes. If the desired state changes back to stopped mid-prime (an override gets cancelled, say), priming aborts early rather than needlessly finishing out the cycle.

### Examples

Shorten priming to 30 seconds:

```sh
mosquitto_pub -t century-connect/pump/priming/duration/set -m '30'
```

Home Assistant binary sensor — "pump is priming":

```yaml
mqtt:
  binary_sensor:
    - name: Pump priming
      state_topic: century-connect/pump/priming
      value_template: "{{ value_json.active }}"
      payload_on: true
      payload_off: false
```

## Debug topics

Not needed for normal HA use, but useful if something looks wrong — every raw RS-485 frame the device sends and whatever comes back, as hex.

| Topic | Direction | Payload | Retained |
|---|---|---|---|
| `century-connect/debug/tx` | state | hex bytes, e.g. `10 02 78 44 00 60 22 50 10 03` | no |
| `century-connect/debug/rx` | state | hex bytes, or `(no response)` | no |

## Limits & ranges

| | |
|---|---|
| Max RPM | 3450 |
| Min useful RPM | ~600 |
| Schedule entries | 16 max |
| Priming duration | 0-600s |
| Poll interval | ~3s |
| Time format | `"HH:MM"` |

600 RPM is the motor's documented practical minimum for continuous operation, not an enforced floor in the firmware itself — the firmware will accept and command anything from 0 to 3450.

## Home Assistant patterns

A starting point for entities — adapt freely.

Core sensors:

```yaml
mqtt:
  sensor:
    - name: Pump RPM
      state_topic: century-connect/pump/rpm
      unit_of_measurement: RPM
      state_class: measurement

    - name: Pump power draw
      state_topic: century-connect/pump/watts
      unit_of_measurement: W
      device_class: power
      state_class: measurement

  binary_sensor:
    - name: Pump running
      state_topic: century-connect/pump/status
      payload_on: "running"
      payload_off: "stopped"

    - name: Pump controller online
      state_topic: century-connect/status
      payload_on: "online"
      payload_off: "offline"
      device_class: connectivity
```

Override remaining time, as a countdown-friendly sensor:

```yaml
mqtt:
  sensor:
    - name: Pump override remaining
      state_topic: century-connect/pump/override
      value_template: "{{ value_json.remaining_s | default(0) }}"
      unit_of_measurement: s
```

> [!TIP]
> There's no native Home Assistant widget for editing a list of time/RPM breakpoints, so the pragmatic approach is a `text` helper holding raw schedule JSON plus a script to publish it (shown under [Schedule examples](#examples)). A custom Lovelace card is a nicer long-term answer if the JSON-box approach feels too raw for daily use.
