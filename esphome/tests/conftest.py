"""Shared pytest infrastructure for testing the century_connect ESPHome
component against real captured Jandy ePump traffic, with no physical
hardware involved.

Mechanism: the component is compiled once per test session for ESPHome's
`host:` platform (a native Linux binary, not an ESP32 cross-compile). Each
test gets a fresh virtual serial port (a pty pair); the already-compiled
binary is launched pointed at it and talks to a small in-process "mock
motor" that replies with whatever bytes the test registers -- typically
real bytes captured from the actual pump. Verification happens over the
real ESPHome native API (the same protocol Home Assistant uses), not by
scraping log output.
"""

from __future__ import annotations

import asyncio
import os
import pty
import shutil
import subprocess
import tempfile
import threading
from pathlib import Path

import aioesphomeapi
import pytest
import pytest_asyncio

HERE = Path(__file__).parent
ESPHOME_BIN = os.path.expanduser("~/.platformio-venv/bin/esphome")
FIXTURE_YAML = HERE / "fixtures" / "phase1_bringup.yaml"
BUILD_DIR = HERE / "fixtures" / ".esphome" / "build" / "century-connect-test"
PORT_ALIAS = "/tmp/century_connect_test_uart"
API_HOST = "127.0.0.1"
API_PORT = 6053


def _hex(s: str) -> bytes:
    return bytes.fromhex(s.replace(" ", ""))


class MockMotor:
    """Replies to exact TX frames with canned RX bytes over a pty.

    Register expected exchanges with `.on(tx_hex, rx_hex)` before `.start()`.
    `rx_hex=None` means "receive this frame but don't reply" (simulates a
    silent/offline motor for that specific command). Any TX frame with no
    registered response is also just silently not replied to.
    """

    def __init__(self, master_fd: int):
        self._master_fd = master_fd
        self._responses: dict[bytes, bytes | None] = {}
        self.received: list[bytes] = []
        self._stop = threading.Event()
        self._thread: threading.Thread | None = None

    def on(self, tx_hex: str, rx_hex: str | None) -> "MockMotor":
        self._responses[_hex(tx_hex)] = _hex(rx_hex) if rx_hex is not None else None
        return self

    def start(self) -> None:
        self._thread = threading.Thread(target=self._run, daemon=True)
        self._thread.start()

    def stop(self) -> None:
        self._stop.set()
        if self._thread is not None:
            self._thread.join(timeout=2)

    def received_count(self, tx_hex: str) -> int:
        tx = _hex(tx_hex)
        return sum(1 for r in self.received if r == tx)

    def _run(self) -> None:
        buf = b""
        while not self._stop.is_set():
            try:
                chunk = os.read(self._master_fd, 64)
            except OSError:
                break
            if not chunk:
                continue
            buf += chunk
            while True:
                frame, buf = self._take_frame(buf)
                if frame is None:
                    break  # incomplete frame, wait for more bytes
                self.received.append(frame)
                rx = self._responses.get(frame)  # None if unregistered -> stay silent
                if rx is not None:
                    try:
                        os.write(self._master_fd, rx)
                    except OSError:
                        pass

    @staticmethod
    def _take_frame(buf: bytes) -> tuple[bytes | None, bytes]:
        """Pulls one complete DLE-STX ... DLE-ETX frame off the front of buf,
        if a full one is present, returning (frame, remainder). A frame with
        no registered reply must still be consumed here -- otherwise it
        desyncs every frame that comes after it."""
        if len(buf) < 4 or buf[0] != 0x10 or buf[1] != 0x02:
            return None, buf
        i = 2
        while i < len(buf) - 1:
            if buf[i] == 0x10 and buf[i + 1] == 0x03:
                end = i + 2
                return buf[:end], buf[end:]
            i += 1
        return None, buf


class Harness:
    """One running instance of the compiled component, wired to a MockMotor,
    with a connected native-API client for making assertions."""

    def __init__(self, binary: str, pref_dir: str | None = None):
        self._binary = binary
        self.motor: MockMotor | None = None
        self.client: aioesphomeapi.APIClient | None = None
        self._proc: subprocess.Popen | None = None
        self._master_fd: int | None = None
        self._entities_by_key: dict[int, str] = {}
        self._services_by_name: dict[str, object] = {}
        self._states: dict[str, object] = {}
        self._log_lines: list[str] = []
        self._log_thread: threading.Thread | None = None
        # Host-platform preferences (the NVS/global_preferences equivalent)
        # persist to a real file keyed by the device name (see
        # esphome/components/host/preferences.cpp), which is FIXED in our
        # fixture YAML -- so every test would otherwise share one file
        # across the whole session. Give each Harness its own isolated
        # ESPHOME_PREFDIR unless the caller explicitly wants to share one
        # (e.g. to test persistence across a real process restart).
        self._owns_pref_dir = pref_dir is None
        self.pref_dir = pref_dir or tempfile.mkdtemp(prefix="century_connect_test_prefs_")

    async def start(self) -> MockMotor:
        """Opens a fresh virtual serial port and returns the MockMotor for
        this test to configure with `.on(...)` calls before it starts
        receiving -- call `.start()` on the returned motor once configured,
        then use `wait_for_state`/`assert_no_state`."""
        master_fd, slave_fd = pty.openpty()
        self._master_fd = master_fd
        slave_path = os.ttyname(slave_fd)
        if os.path.lexists(PORT_ALIAS):
            os.remove(PORT_ALIAS)
        os.symlink(slave_path, PORT_ALIAS)

        self.motor = MockMotor(master_fd)
        return self.motor

    async def launch(self) -> None:
        """Starts the component binary and connects the API client. Call
        after configuring and starting the MockMotor returned by start()."""
        env = dict(os.environ, ESPHOME_PREFDIR=self.pref_dir)
        self._proc = subprocess.Popen(
            [self._binary], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, env=env
        )
        self._log_thread = threading.Thread(target=self._drain_log, daemon=True)
        self._log_thread.start()

        self.client = aioesphomeapi.APIClient(API_HOST, API_PORT, None, noise_psk=None)
        last_error: Exception | None = None
        for _attempt in range(40):
            try:
                await self.client.connect(login=True)
                break
            except Exception as exc:  # noqa: BLE001 -- retrying until the API server is up
                last_error = exc
                await asyncio.sleep(0.25)
        else:
            raise RuntimeError(f"Component API never came up: {last_error}")

        entities, services = await self.client.list_entities_services()
        self._entities_by_key = {e.key: e.object_id for e in entities if hasattr(e, "key")}
        self._services_by_name = {s.name: s for s in services}
        self.client.subscribe_states(self._on_state)

    async def call_service(self, name: str, **kwargs) -> None:
        """Calls a native API service registered by the component (e.g.
        set_schedule, override) -- the same mechanism Home Assistant itself
        uses, via aioesphomeapi.APIClient.execute_service()."""
        service = self._services_by_name.get(name)
        if service is None:
            raise AssertionError(f"No such service '{name}' (known: {list(self._services_by_name)})")
        await self.client.execute_service(service, kwargs)

    def _drain_log(self) -> None:
        assert self._proc is not None and self._proc.stdout is not None
        for line in self._proc.stdout:
            self._log_lines.append(line.rstrip())

    def _on_state(self, state) -> None:
        # aioesphomeapi delivers an initial placeholder state on subscribe
        # (missing_state=True, numeric value NaN) before any real value has
        # ever been published -- don't count that as "received".
        if getattr(state, "missing_state", False):
            return
        object_id = self._entities_by_key.get(state.key)
        if object_id is not None:
            self._states[object_id] = state.state

    async def wait_for_state(self, object_id: str, timeout: float = 5.0):
        loop = asyncio.get_event_loop()
        deadline = loop.time() + timeout
        while loop.time() < deadline:
            if object_id in self._states:
                return self._states[object_id]
            await asyncio.sleep(0.05)
        raise AssertionError(
            f"Never received a state for '{object_id}' within {timeout}s "
            f"(seen so far: {self._states})"
        )

    async def wait_for_value(self, object_id: str, expected, timeout: float = 5.0):
        """Like wait_for_state, but waits for the state to actually BECOME
        `expected` -- necessary once an entity already has some earlier
        value cached (e.g. checking an override took effect after the
        schedule already published a different RPM); wait_for_state alone
        would just return that stale value immediately."""
        loop = asyncio.get_event_loop()
        deadline = loop.time() + timeout
        while loop.time() < deadline:
            if self._states.get(object_id) == expected:
                return
            await asyncio.sleep(0.05)
        raise AssertionError(
            f"'{object_id}' never became {expected!r} within {timeout}s "
            f"(last seen: {self._states.get(object_id)!r})"
        )

    def last_state(self, object_id: str):
        """Returns the most recently received state for object_id (or None
        if none has arrived yet) without waiting -- for asserting a value
        stays put after wait_for_state already confirmed an initial one."""
        return self._states.get(object_id)

    async def assert_no_state(self, object_id: str, within: float = 2.0) -> None:
        await asyncio.sleep(within)
        if object_id in self._states:
            raise AssertionError(
                f"Expected no state for '{object_id}', but got {self._states[object_id]!r}"
            )

    @property
    def log(self) -> str:
        return "\n".join(self._log_lines)

    async def aclose(self) -> None:
        if self.client is not None:
            try:
                await self.client.disconnect()
            except Exception:  # noqa: BLE001 -- best-effort teardown
                pass
        if self.motor is not None:
            self.motor.stop()
        if self._proc is not None:
            self._proc.terminate()
            try:
                self._proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                self._proc.kill()
        if self._master_fd is not None:
            try:
                os.close(self._master_fd)
            except OSError:
                pass
        if self._owns_pref_dir:
            shutil.rmtree(self.pref_dir, ignore_errors=True)


@pytest.fixture(scope="session")
def compiled_binary() -> str:
    result = subprocess.run(
        [ESPHOME_BIN, "compile", str(FIXTURE_YAML)],
        cwd=HERE,
        capture_output=True,
        text=True,
    )
    assert result.returncode == 0, (
        f"esphome compile failed:\n{result.stdout}\n{result.stderr}"
    )
    for root, _dirs, files in os.walk(BUILD_DIR):
        for fn in files:
            full = os.path.join(root, fn)
            if fn == "program" and os.access(full, os.X_OK):
                return full
    pytest.fail(f"Built binary not found under {BUILD_DIR}")


@pytest_asyncio.fixture
async def harness(compiled_binary: str, request: pytest.FixtureRequest):
    h = Harness(compiled_binary)
    yield h
    if request.node.rep_call.failed:
        print(f"\n--- component log ({request.node.name}) ---\n{h.log}")
    await h.aclose()


@pytest.hookimpl(tryfirst=True, hookwrapper=True)
def pytest_runtest_makereport(item, call):
    # Standard pytest recipe for exposing pass/fail outcome to fixture
    # teardown code (used above to print the component's log only on
    # failure, not on every passing test).
    outcome = yield
    report = outcome.get_result()
    setattr(item, f"rep_{report.when}", report)
