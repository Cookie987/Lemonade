import importlib.util
from pathlib import Path

import esphome.codegen as cg
import esphome.config_validation as cv
from esphome.core import CORE

# 纯 C++ 组件：所有逻辑都在 panic 上下文里跑，不需要生成任何初始化代码。
CONFIG_SCHEMA = cv.Schema({}).extend(cv.COMPONENT_SCHEMA).extend(
    {
        # 可选：覆盖 bootloader / panic 屏的反转命令。
        # 不写时跟随 display.invert_colors；这块面板在这套精简初始化序列下
        # 与 mipi_spi 驱动的需求不同，所以允许在 YAML 里显式声明。
        cv.Optional("invert"): cv.boolean,
    }
)


def _load_board_config():
    """按文件路径加载 components/board_config.py。

    外部组件的包名是 esphome.components.<name>，无法用相对 import 跨到
    components 根目录，所以这里显式按路径加载共享提取器。
    """
    path = Path(__file__).resolve().parent.parent / "board_config.py"
    spec = importlib.util.spec_from_file_location("lemonade_board_config", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


async def to_code(config):
    cg.add_define("USE_PANIC_SCREEN")
    # crash_handler.cpp 里对 esphome_panic_hook 的引用是 weak 的，
    # 弱引用不会把静态库里的 panic_screen.cpp.obj 拉进来；这里强制让它成为
    # 未定义符号，链接器才会提取（和 ESPHome 自己 --undefined=__wrap___cxa_atexit 一个套路）。
    cg.add_build_flag("-Wl,--undefined=esphome_panic_hook")

    # 从 YAML（display / spi / output / binary_sensor / switch / sensor）提取板级参数，
    # 生成 app 侧与 bootloader 侧共用的头文件。放在 src/ 根目录（不在 src/esphome 下），
    # 避免被 writer.copy_src_tree 当作多余源文件删除。
    board = _load_board_config()
    values = board.extract(CORE.config)
    header = board.render_header(values)

    dest = CORE.relative_src_path("board_config.h")
    dest.parent.mkdir(parents=True, exist_ok=True)
    if not dest.exists() or dest.read_text(encoding="utf-8") != header:
        dest.write_text(header, encoding="utf-8")
