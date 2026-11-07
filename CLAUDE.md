# esp32-century-connect

ESP32 firmware to control a Century VGreen Evo variable-speed pool pump motor over RS-485, without going through a Jandy/Hayward/Pentair pool automation panel. **End goal: control/monitor the pump from Home Assistant** — the firmware needs to expose pump state (RPM, watts, running/stopped) and accept speed/run commands in a form Home Assistant can consume (MQTT discovery and/or ESPHome native API are the likely candidates; not yet decided).

## Status: end-to-end pump control CONFIRMED against real hardware (2026-08-20) — the schedule engine, priming, and override all drive the real motor correctly, visually/audibly confirmed running by the user, not just protocol-level ACKs. Next: Home Assistant MQTT discovery integration (see docs/MQTT_API.md for the topic surface to build it on).

**Deployed firmware: `mqtt-v0.2.3`** (Arduino/PlatformIO, `src/main.cpp`) — this is the exact git tag currently flashed to the physical device at the pad. `main` may be ahead of this (e.g. in-progress ESPHome work below) without that being what's actually running the motor. **Update this line every time a build is flashed to the real hardware** (OTA or USB) — tag the commit at flash time (`git tag -a mqtt-vX.Y.Z <commit>`) and record it here, so a future session (or a future patch) knows the true baseline to branch from instead of guessing from `main` HEAD.

## Development environment

PlatformIO is not installed system-wide — this is a Gentoo system with an externally-managed Python, so `pip install` at the system level is blocked. Instead, PlatformIO (and `paho-mqtt`, used for ad-hoc MQTT verification from the shell) live in a dedicated venv at `~/.platformio-venv`. Use `~/.platformio-venv/bin/pio ...` for all builds/uploads (e.g. `~/.platformio-venv/bin/pio run --target upload --upload-port /dev/ttyACM0`).

The AtomS3 Lite enumerates as `/dev/ttyACM0` via its native USB-Serial/JTAG peripheral (no separate USB-UART bridge chip). Opening this port resets the chip (hardware auto-reset behavior tied to USB control requests, same mechanism esptool uses for flashing) — `pio device monitor` handles this correctly via a real TTY, but a plain pyserial script reading through a non-interactive shell will just see ROM boot messages and then silently miss the app's own output if it tries to reopen/retry on error, because reopening re-triggers the reset. **For checking whether the firmware itself is alive and working, prefer subscribing to the MQTT status/debug topics over fighting this serial quirk** (see below) — that's exactly why the `century-connect/status` topic exists.

**MQTT broker auth gotcha (found 2026-08-20)**: Home Assistant's Mosquitto add-on does not use standard HA login users for MQTT auth by default — it has its own separate login list, configured under Settings → Add-ons → Mosquitto broker → Configuration tab. `include/secrets.h`'s `MQTT_USER`/`MQTT_PASSWORD` must match an entry there, not an HA account.

**OTA updates (added 2026-08-20)**: the firmware now includes `ArduinoOTA`, so once it's running with this build or later, future updates don't require physically retrieving the device from the motor and plugging in USB — `~/.platformio-venv/bin/pio run --target upload --upload-port century-connect.local` (mDNS hostname) works over WiFi instead. Requires `OTA_PASSWORD` in `include/secrets.h` (gitignored, not committed). This is chicken-and-egg for the very first flash of an OTA-capable build — that one still has to go over USB — but every flash after that can be OTA. Don't OTA-flash while physically wired to the motor without having already validated the build some other way (e.g. `pio run` compiles clean) — an OTA push that bricks the firmware would require a physical USB recovery trip anyway, same as before.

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
| 0x41 | Master→Pump | **"Go"** (originally assumed ping/keepalive — see note below) | no data → pump replies with ACK (CMD 0x01, echoing 0x41) |
| 0x42 | Master→Pump | Stop | no data → ACK |
| 0x43 | Master→Pump | Status | reply CMD 0x1F, data[0]=echo of 0x43, data[1]=mode byte (0x0B = running — same code as `vgmotor`'s `MODE_RUN_VECTOR`) |
| 0x44 | Master→Pump | **Set RPM** (not a passive get — see note below) | data = [reserved=0x00, lo_byte, hi_byte] where `raw = RPM*4, lo=raw&0xFF, hi=(raw>>8)&0xFF`; reply CMD 0x1F, data = [orig_cmd, reserved, lo_byte, hi_byte, ...]; confirmed RPM = `(hi_byte*256 + lo_byte) / 4` (verified: bytes `0x60,0x27` → `(0x27*256+0x60)/4 = 2520 RPM`, matches logged "SET TO 2520 RPM") |
| 0x45 | Master→Pump | Get Watts (read-only) | data = fixed `[0x00, 0x05]` (a query parameter, not a settable value — see note below); reply CMD 0x1F, data = [orig_cmd, reserved, param_echo=0x05, lo_byte, hi_byte]; Watts = `hi_byte*256 + lo_byte` (i.e. `data[4]*256 + data[3]` — see correction below) |
| 0x46 | Master→Pump | Read ID | reply CMD 0x20, data contains ASCII version string, e.g. `"0020"` |

**0x44 vs 0x45 asymmetry (found 2026-08-20, via `devices_jandy.c` + the full `epump.h` capture log, not just the single example frames)**: these are NOT symmetric "get/set" pairs as originally assumed.
- **0x44 (RPM) is fundamentally a set command.** `devices_jandy.c`'s `processPacketToJandyPump()` logs every real panel 0x44 message as `"ControlPanel request Pump ID 0x.. set RPM to %d"` — there is no distinct read-only variant anywhere in the reference source. The real panel continuously resends the *same* target RPM every ~5-11s as an apparent heartbeat/keep-setpoint-alive pattern, not a one-time "set and forget." Sending 0x44 with a blank/zero payload to "just check" RPM would very plausibly be interpreted as **commanding 0 RPM (stop)** — never do this. **Firmware policy**: only send 0x44 when the user has explicitly requested a specific target speed; treat "stop" as the dedicated 0x42 command, not RPM=0 via 0x44 (that path is unverified).
- **0x45 (Watts) is genuinely read-only in practice.** The real panel sends the identical request data (`00 05`) every single poll while only the reply's watts value changes — consistent with watts being a measured, not commandable, quantity (you can't sensibly "set" a motor's power draw). Safe to poll freely with the fixed `[0x00, 0x05]` payload.

**Watts decode was wrong, corrected 2026-08-21.** The formula above (`data[2]/data[3]`) was "verified" against exactly one example frame (`0x05,0x1D` → 1309W) — but that frame had `data[2]` and `data[4]` both coincidentally equal to `0x05`, which masked an off-by-one error. Cross-checking multiple real `epump.h` frames against their own logged PDA `WATTS: nnn` display lines (not just the doc's cited example) showed the true value is `data[3]`/`data[4]`, not `data[2]`/`data[3]` — `data[2]` is just an echo of the `0x05` query sub-parameter we send, not part of the answer. This single bug explained two things that had looked like separate mysteries: watts appearing to read *higher* at lower commanded RPM (the original motivation for this whole investigation), and watts appearing "stuck" at a fixed ~1280W regardless of run state (see the `commandStop()` note above, which is now believed to have been working around this decode bug rather than a real motor quirk — the override there is harmless to leave in place but is no longer load-bearing). Re-decoded with the correct formula, real captures scale sensibly with RPM (0W stopped, 747W at 2650 RPM, ~1538W at 3450 RPM). Fixed in `src/main.cpp`'s `pollWatts()`.

**0x41 is "Go," not just ping/keepalive — CONFIRMED against real hardware 2026-08-20.** First real-hardware test of the schedule engine (see Schedule engine bench-verified entry) got clean, checksum-valid `0x44` ACKs confirming the requested RPM — but the pump never physically ran (confirmed by direct observation: no sound, motor never started, despite solid-green "connected" LED and no fault flash code). A web search surfaced a claim that the Jandy RS-485 protocol uses `0x41` for **"Go"**, distinct from a passive ping — cross-checked against the full `epump.h` capture log, which confirms `0x41` is sent *continuously and repeatedly* throughout an entire real Jandy panel↔ePump session (~every 11s, round-robin with status/RPM/watts), not once at the start. The schedule-engine rewrite had dropped `0x41` entirely in favor of just `0x43`/`0x44`/`0x45`/`0x42`, unlike the original ping-test bring-up sketch which sent it every cycle. Added back as `sendGo()` in `src/main.cpp`, called every poll cycle alongside status/watts.

**Fix confirmed against real hardware, same day.** With `sendGo()` added: the motor's status mode byte flipped to `0x0B` ("running") for the first time ever seen from this motor, watts readings became dynamic (1490-1517W while priming at 3450 RPM, vs. a flat 1280W baseline previously — which turned out to just be the genuine idle draw, not a bug), priming correctly did NOT re-trigger after settling (the repeat-priming loop we saw on the bench and on the first real-hardware attempt is resolved now that real "running" confirmation works), and the pump was **directly, visually/audibly confirmed running** by the user. This also retroactively confirms the original `0x0B = running` mode-byte interpretation was correct all along — it simply could never become true without `Go` present.
- **Open question, untested**: whether the motor's "Communication lost" fault (error #6 in the manual's fault table) is triggered by RPM-setpoint silence specifically, or satisfied by any periodic traffic (e.g. status polling alone). Current firmware assumes the conservative case (continuous RPM resend required, matching the real panel) rather than testing the weaker hypothesis first.

Example verified frames (hex, `\|`-delimited as logged):
```
Ping:        10 02 78 41 cb 10 03            → 10 02 00 01 41 00 54 10 03  (ACK)
Set RPM:     10 02 78 44 00 60 27 55 10 03   → 10 02 00 1f 44 00 60 27 00 fc 10 03  (2520 RPM)
Set Watts:   10 02 78 45 00 05 d4 10 03      → 10 02 00 1f 45 00 05 1d 05 9d 10 03  (1309 W)
Read ID:     10 02 78 46 00 00 03 d3 10 03   → 10 02 00 20 46 00 00 03 30 30 32 30 00 00 3d 10 03  ("0020")
```

## Motor button / freeze protection in Set D (from the Evo manual §4.5.5, checked 2026-11-07)

Source: the full Evo install manual (copy at `eztestpools.com/content/MGT-60-4050-1-ig.pdf`, contains §4.5.5 pp.16-22).
- **Button is disabled in Set D**: "While connected to an automation system in Schedule Set D, the light ... will be continuously lit. All control functionality of the button user interface will be disabled." No local start/stop/speed/pause.
- **Only remaining button functions in Set D**: set RS-485 address (press-and-hold 3s → press 1-4 times → hold 3s) and check address (press 3 times → light blinks N). Address N maps to `0x77+N`; the firmware hardcodes `0x78` (address 1), so an accidental re-address would make the motor stop answering — re-address to 1 to recover.
- **Service Mode** (button start/stop at 2750 RPM) exists but is only triggered from a Pentair EasyTouch/Intellitouch panel; not available under our Jandy emulation.
- **"While in Schedule Set D, both Freeze Protection and priming are disabled."** Priming is already handled in firmware (see Priming). **Freeze protection is not implemented in either firmware** — the automation side is responsible for it.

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

## Status/watts/RPM telemetry and persistent schedule engine (2026-08-20)

`src/main.cpp` now goes well beyond the ping-only bring-up sketch. It polls status (0x43) and watts (0x45) every `POLL_INTERVAL_MS` (3s), and — new — is the actual control authority for the pump via a **persistent, offline-resilient 24-hour schedule**, not just a manual RPM command. Design driven directly by the user's requirement: the pump must keep running its schedule even if it loses WiFi/HA connectivity.

**Schedule**: JSON array of `{"time":"HH:MM","rpm":N}` breakpoints — "from this time until the next entry, run at this RPM." Stored in NVS flash (`Preferences` library, namespace `"century"`, key `"schedule"`) on receipt, so it survives reboot/power loss and is reloaded automatically on every boot *before* WiFi/MQTT even connects. Set via `century-connect/pump/schedule/set` (publish the JSON array); current active schedule is echoed back retained on `century-connect/pump/schedule`. Max 16 entries (`MAX_SCHEDULE_ENTRIES`). Empty/no schedule ever set = stopped (RPM 0), a safe default.

**Override**: ephemeral (NOT persisted — a reboot clears it), for temporarily forcing a specific RPM for a duration. `century-connect/pump/override/set`, JSON `{"rpm":N,"duration_s":N}`; `duration_s <= 0` cancels immediately. While active, overrides the schedule; the instant its timer expires, the very next poll cycle just falls through to a normal schedule lookup for the *current* real time (not wherever the schedule was when the override started) — no special "resume" logic needed, that's just the default control flow. State reported on `century-connect/pump/override` every poll cycle.

**Time source**: NTP via WiFi (`configTzTime`, timezone `America/New_York` → POSIX string `EST5EDT,M3.2.0/2,M11.1.0/2`, handles DST automatically). The AtomS3 has no battery-backed RTC, so on a fresh boot before NTP has synced, the system clock reads Unix epoch 0 (Jan 1 1970) — an easy, reliable "not synced yet" signal (sanity-checked in code as `tm_year + 1900 < 2024`, rather than trusting `getLocalTime()`'s own return value). **Explicit user decision**: rather than sit idle indefinitely until NTP succeeds, the firmware falls back to a synthetic clock (elapsed time since boot, wrapped at 24h, i.e. "assume boot = 12:00 AM") so the schedule starts running immediately, even if temporarily misaligned with the real time of day — self-corrects the moment NTP actually syncs. This only matters after a full power-loss event; losing WiFi alone (board stays powered) doesn't hit this path at all, since the internal clock keeps ticking.

**MQTT topics summary**:
| Topic | Direction | Payload |
|---|---|---|
| `century-connect/pump/schedule/set` | subscribe (command) | JSON array of `{time, rpm}` |
| `century-connect/pump/schedule` | publish (retained state) | same JSON, echoed back |
| `century-connect/pump/override/set` | subscribe (command) | JSON `{rpm, duration_s}` |
| `century-connect/pump/override` | publish (state) | JSON `{active, rpm, remaining_s}` |
| `century-connect/pump/priming` | publish (state) | JSON `{active, remaining_s}` |
| `century-connect/pump/priming/duration/set` | subscribe (command) | plain integer seconds |
| `century-connect/pump/priming/duration` | publish (retained state) | plain integer seconds, echoed back |
| `century-connect/pump/status` | publish (state) | `"running"` / `"stopped"` |
| `century-connect/pump/rpm` | publish (state) | confirmed RPM from the motor's own reply |
| `century-connect/pump/watts` | publish (state) | confirmed watts |
| `century-connect/debug/tx`, `.../rx` | publish (debug) | raw hex, every frame sent/received — kept for ongoing diagnostics, not just bring-up |
| `century-connect/status` | publish (retained, LWT) | `"online"` / `"offline"` |

Superseded: the earlier `set_rpm` command topic (untimed manual override) — removed in favor of the timed override above, since an untimed manual command doesn't fit cleanly once a persistent schedule exists.

`mqtt.setBufferSize(1024)` set explicitly — PubSubClient's default 256-byte buffer is too small for schedule JSON payloads with several entries.

## Priming (2026-08-20)

The motor's own native schedules (Set A/B, per the manual's schedule tables) always run "3 minute prime @ 3450 RPM" whenever starting from a stopped position, before settling into the schedule's actual target speed — this clears trapped air from the pump basket/suction line so it can build suction. **Century Connect Automation Mode has no built-in priming of its own** — the automation system (us) is fully responsible for commanded RPM, so without this, an automation-driven start would skip straight to the target speed with no priming step at all.

Replicated in `src/main.cpp`: `PRIMING_RPM = 3450` (fixed). Duration defaults to 1 minute (`PRIMING_DURATION_DEFAULT_MS`, shortened from the motor's native 3-minute default per user decision) but — unlike the priming-in-progress state itself — **is configurable and persisted in NVS** (key `priming_s`, same `"century"` namespace as the schedule), since it's a configuration value rather than a transient runtime condition. Set via `century-connect/pump/priming/duration/set` (plain integer seconds, 0-600 sanity-clamped via `PRIMING_DURATION_MAX_MS`); current value echoed retained on `century-connect/pump/priming/duration` and republished on every MQTT (re)connect.

**Trigger condition**: uses the motor's own confirmed status reply (`pumpConfirmedRunning`, updated only on a valid `pollStatus()` reply — not our own last-commanded intent) as the source of truth for "was it actually stopped." This makes it robust to reboots, faults, or the motor being controlled some other way outside our firmware — a missed/failed status poll leaves `pumpConfirmedRunning` at its last known value rather than flipping it, so a transient comms glitch can't spuriously re-trigger priming. Defaults to `false` at boot (safe: worst case is priming an already-running pump, which is harmless — just briefly runs it at max speed).

Priming takes priority over whatever the schedule/override's target RPM is for its duration, and aborts early if the desired state changes back to stopped mid-prime (e.g. an override gets cancelled) rather than needlessly priming a pump about to be stopped anyway. The priming-*in-progress* state itself is ephemeral like override — not persisted, a reboot re-evaluates from scratch using the fresh `pumpConfirmedRunning` default — only the *duration setting* survives reboot.

**Known, accepted trade-off**: since `pumpConfirmedRunning` resets to `false` on every reboot (including a firmware update, whether USB or OTA), a reboot while the pump is already running can trigger an unnecessary "spurious" re-prime if the fresh status confirmation doesn't land before the first post-boot speed decision. Considered and deliberately left as-is (2026-08-20): a spurious re-prime just runs the pump at 3450 RPM — a speed it's already rated for and normally reaches anyway — briefly, before settling back to the correct target; harmless since priming's actual purpose (clearing air from a stopped pump) doesn't apply when water's already flowing. Firmware updates are also a rare, human-supervised event, not something that happens unattended. Not worth the added complexity of gating pump control behind a first-real-status-confirmation before acting.

**Bench-verified (2026-08-20, desk test, motor not connected, same style as the earlier schedule-engine test)**: pushed a schedule with a nonzero entry active at the time; priming correctly triggered, sent the max-RPM frame (`10 02 78 44 00 E8 35 EB 10 03`, hand-verified as 3450 RPM), and `pump/priming` counted down correctly. Changed the duration mid-cycle (`priming/duration/set` → `10`); confirmed it did *not* affect the already-in-progress 60s cycle (counted down 29→26→...→0 fully), then correctly applied to the *next* triggered cycle (counted 9→6→3→0). After each cycle, it correctly reverted to the schedule's actual RPM frame (`...00 20 1C...` = 1800 RPM, hand-verified) for exactly one poll interval.

**Observed and expected**: since the motor isn't actually connected on the bench, `pollStatus()` never gets a real reply, so `pumpConfirmedRunning` can never become `true`, so priming re-triggers every cycle after reverting (prime → one cycle at target RPM → re-prime → ...), rather than staying settled. This is correct given the design — it'll resolve once wired to the real motor, where a genuine confirmed "running" status will let it settle normally after one priming cycle. **NVS persistence of the duration setting confirmed 2026-08-20**: set to `45` (distinct from the default `60`), a genuine full USB unplug/replug, then verified two ways: the retained `priming/duration` topic still read `45` — but since that topic is retained, that alone doesn't prove the *device* reloaded it correctly (a stale broker-held retained message would look identical if the device had actually reset to the default and never republished). So also watched a live priming cycle's countdown, which started at `remaining_s: 44` (~45, caught mid-first-tick) rather than `60` — genuine evidence of the device's own in-RAM state post-reboot, not just a possibly-stale retained value. Confirmed for real.

Not yet re-verified against the real motor.

## Schedule engine bench-verified (2026-08-20, desk test, motor not connected)

All done with the AtomS3 on USB power only, disconnected from the motor (`debug/rx` = `(no response)` throughout, expected) — verifying the schedule/override *logic* itself, independent of the still-separately-confirmed Jandy wire protocol:

- **Default safe state**: with no schedule ever set, the firmware correctly sent the dedicated Stop command (`10 02 78 42 CC 10 03`) every poll cycle and reported `pump/rpm` = `0`.
- **Schedule accept + correct encoding**: pushed `[{"time":"00:00","rpm":0},{"time":"14:00","rpm":2200},{"time":"15:00","rpm":0}]` at 14:48 local time; firmware correctly picked the 14:00 entry and sent `10 02 78 44 00 60 22 50 10 03` — hand-verified this decodes to exactly 2200 RPM. Also confirms NTP + the `America/New_York` POSIX TZ string are both working correctly (it picked the right entry for the actual real time, not the boot-relative fallback).
- **Override timer**: pushed `{"rpm":3000,"duration_s":12}`; TX frame correctly switched to `10 02 78 44 00 E0 2E DC 10 03` (3000 RPM), `pump/override` counted down `remaining_s`, and the instant it hit zero the firmware reverted to the schedule's frame (`...00 60 22...`) with no gap or manual intervention.
- **NVS persistence across a genuine power cycle**: fully unplugged the AtomS3's USB-C cable (its only power source in this bench setup) and reconnected it. Without any MQTT republish, `pump/schedule` came back with the same schedule and the TX frame immediately resumed `10 02 78 44 00 60 22 50 10 03` — confirming NVS reload + NTP re-sync both work correctly after a real power loss, not just a soft reset. (First attempt at this test was inconclusive — an accidental USB blip that may not have actually cut power — so this was deliberately redone with a confirmed full unplug before trusting the result.)
- **Override correctly did NOT survive** the same power cycle — came back `{"active":false}` as designed (ephemeral, not written to NVS).

Not yet tested: the fallback-clock behavior (boot-before-NTP-sync) specifically, since WiFi is reliably available both at the desk and the pad — would need to deliberately block NTP to exercise that path. Also not yet tested against the real motor (only against `(no response)`) — next real-hardware test is confirming the schedule engine's commands get real ACKs at the pad, same as the original protocol verification.

## Completed (2026-08-20, this round)

1. ~~Confirm schedule/override commands against real hardware~~ — done. Required finding and fixing the missing `0x41` "Go" command (see above) before the motor would actually run, not just accept/echo RPM values. Schedule engine, priming, and override are now all confirmed working end-to-end against the real motor, including a real physical/audible confirmation of the pump running.
2. ~~Add OTA update support~~ — done (`ArduinoOTA`, hostname `century-connect.local`, password-gated via `OTA_PASSWORD` in `include/secrets.h`). First OTA-capable build still had to go over USB (chicken-and-egg); every build after that can flash over WiFi.
3. ~~Write MQTT API reference for the HA integration~~ — done, `docs/MQTT_API.md`, published as an artifact and committed to the repo.

## ESPHome external component (started 2026-08-20)

Decided to build this after all, motivated specifically by the user wanting to **share the project with the pool-automation community** — not personal necessity, since the MQTT implementation (tagged `mqtt-v0.2.0`) already works fine standalone. Full scoping/design rationale is in the plan that was approved for this work; key points:

- Lives in *this* repo at `esphome/components/century_connect/`, not a separate repo — ESPHome can reference a subdirectory directly.
- **Confirmed not duplicating `github.com/gazoodle/CenturyVSPump`**: that project targets an older motor generation (single DIP switch, standalone Modbus mode) that doesn't exist on the Century Connect/Evo DIP layout (#3+#4) at all. Its issue tracker has an open, unanswered issue (**#17, "Compatibility with Century EVO pumps?"**) asking for exactly what this project provides — real unmet community demand, and a concrete place to link back to once published.
- Architecture verified against ESPHome's official starter template and a real core component (`sml`) before writing any code: hub = `class CenturyConnectComponent : public uart::UARTDevice, public PollingComponent`; child entities (sensor/binary_sensor/etc.) reference the hub via `cv.use_id()` + `cg.get_variable()` + a `register_*`/`set_*` call, same pattern as ESPHome core components.
- **Phase 1 (protocol bring-up) scaffolded and compiles clean**: `century_connect.h/.cpp` (frame build/parse, checksum math, `Go`/Status/Watts — ported near-verbatim from `src/main.cpp`, just swapping `Serial2` for `UARTDevice`'s `write_array`/`read_byte`/`available`), `__init__.py`/`sensor.py`/`binary_sensor.py` (hub + watts sensor + running binary_sensor), `example.yaml`, `README.md` (states motor-generation scope, points DIP #1/Modbus-mode users to gazoodle's project). `esphome compile example.yaml` succeeds. **Not yet flashed or tested against real hardware.**
- `esphome` CLI installed into the same `~/.platformio-venv` venv as PlatformIO (same externally-managed-Python reasoning as before). `esphome/secrets.yaml` is gitignored (placeholder values only, for compile-testing).
- **Dependency gotcha (found 2026-08-20)**: installing `esphome` into `~/.platformio-venv` silently downgraded `paho-mqtt` from v2.x to `1.6.1` (an exact, hard pin in ESPHome's own dependencies) — broke the ad-hoc MQTT diagnostic scripts used throughout this project, which had been written against paho-mqtt v2's `callback_api_version=CallbackAPIVersion.VERSION2` API. Fix: write ad-hoc MQTT scripts against the **v1.x callback signature** (`on_connect(client, userdata, flags, rc)`, no `callback_api_version` kwarg, plain `mqtt.Client()`) so they keep working regardless of which paho-mqtt version ESPHome's pin lands on.
- **Future idea, not scoped**: enable ESPHome's built-in `web_server:` component so the device serves a small local status page, then set that URL as the device's `configuration_url` in HA (a device-registry field for "link to this device's own web UI" — left blank for the current MQTT firmware since it has no web server at all). Came up while manually configuring an MQTT device in HA and noticing the field didn't apply yet.

### Host-platform test infrastructure (added 2026-08-21)

Before Phase 2, built a way to verify the component without ever touching real hardware: `esphome/tests/` compiles the *real* component for ESPHome's `host:` platform (a native Linux binary), wires its `uart:` to a virtual serial port (a pty pair), and runs a small Python "mock motor" on the other end replaying real captured Jandy ePump traffic. Verification happens over the real native API (`aioesphomeapi`, the same protocol HA uses), not log scraping. `esphome/demo/` reuses the same mechanism as a **persistent** mock device that can be added to a real HA instance, for prototyping dashboards/cards against something that behaves like a live pump with no hardware.

Investigated ESPHome's unreleased `uart_mock` component (dev branch only, not in the installed 2026.8.0 release) as a more declarative alternative — not available yet, so the harness drives a raw pty directly instead (`esphome/tests/conftest.py`'s `MockMotor`/`Harness`).

### Phase 2 (schedule/priming/override) — done, 2026-08-21

Full feature parity with the Arduino build (`mqtt-v0.2.3`), verified via the host-platform pytest suite above, **not yet flashed to real hardware**. Design research (persistence, time, control-surface options) is in the approved plan; key implementation notes and gotchas hit along the way:

- **Persistence**: `global_preferences->make_preference<T>()` is POD-only. Schedule JSON uses a length-prefixed `struct { uint16_t len; char data[512]; } __attribute__((packed))` (2-byte prefix, not 1-byte like `template_text`'s `TextSaver<SZ>` — our payload can exceed 255 bytes). Priming duration is a plain `uint32_t`.
- **Time**: depends on `time::RealTimeClock *` (`cv.use_id(time.RealTimeClock)`, same pattern as `esphome/components/sun`). `ESPTime::is_valid()` replaces the Arduino build's `year < 2024` sync-check hack.
- **Control surface**: native API services (`set_schedule`, `override`, `set_priming_duration` — needs `api: {custom_services: true}` in YAML), not a `text:` entity. Real prior art survey (`esphome-dynamic-cron`, `pebblebed-tech/RTC_Scheduler`) confirmed device-local-schedule-with-HA-editing is a real, shipped pattern; `nielsfaber/scheduler-component`/`scheduler-card` (the dominant HACS option) is the *inverse* anti-pattern (HA-authoritative, stops working if HA is down) and was deliberately not copied. A `scheduler-card` HA-side bridge automation (translating its schedule into a `set_schedule` call) is a viable follow-up, out of scope for Phase 2 itself.
- **`int32_t`, not `int`, for service args** — `esphome::api::UserServiceDynamic` only has a compiled `get_execute_arg_value<T>()`/`to_service_arg_type<T>()` specialization for `int32_t`; plain `int` fails at link time with "undefined reference" despite being the same width on this toolchain.
- **`sntp:` doesn't support `host:` platform** — `example.yaml`/`demo/demo.yaml` (real ESP32 target) correctly use `sntp:`; the test fixture and the demo (both `host:`) use `time: - platform: homeassistant` instead, which `aioesphomeapi` answers automatically with real system time via its built-in `GetTimeRequest` handler. For the demo this isn't just a workaround — `homeassistant:` time is the *correct* production choice too, since it's meant to be added to a real HA instance.
- **Host preferences have a 255-byte-per-entry ceiling, real NVS doesn't**: `esphome/components/host/preferences.cpp`'s `HostPreferences::sync()` serializes each preference's length as a single `uint8_t` before writing to disk — any single preference over 255 bytes gets silently truncated/corrupted on `host:` specifically. Our 514-byte schedule buffer always exceeds it regardless of actual JSON content length, so `esphome/tests/test_phase2_persistence.py`'s full-schedule persistence-across-restart test is `xfail`'d with this explanation; the small (4-byte) priming-duration equivalent passes, confirming the actual `global_preferences` save/load-across-restart mechanism itself is sound. This specific case needs real ESP32 hardware to verify.
- **Test isolation gotcha**: host preferences are a real file at `$ESPHOME_PREFDIR/<device name>.prefs`, and the fixture's device name is fixed — so every test would share one preferences file by default. `Harness` gives each test its own temp `ESPHOME_PREFDIR` unless a test deliberately shares one across two sequential `Harness` instances (to test persistence across a real process restart).

## Open items / next steps (as of 2026-08-20)

1. **ESPHome real-hardware cutover**: flash the now-feature-complete component (Phase 1 + Phase 2) to the AtomS3 and bench-verify against the real motor, same methodology as the original Arduino protocol bring-up — the trigger point once this passes is retiring `src/main.cpp`/the MQTT firmware in favor of this build. Two items specifically need real hardware, not just the host-platform pytest suite: full-size schedule persistence across a real reboot (host preferences have a 255-byte-per-entry ceiling real NVS doesn't — see above), and the boot-before-NTP-sync fallback-clock path.
2. ~~**ESPHome Phase 2**~~ — done 2026-08-21, see above.
3. Post-launch, once the ESPHome component is verified on real hardware: comment on `gazoodle/CenturyVSPump` issue #17 linking to this project.
4. HA-side integration for the *MQTT* implementation: discovery config so the pump shows up as a proper entity without manual YAML — lower priority now that ESPHome (which gets this for free) is the sharing-focused path, but the MQTT version still benefits from it for the user's own personal HA instance. `docs/MQTT_API.md` already has example YAML to build from.
5. Not yet handled (either implementation): read ID (0x46) — low priority, not needed for control/telemetry.
6. Untested (either implementation): the fallback-clock path (boot before NTP syncs) and whether the "Communication lost" fault requires continuous RPM resend specifically or just any periodic traffic (see note above) — neither is blocking, both are just unverified edge cases.

## Future idea (not scoped, 2026-08-20): watts-at-fixed-RPM as a filter-condition indicator

Centrifugal pumps (which this motor is) have a counterintuitive property: at a fixed RPM, *more* backpressure (e.g. a dirty filter restricting flow) means *less* power draw, not more — power tracks flow rate, not pressure, and a heavily restricted pump is close to its lowest-power operating point, not its highest. (General centrifugal-pump physics, not verified against Century's own published curve for this motor — the direction is robust, the exact magnitude isn't known.)

Practical implication: since watts is already collected telemetry, a *downward* trend in watts at a given commanded RPM over time (all else equal) is consistent with rising flow restriction — i.e. a filter needing cleaning. Could eventually be a genuinely useful derived sensor/alert in Home Assistant ("pump watts at 1350 RPM has dropped below X — check the filter"). Not scoped or scheduled; just worth not losing.

## Future idea (not scoped, 2026-08-20): combined RPM+Watts dashboard chart

Home Assistant's built-in History Graph / Statistics Graph cards can't overlay entities with different units (RPM, W) onto one chart with dual Y-axes — confirmed limitation, not a config issue (there's a long-open, unresolved frontend feature request for it). The standard community solution is the **ApexCharts Card** (via HACS), which supports true multi-Y-axis line charts. Not pursued yet — user wanted this on the backburner rather than installing HACS right now. If revisited: needs HACS installed first, then an ApexCharts config with per-series `yaxis_id` splitting RPM/Watts onto left/right axes.
