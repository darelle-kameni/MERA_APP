from __future__ import annotations

from dataclasses import dataclass, field
from enum import Enum
from typing import Any


class BaseDeviceClass:
    TEMPERATURE = "temperature"
    HUMIDITY = "humidity"
    PRESSURE = "pressure"
    ILLUMINANCE = "illuminance"
    BATTERY = "battery"
    VOLTAGE = "voltage"
    CURRENT = "current"
    POWER = "power"
    ENERGY = "energy"
    SIGNAL_STRENGTH = "signal_strength"
    MOISTURE = "moisture"
    CO2 = "carbon_dioxide"
    CO = "carbon_monoxide"
    PM25 = "pm25"
    PM10 = "pm10"
    GAS = "gas"
    PROBLEM = "problem"
    CONNECTIVITY = "connectivity"
    SAFETY = "safety"
    MOVING = "moving"
    OCCUPANCY = "occupancy"
    OPENING = "opening"
    PLUG = "plug"
    POWER_FACTOR = "power_factor"
    RESTART = "restart"
    UPDATE = "update"


class SensorDeviceClass:
    TEMPERATURE = BaseDeviceClass.TEMPERATURE
    HUMIDITY = BaseDeviceClass.HUMIDITY
    PRESSURE = BaseDeviceClass.PRESSURE
    ILLUMINANCE = BaseDeviceClass.ILLUMINANCE
    BATTERY = BaseDeviceClass.BATTERY
    VOLTAGE = BaseDeviceClass.VOLTAGE
    CURRENT = BaseDeviceClass.CURRENT
    POWER = BaseDeviceClass.POWER
    ENERGY = BaseDeviceClass.ENERGY
    SIGNAL_STRENGTH = BaseDeviceClass.SIGNAL_STRENGTH
    MOISTURE = BaseDeviceClass.MOISTURE
    CO2 = BaseDeviceClass.CO2
    GAS = BaseDeviceClass.GAS
    PM25 = BaseDeviceClass.PM25
    PM10 = BaseDeviceClass.PM10


class Units(str, Enum):
    CELSIUS = "°C"
    FAHRENHEIT = "°F"
    KELVIN = "K"
    PERCENTAGE = "%"
    HPA = "hPa"
    MBAR = "mbar"
    INHG = "inHg"
    MMHG = "mmHg"
    LUX = "lx"
    VOLT = "V"
    AMPERE = "A"
    WATT = "W"
    KILOWATT = "kW"
    WATT_HOUR = "Wh"
    KILOWATT_HOUR = "kWh"
    MEGAWATT_HOUR = "MWh"
    PPM = "ppm"
    PPB = "ppb"
    MICROGRAMS_PER_CUBIC_METER = "µg/m³"
    MILLIGRAMS_PER_CUBIC_METER = "mg/m³"


@dataclass
class SensorDescription:
    key: str
    device_class: Any = None
    native_unit_of_measurement: str | None = None
    name: str | None = None


@dataclass
class SensorValue:
    key: str
    device_class: Any = None
    native_value: Any = None
    native_unit_of_measurement: str | None = None
    name: str | None = None


@dataclass
class BinarySensorDescription:
    key: str
    device_class: Any = None
    name: str | None = None


@dataclass
class BinarySensorValue:
    key: str
    device_class: Any = None
    native_value: bool | None = None
    name: str | None = None


@dataclass
class DeviceKey:
    key: str


@dataclass
class SensorUpdate:
    title: str | None = None
    device: DeviceKey | None = None
    entity_descriptions: dict[Any, Any] = field(default_factory=dict)
    entity_values: dict[Any, Any] = field(default_factory=dict)
    entity_names: dict[Any, Any] = field(default_factory=dict)
    binary_entity_descriptions: dict[Any, Any] = field(default_factory=dict)
    binary_entity_values: dict[Any, Any] = field(default_factory=dict)
    binary_entity_names: dict[Any, Any] = field(default_factory=dict)
    events: dict[Any, Any] = field(default_factory=dict)


class DeviceClass:
    pass
