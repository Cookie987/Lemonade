import esphome.codegen as cg
from esphome.components import esp32, lua_runtime, sd_mmc_card, switch
from esphome.components.esp32 import (
    VARIANT_ESP32S3,
    add_idf_component,
    add_idf_sdkconfig_option,
)
import esphome.config_validation as cv

from .. import usb_msc_ns

DEPENDENCIES = ["esp32", "sd_mmc_card", "usb_host", "lua_runtime"]

CONF_SD_CARD = "sd_card"
CONF_USB_MODE_SWITCH = "usb_mode_switch"
CONF_LUA_RUNTIME = "lua_runtime"
CONF_ALLOW_LIGHT_SLEEP = "allow_light_sleep"

UsbMscSwitch = usb_msc_ns.class_("UsbMscSwitch", switch.Switch, cg.Component)

CONFIG_SCHEMA = cv.All(
    switch.switch_schema(
        UsbMscSwitch,
        # Never restore into card-reader mode at boot: the USB host stack has just
        # been installed and the card mounted, and a power cycle is the way out if
        # the switch ever gets stuck.
        default_restore_mode="ALWAYS_OFF",
        icon="mdi:usb-flash-drive",
    )
    .extend(
        {
            cv.Required(CONF_SD_CARD): cv.use_id(sd_mmc_card.SdMmc),
            # usb_mode's switch: whose PHY choice gets replayed on the way out.
            cv.Optional(CONF_USB_MODE_SWITCH): cv.use_id(switch.Switch),
            # Lua runtime: running apps are aborted before the card is taken away.
            cv.Optional(CONF_LUA_RUNTIME): cv.use_id(lua_runtime.LuaRuntime),
            # USB dies in light sleep (a pending transfer fails and the device drops
            # off the bus), so the card reader holds ESP_PM_APB_FREQ_MAX +
            # ESP_PM_NO_LIGHT_SLEEP unless this is explicitly allowed.
            cv.Optional(CONF_ALLOW_LIGHT_SLEEP, default=False): cv.boolean,
        }
    )
    .extend(cv.COMPONENT_SCHEMA),
    esp32.only_on_variant(supported=[VARIANT_ESP32S3]),
)


async def to_code(config):
    var = await switch.new_switch(config)
    await cg.register_component(var, config)
    cg.add(var.set_sd_card(await cg.get_variable(config[CONF_SD_CARD])))
    cg.add(var.set_allow_light_sleep(config[CONF_ALLOW_LIGHT_SLEEP]))
    if CONF_USB_MODE_SWITCH in config:
        cg.add(var.set_usb_mode_switch(await cg.get_variable(config[CONF_USB_MODE_SWITCH])))
    if CONF_LUA_RUNTIME in config:
        cg.add(var.set_lua_runtime(await cg.get_variable(config[CONF_LUA_RUNTIME])))

    # esp_tinyusb 1.x: tinyusb_msc_storage_init_sdmmc() takes an already initialised
    # sdmmc_card_t, which is exactly what sd_mmc_card hands over - no second SDMMC
    # host init and no FATFS layer underneath the PC's writes.
    add_idf_component(name="espressif/esp_tinyusb", ref="1.7.6~1")
    add_idf_sdkconfig_option("CONFIG_TINYUSB_MSC_ENABLED", True)
    # esp_tinyusb mounts the card on its own when the PC ejects the volume
    # (tud_umount_cb). Keep that away from /sdcard and /data: this path is never
    # used by the firmware, and the mount is dropped again on the way out.
    add_idf_sdkconfig_option("CONFIG_TINYUSB_MSC_MOUNT_PATH", "/msc")
