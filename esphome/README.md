# Century Connect ESPHome external component

Control a Century VGreen Evo (or other Century/Regal motor with **Century
Connect**) variable-speed pool pump motor from Home Assistant, over RS-485 —
no Jandy/Hayward/Pentair automation panel required.

## Is this for your motor?

Century Connect-equipped motors select their automation protocol with **two**
DIP switches (#3 and #4) in the motor's top box. This component targets
**Schedule Set D — Century Connect Automation Mode**, DIP #3 **ON** and #4
**ON**.

If your motor instead has a **single** DIP switch that puts it into a
standalone Modbus mode, you have an older, pre-Century-Connect motor
generation, and this component is the wrong one — see
[gazoodle/CenturyVSPump](https://github.com/gazoodle/CenturyVSPump) instead,
which targets exactly that generation.

## Status

Protocol bring-up (status, watts, and the `Go` command that's required for
the motor to actually run rather than just acknowledge commands) is ported
and compiles clean. **Not yet flashed or verified against real hardware** —
see the parent repo's `CLAUDE.md` for the full verification history against
the Arduino/MQTT implementation this was ported from, and `docs/schedule.json`
/ `docs/MQTT_API.md` for a working reference of the full feature set (schedule,
priming, override) this component is being brought up to parity with.

## Usage

```yaml
external_components:
  - source:
      type: git
      url: https://github.com/screamnAbdab/esp32-century-connect
      ref: main
    components: [century_connect]
    refresh: 1d
```

See `example.yaml` in this directory for a full working configuration.

## Credit

Protocol reverse-engineering leans heavily on real captured RS-485 traffic
from the [aqualinkd](https://github.com/aqualinkd/AqualinkD) project (a
genuine Jandy panel talking to a genuine Jandy ePump) — Century Connect's
"Jandy dialect" shares the same frame format, checksum, and function codes.
Full derivation and verification notes in the parent repo's `CLAUDE.md`.
