import esphome.codegen as cg
import esphome.config_validation as cv
from esphome.components import binary_sensor

from . import CONF_CENTURY_CONNECT_ID, CenturyConnectComponent

DEPENDENCIES = ["century_connect"]

CONFIG_SCHEMA = binary_sensor.binary_sensor_schema().extend(
    {
        cv.GenerateID(CONF_CENTURY_CONNECT_ID): cv.use_id(CenturyConnectComponent),
    }
)


async def to_code(config):
    hub = await cg.get_variable(config[CONF_CENTURY_CONNECT_ID])
    var = await binary_sensor.new_binary_sensor(config)
    cg.add(hub.set_running_binary_sensor(var))
