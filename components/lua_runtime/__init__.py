import esphome.codegen as cg
import esphome.config_validation as cv
from esphome import automation
from esphome.components import esp32
from esphome.const import CONF_ID, CONF_PATH, CONF_SUBSTITUTIONS, CONF_MEDIA_PLAYER
from esphome.core import CORE
from pathlib import Path

DEPENDENCIES = ["esp32"]

CONF_ENABLE_STUB = "enable_stub"
CONF_FORCE_32BIT = "force_32bit"
CONF_ASYNC_CORE = "async_core"
CONF_RTTTL = "rtttl"

lua_runtime_ns = cg.esphome_ns.namespace("lua_runtime")
LuaRuntime = lua_runtime_ns.class_("LuaRuntime", cg.Component)
LuaRunFileAction = lua_runtime_ns.class_("LuaRunFileAction", automation.Action)
LuaRunFileAsyncAction = lua_runtime_ns.class_("LuaRunFileAsyncAction", automation.Action)

CONFIG_SCHEMA = cv.All(
    cv.require_esphome_version(2025, 7, 0),
    cv.Schema(
        {
            cv.GenerateID(): cv.declare_id(LuaRuntime),
            cv.Optional(CONF_ENABLE_STUB, default=True): cv.boolean,
            cv.Optional(CONF_FORCE_32BIT, default=True): cv.boolean,
            cv.Optional(CONF_ASYNC_CORE, default=0): cv.one_of(0, 1, int=True),
        }
    ).extend(cv.COMPONENT_SCHEMA),
)


# Exclude standalone CLI entrypoints from the firmware build
# (they define their own main()).
EXCLUDED_SOURCES = {
    "lua.c",
    "luac.c",
}


def FILTER_SOURCE_FILES():
    return EXCLUDED_SOURCES


async def to_code(config):
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)

    if CORE.is_esp32:
        esp32.include_builtin_idf_component("esp_http_client")
        esp32.add_idf_sdkconfig_option("CONFIG_MBEDTLS_CERTIFICATE_BUNDLE", True)

    if config[CONF_ENABLE_STUB]:
        cg.add_define("LUA_RUNTIME_STUB")

    # 整数宽度会改变 lua_Integer/lua_Number 以及 TValue 的布局，整个 Lua 运行时必须
    # 用同一个值：这里用全局 build flag，不能用 add_define —— 后者只写进
    # esphome/core/defines.h，只有 C++ 侧 include 得到，Lua 的 .c 源文件看不到，
    # 会造成核心 32 位、绑定 64 位的 ABI 分裂（表现为莫名其妙的指针/栈错乱）。
    # 32 位是 luaconf.h 的默认值，不需要额外 flag。
    if not config[CONF_FORCE_32BIT]:
        # 64 位：宽整数（精确时间戳、大容量），代价是每个 Lua 值占两倍内存。
        # 切换这个 flag 会让整份工程重编，属正常现象。
        cg.add_build_flag("-DLUA_RUNTIME_64BIT")

    cg.add(var.set_async_core(config[CONF_ASYNC_CORE]))

    try:
        uid_global = await cg.get_variable("uid")
        cg.add(var.set_uid_global(uid_global))
    except Exception:
        pass

    rtttl_configs = CORE.config.get(CONF_RTTTL, []) if CORE.config else []
    if not isinstance(rtttl_configs, list):
        rtttl_configs = [rtttl_configs]
    for rtttl_config in rtttl_configs:
        rtttl = await cg.get_variable(rtttl_config[CONF_ID])
        cg.add(var.register_rtttl_player(str(rtttl_config[CONF_ID]), rtttl))

    media_player_configs = CORE.config.get(CONF_MEDIA_PLAYER, []) if CORE.config else []
    if not isinstance(media_player_configs, list):
        media_player_configs = [media_player_configs]
    for media_player_config in media_player_configs:
        media_player = await cg.get_variable(media_player_config[CONF_ID])
        cg.add(var.register_media_player(str(media_player_config[CONF_ID]), media_player))

    # Bridge the Lua `usb` API to a usb_cdc_rx component (host-mode USB CDC).
    # Optional: only wired when the config actually has a usb_cdc_rx.
    usb_rx_configs = CORE.config.get("usb_cdc_rx") if CORE.config else None
    if usb_rx_configs:
        if not isinstance(usb_rx_configs, list):
            usb_rx_configs = [usb_rx_configs]
        rx_var = await cg.get_variable(usb_rx_configs[0][CONF_ID])
        cg.add(var.set_usb_source(rx_var))
        cg.add_define("USE_LUA_USB")

    # Export lemonade_version (from substitutions) as a C define if present
    lemonade_ver = None
    try:
        subs = CORE.config.get(CONF_SUBSTITUTIONS, {}) if CORE.config else {}
        lemonade_ver = subs.get("lemonade_version")
    except Exception:
        lemonade_ver = None

    if lemonade_ver:
        cg.add_define("LEMONADE_VERSION", f"\"{lemonade_ver}\"")

    component_dir = Path(__file__).resolve().parent


LUA_RUN_FILE_ACTION_SCHEMA = cv.Schema(
    {
        cv.GenerateID(): cv.use_id(LuaRuntime),
        cv.Required(CONF_PATH): cv.templatable(cv.string_strict),
    }
)


@automation.register_action(
    "lua_runtime.run_file",
    LuaRunFileAction,
    LUA_RUN_FILE_ACTION_SCHEMA,
    synchronous=True,
)
async def lua_run_file_to_code(config, action_id, template_arg, args):
    parent = await cg.get_variable(config[CONF_ID])
    var = cg.new_Pvariable(action_id, template_arg, parent)
    path_ = await cg.templatable(config[CONF_PATH], args, cg.std_string)
    cg.add(var.set_path(path_))
    return var


@automation.register_action(
    "lua_runtime.run_file_async",
    LuaRunFileAsyncAction,
    LUA_RUN_FILE_ACTION_SCHEMA,
    synchronous=True,
)
async def lua_run_file_async_to_code(config, action_id, template_arg, args):
    parent = await cg.get_variable(config[CONF_ID])
    var = cg.new_Pvariable(action_id, template_arg, parent)
    path_ = await cg.templatable(config[CONF_PATH], args, cg.std_string)
    cg.add(var.set_path(path_))
    return var
