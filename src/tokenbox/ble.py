"""Bluetooth LE link to the display, with the same read/write calls as the serial port.

The display is found by the name it reported over USB, so plug it in once
first. The operating system handles pairing: the display shows a passkey that
is typed on the computer.
"""

from __future__ import annotations

import asyncio
import sys
import threading

from . import collect, devices

SERVICE = "6e400001-b5a3-f393-e0a9-e50e24dcca9e"
RX = "6e400002-b5a3-f393-e0a9-e50e24dcca9e"  # host -> display
TX = "6e400003-b5a3-f393-e0a9-e50e24dcca9e"  # display -> host
NAME_FILE = collect.CACHE_DIR / "ble_name"
PAIR_TIMEOUT_S = 60  # the first write waits for the passkey to be typed


def remember(name: str) -> None:
    _, is_new = devices.remember_device(ble_name=name)
    if name != known_name():
        collect.CACHE_DIR.mkdir(parents=True, exist_ok=True)
        NAME_FILE.write_text(name)
    if is_new:
        print(f"will use {name} over Bluetooth when unplugged", file=sys.stderr)


def known_name() -> str | None:
    try:
        return NAME_FILE.read_text().strip() or None
    except OSError:
        return None


def known_names() -> list[str]:
    return devices.known_ble_names()


def discover_names(wanted: set[str], timeout: float = 4.0) -> set[str]:
    """Scan once and return advertising tokenbox display names matching `wanted`."""
    if not wanted:
        return set()

    async def _scan():
        from bleak import BleakScanner

        found = await BleakScanner.discover(timeout=timeout, service_uuids=[SERVICE], return_adv=True)
        out: set[str] = set()
        for dev, adv in found.values():
            n = adv.local_name or dev.name or ""
            if n in wanted:
                out.add(n)
        return out

    return asyncio.run(_scan())


class BleLink:
    """A connected display. Bleak runs on its own event loop thread."""

    def __init__(self, name: str) -> None:
        self.name = name
        self._buf = bytearray()
        self._lock = threading.Lock()
        self._client = None
        self._loop = asyncio.new_event_loop()
        self._thread = threading.Thread(target=self._loop.run_forever, daemon=True)
        self._thread.start()
        try:
            self._run(self._connect(), PAIR_TIMEOUT_S + 30)
        except BaseException:
            self.close()
            raise

    def _run(self, coro, timeout: float):
        return asyncio.run_coroutine_threadsafe(coro, self._loop).result(timeout)

    def _received(self, _char, data: bytearray) -> None:
        with self._lock:
            self._buf += data

    async def _connect(self) -> None:
        from bleak import BleakClient, BleakScanner

        dev = await BleakScanner.find_device_by_filter(
            lambda d, adv: (adv.local_name or d.name) == self.name, timeout=5, service_uuids=[SERVICE]
        )
        if dev is None:
            raise LookupError(f"{self.name} not found")
        client = BleakClient(dev)
        await client.connect()
        self._client = client
        await client.start_notify(TX, self._received)
        # An empty line: makes the OS pair now, before there is data to lose.
        await asyncio.wait_for(client.write_gatt_char(RX, b"\n", response=True), PAIR_TIMEOUT_S)

    async def _send(self, data: bytes) -> None:
        char = self._client.services.get_characteristic(RX)
        size = min(max(char.max_write_without_response_size, 20), 512)
        for i in range(0, len(data), size):
            await self._client.write_gatt_char(char, data[i : i + size], response=True)

    def write(self, data: bytes) -> None:
        self._run(self._send(data), 10)

    def read(self, n: int) -> bytes:
        if not self._client.is_connected:
            raise ConnectionError("Bluetooth disconnected")
        with self._lock:
            data = bytes(self._buf[:n])
            del self._buf[:n]
        return data

    def flush(self) -> None:
        pass  # writes are acknowledged

    def close(self) -> None:
        if not self._thread.is_alive():
            return
        if self._client is not None:
            try:
                self._run(self._client.disconnect(), 5)
            except Exception:
                pass
        self._loop.call_soon_threadsafe(self._loop.stop)
        self._thread.join(timeout=2)
