"""LemonadeOS 服务层组件。

跟界面无关的固件底座都放在这里，业务用 YAML lambda 直接调 ``lemonade::xxx()``：

* ``storage`` —— 内部 flash / SD 卡二选一，以及路径解析、原子写、追加写；
* ``messages`` / ``chat`` —— 聊天消息的 PSRAM ring + 追加式落盘、联系人模型；
* ``media`` —— 运行时图片解码（全屏背景 JPEG、应用图标 PNG）与缓存预算；
* ``home`` —— 主屏幕模型（应用扫描、图标表、网格坐标、布局持久化）。

约定见 ``lemonade.h``：组件里不放 LVGL 对象、不做页面布局、不跑动画。
"""

import esphome.codegen as cg
import esphome.config_validation as cv
from esphome.const import CONF_ID

CODEOWNERS = ["@Cookie987"]
DEPENDENCIES = ["esp32"]
AUTO_LOAD = ["json", "lvgl_s3_blend"]

CONF_STORAGE = "storage"
CONF_MEDIA = "media"
CONF_HOME = "home"

CONF_PREFER_SD = "prefer_sd"
CONF_SD_ROOT = "sd_root"
CONF_INTERNAL_ROOT = "internal_root"
CONF_IMAGE_CACHE_BYTES = "image_cache_bytes"
CONF_APP_DIR = "app_dir"
CONF_GRID_COLS = "grid_cols"
CONF_MAX_ICONS = "max_icons"
CONF_GRID_FIRST_X = "grid_first_x"
CONF_GRID_DX = "grid_dx"
CONF_GRID_FIRST_Y = "grid_first_y"
CONF_GRID_DY = "grid_dy"

lemonade_ns = cg.esphome_ns.namespace("lemonade")
LemonadeOS = lemonade_ns.class_("LemonadeOS", cg.Component)

STORAGE_SCHEMA = cv.Schema(
    {
        # 有卡优先写卡：SD 卡写不经过 flash cache，UI 不会被写盘冻住
        cv.Optional(CONF_PREFER_SD, default=True): cv.boolean,
        cv.Optional(CONF_SD_ROOT, default="/sdcard/var"): cv.string_strict,
        cv.Optional(CONF_INTERNAL_ROOT, default="/data"): cv.string_strict,
    }
)

MEDIA_SCHEMA = cv.Schema(
    {
        # 应用图标（PNG）缓存总预算，超出后图标回落成文件源
        cv.Optional(CONF_IMAGE_CACHE_BYTES, default=1536 * 1024): cv.int_range(min=0, max=8 * 1024 * 1024),
    }
)

HOME_SCHEMA = cv.Schema(
    {
        cv.Optional(CONF_APP_DIR, default="/sdcard/opt"): cv.string_strict,
        cv.Optional(CONF_GRID_COLS, default=3): cv.int_range(min=1, max=8),
        cv.Optional(CONF_MAX_ICONS, default=32): cv.int_range(min=5, max=64),
        cv.Optional(CONF_GRID_FIRST_X, default=-96): cv.int_range(min=-320, max=320),
        cv.Optional(CONF_GRID_DX, default=96): cv.int_range(min=1, max=320),
        cv.Optional(CONF_GRID_FIRST_Y, default=-45): cv.int_range(min=-240, max=240),
        cv.Optional(CONF_GRID_DY, default=90): cv.int_range(min=1, max=240),
    }
)

CONFIG_SCHEMA = cv.Schema(
    {
        cv.GenerateID(): cv.declare_id(LemonadeOS),
        cv.Optional(CONF_STORAGE): STORAGE_SCHEMA,
        cv.Optional(CONF_MEDIA): MEDIA_SCHEMA,
        cv.Optional(CONF_HOME): HOME_SCHEMA,
    }
).extend(cv.COMPONENT_SCHEMA)


async def to_code(config):
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)

    storage_config = config.get(CONF_STORAGE, {})
    if storage_config:
        cg.add(var.set_prefer_sd(storage_config[CONF_PREFER_SD]))
        cg.add(var.set_sd_root(storage_config[CONF_SD_ROOT]))
        cg.add(var.set_internal_root(storage_config[CONF_INTERNAL_ROOT]))

    media_config = config.get(CONF_MEDIA, {})
    if media_config:
        cg.add(var.set_image_cache_bytes(media_config[CONF_IMAGE_CACHE_BYTES]))

    home_config = config.get(CONF_HOME, {})
    if home_config:
        cg.add(var.set_app_dir(home_config[CONF_APP_DIR]))
        cg.add(
            var.set_grid(
                home_config[CONF_GRID_COLS],
                home_config[CONF_MAX_ICONS],
                home_config[CONF_GRID_FIRST_X],
                home_config[CONF_GRID_DX],
                home_config[CONF_GRID_FIRST_Y],
                home_config[CONF_GRID_DY],
            )
        )
