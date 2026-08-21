# Persistent mock pump (for HA dashboard/card prototyping)

Runs the real `century_connect` component against a simulated pump, with no
physical hardware, so you can add a device to your actual Home Assistant
instance and build/test dashboards (e.g. a scheduling card) against
something that behaves like a live pump.

```
~/.platformio-venv/bin/python3 run_demo.py
```

Then in Home Assistant: Settings -> Devices & Services -> Add Integration ->
ESPHome. It should be discoverable via mDNS as `century-connect-demo`; if
not, add manually using this machine's IP and port `6053`.

Simulates one full compressed day every 10 minutes (`CYCLE_SECONDS` in
`run_demo.py`), looping forever, following the shape of the real schedule in
`docs/schedule.json`. Ctrl-C to stop.

**Currently exposes only what Phase 1 of the component provides**: `Pump
Watts (DEMO)` and `Pump Running (DEMO)`. There's no schedule-editing entity
yet -- that doesn't exist until Phase 2 (schedule/priming/override) is
built. This is useful today for prototyping things like history graphs or
automations against the two read-only sensors; a real scheduling card needs
Phase 2's entities to exist first.

**Watts values**: RPM 2650 -> 747W and RPM 3450 -> 1538W are real captures
from the actual motor. The other simulated schedule speeds don't have a
real capture on file, so their watts are a cube-law (pump affinity law)
*estimate* calibrated off those two real points -- not verified real data,
just enough to make a demo chart look physically plausible.

Remove the device from Home Assistant when you're done with it (Settings ->
Devices & Services -> Century Connect Pump (DEMO) -> Delete), and stop the
script -- it doesn't need to be left running.
