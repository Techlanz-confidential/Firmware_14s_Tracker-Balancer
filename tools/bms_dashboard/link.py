"""BLE link to the board with bleak (3.x): scanning, one connection, commands with ACKs.

Runs its own asyncio loop on a background thread. The UI calls the thread-safe
methods and reads events from `events` (a queue.Queue); nothing here touches Tk.

Events (tuples):
    ("scan", address, name, rssi, AdvertSummary | None)
    ("link", state_text, connected: bool)
    ("frame", Frame)
    ("error", text)
"""
from __future__ import annotations

import asyncio
import queue
import threading
from concurrent.futures import Future
from typing import Optional

from bleak import BleakClient, BleakScanner
from bleak.backends.characteristic import BleakGATTCharacteristic
from bleak.backends.device import BLEDevice
from bleak.backends.scanner import AdvertisementData
from bleak.exc import BleakError

from . import protocol as p

ACK_TIMEOUT_S = 5.0       # the board answers on its next 333 ms tick
LOG_PART_TIMEOUT_S = 4.0  # three frames after the ACK
CONNECT_TIMEOUT_S = 20.0


class CommandError(Exception):
    pass


class BmsLink:
    def __init__(self) -> None:
        self.events: "queue.Queue[tuple]" = queue.Queue()
        self._loop = asyncio.new_event_loop()
        self._thread = threading.Thread(target=self._run, name="ble", daemon=True)
        self._thread.start()
        self._client: Optional[BleakClient] = None
        self._devices: dict[str, BLEDevice] = {}
        self._scan_task: Optional[asyncio.Task] = None
        self._command_lock: Optional[asyncio.Lock] = None
        self._ack_waiter: Optional[tuple[int, asyncio.Future]] = None
        self._log_waiter: Optional[tuple[p.LogAssembler, asyncio.Future]] = None

    # ------------------------------------------------------------------ thread plumbing

    def _run(self) -> None:
        asyncio.set_event_loop(self._loop)
        self._command_lock = asyncio.Lock()
        self._loop.run_forever()

    def _submit(self, coro) -> Future:
        return asyncio.run_coroutine_threadsafe(coro, self._loop)

    def close(self) -> None:
        try:
            self._submit(self._shutdown()).result(timeout=5)
        except Exception:
            pass
        self._loop.call_soon_threadsafe(self._loop.stop)

    async def _shutdown(self) -> None:
        await self._stop_scan()
        if self._client is not None:
            await self._client.disconnect()

    # ------------------------------------------------------------------ scanning

    def start_scan(self) -> Future:
        return self._submit(self._start_scan())

    def stop_scan(self) -> Future:
        return self._submit(self._stop_scan())

    async def _start_scan(self) -> None:
        if self._scan_task is None or self._scan_task.done():
            self._scan_task = asyncio.create_task(self._scan())

    async def _stop_scan(self) -> None:
        if self._scan_task is not None:
            self._scan_task.cancel()
            try:
                await self._scan_task
            except asyncio.CancelledError:
                pass
            self._scan_task = None

    async def _scan(self) -> None:
        try:
            async with BleakScanner(service_uuids=[p.SERVICE_UUID]) as scanner:
                async for device, adv in scanner.advertisement_data():
                    self._devices[device.address] = device
                    self.events.put(("scan", device.address, adv.local_name or device.name or "",
                                     adv.rssi, p.advert(adv.manufacturer_data)))
        except asyncio.CancelledError:
            raise
        except (BleakError, OSError) as exc:
            self.events.put(("error", f"Scanning stopped: {exc}"))

    # ------------------------------------------------------------------ connection

    def connect(self, address: str) -> Future:
        return self._submit(self._connect(address))

    def disconnect(self) -> Future:
        return self._submit(self._disconnect())

    async def _connect(self, address: str) -> None:
        await self._stop_scan()  # Windows connects more reliably without a running scan
        if self._client is not None and self._client.is_connected:
            return
        target = self._devices.get(address, address)
        self.events.put(("link", f"Connecting to {address}", False))
        client = BleakClient(target, disconnected_callback=self._on_disconnect,
                             services=[p.SERVICE_UUID], timeout=CONNECT_TIMEOUT_S)
        try:
            await client.connect()
            await client.start_notify(p.DATA_UUID, self._on_notify)
        except (BleakError, OSError, asyncio.TimeoutError) as exc:
            self.events.put(("link", f"Connection failed: {exc}", False))
            try:
                await client.disconnect()
            except (BleakError, OSError):
                pass
            return
        self._client = client
        self.events.put(("link", f"Connected to {address}", True))

    async def _disconnect(self) -> None:
        if self._client is not None:
            await self._client.disconnect()

    def _on_disconnect(self, client: BleakClient) -> None:
        # bleak calls this on the loop thread.
        if client is self._client:
            self._client = None
        for waiter in (self._ack_waiter, self._log_waiter):
            if waiter is not None and not waiter[1].done():
                waiter[1].set_exception(CommandError("link lost"))
        self.events.put(("link", "Disconnected", False))

    def _on_notify(self, _char: BleakGATTCharacteristic, data: bytearray) -> None:
        frame = p.decode(bytes(data))
        if frame is None:
            return
        if frame.kind == 0xA6 and self._ack_waiter is not None:
            cmd, future = self._ack_waiter
            if frame.body.cmd == cmd and not future.done():
                future.set_result(frame.body)
        if frame.kind == 0xAC and self._log_waiter is not None:
            assembler, future = self._log_waiter
            if assembler.add(frame.body) and not future.done():
                future.set_result(assembler)
        self.events.put(("frame", frame))

    # ------------------------------------------------------------------ commands

    def send(self, payload: bytes) -> Future:
        """Thread-safe: concurrent Future resolving to the board's Ack."""
        return self._submit(self._send(payload))

    async def _send(self, payload: bytes) -> p.Ack:
        async with self._command_lock:  # the board holds one command at a time
            return await self._send_locked(payload)

    async def _send_locked(self, payload: bytes) -> p.Ack:
        client = self._client
        if client is None or not client.is_connected:
            raise CommandError("not connected")
        future = self._loop.create_future()
        self._ack_waiter = (payload[0], future)
        try:
            await client.write_gatt_char(p.CMD_UUID, payload, response=True)
            return await asyncio.wait_for(future, ACK_TIMEOUT_S)
        except asyncio.TimeoutError as exc:
            raise CommandError(f"no answer to command 0x{payload[0]:02X}") from exc
        except (BleakError, OSError) as exc:
            raise CommandError(f"write failed: {exc}") from exc
        finally:
            self._ack_waiter = None

    def read_log(self, age: int) -> Future:
        """Thread-safe: (Ack, LogRecord | None) for one fault log record."""
        return self._submit(self._read_log(age))

    async def _read_log(self, age: int):
        async with self._command_lock:
            future = self._loop.create_future()
            self._log_waiter = (p.LogAssembler(age), future)
            try:
                ack = await self._send_locked(p.log_command(age))
                if not ack.ok:
                    return ack, None
                assembler = await asyncio.wait_for(future, LOG_PART_TIMEOUT_S)
                return ack, assembler.record()
            except asyncio.TimeoutError as exc:
                raise CommandError(f"fault log record {age} incomplete") from exc
            finally:
                self._log_waiter = None
