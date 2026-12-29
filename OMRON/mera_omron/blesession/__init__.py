from __future__ import annotations

import asyncio
import contextlib
import functools
import inspect
import logging
from dataclasses import dataclass, field
from typing import Any, AsyncIterator, Callable

from bleak import BleakClient
from bleak.backends.characteristic import BleakGATTCharacteristic

_LOGGER = logging.getLogger(__name__)

DISCONNECT_TIMEOUT_S = 10.0
WRITE_TIMEOUT_S = 10.0


class NotificationTimeout(asyncio.TimeoutError):
    pass


class WriteTimeout(asyncio.TimeoutError):
    pass


class ConnectFailed(ConnectionError):
    def __init__(self, message: str = "", detail: str | None = None):
        super().__init__(message)
        self.detail = detail


class stages:
    SESSION = "session"
    AUTH = "auth"
    TRANSFER = "transfer"
    FINISH = "finish"


class _Stage:
    def __init__(self, name: str, shared: str):
        self.name = name
        self.shared = shared


class _SessionTraceBase:
    def __init__(self, stage_map: dict[str, _Stage] | None = None):
        self.stage_map = stage_map or {}
        self.facts: dict[str, Any] = {}
        self.link = None
        self.failed_stage: str | None = None
        self.failed_detail: str | None = None
        self._timers: dict[str, float] = {}

    @contextlib.asynccontextmanager
    async def timed(self, stage: str):
        import time
        start = time.monotonic()
        try:
            yield
        except Exception as exc:
            self.failed_stage = stage
            if not self.failed_detail and hasattr(exc, "detail"):
                self.failed_detail = getattr(exc, "detail")
            raise
        finally:
            self._timers[stage] = time.monotonic() - start

    def note(self, **kwargs):
        self.facts.update(kwargs)

    def forgive(self, stage: str):
        if self.failed_stage == stage:
            self.failed_stage = None
            self.failed_detail = None


class SessionTrace(_SessionTraceBase):
    def __init__(self, stage_map=None):
        super().__init__(stage_map)


def traced(stage: str):
    def decorator(func):
        @functools.wraps(func)
        async def wrapper(self, *args, **kwargs):
            trace = getattr(self, "trace", None)
            if trace is not None and hasattr(trace, "timed"):
                async with trace.timed(stage):
                    return await func(self, *args, **kwargs)
            return await func(self, *args, **kwargs)
        return wrapper
    return decorator


class Notifications:
    def __init__(self, client: BleakClient, char_uuid: str, settle: float = 0.0, recover: bool = False):
        self.client = client
        self.char_uuid = char_uuid
        self.settle = settle
        self.recover = recover
        self._queue: asyncio.Queue[bytes] = asyncio.Queue()
        self._loop = asyncio.get_running_loop()

    async def __aenter__(self):
        await start_notify_with_recovery(self.client, self.char_uuid, self._on_notify, recover=self.recover)
        if self.settle > 0:
            await asyncio.sleep(self.settle)
        return self

    async def __aexit__(self, exc_type, exc, tb):
        await stop_notify_best_effort(self.client, self.char_uuid)
        return False

    def _on_notify(self, sender, data):
        try:
            self._queue.put_nowait(bytes(data))
        except Exception:
            pass

    def clear(self):
        items = []
        while True:
            try:
                items.append(self._queue.get_nowait())
            except asyncio.QueueEmpty:
                break
        return items

    async def next(self, timeout: float, step: str = ""):
        try:
            async with asyncio.timeout(timeout):
                return await self._queue.get()
        except TimeoutError as exc:
            raise NotificationTimeout(f"Notification timeout for {self.char_uuid} step={step}") from exc

    async def request(self, char_uuid: str, data: bytes, timeout: float, write_timeout: float = WRITE_TIMEOUT_S,
                     step: str = "", response: bool | None = None, accept: Callable[[bytes], bool] | None = None):
        self.clear()
        await _write_char(self.client, char_uuid, data, response=response, timeout=write_timeout)
        deadline = asyncio.get_running_loop().time() + timeout
        while True:
            remaining = deadline - asyncio.get_running_loop().time()
            if remaining <= 0:
                raise NotificationTimeout(f"Request timeout for {char_uuid} step={step}")
            try:
                async with asyncio.timeout(remaining):
                    item = await self._queue.get()
            except TimeoutError as exc:
                raise NotificationTimeout(f"Request timeout for {char_uuid} step={step}") from exc
            if accept is None or accept(item):
                return item


async def _write_char(client: BleakClient, char_specifier, data: bytes, response: bool | None = None, timeout: float = WRITE_TIMEOUT_S):
    try:
        async with asyncio.timeout(timeout):
            if response is None:
                try:
                    await client.write_gatt_char(char_specifier, data, response=False)
                    return
                except TypeError:
                    await client.write_gatt_char(char_specifier, data)
                    return
            await client.write_gatt_char(char_specifier, data, response=response)
            return
    except TimeoutError as exc:
        raise WriteTimeout(str(exc)) from exc


async def guarded_write(client: BleakClient, char_specifier, data: bytes, step: str = "", response: bool | None = None):
    return await _write_char(client, char_specifier, data, response=response)


async def start_notify_with_recovery(client: BleakClient, char_uuid: str, callback, recover: bool = False):
    def _cb(sender, data):
        try:
            sig = inspect.signature(callback)
            if len(sig.parameters) == 2:
                callback(sender, data)
            else:
                callback(sender, bytearray(data))
        except Exception:
            try:
                callback(sender, data)
            except Exception as exc:
                _LOGGER.debug("notify callback error: %s", exc)

    try:
        await client.start_notify(char_uuid, _cb)
    except Exception as exc:
        if recover:
            try:
                await client.stop_notify(char_uuid)
            except Exception:
                pass
            await client.start_notify(char_uuid, _cb)
            return
        raise


async def stop_notify_best_effort(client: BleakClient, char_uuid: str):
    try:
        await client.stop_notify(char_uuid)
    except Exception:
        pass


def connected_via(client: BleakClient):
    return None


def probe_link(client: BleakClient, ble_device=None):
    from .link import LinkInfo
    return LinkInfo(via=None, source=None, proxy=None)
