from __future__ import annotations

import asyncio
import logging

from bleak import BleakClient
from bleak.exc import BleakError

_LOGGER = logging.getLogger(__name__)


async def establish_connection(client_class=BleakClient, device=None, name=None, max_attempts: int = 3, **kwargs):
    if device is None and isinstance(client_class, str):
        device = client_class
        client_class = BleakClient
    attempts = max_attempts
    last_exc = None
    for attempt in range(1, attempts + 1):
        try:
            client = client_class(device, **kwargs)
            await client.connect(timeout=kwargs.get("timeout", 30))
            return client
        except (BleakError, TimeoutError, asyncio.TimeoutError, OSError) as exc:
            last_exc = exc
            if attempt == attempts:
                raise
            await asyncio.sleep(0.5)
    if last_exc:
        raise last_exc
    raise ConnectionError("Failed to establish connection")
