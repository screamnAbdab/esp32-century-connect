import esphome.codegen as cg
import esphome.config_validation as cv
from esphome.components import binary_sensor
from esphome.const import CONF_TYPE

from . import CONF_CENTURY_CONNECT_ID, CenturyConnectComponent

DEPENDENCIES = ["century_connect"]

TYPE_RUNNING = "running"
TYPE_PRIMING = "priming"

TYPES = {
    TYPE_RUNNING: ("set_running_binary_sensor", binary_sensor.binary_sensor_schema()),
    TYPE_PRIMING: (
        "set_priming_binary_sensor",
        binary_sensor.binary_sensor_schema(icon="mdi:water-pump"),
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
    var = await binary_sensor.new_binary_sensor(config)
    setter, _schema = TYPES[config[CONF_TYPE]]
    cg.add(getattr(hub, setter)(var))
