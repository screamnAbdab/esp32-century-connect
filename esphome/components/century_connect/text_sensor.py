import esphome.codegen as cg
import esphome.config_validation as cv
from esphome.components import text_sensor

from . import CONF_CENTURY_CONNECT_ID, CenturyConnectComponent

DEPENDENCIES = ["century_connect"]

CONFIG_SCHEMA = text_sensor.text_sensor_schema(icon="mdi:calendar-clock").extend(
    {
        cv.GenerateID(CONF_CENTURY_CONNECT_ID): cv.use_id(CenturyConnectComponent),
    }
)


async def to_code(config):
    hub = await cg.get_variable(config[CONF_CENTURY_CONNECT_ID])
    var = await text_sensor.new_text_sensor(config)
    cg.add(hub.set_schedule_text_sensor(var))
