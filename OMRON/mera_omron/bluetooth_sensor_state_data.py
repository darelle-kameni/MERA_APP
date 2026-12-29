from __future__ import annotations

from typing import Any

from sensor_state_data import SensorUpdate


class BluetoothData:
    def __init__(self):
        self._data: dict[str, Any] = {}

    def update(self, service_info) -> SensorUpdate:
        return SensorUpdate()

    def supported(self, service_info) -> bool:
        return True
