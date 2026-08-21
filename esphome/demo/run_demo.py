#!/usr/bin/env python3
"""Runs a persistent mock Century Connect pump for prototyping Home Assistant
dashboards/cards (e.g. a scheduling card) with no physical hardware.

Compiles century_connect for ESPHome's `host:` platform (see ../demo.yaml)
and runs it against a generic mock motor: the motor just honestly confirms
whatever RPM it's told and reports status/watts accordingly -- all the real
schedule/priming/override intelligence runs for real, on the compiled
component, exactly as it will on the real ESP32. On startup this script
pushes the real schedule (docs/schedule.json) via the set_schedule service
so the demo shows real behavior immediately; use the override service from
HA (Developer Tools -> Actions -> esphome.century_connect_demo_override) to
see live changes without waiting for a real time-of-day schedule breakpoint.

Add it in HA via Settings -> Devices & Services -> Add Integration ->
ESPHome (mDNS should find "century-connect-demo", or add manually by this
machine's IP and port 6053). Ctrl-C to stop; remove the device from HA
afterwards if you don't want it lingering.

Watts values: RPM 2650 -> 747W and RPM 3450 -> 1538W are real captures from
the actual motor (see CLAUDE.md, 2026-08-21). Other RPMs don't have a real
capture on file, so their watts are a cube-law (pump affinity law)
*estimate* calibrated off those two real points -- NOT verified real data.
Good enough to make a demo chart look physically sensible; do not mistake
these for hand-verified protocol data.
"""
import asyncio
import json
import os
import pty
import signal
import subprocess
import sys
import threading
import time

import aioesphomeapi

ESPHOME_BIN = os.path.expanduser("~/.platformio-venv/bin/esphome")
HERE = os.path.dirname(os.path.abspath(__file__))
YAML = os.path.join(HERE, "demo.yaml")
PORT_ALIAS = "/tmp/century_connect_demo_uart"
SCHEDULE_JSON_PATH = os.path.join(HERE, "..", "..", "docs", "schedule.json")

REAL_WATTS = {2650: 747, 3450: 1538}  # real captures, see module docstring
REFERENCE_RPM, REFERENCE_WATTS = 2650, 747


def estimate_watts(rpm: int) -> int:
    if rpm == 0:
        return 0
    if rpm in REAL_WATTS:
        return REAL_WATTS[rpm]
    return round(REFERENCE_WATTS * (rpm / REFERENCE_RPM) ** 3)


def build_reply(dest_echo: int, cmd: int, data: bytes) -> bytes:
    body = bytes([dest_echo, cmd]) + data
    checksum = (0x10 + 0x02 + sum(body)) & 0xFF
    return bytes([0x10, 0x02]) + body + bytes([checksum, 0x10, 0x03])


def take_frame(buf: bytes) -> tuple[bytes | None, bytes]:
    if len(buf) < 4 or buf[0] != 0x10 or buf[1] != 0x02:
        return None, buf
    i = 2
    while i < len(buf) - 1:
        if buf[i] == 0x10 and buf[i + 1] == 0x03:
            end = i + 2
            return buf[:end], buf[end:]
        i += 1
    return None, buf


class MockMotorState:
    """A generic, stateful Jandy ePump simulator: honestly confirms whatever
    RPM it's last told via 0x44/0x42, no separate simulated schedule -- the
    real schedule engine lives in the compiled component now."""

    def __init__(self):
        self.rpm = 0

    def reply_for(self, frame: bytes) -> bytes | None:
        if len(frame) < 7:
            return None
        cmd = frame[3]
        data = frame[4:-3]  # strip DLE STX DEST CMD ... CHECKSUM DLE ETX

        if cmd == 0x41:  # Go
            return build_reply(0x00, 0x01, bytes([0x41, 0x00]))
        if cmd == 0x42:  # Stop
            if self.rpm != 0:
                print("[mock motor] commanded STOP")
            self.rpm = 0
            return build_reply(0x00, 0x01, bytes([0x42, 0x00]))
        if cmd == 0x43:  # Status
            mode = 0x0B if self.rpm > 0 else 0x00
            return build_reply(0x00, 0x1F, bytes([0x43, mode, 0x00, 0x00, 0x00]))
        if cmd == 0x44 and len(data) >= 3:  # Set RPM
            raw = data[2] * 256 + data[1]
            rpm = raw // 4
            if rpm != self.rpm:
                print(f"[mock motor] commanded RPM -> {rpm} ({estimate_watts(rpm)}W)")
            self.rpm = rpm
            return build_reply(0x00, 0x1F, bytes([0x44, 0x00, data[1], data[2]]))
        if cmd == 0x45:  # Watts
            watts = estimate_watts(self.rpm)
            return build_reply(0x00, 0x1F, bytes([0x45, 0x00, 0x05, watts & 0xFF, (watts >> 8) & 0xFF]))
        return None


def mock_pump_loop(master_fd: int, stop_event: threading.Event) -> None:
    buf = b""
    state = MockMotorState()
    while not stop_event.is_set():
        try:
            chunk = os.read(master_fd, 64)
        except OSError:
            return
        if not chunk:
            continue
        buf += chunk
        while True:
            frame, buf = take_frame(buf)
            if frame is None:
                break
            rx = state.reply_for(frame)
            if rx is not None:
                try:
                    os.write(master_fd, rx)
                except OSError:
                    return


async def push_real_schedule() -> None:
    """Waits for the API to come up, then pushes docs/schedule.json via the
    set_schedule service so the demo shows real behavior immediately."""
    with open(SCHEDULE_JSON_PATH) as f:
        schedule = json.load(f)

    client = aioesphomeapi.APIClient("127.0.0.1", 6053, None, noise_psk=None)
    for _attempt in range(40):
        try:
            await client.connect(login=True)
            break
        except Exception:
            await asyncio.sleep(0.5)
    else:
        print("Could not connect to push the initial schedule -- push it manually via HA.")
        return

    await client.execute_service(
        next(s for s in (await client.list_entities_services())[1] if s.name == "set_schedule"),
        {"schedule_json": json.dumps(schedule)},
    )
    print(f"Pushed real schedule from {SCHEDULE_JSON_PATH}")
    await client.disconnect()


def main() -> None:
    master_fd, slave_fd = pty.openpty()
    slave_path = os.ttyname(slave_fd)
    if os.path.lexists(PORT_ALIAS):
        os.remove(PORT_ALIAS)
    os.symlink(slave_path, PORT_ALIAS)
    print(f"Virtual serial port: {PORT_ALIAS} -> {slave_path}")

    print("Compiling (host platform, native binary, no ESP32 toolchain)...")
    result = subprocess.run([ESPHOME_BIN, "compile", YAML], cwd=HERE, capture_output=True, text=True)
    if result.returncode != 0:
        print(result.stdout)
        print(result.stderr)
        sys.exit("Compile failed")

    build_dir = os.path.join(HERE, ".esphome", "build", "century-connect-demo")
    binary = None
    for root, _dirs, files in os.walk(build_dir):
        for fn in files:
            full = os.path.join(root, fn)
            if fn == "program" and os.access(full, os.X_OK):
                binary = full
    if not binary:
        sys.exit(f"Could not find built binary under {build_dir}")

    stop_event = threading.Event()
    pump_thread = threading.Thread(target=mock_pump_loop, args=(master_fd, stop_event), daemon=True)
    pump_thread.start()

    print(f"Starting {binary}")
    print("Add this device in Home Assistant now (Settings -> Devices & Services ->")
    print("Add Integration -> ESPHome). Ctrl-C to stop.\n")

    proc = subprocess.Popen([binary])

    def handle_sigint(_sig, _frame):
        print("\nStopping...")
        stop_event.set()
        proc.terminate()

    signal.signal(signal.SIGINT, handle_sigint)

    try:
        asyncio.run(push_real_schedule())
    except Exception as exc:  # noqa: BLE001 -- best-effort, demo still runs without it
        print(f"Could not push initial schedule: {exc!r}")

    proc.wait()
    stop_event.set()
    os.close(master_fd)
    if os.path.lexists(PORT_ALIAS):
        os.remove(PORT_ALIAS)


if __name__ == "__main__":
    main()
