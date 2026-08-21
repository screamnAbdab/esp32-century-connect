"""Persistence tests for the Phase 2 schedule/priming-duration storage
(global_preferences, ESP32's NVS equivalent to the Arduino build's
Preferences library). Per the approved plan, whether host: platform
preferences survive a fresh process launch (a genuine "reboot" test) or are
session-scoped was an open question to resolve empirically here, rather
than assumed. Answer: they do -- host: preferences are a real file at
$ESPHOME_PREFDIR/<device name>.prefs (see
esphome/components/host/preferences.cpp), which is exactly why Harness
gives each test its own isolated ESPHOME_PREFDIR by default (otherwise
every test would share one file, since the fixture's device name is
fixed) -- these tests deliberately share one directory across two
sequential Harness instances instead, to prove persistence survives a
real process restart.

Found in the process: HostPreferences::sync() serializes each preference's
byte length as a single uint8_t (`uint8_t len = it.second.size();`) before
writing it to disk -- any single preference over 255 bytes gets silently
truncated/corrupted on host: platform specifically. Our schedule buffer is
a fixed 514 bytes (2-byte length prefix + SCHEDULE_JSON_MAX_LEN=512),
comfortably over that ceiling; real ESP32 NVS has no such per-entry limit,
so this is a host-testing-only artifact, not a bug in century_connect. The
priming-duration test below (a bare uint32_t, 4 bytes) isn't affected and
passes, confirming the actual global_preferences save/load-across-restart
mechanism itself is sound -- the schedule-specific case just needs real
ESP32 hardware to verify end-to-end, tracked as a real-hardware item.
"""

from __future__ import annotations

import asyncio
import json
import shutil
import tempfile

import pytest

from conftest import Harness


@pytest.mark.xfail(
    reason="host: platform's HostPreferences::sync() truncates any single preference "
    "over 255 bytes (1-byte length prefix) -- our 514-byte schedule buffer always "
    "exceeds that on host regardless of actual JSON content length. Real ESP32 NVS "
    "has no such limit; verify this specific case on real hardware instead.",
    strict=True,
)
async def test_schedule_persists_across_process_restart(compiled_binary: str):
    """Saves a schedule, fully tears down the component process (not just
    disconnects -- a real subprocess exit), then launches a second, separate
    process instance of the same binary and confirms the schedule comes
    back without ever being re-sent."""
    schedule = [{"time": "06:00", "rpm": 1750}, {"time": "20:00", "rpm": 0}]
    pref_dir = tempfile.mkdtemp(prefix="century_connect_test_prefs_shared_")
    try:
        first = Harness(compiled_binary, pref_dir=pref_dir)
        await first.start()
        first.motor.start()
        await first.launch()
        await first.call_service("set_schedule", schedule_json=json.dumps(schedule))
        # Give the save + global_preferences->sync() a moment to land before
        # we tear the process down.
        await asyncio.sleep(0.5)
        await first.aclose()

        second = Harness(compiled_binary, pref_dir=pref_dir)
        await second.start()
        second.motor.start()
        await second.launch()

        loaded = await second.wait_for_state("pump_schedule")
        await second.aclose()

        assert json.loads(loaded) == schedule
    finally:
        shutil.rmtree(pref_dir, ignore_errors=True)


async def test_priming_duration_persists_across_process_restart(compiled_binary: str):
    pref_dir = tempfile.mkdtemp(prefix="century_connect_test_prefs_shared_")
    try:
        first = Harness(compiled_binary, pref_dir=pref_dir)
        await first.start()
        first.motor.start()
        await first.launch()
        await first.call_service("set_priming_duration", seconds=45)
        await asyncio.sleep(0.5)
        await first.aclose()

        second = Harness(compiled_binary, pref_dir=pref_dir)
        await second.start()
        second.motor.start()
        await second.launch()
        assert "Loaded priming duration from flash: 45s" in second.log
        await second.aclose()
    finally:
        shutil.rmtree(pref_dir, ignore_errors=True)
