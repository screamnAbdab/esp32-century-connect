import esphome.codegen as cg
import esphome.config_validation as cv
from esphome.components import sensor
from esphome.const import (
    CONF_TYPE,
    DEVICE_CLASS_POWER,
    STATE_CLASS_MEASUREMENT,
    UNIT_WATT,
)

from . import CONF_CENTURY_CONNECT_ID, CenturyConnectComponent

DEPENDENCIES = ["century_connect"]

TYPE_WATTS = "watts"
TYPE_RPM = "rpm"
TYPE_OVERRIDE_REMAINING = "override_remaining"

TYPES = {
    TYPE_WATTS: (
        "set_watts_sensor",
        sensor.sensor_schema(
            unit_of_measurement=UNIT_WATT,
            accuracy_decimals=0,
            device_class=DEVICE_CLASS_POWER,
            state_class=STATE_CLASS_MEASUREMENT,
        ),
    ),
    TYPE_RPM: (
        "set_rpm_sensor",
        sensor.sensor_schema(
            unit_of_measurement="RPM",
            accuracy_decimals=0,
            icon="mdi:speedometer",
            state_class=STATE_CLASS_MEASUREMENT,
        ),
    ),
    TYPE_OVERRIDE_REMAINING: (
        "set_override_remaining_sensor",
        sensor.sensor_schema(
            unit_of_measurement="s",
            accuracy_decimals=0,
            icon="mdi:timer-sand",
            state_class=STATE_CLASS_MEASUREMENT,
        ),
    ),
}

CONFIG_SCHEMA = cv.typed_schema(
    {
        type_id: schema.extend(
            {cv.GenerateID(CONF_CENTURY_CONNECT_ID): cv.use_id(CenturyConnectComponent)}
        )
        for type_id, (_setter, schema) in TYPES.items()
    }
)


async def to_code(config):
    hub = await cg.get_variable(config[CONF_CENTURY_CONNECT_ID])
    var = await sensor.new_sensor(config)
    setter, _schema = TYPES[config[CONF_TYPE]]
    cg.add(getattr(hub, setter)(var))
