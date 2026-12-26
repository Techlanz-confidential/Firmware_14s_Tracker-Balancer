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
import time
import struct
from concurrent.futures import Future
from typing import Optional

from bleak import BleakClient, BleakScanner
from bleak.backends.characteristic import BleakGATTCharacteristic
from bleak.backends.device import BLEDevice
from bleak.backends.scanner import AdvertisementData
from bleak.exc import BleakError

from . import protocol as p

ACK_TIMEOUT_S = 5.0       # the board answers on its next 100 ms tick
LOG_PART_TIMEOUT_S = 4.0  # five frames after the ACK (three before protocol 9)
CONNECT_TIMEOUT_S = 20.0
THRESHOLD_CONFIRM_TIMEOUT_S = 13.0  # firmware drops a staged threshold after 12 s (BMS_CFG_CONFIRM_MS)


class CommandError(Exception):
    pass


class BmsLink:
    def __init__(self) -> None:
        self.events: "queue.Queue[tuple]" = queue.Queue()
        self._loop = asyncio.new_event_loop()
        self._thread = threading.Thread(target=self._run, name="ble", daemon=True)
        self._client: Optional[BleakClient] = None
        self._devices: dict[str, BLEDevice] = {}
        self._scan_task: Optional[asyncio.Task] = None
        self._command_lock: Optional[asyncio.Lock] = None
        self._ack_waiter: Optional[tuple[int, asyncio.Future]] = None
        self._pages = None
        self._log_waiter: Optional[tuple[p.LogAssembler, asyncio.Future]] = None

        self._thread.start()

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
        elif self._client is not None:
            return
        if self._pages is not None:
            self._pages.put_nowait(None)
        for waiter in (self._ack_waiter, self._log_waiter):
            if waiter is not None and not waiter[1].done():
                waiter[1].set_exception(CommandError("link lost"))
        self.events.put(("link", "Disconnected", False))

    def _on_notify(self, _char: BleakGATTCharacteristic, data: bytearray) -> None:
        frame = p.decode(bytes(data))
        if frame is None:
            return
        frame.received_at = time.time()
        frame.received_monotonic = time.monotonic()
        if frame.kind == 0xA6 and self._ack_waiter is not None:
            cmd, future = self._ack_waiter
            if frame.body.cmd == cmd and not future.done():
                future.set_result(frame.body)
        if frame.kind == 0xAC and self._log_waiter is not None:
            assembler, future = self._log_waiter
            if assembler.add(frame.body) and not future.done():
                future.set_result(assembler)
        if self._pages is not None and frame.kind in (0xA6, 0xAE, 0xA4, 0xA5, 0xB5):
            self._pages.put_nowait(bytes(data))
        self.events.put(("frame", frame))

    # ------------------------------------------------------------------ commands

    def send(self, payload: bytes) -> Future:
        """Thread-safe: concurrent Future resolving to the board's Ack."""
        return self._submit(self._send(self._client, payload))

    async def _send(self, client, payload: bytes) -> p.Ack:
        async with self._command_lock:  # the board holds one command at a time
            self._check_client(client)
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
                ack = await self._send_locked(p.log_record_command(age))
                if not ack.ok:
                    return ack, None
                assembler = await asyncio.wait_for(future, LOG_PART_TIMEOUT_S)
                return ack, assembler.record()
            except asyncio.TimeoutError as exc:
                raise CommandError(f"fault log record {age} incomplete") from exc
            finally:
                self._log_waiter = None

    @staticmethod
    def _accepted(ack):
        if not ack.ok:
            raise CommandError(p.ACK_RESULTS.get(ack.result, f"Board error {ack.result}"))
        return ack

    def _check_client(self, client):
        if client is None or self._client is not client or not client.is_connected:
            raise CommandError("Connection changed; read the board again.")

    async def _read_pages(self, client, cmd, count):
        """Hold the caller's command lock through the ACK and all matching parts."""
        self._check_client(client)
        pages = self._pages = asyncio.Queue()
        try:
            ack = self._accepted(await self._send_locked(cmd))
            status = None
            if cmd[0] == p.CMD_CFG_READ:
                status = p.config_status(ack)
                if (status.version, status.size) not in ((1, 152), (2, 152), (3, 156), (4, 156), (5, 172), (6, 172)) or status.parts < 10:
                    raise CommandError("Unsupported configuration record format")
            parts = {}
            seq = None
            target = status.parts if status is not None else count
            deadline = self._loop.time() + 12
            while len(parts) < target:
                raw = await asyncio.wait_for(pages.get(), deadline - self._loop.time())
                if raw is None:
                    raise CommandError("Disconnected during read")
                if raw[0] == 0xA6 and raw[2] == cmd[0]:
                    seq = raw[1]
                    if cmd[0] == p.CMD_READ_THRESHOLDS and raw[4] >= 2:
                        target = raw[4]
                elif raw[1] == seq:
                    if status is not None and raw[0] == 0xAE and raw[2] == cmd[1] and raw[3] < target:
                        parts[raw[3]] = raw[4:]
                    elif status is None and raw[0] in (0xA4, 0xA5):
                        parts[raw[0] - 0xA4] = raw[2:]
                    elif status is None and raw[0] == 0xB5:
                        parts[2] = raw[2:]
            return status, b"".join(parts[i] for i in range(target))
        except asyncio.TimeoutError as exc:
            raise CommandError("Incomplete board response; read again.") from exc
        finally:
            self._pages = None

    def read_record(self, staged=False):
        return self._submit(self._read_record(self._client, staged))

    async def _read_record(self, client, staged):
        async with self._command_lock:
            status, data = await self._read_pages(client, p.command(p.CMD_CFG_READ, int(staged)), 10)
            return status, p.config_record(data[:status.size])

    def stage_field(self, field, value, index=0):
        return self._submit(self._stage_field(self._client, field, value, index))

    async def _stage_field(self, client, field, value, index):
        async with self._command_lock:
            for chunk in p.config_write(field, value, index):
                self._check_client(client)
                self._accepted(await self._send_locked(chunk))

    def calibrate_current(self, meter_ma, bms_ma):
        """Stage the meter/BMS current pair (fields 19, 20) and submit; the board folds it into the shunt."""
        return self._submit(self._calibrate_current(self._client, meter_ma, bms_ma))

    async def _calibrate_current(self, client, meter_ma, bms_ma):
        async with self._command_lock:
            for field, value in ((19, meter_ma), (20, bms_ma)):
                for chunk in p.config_write(field, value):
                    self._check_client(client)
                    self._accepted(await self._send_locked(chunk))
            self._check_client(client)
            return self._accepted(await self._send_locked(p.config_submit()))

    def apply_calibration(self, shunt_uohm_x10: int, meter_ma: int = 0, bms_ma: int = 0):
        """Stage calibrated shunt (field 18) and optional current pair (fields 19, 20), then submit."""
        return self._submit(self._apply_calibration(self._client, shunt_uohm_x10, meter_ma, bms_ma))

    async def _apply_calibration(self, client, shunt_uohm_x10: int, meter_ma: int, bms_ma: int):
        async with self._command_lock:
            pairs = [(18, shunt_uohm_x10)]
            if meter_ma > 0 and bms_ma > 0:
                pairs.extend(((19, meter_ma), (20, bms_ma)))
            for field, value in pairs:
                for chunk in p.config_write(field, value):
                    self._check_client(client)
                    self._accepted(await self._send_locked(chunk))
            self._check_client(client)
            return self._accepted(await self._send_locked(p.config_submit()))

    def calibrate_points(self, points):
        """Send [(BMS A, meter A)], + charging; the board fits and stages them, then submit. [] clears its table."""
        return self._submit(self._calibrate_points(self._client, points))

    async def _calibrate_points(self, client, points):
        async with self._command_lock:
            for index, (bms_a, meter_a) in enumerate(points):
                self._check_client(client)
                self._accepted(await self._send_locked(p.current_cal_point(index, bms_a, meter_a)))
            self._check_client(client)
            ack = await self._send_locked(p.current_cal_fit(len(points)) if points else p.current_cal_clear())
            if not ack.ok and ack.result == 3:
                bad = p.current_cal_status(ack).bad_point
                if bad < len(points):
                    raise CommandError(f"The point at {abs(points[bad][1]):g} A does not fit the others. Take it again.")
                raise CommandError("The points do not give a usable shunt value.")
            cal = p.current_cal_status(self._accepted(ack))
            self._accepted(await self._send_locked(p.config_submit()))
            return cal

    def current_cal_info(self):
        return self._submit(self._current_cal_info(self._client))

    async def _current_cal_info(self, client):
        async with self._command_lock:
            self._check_client(client)
            return p.current_cal_status(self._accepted(await self._send_locked(p.command(p.CMD_CUR_CAL))))

    def calibrate_pack(self, meter_mv: Optional[int]):
        """Stage the AFE Pack Gain for a meter reading (None: the factory trim), then submit."""
        return self._submit(self._calibrate_pack(self._client, meter_mv))

    async def _calibrate_pack(self, client, meter_mv: Optional[int]):
        async with self._command_lock:
            self._check_client(client)
            start = p.pack_cal_factory() if meter_mv is None else p.pack_cal_start(meter_mv)
            cal = p.pack_cal_status(self._accepted(await self._send_locked(start)))
            deadline = self._loop.time() + 12
            while cal.state == p.PACK_CAL_MEASURING:
                if self._loop.time() > deadline:
                    raise CommandError("The board did not finish the PACK measurement")
                await asyncio.sleep(0.4)
                self._check_client(client)
                cal = p.pack_cal_status(self._accepted(await self._send_locked(p.command(p.CMD_PACK_CAL))))
            if cal.state != p.PACK_CAL_STAGED:
                raise CommandError("The board could not measure PACK, or the gain would change by more than 10 %")
            self._accepted(await self._send_locked(p.config_submit()))
            return cal

    def pack_cal_info(self):
        return self._submit(self._pack_cal_info(self._client))

    async def _pack_cal_info(self, client):
        async with self._command_lock:
            self._check_client(client)
            return p.pack_cal_status(self._accepted(await self._send_locked(p.command(p.CMD_PACK_CAL))))

    def config_status(self):
        return self._submit(self._config_status(self._client))

    async def _config_status(self, client):
        async with self._command_lock:
            self._check_client(client)
            ack = self._accepted(await self._send_locked(p.command(p.CMD_CFG_READ, p.CFG_SUMMARY_ONLY)))
            return p.config_status(ack)

    def read_thresholds(self):
        return self._submit(self._thresholds(self._client))

    def save_threshold(self, field, value):
        return self._submit(self._thresholds(self._client, field, value))

    async def _thresholds(self, client, field=None, value=None):
        if field is not None:
            if not 0 <= field < len(p.ALL_THRESHOLD_FIELDS):
                raise ValueError("Unknown threshold")
            fmt = "<h" if 7 <= field <= 10 else "<H"
            payload = bytes((0x11, field)) + struct.pack(fmt, value)
            async with self._command_lock:
                self._check_client(client)
                self._accepted(await self._send_locked(payload))
        # The board stages the value and applies it only in Configuration confirmation: after a
        # 3 s SW1 hold (physical or simulated via SW1 button), or automatically when SW1 check is off.
        # Release the command lock between polls so software SW1 confirm can run while waiting.
        deadline = self._loop.time() + THRESHOLD_CONFIRM_TIMEOUT_S
        while True:
            async with self._command_lock:
                _, data = await self._read_pages(client, p.command(p.CMD_READ_THRESHOLDS), 2)
            values = p.decode_thresholds(data)
            if field is None or values.get(p.ALL_THRESHOLD_FIELDS[field]) == value:
                return values
            if self._loop.time() >= deadline:
                raise CommandError("The board did not apply the threshold (hold SW1 for 3 s within 12 s; "
                                   "Configuration confirmation runs only in Standby); the table shows the "
                                   "board values")
            await asyncio.sleep(0.5)
