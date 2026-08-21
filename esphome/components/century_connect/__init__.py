import esphome.codegen as cg
import esphome.config_validation as cv
from esphome.components import time, uart
from esphome.const import CONF_ID, CONF_TIME_ID

# Custom API services (set_schedule/override) need api::CustomAPIDevice --
# the user's YAML must have `api: {custom_services: true}` or compilation
# fails (enforced by the api component's own static_assert), but that's a
# compile-time requirement, not a component load-order dependency, so it's
# documented in example.yaml/demo.yaml rather than listed here.
DEPENDENCIES = ["uart", "time"]
AUTO_LOAD = ["json"]
CODEOWNERS = ["@screamnAbdab"]

century_connect_ns = cg.esphome_ns.namespace("century_connect")
CenturyConnectComponent = century_connect_ns.class_(
    "CenturyConnectComponent", cg.PollingComponent, uart.UARTDevice
)

CONF_CENTURY_CONNECT_ID = "century_connect_id"

# 5.5s: matches the alternating control/telemetry cadence verified against
# real hardware on the Arduino build (mqtt-v0.2.2) -- see CLAUDE.md.
CONFIG_SCHEMA = (
    cv.Schema(
        {
            cv.GenerateID(): cv.declare_id(CenturyConnectComponent),
            cv.GenerateID(CONF_TIME_ID): cv.use_id(time.RealTimeClock),
        }
    )
    .extend(cv.polling_component_schema("5500ms"))
    .extend(uart.UART_DEVICE_SCHEMA)
)


async def to_code(config):
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)
    await uart.register_uart_device(var, config)

    time_ = await cg.get_variable(config[CONF_TIME_ID])
    cg.add(var.set_time(time_))
