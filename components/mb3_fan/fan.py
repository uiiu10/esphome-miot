"""Expose mb3 power, modes, and the saved Favorite motor speed as one fan."""

import esphome.codegen as cg
import esphome.config_validation as cv
from esphome.components import fan
from esphome.components.miot import CONF_MIOT_ID, Miot

DEPENDENCIES = ["miot"]
mb3_ns = cg.esphome_ns.namespace("mb3_fan")
MB3Fan = mb3_ns.class_("MB3Fan", cg.Component, fan.Fan)

CONFIG_SCHEMA = (
    fan.fan_schema(MB3Fan, default_restore_mode="NO_RESTORE")
    .extend({cv.GenerateID(CONF_MIOT_ID): cv.use_id(Miot)})
    .extend(cv.COMPONENT_SCHEMA)
)


async def to_code(config):
    parent = await cg.get_variable(config[CONF_MIOT_ID])
    var = await fan.new_fan(config, parent)
    await cg.register_component(var, config)
    fan.set_preset_modes(var, ["Auto", "Night", "Low", "Medium", "High"])
