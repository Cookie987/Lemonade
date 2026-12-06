import importlib.util
import shutil
from pathlib import Path

import esphome.config_validation as cv
from esphome.core import CORE

CONFIG_SCHEMA = cv.Schema({}).extend(cv.COMPONENT_SCHEMA).extend(
    {
        # 与 panic_screen 共用同一个反转覆盖，见 components/board_config.py。
        cv.Optional("invert"): cv.boolean,
    }
)


def _load_board_config():
    """按文件路径加载 components/board_config.py（见 panic_screen/__init__.py 的说明）。"""
    path = Path(__file__).resolve().parent.parent / "board_config.py"
    spec = importlib.util.spec_from_file_location("lemonade_board_config", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


async def to_code(config):
    source_dir = Path(__file__).resolve().parent
    src_bootloader = source_dir / "bootloader_components"
    dst_bootloader = CORE.relative_build_path("bootloader_components")
    if dst_bootloader.exists():
        shutil.rmtree(dst_bootloader)
    shutil.copytree(src_bootloader, dst_bootloader)

    # bootloader 单独编译，拿不到 app 的 defines.h，所以这里落一份真实的头文件
    # （app 侧 panic_screen 会往 src/ 写同一份内容）。
    board = _load_board_config()
    header = board.render_header(board.extract(CORE.config))
    dest = dst_bootloader / "bootloader_hook" / "board_config.h"
    dest.write_text(header, encoding="utf-8")
