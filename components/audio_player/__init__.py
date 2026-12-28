import esphome.codegen as cg
from esphome.components.esp32 import add_idf_component
from esphome.components import audio_dac, speaker
from esphome.const import CONF_AUDIO_DAC, CONF_ID, CONF_SPEAKER
import esphome.config_validation as cv

CODEOWNERS = ["@LemonadeOS"]
DEPENDENCIES = ["audio", "audio_dac", "speaker"]

audio_player_ns = cg.esphome_ns.namespace("audio_player")
AudioPlayer = audio_player_ns.class_("AudioPlayer", cg.Component)

CONFIG_SCHEMA = cv.All(
    cv.Schema(
        {
            cv.GenerateID(): cv.declare_id(AudioPlayer),
            cv.Required(CONF_SPEAKER): cv.use_id(speaker.Speaker),
            cv.Required(CONF_AUDIO_DAC): cv.use_id(audio_dac.AudioDac),
        }
    ).extend(cv.COMPONENT_SCHEMA),
    cv.only_on_esp32,
)


async def to_code(config):
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)
    cg.add(var.set_speaker(await cg.get_variable(config[CONF_SPEAKER])))
    cg.add(var.set_audio_dac(await cg.get_variable(config[CONF_AUDIO_DAC])))
    cg.add_define("USE_AUDIO_PLAYER")
    cg.add_define("USE_AUDIO_PSRAM_BUDGET")
    cg.add_define("USE_ESP_AUDIO_EFFECTS")
    add_idf_component(name="espressif/esp_audio_effects", ref="1.4.6")
