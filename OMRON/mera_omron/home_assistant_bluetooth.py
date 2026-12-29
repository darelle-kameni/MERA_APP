from __future__ import annotations

from dataclasses import dataclass
from typing import Any


@dataclass
class BluetoothServiceInfoBleak:
    name: str | None
    address: str
    rssi: int | None
    manufacturer_data: dict[int, bytes]
    service_data: dict[str, bytes]
    service_uuids: list[str]
    source: str
    device: Any = None
    advertisement: Any = None
    connectable: bool = False
    time: float = 0.0
    tx_power: int | None = None
