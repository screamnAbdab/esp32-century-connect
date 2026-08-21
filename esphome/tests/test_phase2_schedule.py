"""Tests for century_connect's Phase 2 control brain: schedule lookup,
priming, and override -- ported from src/main.cpp (verified against real
hardware as mqtt-v0.2.3) to ESPHome's global_preferences/time: mechanisms.
Run against real captured Jandy ePump traffic with no physical hardware.

Priming duration is set to 1s in most tests here (via the
set_priming_duration service) specifically so priming completes fast
enough for a snappy test, not because 1s is realistic -- the real default
is 60s, same as the Arduino build.
"""

from __future__ import annotations

import asyncio
import datetime
import json

from conftest import Harness


def _checksum(prefix: bytes) -> int:
    return sum(prefix) & 0xFF


def rpm_set_tx(rpm: int) -> str:
    raw = rpm * 4
    lo, hi = raw & 0xFF, (raw >> 8) & 0xFF
    body = bytes([0x10, 0x02, 0x78, 0x44, 0x00, lo, hi])
    return (body + bytes([_checksum(body), 0x10, 0x03])).hex(" ").upper()


def rpm_set_reply(rpm: int) -> str:
    raw = rpm * 4
    lo, hi = raw & 0xFF, (raw >> 8) & 0xFF
    body = bytes([0x10, 0x02, 0x00, 0x1F, 0x44, 0x00, lo, hi, 0x00])
    return (body + bytes([_checksum(body), 0x10, 0x03])).hex(" ").upper()


GO_TX = "10 02 78 41 CB 10 03"
GO_REPLY = "10 02 00 01 41 00 54 10 03"
STOP_TX = "10 02 78 42 CC 10 03"
STOP_REPLY = "10 02 00 01 42 00 55 10 03"
STATUS_TX = "10 02 78 43 CD 10 03"
STATUS_RUNNING_REPLY = "10 02 00 1F 43 0B 00 00 00 7F 10 03"


def _register_common(motor, extra_rpm: int | None = None) -> None:
    motor.on(GO_TX, GO_REPLY)
    motor.on(STOP_TX, STOP_REPLY)
    motor.on(rpm_set_tx(3450), rpm_set_reply(3450))  # PRIMING_RPM, always relevant
    if extra_rpm is not None:
        motor.on(rpm_set_tx(extra_rpm), rpm_set_reply(extra_rpm))


async def _run(harness: Harness) -> None:
    harness.motor.start()
    await harness.launch()


async def test_schedule_lookup_drives_rpm_command(harness: Harness):
    """Pushing a schedule with an entry active right now must result in the
    pump being commanded to that RPM (after priming settles -- see
    test_priming_settles_to_schedule_target for that transition alone)."""
    motor = await harness.start()
    _register_common(motor, extra_rpm=2200)
    motor.on(STATUS_TX, STATUS_RUNNING_REPLY)  # needed so priming can settle, see below
    await _run(harness)
    await harness.call_service("set_priming_duration", seconds=1)

    now = datetime.datetime.now()
    schedule = [
        {"time": "00:00", "rpm": 0},
        {"time": f"{now.hour:02d}:{now.minute:02d}", "rpm": 2200},
    ]
    await harness.call_service("set_schedule", schedule_json=json.dumps(schedule))

    # Priming (3450) runs first for 1s, then settles to the schedule's 2200.
    await harness.wait_for_value("pump_rpm", 2200.0, timeout=5)


async def test_priming_settles_to_schedule_target(harness: Harness):
    """Transitioning from stopped to running always primes at max RPM first
    (no built-in priming in Century Connect Automation Mode -- see
    CLAUDE.md), then settles to the real target once the motor confirms
    running via a real Status reply."""
    motor = await harness.start()
    _register_common(motor, extra_rpm=1750)
    # Deliberately no Status reply registered yet -- the motor "hasn't
    # confirmed running", which is exactly what should keep priming active.
    await _run(harness)
    await harness.call_service("set_priming_duration", seconds=1)

    now = datetime.datetime.now()
    schedule = [{"time": f"{now.hour:02d}:{now.minute:02d}", "rpm": 1750}]
    await harness.call_service("set_schedule", schedule_json=json.dumps(schedule))

    # Going from stopped to a nonzero target starts priming at max RPM first.
    await harness.wait_for_value("pump_priming", True, timeout=5)
    assert harness.last_state("pump_rpm") == 3450.0

    # Only once the motor confirms running (a real Status reply) can priming
    # settle -- register it now, simulating the motor having actually spun
    # up during the priming cycle.
    motor.on(STATUS_TX, STATUS_RUNNING_REPLY)

    await harness.wait_for_value("pump_priming", False, timeout=5)
    assert harness.last_state("pump_rpm") == 1750.0


async def test_override_overrides_schedule_then_expires(harness: Harness):
    """An active override takes priority over the schedule; once it expires
    the very next cycle falls through to a fresh schedule lookup, not
    wherever the schedule was when the override started -- exact scenario
    bench-verified for the Arduino build (mqtt-v0.2.0), regression-tested
    here for the ESPHome port too."""
    motor = await harness.start()
    _register_common(motor, extra_rpm=3000)
    motor.on(rpm_set_tx(1350), rpm_set_reply(1350))
    motor.on(STATUS_TX, STATUS_RUNNING_REPLY)  # pump confirmed running throughout -- no re-priming
    await _run(harness)
    await harness.call_service("set_priming_duration", seconds=1)

    now = datetime.datetime.now()
    schedule = [{"time": f"{now.hour:02d}:{now.minute:02d}", "rpm": 1350}]
    await harness.call_service("set_schedule", schedule_json=json.dumps(schedule))
    await asyncio.sleep(2.5)  # let priming clear and settle onto the schedule's 1350

    # duration_s needs real margin over the ~2s control-cycle cadence
    # (1s update_interval, alternating control/telemetry) -- too short a
    # duration can expire before the first control cycle ever applies it.
    await harness.call_service("override", rpm=3000, duration_s=10)
    await harness.wait_for_value("pump_rpm", 3000.0, timeout=5)
    assert harness.last_state("pump_override_remaining") > 0

    await asyncio.sleep(11)  # let the 10s override expire
    assert harness.last_state("pump_rpm") == 1350.0
    assert harness.last_state("pump_override_remaining") == 0.0


async def test_no_schedule_ever_set_stays_stopped(harness: Harness):
    """No schedule ever saved = stopped, the same safe default as the
    Arduino build -- not "0 RPM commanded", genuinely never sends Go or a
    nonzero RPM at all."""
    motor = await harness.start()
    motor.on(GO_TX, GO_REPLY)
    motor.on(STOP_TX, STOP_REPLY)
    await _run(harness)

    rpm = await harness.wait_for_state("pump_rpm")
    assert rpm == 0.0
    await asyncio.sleep(2.5)
    assert motor.received_count(GO_TX) == 0
