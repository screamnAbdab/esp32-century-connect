import esphome.codegen as cg
import esphome.config_validation as cv
from esphome.components import sensor
from esphome.const import DEVICE_CLASS_POWER, STATE_CLASS_MEASUREMENT, UNIT_WATT

from . import CONF_CENTURY_CONNECT_ID, CenturyConnectComponent

DEPENDENCIES = ["century_connect"]

CONFIG_SCHEMA = sensor.sensor_schema(
    unit_of_measurement=UNIT_WATT,
    accuracy_decimals=0,
    device_class=DEVICE_CLASS_POWER,
    state_class=STATE_CLASS_MEASUREMENT,
).extend(
    {
        cv.GenerateID(CONF_CENTURY_CONNECT_ID): cv.use_id(CenturyConnectComponent),
    }
)


async def to_code(config):
    hub = await cg.get_variable(config[CONF_CENTURY_CONNECT_ID])
    var = await sensor.new_sensor(config)
    cg.add(hub.set_watts_sensor(var))
