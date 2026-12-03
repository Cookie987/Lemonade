import esphome.codegen as cg
import esphome.config_validation as cv

# 纯 C++ 组件：所有逻辑都在 panic 上下文里跑，不需要生成任何初始化代码。
# 这里只声明 USE_PANIC_SCREEN，并让 ESPHome 把 panic_screen.cpp 编进固件。
CONFIG_SCHEMA = cv.Schema({}).extend(cv.COMPONENT_SCHEMA)


async def to_code(config):
    cg.add_define("USE_PANIC_SCREEN")
    # crash_handler.cpp 里对 esphome_panic_hook 的引用是 weak 的，
    # 弱引用不会把静态库里的 panic_screen.cpp.obj 拉进来；这里强制让它成为
    # 未定义符号，链接器才会提取（和 ESPHome 自己 --undefined=__wrap___cxa_atexit 一个套路）。
    cg.add_build_flag("-Wl,--undefined=esphome_panic_hook")
