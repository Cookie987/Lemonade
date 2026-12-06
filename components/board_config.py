"""从 ESPHome 校验后的配置（CORE.config）提取板级引脚/显示参数。

单一数据源 = YAML。panic_screen（app 侧 C++）和 lemonade_bootloader
（bootloader 侧 C）都消费这里生成的 ``board_config.h``，两边不再各自硬编码。

之所以能在 Python 侧直接读，是因为 ESPHome 在 ``to_code`` 之前已经把
packages / substitutions / schema 默认值全部合并进 ``CORE.config``，而且
``display`` 的 pin 已经被归一化成 ``{"number": 6, ...}`` 这种 dict。

用法::

    from .board_config import extract, render_header
    header = render_header(extract(CORE.config))
"""

from __future__ import annotations

from typing import Any

import esphome.config_validation as cv

# mipi 的 MADCTL 位定义（与 esphome/components/mipi/__init__.py 保持一致）
MADCTL_MY = 0x80
MADCTL_MX = 0x40
MADCTL_MV = 0x20
MADCTL_BGR = 0x08
MADCTL_XFLIP = 0x02
MADCTL_YFLIP = 0x01
MADCTL_FLIP_FLAG = 0x100

# ST7789V 的 COLMOD 值
COLMOD = {16: 0x55, 18: 0x66}

# ESP32-S3 ADC1 通道 → GPIO
ADC1_GPIO_TO_CHANNEL = {1: 0, 2: 1, 3: 2, 4: 3, 5: 4, 6: 5, 7: 6, 8: 7, 9: 8, 10: 9}

DEFAULT_COLOR_ORDER = "BGR"


def _pin_number(value: Any, what: str) -> int:
    """把一个校验后的 pin 配置归一化成 GPIO 编号。"""
    if isinstance(value, dict):
        value = value.get("number")
    if isinstance(value, bool):
        raise cv.Invalid(f"{what}: 不是有效的 GPIO 配置")
    if isinstance(value, int):
        return value
    if isinstance(value, str):
        text = value.strip().upper()
        if text.startswith("GPIO"):
            text = text[4:]
        if text.isdigit():
            return int(text)
    raise cv.Invalid(f"{what}: 无法解析 GPIO 编号 {value!r}")


def _as_list(value: Any) -> list:
    if value is None:
        return []
    return value if isinstance(value, list) else [value]


def _id_text(value: Any) -> str:
    return "" if value is None else str(value)


def _find(items: list, domain: str, *, platform: str | None = None, id_name: str | None = None) -> dict:
    for item in items:
        if platform is not None and str(item.get("platform", "")).lower() != platform:
            continue
        if id_name is not None and _id_text(item.get("id")) != id_name:
            continue
        return item
    hint = []
    if platform:
        hint.append(f"platform: {platform}")
    if id_name:
        hint.append(f"id: {id_name}")
    raise cv.Invalid(f"找不到 {' / '.join(hint) or domain} 配置（{domain}）")


def _display(config: dict) -> dict:
    return _find(_as_list(config.get("display")), "display", platform="mipi_spi")


def _spi_pins(config: dict, display: dict) -> tuple[int, int]:
    buses = _as_list(config.get("spi"))
    if not buses:
        raise cv.Invalid("没有 spi: 配置，无法确定 LCD 的 SCLK/MOSI")
    bus = buses[0]
    spi_id = display.get("spi_id")
    if spi_id is not None:
        for candidate in buses:
            if candidate.get("id") is spi_id or str(candidate.get("id")) == str(spi_id):
                bus = candidate
                break
    return (
        _pin_number(bus.get("clk_pin"), "spi.clk_pin"),
        _pin_number(bus.get("mosi_pin"), "spi.mosi_pin"),
    )


def _madctl(display: dict) -> int:
    """按 mipi 的 get_madctl 逻辑，由 transform + color_order 推出 MADCTL。"""
    transform = display.get("transform")
    if not isinstance(transform, dict):
        transform = {}
    use_flip = bool(display.get("use_axis_flips", False))
    madctl = MADCTL_FLIP_FLAG if use_flip else 0
    if transform.get("mirror_x"):
        madctl |= MADCTL_XFLIP if use_flip else MADCTL_MX
    if transform.get("mirror_y"):
        madctl |= MADCTL_YFLIP if use_flip else MADCTL_MY
    if transform.get("swap_xy") is True:
        madctl |= MADCTL_MV
    if str(display.get("color_order", DEFAULT_COLOR_ORDER)).upper() == "BGR":
        madctl |= MADCTL_BGR
    return madctl


def _invert_cmd(config: dict, display: dict) -> int:
    """反转命令。

    默认跟随 display.invert_colors，但 bootloader / panic_screen 用的是自己那套
    精简初始化序列（不是 mipi_spi 的序列），同一块面板在两套序列下需要的反转
    可能不同。所以允许在 YAML 里显式覆盖：

        panic_screen:
          invert: true      # 0x21 INVON
        # 或者
        lemonade_bootloader:
          invert: false     # 0x20 INVOFF

    两个组件读同一个提取器，写一处即可，另一处会跟随。
    """
    for domain in ("panic_screen", "lemonade_bootloader"):
        block = config.get(domain)
        if isinstance(block, dict) and "invert" in block:
            return 0x21 if block["invert"] else 0x20
    return 0x21 if display.get("invert_colors") else 0x20


def _colmod(display: dict) -> int:
    mode = str(display.get("pixel_mode", "16bit")).lower()
    depth = int(mode.removesuffix("bit"))
    return COLMOD.get(depth, 0x55)


def _multiply(sensor: dict) -> float:
    for flt in _as_list(sensor.get("filters")):
        if isinstance(flt, dict) and "multiply" in flt:
            return float(flt["multiply"])
    return 1.0


def extract(config: dict) -> dict[str, Any]:
    """从校验后的全局配置提取所有板级参数。"""
    display = _display(config)
    scl, sda = _spi_pins(config, display)

    backlight = _find(_as_list(config.get("output")), "output", platform="ledc", id_name="backlight_pin")
    key = _find(_as_list(config.get("binary_sensor")), "binary_sensor", platform="gpio", id_name="home")
    acc = _find(_as_list(config.get("switch")), "switch", platform="gpio", id_name="acc")
    battery = _find(_as_list(config.get("sensor")), "sensor", platform="adc", id_name="battery_voltage")

    key_pin = key.get("pin") or {}
    key_number = _pin_number(key_pin, "binary_sensor.home.pin")
    key_inverted = bool(key_pin.get("inverted", False)) if isinstance(key_pin, dict) else False

    battery_pin = _pin_number(battery.get("pin"), "sensor.battery_voltage.pin")
    if battery_pin not in ADC1_GPIO_TO_CHANNEL:
        raise cv.Invalid(f"sensor.battery_voltage.pin = GPIO{battery_pin} 不在 ESP32-S3 ADC1 支持范围内")

    dimensions = display.get("dimensions") or {}
    width = int(dimensions.get("width"))
    height = int(dimensions.get("height"))

    return {
        "lcd_model": str(display.get("model", "")).upper(),
        "lcd_width": width,
        "lcd_height": height,
        "lcd_cs": _pin_number(display.get("cs_pin"), "display.cs_pin"),
        "lcd_rst": _pin_number(display.get("reset_pin"), "display.reset_pin"),
        "lcd_dc": _pin_number(display.get("dc_pin"), "display.dc_pin"),
        "lcd_scl": scl,
        "lcd_sda": sda,
        "lcd_madctl": _madctl(display),
        "lcd_invert_cmd": _invert_cmd(config, display),
        "lcd_colmod": _colmod(display),
        "backlight_pin": _pin_number(backlight.get("pin"), "output.backlight_pin.pin"),
        "key_pin": key_number,
        "key_active_level": 0 if key_inverted else 1,
        "acc_pin": _pin_number(acc.get("pin"), "switch.acc.pin"),
        "battery_adc_gpio": battery_pin,
        "battery_adc_channel": ADC1_GPIO_TO_CHANNEL[battery_pin],
        "battery_multiplier": _multiply(battery),
    }


def render_header(values: dict[str, Any]) -> str:
    """渲染成 C/C++ 都能用的 ``board_config.h``。"""
    model = values["lcd_model"]
    if model and model != "ST7789V":
        raise cv.Invalid(f"panic_screen/bootloader 只支持 ST7789V，当前 display.model = {model}")

    lines = [
        "// 由 components/board_config.py 从 YAML 自动生成，请勿手改。",
        "// 数据源：display / spi / output / binary_sensor / switch / sensor。",
        "#pragma once",
        "",
        f"#define BOARD_LCD_WIDTH {values['lcd_width']}",
        f"#define BOARD_LCD_HEIGHT {values['lcd_height']}",
        f"#define BOARD_LCD_PIN_CS {values['lcd_cs']}",
        f"#define BOARD_LCD_PIN_RST {values['lcd_rst']}",
        f"#define BOARD_LCD_PIN_DC {values['lcd_dc']}",
        f"#define BOARD_LCD_PIN_SCL {values['lcd_scl']}",
        f"#define BOARD_LCD_PIN_SDA {values['lcd_sda']}",
        f"#define BOARD_LCD_MADCTL 0x{values['lcd_madctl']:02X}",
        f"#define BOARD_LCD_INVERT_CMD 0x{values['lcd_invert_cmd']:02X}",
        f"#define BOARD_LCD_COLMOD 0x{values['lcd_colmod']:02X}",
        "",
        f"#define BOARD_BACKLIGHT_PIN {values['backlight_pin']}",
        f"#define BOARD_KEY_PIN {values['key_pin']}",
        f"#define BOARD_KEY_ACTIVE_LEVEL {values['key_active_level']}",
        f"#define BOARD_ACC_PIN {values['acc_pin']}",
        "",
        f"#define BOARD_BATTERY_ADC_GPIO {values['battery_adc_gpio']}",
        f"#define BOARD_BATTERY_ADC_CHANNEL {values['battery_adc_channel']}",
        f"#define BOARD_BATTERY_MULTIPLIER {values['battery_multiplier']:g}",
        "",
    ]
    return "\n".join(lines)
