// panic_screen — 在 panic 现场把崩溃信息直接画到 ST7789V 上，然后停住，
// 等用户按 HOME 键（或 120 秒超时）再重启。
//
// 调用点：ESPHome 的 __wrap_esp_panic_handler()（components/esp32/crash_handler.cpp）。
// 那里已经把崩溃信息抓进 .noinit（解锁后看日志的链路不受影响），并且
// panic_enable_cache() 已经恢复过 flash 映射，所以这里可以读字库和常量。
//
// panic 上下文的硬约束（改这个文件前先读一遍）：
//   * 不分配内存、不进 FreeRTOS、不碰 heap/ESP_LOG/LVGL/文件系统；
//   * 不用 SPI 外设和 DMA —— 它们此刻状态未知，全部 bit-bang；
//   * 只用静态数据，字符串在栈上拼；
//   * 另一个核已经被 IDF stall，中断也是关的。

#include <cstdint>

#include "esp_attr.h"
#include "esp_cpu.h"
#include "esp_private/esp_clk.h"
#include "esp_rom_gpio.h"
#include "esp_rom_sys.h"
#include "esp_system.h"
#include "hal/gpio_ll.h"
#include "hal/gpio_types.h"
#include "soc/gpio_sig_map.h"
#include "soc/gpio_struct.h"
#include "soc/soc.h"

#include "esp_private/panic_internal.h"
#include "esp_private/system_internal.h"

#if CONFIG_IDF_TARGET_ARCH_XTENSA
#include "esp_cpu_utils.h"
#include "esp_debug_helpers.h"
#include "xtensa_context.h"
#endif

#include "board_config.h"
#include "font8x16.h"

// panic.c 里的辅助函数没有公开头文件，显式声明。
// feed_wdts 会按需喂 TIMG/RTC WDT（TIMG 已被 panic 关掉，实际喂的是 RTC WDT）。
extern "C" void esp_panic_handler_feed_wdts(void);

namespace {

// ---------------------------------------------------------------- 硬件参数
// 全部来自 board_config.h（由 components/board_config.py 从 YAML 生成），
// 不再在这里硬编码：换板子只要改 hardware.yaml，panic_screen 自动跟随。

constexpr gpio_num_t kPinCs = static_cast<gpio_num_t>(BOARD_LCD_PIN_CS);
constexpr gpio_num_t kPinRst = static_cast<gpio_num_t>(BOARD_LCD_PIN_RST);
constexpr gpio_num_t kPinDc = static_cast<gpio_num_t>(BOARD_LCD_PIN_DC);
constexpr gpio_num_t kPinScl = static_cast<gpio_num_t>(BOARD_LCD_PIN_SCL);
constexpr gpio_num_t kPinSda = static_cast<gpio_num_t>(BOARD_LCD_PIN_SDA);
constexpr gpio_num_t kPinBacklight = static_cast<gpio_num_t>(BOARD_BACKLIGHT_PIN);
constexpr gpio_num_t kPinKey = static_cast<gpio_num_t>(BOARD_KEY_PIN);

constexpr uint16_t kWidth = BOARD_LCD_WIDTH;
constexpr uint16_t kHeight = BOARD_LCD_HEIGHT;
constexpr uint8_t kMadctl = BOARD_LCD_MADCTL;
constexpr uint8_t kInvertCmd = BOARD_LCD_INVERT_CMD;
constexpr uint8_t kColmod = BOARD_LCD_COLMOD;
constexpr uint32_t kTimeoutS = 120;
constexpr uint32_t kKeyHoldSamples = 15;  // 15 × 20ms = 300ms 去抖

constexpr uint16_t kBlack = 0x0000;
constexpr uint16_t kWhite = 0xFFFF;
constexpr uint16_t kRed = 0xF800;
constexpr uint16_t kYellow = 0xFFE0;
constexpr uint16_t kCyan = 0x07FF;
constexpr uint16_t kGray = 0x8410;

// ---------------------------------------------------------------- 字符串拼接

struct Sb {
  char b[48];
  uint8_t n;
};

void IRAM_ATTR sb_init(Sb *s) {
  s->n = 0;
  s->b[0] = '\0';
}

void IRAM_ATTR sb_str(Sb *s, const char *t) {
  while (*t != '\0' && s->n < sizeof(s->b) - 1) {
    s->b[s->n++] = *t++;
  }
  s->b[s->n] = '\0';
}

void IRAM_ATTR sb_hex32(Sb *s, uint32_t v) {
  static const char kHex[] = "0123456789abcdef";
  char t[9];
  for (int i = 0; i < 8; i++) {
    t[i] = kHex[(v >> ((7 - i) * 4)) & 0x0F];
  }
  t[8] = '\0';
  sb_str(s, t);
}

void IRAM_ATTR sb_dec(Sb *s, uint32_t v) {
  char t[11];
  uint8_t i = 0;
  if (v == 0) {
    sb_str(s, "0");
    return;
  }
  while (v != 0 && i < sizeof(t)) {
    t[i++] = static_cast<char>('0' + (v % 10));
    v /= 10;
  }
  while (i > 0) {
    char c[2] = {t[--i], '\0'};
    sb_str(s, c);
  }
}

// ---------------------------------------------------------------- GPIO / 面板

inline void IRAM_ATTR pin_write(gpio_num_t pin, uint32_t level) { gpio_ll_set_level(&GPIO, pin, level); }

// 把引脚从外设（SPI2 的 GPIO 矩阵路由）手里抢回来，交给普通 GPIO 输出。
void IRAM_ATTR pin_claim_output(gpio_num_t pin) {
  esp_rom_gpio_pad_select_gpio(pin);
  esp_rom_gpio_connect_out_signal(pin, SIG_GPIO_OUT_IDX, false, false);
  gpio_ll_output_enable(&GPIO, pin);
}

inline void IRAM_ATTR spi_write_byte(uint8_t data) {
  for (int bit = 7; bit >= 0; --bit) {
    pin_write(kPinScl, 0);
    pin_write(kPinSda, (data >> bit) & 1u);
    pin_write(kPinScl, 1);
  }
}

void IRAM_ATTR lcd_cmd(uint8_t cmd) {
  pin_write(kPinCs, 0);
  pin_write(kPinDc, 0);
  spi_write_byte(cmd);
  pin_write(kPinCs, 1);
}

void IRAM_ATTR lcd_data(uint8_t data) {
  pin_write(kPinCs, 0);
  pin_write(kPinDc, 1);
  spi_write_byte(data);
  pin_write(kPinCs, 1);
}

void IRAM_ATTR lcd_cmd_data(uint8_t cmd, const uint8_t *data, uint8_t len) {
  lcd_cmd(cmd);
  for (uint8_t i = 0; i < len; i++) {
    lcd_data(data[i]);
  }
}

// 设置绘图窗口（MADCTL 由 YAML 的 transform 决定，坐标空间见 kWidth × kHeight）
void IRAM_ATTR lcd_window(uint16_t x, uint16_t y, uint16_t w, uint16_t h) {
  lcd_cmd(0x2A);
  lcd_data(x >> 8);
  lcd_data(x & 0xFF);
  lcd_data((x + w - 1) >> 8);
  lcd_data((x + w - 1) & 0xFF);

  lcd_cmd(0x2B);
  lcd_data(y >> 8);
  lcd_data(y & 0xFF);
  lcd_data((y + h - 1) >> 8);
  lcd_data((y + h - 1) & 0xFF);

  lcd_cmd(0x2C);
}

void IRAM_ATTR lcd_fill(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint16_t color) {
  lcd_window(x, y, w, h);
  pin_write(kPinCs, 0);
  pin_write(kPinDc, 1);
  const uint8_t hi = color >> 8;
  const uint8_t lo = color & 0xFF;
  for (uint32_t i = 0; i < static_cast<uint32_t>(w) * h; i++) {
    spi_write_byte(hi);
    spi_write_byte(lo);
  }
  pin_write(kPinCs, 1);
}

// 8x16 点阵字符；字库在 flash，此时 cache 已恢复
void IRAM_ATTR lcd_char(uint16_t x, uint16_t y, char ch, uint16_t fg, uint16_t bg) {
  if (ch < ' ' || ch > '~') {
    ch = ' ';
  }
  const uint16_t idx = static_cast<uint16_t>(ch - ' ') * 16;

  lcd_window(x, y, 8, 16);

  pin_write(kPinCs, 0);
  pin_write(kPinDc, 1);
  const uint8_t fg_h = fg >> 8;
  const uint8_t fg_l = fg & 0xFF;
  const uint8_t bg_h = bg >> 8;
  const uint8_t bg_l = bg & 0xFF;

  // 字库里每个字符 16 字节：前 8 字节是上半部分的 8 列，后 8 字节是下半部分
  for (uint8_t row = 0; row < 16; row++) {
    for (uint8_t col = 0; col < 8; col++) {
      const uint8_t bits = (row < 8) ? F8X16[idx + col] : F8X16[idx + col + 8];
      const uint8_t mask = static_cast<uint8_t>(1u << (row & 0x07));
      if ((bits & mask) != 0) {
        spi_write_byte(fg_h);
        spi_write_byte(fg_l);
      } else {
        spi_write_byte(bg_h);
        spi_write_byte(bg_l);
      }
    }
  }
  pin_write(kPinCs, 1);
}

void IRAM_ATTR lcd_text(uint16_t x, uint16_t y, const char *str, uint16_t fg, uint16_t bg) {
  while (*str != '\0') {
    lcd_char(x, y, *str, fg, bg);
    x += 8;
    str++;
  }
}

// ---------------------------------------------------------------- 面板准备

void IRAM_ATTR panel_takeover() {
  pin_claim_output(kPinCs);
  pin_claim_output(kPinRst);
  pin_claim_output(kPinDc);
  pin_claim_output(kPinScl);
  pin_claim_output(kPinSda);
  pin_write(kPinCs, 1);
  pin_write(kPinDc, 1);

  // 背光平时是 LEDC 出的，睡着时可能是 0；抢回 GPIO 拉满，否则崩溃页看不见
  pin_claim_output(kPinBacklight);
  pin_write(kPinBacklight, 1);
}

void IRAM_ATTR panel_init() {
  pin_write(kPinRst, 1);
  esp_rom_delay_us(5000);
  pin_write(kPinRst, 0);
  esp_rom_delay_us(20000);
  pin_write(kPinRst, 1);
  esp_rom_delay_us(120000);

  lcd_cmd(0x11);  // SLPOUT
  esp_rom_delay_us(120000);

  const uint8_t colmod[] = {kColmod};
  lcd_cmd_data(0x3A, colmod, 1);

  // transform / color_order 由 YAML 推出（见 components/board_config.py）
  const uint8_t madctl[] = {kMadctl};
  lcd_cmd_data(0x36, madctl, 1);

  lcd_cmd(kInvertCmd);  // INVON / INVOFF，由 invert_colors 决定
  lcd_cmd(0x13);  // NORON
  lcd_cmd(0x29);  // DISPON
  esp_rom_delay_us(20000);
}

// ---------------------------------------------------------------- 崩溃信息

const char *IRAM_ATTR exception_name(panic_exception_t type) {
  switch (type) {
    case PANIC_EXCEPTION_DEBUG:
      return "DEBUG EXCEPTION";
    case PANIC_EXCEPTION_IWDT:
      return "INTERRUPT WDT";
    case PANIC_EXCEPTION_TWDT:
      return "TASK WDT";
    case PANIC_EXCEPTION_ABORT:
      return "ABORT/ASSERT";
    case PANIC_EXCEPTION_FAULT:
    default:
      return "FAULT";
  }
}

#if CONFIG_IDF_TARGET_ARCH_XTENSA
inline bool IRAM_ATTR is_code_addr(uint32_t addr) {
  return (addr >= SOC_IROM_LOW && addr < SOC_IROM_HIGH) || (addr >= SOC_IRAM_LOW && addr < SOC_IRAM_HIGH);
}
#endif

// 从异常帧走一遍 Xtensa 调用栈，最多取 max 个 PC
uint8_t IRAM_ATTR collect_backtrace(const void *frame, uint32_t *out, uint8_t max) {
#if CONFIG_IDF_TARGET_ARCH_XTENSA
  if (frame == nullptr || max == 0) {
    return 0;
  }
  auto *exc = static_cast<const XtExcFrame *>(frame);
  esp_backtrace_frame_t bt = {
      .pc = static_cast<uint32_t>(exc->pc),
      .sp = static_cast<uint32_t>(exc->a1),
      .next_pc = static_cast<uint32_t>(exc->a0),
      .exc_frame = exc,
  };

  uint8_t count = 0;
  uint32_t pc = esp_cpu_process_stack_pc(bt.pc);
  if (is_code_addr(pc)) {
    out[count++] = pc;
  }
  while (count < max && bt.next_pc != 0) {
    if (!esp_backtrace_get_next_frame(&bt)) {
      break;
    }
    pc = esp_cpu_process_stack_pc(bt.pc);
    if (is_code_addr(pc)) {
      out[count++] = pc;
    }
  }
  return count;
#else
  (void) frame;
  (void) out;
  (void) max;
  return 0;
#endif
}

uint32_t IRAM_ATTR crash_pc(const panic_info_t *info) {
  uint32_t pc = reinterpret_cast<uint32_t>(info->addr);
  if (pc == 0 && info->frame != nullptr) {
#if CONFIG_IDF_TARGET_ARCH_XTENSA
    pc = static_cast<uint32_t>(static_cast<const XtExcFrame *>(info->frame)->pc);
#endif
  }
  return pc;
}

// ---------------------------------------------------------------- 渲染

void IRAM_ATTR draw_countdown(uint32_t left) {
  char digits[4] = {' ', ' ', ' ', '\0'};
  if (left >= 100) {
    digits[0] = static_cast<char>('0' + (left / 100) % 10);
    digits[1] = static_cast<char>('0' + (left / 10) % 10);
    digits[2] = static_cast<char>('0' + left % 10);
  } else if (left >= 10) {
    digits[1] = static_cast<char>('0' + left / 10);
    digits[2] = static_cast<char>('0' + left % 10);
  } else {
    digits[2] = static_cast<char>('0' + left);
  }

  Sb s;
  sb_init(&s);
  sb_str(&s, "AUTO REBOOT IN ");
  sb_str(&s, digits);
  sb_str(&s, "s   ");
  lcd_fill(0, 216, kWidth, 20, kBlack);
  lcd_text(8, 218, s.b, kYellow, kBlack);
}

void IRAM_ATTR render(const panic_info_t *info) {
  const panic_exception_t type = g_panic_abort ? PANIC_EXCEPTION_ABORT : info->exception;
  const uint32_t pc = crash_pc(info);
  const uint32_t core = info->core < 0 ? 0 : static_cast<uint32_t>(info->core);

  Sb s;

  lcd_fill(0, 0, kWidth, kHeight, kBlack);

  lcd_text(8, 6, "*** SYSTEM CRASH ***", kRed, kBlack);

  sb_init(&s);
  sb_str(&s, "TYPE: ");
  sb_str(&s, exception_name(type));
  lcd_text(8, 28, s.b, kWhite, kBlack);

  sb_init(&s);
  sb_str(&s, "REASON: ");
  sb_str(&s, info->reason != nullptr ? info->reason : "-");
  lcd_text(8, 48, s.b, kWhite, kBlack);

  sb_init(&s);
  sb_str(&s, "CORE: ");
  sb_dec(&s, core);
  sb_str(&s, "  PC: 0x");
  sb_hex32(&s, pc);
  lcd_text(8, 68, s.b, kCyan, kBlack);

  uint32_t bt[6] = {0};
  const uint8_t bt_count = collect_backtrace(info->frame, bt, 6);
  for (uint8_t i = 0; i < bt_count; i++) {
    sb_init(&s);
    sb_str(&s, "BT");
    sb_dec(&s, i);
    sb_str(&s, ": 0x");
    sb_hex32(&s, bt[i]);
    lcd_text(8, static_cast<uint16_t>(92 + i * 18), s.b, kWhite, kBlack);
  }
  if (bt_count == 0) {
    lcd_text(8, 92, "BT: (unavailable)", kGray, kBlack);
  }

  lcd_text(8, 198, "PRESS POWER KEY TO REBOOT", kCyan, kBlack);
}

// ---------------------------------------------------------------- 按键 / 停机

void IRAM_ATTR key_init() {
  esp_rom_gpio_pad_select_gpio(kPinKey);
  gpio_ll_input_enable(&GPIO, kPinKey);
  // 按键极性来自 binary_sensor.home.pin.inverted：高有效时下拉、低有效时上拉。
  if (BOARD_KEY_ACTIVE_LEVEL) {
    gpio_ll_pullup_dis(&GPIO, kPinKey);
    gpio_ll_pulldown_en(&GPIO, kPinKey);
  } else {
    gpio_ll_pulldown_dis(&GPIO, kPinKey);
    gpio_ll_pullup_en(&GPIO, kPinKey);
  }
}

inline bool IRAM_ATTR key_down() {
  return gpio_ll_get_level(&GPIO, kPinKey) == (BOARD_KEY_ACTIVE_LEVEL ? 1 : 0);
}

void IRAM_ATTR serve_forever() {
  uint32_t freq = static_cast<uint32_t>(esp_clk_cpu_freq());
  if (freq == 0) {
    freq = 240000000;
  }

  uint32_t last = esp_cpu_get_cycle_count();
  uint64_t cycles = 0;
  uint32_t shown = 0xFFFFFFFFu;
  uint32_t hold = 0;

  for (;;) {
    // IDF 进 panic 时已经把 RTC WDT 设成 10s，且 TIMG WDT 全部关闭。
    // 这里持续喂狗，把 10s 变成"只要循环还活着就永不超时"。
    //
    // 注意：不要用 esp_panic_handler_enable_rtc_wdt() 把超时改大 ——
    // 那个函数内部是 (timeout_ms * rtc_clk_slow_freq_get_hz() / 1000ULL)，
    // 两个 uint32_t 先做 32 位乘法，120s × 150kHz 会溢出，实际超时变成 ~28s，
    // 触发后整机复位、ACC 电源自锁丢失，表现为"倒计时没走完就掉电"。
    esp_panic_handler_feed_wdts();

    const uint32_t now = esp_cpu_get_cycle_count();
    cycles += static_cast<uint32_t>(now - last);  // CCOUNT 约 17.9s 回绕一次
    last = now;

    const uint32_t seconds = static_cast<uint32_t>(cycles / freq);
    const uint32_t left = seconds >= kTimeoutS ? 0 : kTimeoutS - seconds;
    if (left != shown) {
      shown = left;
      draw_countdown(left);
    }
    if (left == 0) {
      break;
    }

    if (key_down()) {
      if (++hold >= kKeyHoldSamples) {
        break;
      }
    } else {
      hold = 0;
    }

    esp_rom_delay_us(20000);
  }

  esp_rom_printf("[panic_screen] rebooting now\n");
  esp_restart_noos();
}

}  // namespace

// 由 ESPHome 的 __wrap_esp_panic_handler() 调用。
// 返回 true 表示接管：不再调用 IDF 的 esp_panic_handler()，本函数不返回。
extern "C" bool IRAM_ATTR esphome_panic_hook(panic_info_t *info) {
  if (info == nullptr) {
    return false;
  }

  // 先画：万一 esp_rom_printf 在“USB 控制台无主机”之类的状态下卡住，
  // 至少画面已经出来了（RTC WDT 还是 panic 入口设的 10s，会兜底重启）。
  panel_takeover();
  panel_init();
  render(info);

  const panic_exception_t type = g_panic_abort ? PANIC_EXCEPTION_ABORT : info->exception;
  esp_rom_printf("\n[panic_screen] %s core=%d pc=0x%08x reason=%s\n", exception_name(type), info->core,
                 static_cast<unsigned>(crash_pc(info)), info->reason != nullptr ? info->reason : "-");

  // 注意：这里刻意不改 RTC WDT 的超时（原因见 serve_forever 里的注释）。
  // IDF 已经把 RTC WDT 设成 10s 并关闭了 TIMG WDT，serve_forever 里持续喂狗即可。

  // 跳过 IDF 的默认收尾（打印 + 立刻重启），但保留重置原因的语义。
  esp_reset_reason_set_hint(ESP_RST_PANIC);

  key_init();
  serve_forever();
  return true;
}
