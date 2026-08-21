"""Tests for century_connect's protocol layer (Go/Status/Watts/RPM/Stop),
run against real captured Jandy ePump traffic with no physical hardware.

Several of these are direct regression tests for bugs found and fixed against
the real motor earlier today (2026-08-21) -- see CLAUDE.md.

Note: with no schedule or override ever set, the component's default state
is "stopped" (matching the Arduino build), which means command_stop_()
runs every control cycle and unconditionally force-publishes rpm=0 and
watts=0 -- independent of whatever the Watts/Status polls report. Tests
that only care about telemetry decoding push a short override first so the
component is actually commanded to run, avoiding that override; tests that
specifically exercise malformed-reply handling assert the forced-stopped
value (0) is what shows up, not a bogus value leaked from the bad reply.
"""

from __future__ import annotations

import asyncio

from conftest import Harness


async def _run(harness: Harness) -> None:
    """Starts the mock motor (already configured by the test) and launches
    the component against it."""
    harness.motor.start()
    await harness.launch()


async def test_watts_decode_matches_real_capture(harness: Harness):
    """Regression test for the watts decode bug (mqtt-v0.2.3): the value
    lives in data[3]/data[4], not data[2]/data[3]. This exact reply was
    captured from the real motor at 2650 RPM and misdecoded as 1515W before
    the fix; the correct value is 747W."""
    motor = await harness.start()
    motor.on("10 02 78 45 00 05 D4 10 03", "10 02 00 1F 45 00 05 EB 02 68 10 03")
    motor.on("10 02 78 41 CB 10 03", "10 02 00 01 41 00 54 10 03")
    await _run(harness)
    await harness.call_service("override", rpm=2650, duration_s=60)

    # wait_for_state alone would return the stale 0.0 already cached from
    # command_stop_()'s initial publish before the override took effect.
    await harness.wait_for_value("pump_watts", 747.0, timeout=5)


async def test_watts_decode_second_real_example(harness: Harness):
    """A second, independent real capture (3450 RPM, priming) -- guards
    against a fix that only happens to work for one example, the same way
    the original (wrong) formula only happened to work for one example."""
    motor = await harness.start()
    motor.on("10 02 78 45 00 05 D4 10 03", "10 02 00 1F 45 00 05 02 06 83 10 03")
    motor.on("10 02 78 41 CB 10 03", "10 02 00 01 41 00 54 10 03")
    await _run(harness)
    await harness.call_service("override", rpm=3450, duration_s=60)

    await harness.wait_for_value("pump_watts", 1538.0, timeout=5)


async def test_status_running(harness: Harness):
    motor = await harness.start()
    motor.on("10 02 78 43 CD 10 03", "10 02 00 1F 43 0B 00 00 00 7F 10 03")
    await _run(harness)

    running = await harness.wait_for_state("pump_running")
    assert running is True


async def test_status_stopped(harness: Harness):
    motor = await harness.start()
    motor.on("10 02 78 43 CD 10 03", "10 02 00 1F 43 00 00 00 00 74 10 03")
    await _run(harness)

    running = await harness.wait_for_state("pump_running")
    assert running is False


async def test_go_sent_while_running(harness: Harness):
    """Go (0x41) must be sent every control cycle while actually commanded
    to run -- its absence was the original real-hardware bug where the pump
    accepted RPM commands but never physically ran (mqtt-v0.2.0 -> v0.2.1,
    see CLAUDE.md, 2026-08-20)."""
    motor = await harness.start()
    motor.on("10 02 78 41 CB 10 03", "10 02 00 01 41 00 54 10 03")
    await _run(harness)
    await harness.call_service("override", rpm=2200, duration_s=60)

    # update_interval is 1s in the test fixture; two full control cycles
    # (every other update()) is plenty of margin without making this slow.
    await asyncio.sleep(4.5)
    assert motor.received_count("10 02 78 41 CB 10 03") >= 2


async def test_go_not_sent_while_stopped(harness: Harness):
    """Regression test for the same bug from the opposite direction
    (mqtt-v0.2.1): Go must NOT be sent while the pump is correctly commanded
    stopped -- sending it anyway is what kept the real motor running
    overnight through a scheduled-stop window (see CLAUDE.md)."""
    motor = await harness.start()
    motor.on("10 02 78 41 CB 10 03", "10 02 00 01 41 00 54 10 03")
    await _run(harness)
    # No schedule/override ever set -> stays stopped by default.

    await asyncio.sleep(2.5)
    assert motor.received_count("10 02 78 41 CB 10 03") == 0


async def test_truncated_watts_reply_rejected(harness: Harness):
    """Regression test for the dataLen guard (mqtt-v0.2.3): a reply with
    only 4 data bytes (missing the hi byte) must be rejected outright, not
    decoded from whatever garbage happens to sit past the end of the real
    reply. This is the real watts reply with its last data byte dropped and
    the checksum recomputed for the shorter frame. No override is set, so
    the component is stopped and force-publishes watts=0 regardless -- the
    real assertion here is that it's exactly 0, not some bogus value leaked
    from the truncated reply."""
    motor = await harness.start()
    motor.on("10 02 78 45 00 05 D4 10 03", "10 02 00 1F 45 00 05 EB 66 10 03")
    await _run(harness)

    watts = await harness.wait_for_state("pump_watts")
    assert watts == 0.0
    await asyncio.sleep(2.5)
    assert harness.last_state("pump_watts") == 0.0


async def test_bad_checksum_rejected(harness: Harness):
    """A reply with a corrupted checksum must be discarded, not parsed as if
    it were valid -- simulates line noise on the RS-485 bus. Same
    stopped-by-default reasoning as test_truncated_watts_reply_rejected."""
    motor = await harness.start()
    motor.on("10 02 78 45 00 05 D4 10 03", "10 02 00 1F 45 00 05 EB 02 00 10 03")
    await _run(harness)

    watts = await harness.wait_for_state("pump_watts")
    assert watts == 0.0
    await asyncio.sleep(2.5)
    assert harness.last_state("pump_watts") == 0.0


async def test_silent_motor_no_crash(harness: Harness):
    """A motor that never replies to anything (unplugged, off, still
    booting) must not crash the component. Watts/RPM still settle to 0
    because the component is (correctly) commanding a stop regardless of
    whether the motor acknowledges it -- pump_running has no state at all,
    since that only ever comes from a real Status reply, which never
    arrives here."""
    motor = await harness.start()
    motor.on("10 02 78 45 00 05 D4 10 03", None)
    motor.on("10 02 78 43 CD 10 03", None)
    motor.on("10 02 78 41 CB 10 03", None)
    motor.on("10 02 78 42 CC 10 03", None)
    await _run(harness)

    watts = await harness.wait_for_state("pump_watts")
    assert watts == 0.0
    await harness.assert_no_state("pump_running", within=0.1)
