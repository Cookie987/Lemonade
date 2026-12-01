import esphome.codegen as cg
import esphome.config_validation as cv
from esphome.components.lvgl.widgets import get_widgets
from esphome.components.lvgl.widgets.keyboard import lv_keyboard_t
from esphome.const import CONF_ID

DEPENDENCIES = ["esp32", "lvgl"]

CONF_KEYBOARD = "keyboard"
CONF_DICT_DIR = "dict_dir"
CONF_DICT_PACKAGE = "dict_package"
CONF_PSRAM_LIMIT = "psram_limit"
CONF_ATTACH_ALL = "attach_all"
CONF_AUTO_LOAD = "auto_load"

pinyin_ime_ns = cg.esphome_ns.namespace("pinyin_ime")
PinyinImeComponent = pinyin_ime_ns.class_("PinyinImeComponent", cg.Component)


def _size(value):
    """接受字节数，或带 KB/MB 后缀的字符串。"""
    if isinstance(value, int):
        return cv.int_range(min=64 * 1024, max=64 * 1024 * 1024)(value)
    if isinstance(value, str):
        text = value.strip().upper()
        for suffix, scale in (("MB", 1024 * 1024), ("KB", 1024), ("B", 1)):
            if text.endswith(suffix):
                try:
                    number = int(text[: -len(suffix)].strip())
                except ValueError as err:
                    raise cv.Invalid(f"无法解析容量: {value}") from err
                return _size(number * scale)
        try:
            return _size(int(text))
        except ValueError as err:
            raise cv.Invalid(f"无法解析容量: {value}") from err
    raise cv.Invalid(f"容量必须是整数或 '1MB' 这样的字符串，收到 {value!r}")


CONFIG_SCHEMA = cv.Schema(
    {
        cv.GenerateID(): cv.declare_id(PinyinImeComponent),
        # 词库目录由 LemonadeOS 给，组件内部不假设任何路径。
        # 默认 /sdcard/opt：lib 包和普通应用装在同一个根目录，桌面按 type 过滤。
        cv.Optional(CONF_DICT_DIR, default="/sdcard/opt"): cv.string_strict,
        cv.Optional(CONF_DICT_PACKAGE, default="com.lemonade.ime"): cv.string_strict,
        cv.Optional(CONF_PSRAM_LIMIT, default="1MB"): _size,
        # 不给 keyboard 就注册成全局默认 provider（Lua 应用自建的键盘也能用）
        cv.Optional(CONF_KEYBOARD): cv.use_id(lv_keyboard_t),
        cv.Optional(CONF_ATTACH_ALL, default=True): cv.boolean,
        cv.Optional(CONF_AUTO_LOAD, default=True): cv.boolean,
    }
).extend(cv.COMPONENT_SCHEMA)


async def to_code(config):
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)

    cg.add(var.set_dict_dir(config[CONF_DICT_DIR]))
    cg.add(var.set_dict_package(config[CONF_DICT_PACKAGE]))
    cg.add(var.set_psram_limit(config[CONF_PSRAM_LIMIT]))
    cg.add(var.set_attach_all(config[CONF_ATTACH_ALL]))
    cg.add(var.set_auto_load(config[CONF_AUTO_LOAD]))

    if keyboard_config := config.get(CONF_KEYBOARD):
        widgets = await get_widgets(config, CONF_KEYBOARD)
        if widgets:
            # 挂到指定键盘；attach_all 为真时其余键盘仍走全局默认 provider
            cg.add(var.attach(widgets[0].obj))
