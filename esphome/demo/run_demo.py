#!/usr/bin/env python3
"""Runs a persistent mock Century Connect pump for prototyping Home Assistant
dashboards/cards (e.g. a scheduling card) with no physical hardware.

Compiles century_connect for ESPHome's `host:` platform (see ../demo.yaml)
and runs it against a simulated pump that loops through a compressed
version of the real schedule checked into docs/schedule.json, so state
changes are visible in Home Assistant within minutes instead of over a real
day. Add it in HA via Settings -> Devices & Services -> Add Integration ->
ESPHome (mDNS should find "century-connect-demo", or add manually by this
machine's IP and port 6053). Ctrl-C to stop; remove the device from HA
afterwards if you don't want it lingering.

Watts values: RPM 2650 -> 747W and RPM 3450 -> 1538W are real captures from
the actual motor (see CLAUDE.md, 2026-08-21). The other schedule speeds
below don't have a real capture on file, so their watts are a cube-law
(pump affinity law) *estimate* calibrated off those two real points -- NOT
verified real data. Good enough to make a demo chart look physically
sensible; do not mistake these for hand-verified protocol data.
"""
import os
import pty
import signal
import subprocess
import sys
import threading
import time

ESPHOME_BIN = os.path.expanduser("~/.platformio-venv/bin/esphome")
HERE = os.path.dirname(os.path.abspath(__file__))
YAML = os.path.join(HERE, "demo.yaml")
PORT_ALIAS = "/tmp/century_connect_demo_uart"

# (minute-of-day, rpm) breakpoints, same shape as docs/schedule.json.
SCHEDULE = [
    (0, 0),
    (5 * 60, 3250),
    (7 * 60, 2650),
    (11 * 60, 1950),
    (15 * 60, 1350),
    (23 * 60, 0),
]
CYCLE_SECONDS = 600  # one simulated 24h day every 10 real minutes, looping forever

REAL_WATTS = {2650: 747, 3450: 1538}  # real captures, see module docstring
REFERENCE_RPM, REFERENCE_WATTS = 2650, 747


def estimate_watts(rpm: int) -> int:
    if rpm == 0:
        return 0
    if rpm in REAL_WATTS:
        return REAL_WATTS[rpm]
    return round(REFERENCE_WATTS * (rpm / REFERENCE_RPM) ** 3)


def current_rpm(now: float) -> int:
    minute_of_day = ((now % CYCLE_SECONDS) / CYCLE_SECONDS) * 1440
    best = SCHEDULE[-1][1]
    for minute, rpm in SCHEDULE:
        if minute <= minute_of_day:
            best = rpm
        else:
            break
    return best


def build_reply(dest_echo: int, cmd: int, data: bytes) -> bytes:
    body = bytes([dest_echo, cmd]) + data
    checksum = (0x10 + 0x02 + sum(body)) & 0xFF
    return bytes([0x10, 0x02]) + body + bytes([checksum, 0x10, 0x03])


GO_TX = bytes.fromhex("100278" "41" "cb" "1003")
STATUS_TX = bytes.fromhex("100278" "43" "cd" "1003")
WATTS_TX = bytes.fromhex("100278" "45" "0005d4" "1003")


def reply_for(frame: bytes) -> bytes | None:
    rpm = current_rpm(time.time())
    if frame == GO_TX:
        return build_reply(0x00, 0x01, bytes([0x41, 0x00]))
    if frame == STATUS_TX:
        mode = 0x0B if rpm > 0 else 0x00
        return build_reply(0x00, 0x1F, bytes([0x43, mode, 0x00, 0x00, 0x00]))
    if frame == WATTS_TX:
        watts = estimate_watts(rpm)
        return build_reply(0x00, 0x1F, bytes([0x45, 0x00, 0x05, watts & 0xFF, (watts >> 8) & 0xFF]))
    return None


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


def mock_pump_loop(master_fd: int, stop_event: threading.Event) -> None:
    buf = b""
    last_logged_rpm = None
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
            rpm = current_rpm(time.time())
            if rpm != last_logged_rpm:
                watts = estimate_watts(rpm)
                print(f"[mock pump] now simulating {rpm} RPM ({watts}W)")
                last_logged_rpm = rpm
            rx = reply_for(frame)
            if rx is not None:
                try:
                    os.write(master_fd, rx)
                except OSError:
                    return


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
    print("Add Integration -> ESPHome). It simulates one full day every "
          f"{CYCLE_SECONDS // 60} minutes, looping forever. Ctrl-C to stop.\n")

    proc = subprocess.Popen([binary])

    def handle_sigint(_sig, _frame):
        print("\nStopping...")
        stop_event.set()
        proc.terminate()

    signal.signal(signal.SIGINT, handle_sigint)
    proc.wait()
    stop_event.set()
    os.close(master_fd)
    if os.path.lexists(PORT_ALIAS):
        os.remove(PORT_ALIAS)


if __name__ == "__main__":
    main()
