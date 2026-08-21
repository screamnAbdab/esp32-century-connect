import esphome.codegen as cg
import esphome.config_validation as cv
from esphome.components import uart
from esphome.const import CONF_ID

DEPENDENCIES = ["uart"]
CODEOWNERS = ["@screamnAbdab"]

century_connect_ns = cg.esphome_ns.namespace("century_connect")
CenturyConnectComponent = century_connect_ns.class_(
    "CenturyConnectComponent", cg.PollingComponent, uart.UARTDevice
)

CONF_CENTURY_CONNECT_ID = "century_connect_id"

CONFIG_SCHEMA = (
    cv.Schema(
        {
            cv.GenerateID(): cv.declare_id(CenturyConnectComponent),
        }
    )
    .extend(cv.polling_component_schema("3s"))
    .extend(uart.UART_DEVICE_SCHEMA)
)


async def to_code(config):
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)
    await uart.register_uart_device(var, config)
