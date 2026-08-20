# esp32-century-connect

ESP32 firmware to control a Century VGreen Evo variable-speed pool pump motor over RS-485, without going through a Jandy/Hayward/Pentair pool automation panel. **End goal: control/monitor the pump from Home Assistant** — the firmware needs to expose pump state (RPM, watts, running/stopped) and accept speed/run commands in a form Home Assistant can consume (MQTT discovery and/or ESPHome native API are the likely candidates; not yet decided).

## Status: Jandy protocol CONFIRMED against real hardware (2026-08-20) — ping frame round-tripped byte-for-byte correctly. Next: build real control/state logic (RPM, watts, status, stop) and the actual HA MQTT integration on top of the now-verified protocol.

## Development environment

PlatformIO is not installed system-wide — this is a Gentoo system with an externally-managed Python, so `pip install` at the system level is blocked. Instead, PlatformIO (and `paho-mqtt`, used for ad-hoc MQTT verification from the shell) live in a dedicated venv at `~/.platformio-venv`. Use `~/.platformio-venv/bin/pio ...` for all builds/uploads (e.g. `~/.platformio-venv/bin/pio run --target upload --upload-port /dev/ttyACM0`).

The AtomS3 Lite enumerates as `/dev/ttyACM0` via its native USB-Serial/JTAG peripheral (no separate USB-UART bridge chip). Opening this port resets the chip (hardware auto-reset behavior tied to USB control requests, same mechanism esptool uses for flashing) — `pio device monitor` handles this correctly via a real TTY, but a plain pyserial script reading through a non-interactive shell will just see ROM boot messages and then silently miss the app's own output if it tries to reopen/retry on error, because reopening re-triggers the reset. **For checking whether the firmware itself is alive and working, prefer subscribing to the MQTT status/debug topics over fighting this serial quirk** (see below) — that's exactly why the `century-connect/status` topic exists.

**MQTT broker auth gotcha (found 2026-08-20)**: Home Assistant's Mosquitto add-on does not use standard HA login users for MQTT auth by default — it has its own separate login list, configured under Settings → Add-ons → Mosquitto broker → Configuration tab. `include/secrets.h`'s `MQTT_USER`/`MQTT_PASSWORD` must match an entry there, not an HA account.

## Hardware

- **MCU**: M5Stack AtomS3 Lite (ESP32-S3, dual-core LX7 @240MHz, 512KB SRAM, 8MB flash, USB-C, Wi-Fi). Ordered.
- **RS-485 transceiver**: M5Stack Atomic RS485 Base (SP3485EN transceiver, SOP-8). Officially listed by M5Stack as compatible with AtomS3 Lite. Ordered, arrived.
  - Has a built-in DC-DC step-down (6-24V in) to power the Atom from the RS-485 connector's line voltage — likely means no separate PSU is needed, *if* the motor's Century Connect connector carries 12V on the R wire (confirmed present on older/pre-Century-Connect VGreen motors; not yet confirmed on this Evo — check with a multimeter across R/G before wiring in, see Physical Wiring section below).
  - **DE/RE (direction control): confirmed via M5Stack's official schematic (docs.m5stack.com/en/atom/Atomic%20RS485%20Base, PDF updated 2026-08-05) — there is no MCU-controlled direction pin.** RE̅/DE on the SP3485EN are driven on-board by a transistor circuit (Q1, SS8050) gated off the RS485_TX line itself, with a 4.7KΩ pull-up (R3) — a self-contained auto-direction circuit. The 5-pin header to the ATOM carries only `3V3 / RS485_RX / RS485_TX / 5V / GND`, confirming no enable signal is exposed. Firmware implication: just write to the UART, no `pinMode`/`digitalWrite` direction toggling needed. **Resolved 2026-08-20**: confirmed against real hardware — no self-echo observed. The RX buffer contained exactly the expected ACK bytes with nothing extra in front, so the transistor-gated circuit switches cleanly enough in practice; no echo-stripping logic needed in the parser.
  - No onboard 120Ω termination resistor (fine for our short point-to-point run: controller directly to one pump).
- **Motor**: Century VGreen Evo variable speed pool pump motor (Regal Rexnord / Century brand), current generation with CEC-2021-compliant schedules and Century Connect™ support.

## The motor's RS-485 modes (from the official Evo install manual)

Two DIP switches (#3, #4) in the motor's top box select one of 4 modes ("Schedule Sets"). All 4 positions are accounted for — there is no separate/generic "Modbus mode" on this motor generation:

| #3 | #4 | Mode |
|---|---|---|
| OFF | OFF | Schedule Set A — standalone on/off timer schedules |
| ON | OFF | Schedule Set B — CEC 2021 compliant schedules |
| OFF | ON | Schedule Set C — Water Feature Mode (manual RPM via button, no schedule) |
| ON | ON | **Schedule Set D — Century Connect™ Automation Mode** (RS-485 automation) |

Only Schedule Set D exposes RS-485 automation control. This supersedes an older/different DIP scheme (documented in third-party projects for pre-"Century Connect" firmware) that had a dedicated standalone Modbus mode behind a different switch — that mode does not exist in this DIP layout.

**Important**: Do not assume forum/GitHub research about "VGreen"/"VGreen Evo" Modbus mode applies to this motor without checking the DIP switch story matches — Century changed the automation approach ~18 months after the Evo's launch when Century Connect was introduced.

## Protocol decision: emulate a Jandy ePump

Century Connect Automation Mode is not one fixed protocol — search evidence indicates the motor's RS-485 receiver auto-detects and responds to any of three distinct wire protocols (Jandy, Pentair, or Hayward automation-system dialects), matching whichever brand of automation panel is talking to it. The install manual's wiring diagrams confirm three separate pin-mapping conventions for Hayward (OmniLogic/ProLogic/OmniPL/EcoStar), Jandy/Fluidra (iAqualink/AquaLink RS/iQPump/JEP-R), and Pentair (EasyTouch/Intellitouch), all using the same 4-wire R/B/Y/G connector.

We chose to implement the **Jandy ePump protocol** as the primary target (over Pentair or Hayward) because:
- It has the strongest verification: real captured RS-485 traffic between a genuine Jandy panel and a genuine Jandy ePump exists in the `aqualinkd` open-source project (`source/epump.h`), and the checksum/RPM-scaling math was independently hand-verified against those raw bytes (see below).
- Its function-code numbering (0x41-0x46) is **numerically identical** to the Regal "Gen3 EPC Modbus" protocol used on older/non-Evo VGreen motors (documented in a leaked Regal PDF, checked into the `gazoodle/CenturyVSPump` repo, and reimplemented in the `mstovenour/vgmotor` Python project) — including the same RPM ×4 scaling factor. This strongly suggests Century built one motor-control core and Century Connect's Jandy dialect is its most direct/native exposure.
- Simpler framing than Pentair (single-byte checksum vs 16-bit) and better-documented than Hayward's HUA protocol (which we could not independently verify from a primary source — treat any Hayward packet format found online as unverified).

Pentair was the fallback plan if Jandy framing didn't get a response on the bench — no longer needed, see below.

**CONFIRMED against real hardware 2026-08-20.** The ping frame (`10 02 78 41 CB 10 03`) sent from the actual firmware to the actual motor (Schedule Set D, DIP #3/#4 ON) got back `10 02 00 01 41 00 54 10 03` — an exact byte-for-byte match to the predicted ACK, with no leading self-echo garbage. This confirms, all at once: the Jandy frame format and checksum math, the 9600 8N1 serial settings, the DE/RE auto-direction circuit (no self-echo interference observed), and the R/B/Y/G wiring inference (R=+12V/B=Data+/Y=Data-/G=Ground — also independently confirmed by labels on the motor's own connector matching B→A/Y→B on the Atomic RS485 Base, no swap needed). The Jandy ePump protocol spec below can now be treated as verified, not hypothesized — safe to build real control logic (RPM/watts/status/stop) on top of it.

## Jandy ePump protocol spec (verified against real captured traffic)

Source: `aqualinkd` project (github.com/sfeakes/aqualinkd), `source/epump.h` contains real logged RS-485 traffic between a Jandy AquaLink panel and a physical Jandy ePump. Checksum and RPM-scaling formulas below were derived and hand-verified by summing raw bytes from multiple real captured frames — not just copied from the repo's (AI-generated) `JANDY_RS485_PROTOCOL.md` doc, which got the checksum span wrong (see note).

**Serial settings**: 9600 baud, 8N1, half-duplex. (Confirmed via multiple `aqualinkd` community discussions referencing Jandy RS-485 bus settings — not from a captured-traffic primary source like the byte-level spec below, so treat as "well-corroborated" rather than "hand-verified.")

**Frame format**: `[0x10 DLE] [0x02 STX] [DEST] [CMD] [DATA...] [CHECKSUM] [0x10 DLE] [0x03 ETX]`

**Checksum**: sum of every byte from the leading `0x10` through the last data byte (inclusive), mod 256. (Note: `aqualinkd`'s own `JANDY_RS485_PROTOCOL.md` claims the sum starts at DEST, excluding DLE/STX — that is wrong; verified against 3 real frames that the sum must start at the leading DLE byte.)

**Pump device address**: `0x78` for motor/address 1 (range `0x78`-`0x7B` for addresses 1-4, matching the manual's "set numeric address 1-4" step for multi-pump Jandy/Pentair setups). Master/controller address is `0x00`.

**Function codes** (verified against real captures):

| CMD | Direction | Purpose | Data / response format |
|---|---|---|---|
| 0x41 | Master→Pump | Ping/keepalive | no data → pump replies with ACK (CMD 0x01, echoing 0x41) |
| 0x42 | Master→Pump | Stop | no data → ACK |
| 0x43 | Master→Pump | Status | reply CMD 0x1F, data[0]=echo of 0x43, data[1]=mode byte (0x0B = running — same code as `vgmotor`'s `MODE_RUN_VECTOR`) |
| 0x44 | Master→Pump | Get/Set RPM | reply CMD 0x1F, data = [orig_cmd, reserved, lo_byte, hi_byte, ...]; RPM = `(hi_byte*256 + lo_byte) / 4` (verified: bytes `0x60,0x27` → `(0x27*256+0x60)/4 = 2520 RPM`, matches logged "SET TO 2520 RPM") |
| 0x45 | Master→Pump | Get/Set Watts | reply CMD 0x1F, data = [orig_cmd, reserved, hi_byte, lo_byte, ...]; Watts = `hi_byte*256 + lo_byte` (verified: bytes `0x05,0x1D` → `5*256+29 = 1309W`, matches logged value) |
| 0x46 | Master→Pump | Read ID | reply CMD 0x20, data contains ASCII version string, e.g. `"0020"` |

Example verified frames (hex, `\|`-delimited as logged):
```
Ping:        10 02 78 41 cb 10 03            → 10 02 00 01 41 00 54 10 03  (ACK)
Set RPM:     10 02 78 44 00 60 27 55 10 03   → 10 02 00 1f 44 00 60 27 00 fc 10 03  (2520 RPM)
Set Watts:   10 02 78 45 00 05 d4 10 03      → 10 02 00 1f 45 00 05 1d 05 9d 10 03  (1309 W)
Read ID:     10 02 78 46 00 00 03 d3 10 03   → 10 02 00 20 46 00 00 03 30 30 32 30 00 00 3d 10 03  ("0020")
```

## Physical wiring to the motor (R/B/Y/G connector)

The motor's RS-485 connector in the top box is a 4-terminal block labeled **R / B / Y / G** directly on the board (per the Century manual's photo). The manual's Jandy/Hayward/Pentair wiring diagrams route a real automation panel's own pin numbering to these 4 letters — but since we're building a device that *acts as* the panel (not connecting a real one), that panel-side pin-crossing table doesn't apply to us; we wire straight into R/B/Y/G in their fixed electrical role.

**CONFIRMED 2026-08-20**: `R = +12V power, B = Data+, Y = Data-, G = Ground`. Originally inferred from the `aqualinkd` project wiki's Jandy panel pinout (color initials spelling R-B-Y-G) — now doubly confirmed: the motor's own connector has labels mapping B→A and Y→B on the Atomic RS485 Base, and real end-to-end communication succeeded with this wiring on the first attempt, no swapping needed. The board also powered on successfully from the motor's R/G line (through the base's onboard DC-DC), confirming the 12V presence without needing a separate standalone multimeter check.

Practical wiring plan: `R → Atomic RS485 Base 12-24V in`, `G → GND`, `B/Y → the base's A/B data terminals` (which of B/Y maps to which of A/B is low-risk to get backwards — worst case is no communication, not hardware damage, since it's just a differential pair; try both orientations if the first doesn't get a response).

**Wire gauge (2026-08-20)**: 22 AWG stranded, twisted pair for B/Y (data). Stranded, not solid — avoids fatigue-cracking from motor vibration over time (rules out plain CAT5/6, which is usually solid-core). 22 AWG has ample margin for both the data pair and the R/G power pair, since the AtomS3's draw is well under 500mA even at peak. Twist B/Y together for noise immunity against the motor drive's electrical noise; R/G doesn't need twisting. Run stays short (point-to-point, no termination resistor needed either way, per above). Use outdoor/UV-resistant insulation for any segment run outside the equipment enclosure.

## Key reference repos (cloned into scratchpad during research, not vendored into this repo yet)

- `github.com/sfeakes/aqualinkd` — Jandy/Pentair RS-485 daemon; `source/epump.h` has the real captured ePump traffic this project's protocol spec is based on. `source/devices_pentair.c/h` has the Pentair fallback protocol.
- `github.com/mstovenour/vgmotor` — Python/pymodbus implementation of the older Regal "Gen3 EPC Modbus" protocol (0x41-0x46, 0x64-0x65 function codes). Confirms the same function numbering and RPM×4 scaling as the Jandy ePump protocol above — good cross-reference for anything Jandy framing doesn't cover (e.g. EVO config/schedule read-write, which has no Jandy equivalent).
- `github.com/gazoodle/CenturyVSPump` — ESPHome component for the older/non-Evo standalone Modbus mode; includes the leaked Regal "Gen3 EPC Modbus Communication Protocol Rev4.17" PDF (`docs/`). Not directly usable (targets older DIP-switch scheme, requires a patched ESPHome modbus fork), but the PDF is a useful reference.
- Century VGreen Evo official install manual, `CENTURY-VGREEN-INSTALL-AND-OP-MANUAL-SQ.pdf` (images.inyopools.com) — source of the DIP switch table and Century Connect wiring diagrams above. **Note**: a different, shorter PDF also circulates under the same product name (`EVQ225.pdf`, also on inyopools.com) that omits the Century Connect / Schedule Set D / automation-wiring sections entirely — confirmed by direct comparison 2026-08-20. If re-fetching this reference, verify the table of contents includes "4.5.5 Schedule Set D (Century Connect™ Automation Mode)" before trusting it.

## Firmware framework & Home Assistant integration decision (2026-08-09)

**Decided**: PlatformIO + Arduino framework, standalone sketch, HA integration via MQTT with HA MQTT discovery — not an ESPHome external component (yet).

Rationale:
- Arduino's `HardwareSerial` API makes RS-485 half-duplex + DE/RE pin handling straightforward, and it's what the reference repos (`esp32-pentair-controller`, `Zuntara/Arduino.Pentair`) already use — useful for cross-checking framing/timing quirks. Raw ESP-IDF would add boilerplate (wifi/mqtt) without a clear benefit at this stage.
- The Jandy protocol spec was, at the time of this decision, still an unverified hypothesis against real hardware — **now confirmed 2026-08-20, see the Protocol decision section above.** A standalone sketch with a bare `loop()` and debug output gave the fastest iteration loop for bench-verifying byte-level framing and DE/RE timing — no fighting an ESPHome component lifecycle while also debugging the protocol.
- Now that the Jandy frames are confirmed working on real hardware, porting the verified protocol logic into an ESPHome external component (to get OTA/web UI/native HA API for free) is a much smaller, lower-risk step than doing both at once — worth reconsidering once the MQTT-based control/state firmware below is solid.

## Bring-up debug channel: MQTT, not USB serial (2026-08-20)

The pool equipment pad has no laptop access for a wired USB-serial bring-up session, so the ping-test sketch reports over WiFi/MQTT instead of (or in addition to) USB serial. This isn't throwaway work — it's the same MQTT integration item 4 always needed, just built now instead of after protocol verification. Verified viable: a Shelly device already lives at the pad on WiFi, integrated with HA (weak but functional signal) — confirms WiFi reachability without needing a fresh site test. An MQTT broker (HA's Mosquitto add-on) is already running.

Debug topics (bring-up only, not the eventual pump-state/control topics): `century-connect/debug/tx`, `century-connect/debug/rx` — raw hex of each ping frame sent and whatever came back. View with a phone MQTT client (e.g. MQTT Explorer/IoT MQTT Panel) subscribed to `century-connect/debug/#`.

## Completed (original open items, all closed 2026-08-20)

1. ~~Verify hardware~~ — done. DE/RE confirmed via official schematic; R/G 12V confirmed by the board successfully powering on from the motor's line (superseded the standalone multimeter check).
2. ~~Bench-test the Jandy ping frame~~ — done, confirmed byte-for-byte against real hardware. See the Protocol decision and Physical wiring sections above for full detail. Two-stage test plan used (isolate firmware/WiFi/MQTT from motor/protocol issues): Stage 1 (desk, USB power, no motor) proved firmware+WiFi+MQTT; Stage 2 (at the pad, wired to motor) proved the protocol itself.
3. ~~Decide on firmware framework~~ — done, see decision above.
4. ~~Scaffold the ESP32 project~~ — done: `platformio.ini` (board `m5stack-atoms3`), `src/main.cpp`, WiFi+MQTT wired in from the start.

## Open items / next steps (as of 2026-08-20, post-protocol-verification)

1. Extend `src/main.cpp` beyond the ping-only bring-up sketch: implement the other Jandy commands (0x43 status, 0x44 get/set RPM, 0x45 get/set watts, 0x46 read ID) with real parsing of the response payloads (not just raw hex passthrough) into RPM/watts/running values.
2. Design the actual HA-facing MQTT topic structure and discovery config — distinct from the bring-up-only `century-connect/debug/tx`+`rx` topics. Needs: state topics (RPM, watts, running/stopped), a command topic for setting RPM/stop, and HA MQTT discovery messages so the pump shows up as a proper entity rather than requiring manual YAML.
3. Decide the polling/control loop shape: how often to poll status/RPM/watts from the motor, and how command messages from HA get turned into 0x44/0x42 frames sent to the motor.
4. Longer-term: revisit the ESPHome external component port (deferred per the framework decision above) once the MQTT control/state firmware is solid.
