#pragma once

#include <string>
#include <vector>

#include "esphome/core/component.h"
#include "esphome/core/defines.h"
#include "lvgl.h"

#include "ime_dict.h"
#include "pinyin_decoder.h"

namespace esphome {
namespace pinyin_ime {

/** 词库档位：按空闲 PSRAM 自动选。 */
enum class DictTier : uint8_t {
  TIER_NONE = 0,   // 内置（没装载）
  TIER_LOW = 1,    // ~350KB
  TIER_MID = 2,    // ~512KB
  TIER_HIGH = 3,   // ~835KB
};

/** 空闲 PSRAM 低于这个值时，装载时跳过 BIGRAM 段（省 100KB+，整句掉几个点）。
 * 1638KB = 1.6MB，正是「8 个应用在跑」时的典型空闲量。 */
constexpr size_t BIGRAM_MIN_FREE_KB = 1900;

/**
 * 拼音输入法引擎：加载 SD 上的 dict.bin 到 PSRAM，给 LVGL 键盘提供候选。
 *
 * 职责边界（docs/ime-pinyin-improvement.md §6）：路径、文件 I/O、PSRAM 分配、
 * SD 状态全在这里；LVGL fork 只拿到函数指针和字符串，不知道词库在哪。
 *
 * 每次装载前量空闲 PSRAM，按档位表选一个能放下的；SD 拔出时立即释放。
 */
class PinyinImeComponent : public Component {
 public:
  PinyinImeComponent() = default;
  /*组件是静态生命周期对象，ESPHome 不会动态删除它；析构只用来在单元测试/重载时
   *释放 PSRAM。基类 Component 的析构不是虚的，所以这里不加 override。*/
  ~PinyinImeComponent();

  void setup() override;
  void loop() override;
  void dump_config() override;
  float get_setup_priority() const override { return setup_priority::AFTER_CONNECTION; }

  /* ── 配置（由 __init__.py 填） ─────────────────────────────── */
  void set_dict_dir(const std::string &dir) { dict_dir_ = dir; }
  void set_dict_package(const std::string &pkg) { dict_package_ = pkg; }
  void set_psram_limit(size_t bytes) { psram_limit_ = bytes; }
  void set_attach_all(bool all) { attach_all_ = all; }
  void set_auto_load(bool v) { auto_load_ = v; }

  /* ── 运行时 API（lambda 里可调） ───────────────────────────── */
  /** 把 provider 挂到某个键盘上。 */
  void attach(lv_obj_t *keyboard);
  /** 注册成全局默认 provider（所有没单独设置的键盘都用它）。 */
  void attach_default();

  /** SD 插拔：inserted=false 立即释放；true 标记 dirty，下次按键再装。 */
  void on_sdcard(bool inserted);

  /** 立刻尝试装载（可从 lambda 调）。返回当前档位。 */
  DictTier load_now();
  void unload();

  DictTier tier() const { return tier_; }
  bool loaded() const { return dict_.loaded(); }
  uint32_t word_count() const { return dict_.loaded() ? dict_.word_count() : 0; }
  size_t dict_bytes() const { return dict_.size_bytes(); }
  const std::string &last_error() const { return last_error_; }

  /* ── provider 回调（C 风格，给 LVGL 用） ───────────────────── */
  static int provider_candidates(const char *pinyin, const char **out, int max, void *user);
  static const char *provider_preedit(const char *pinyin, void *user);
  static void provider_learn(const char *pinyin, const char *word, void *user);

 protected:
  bool ensure_loaded_();
  bool load_tier_(DictTier want, std::string &error);
  /** 在 dict_dir_ 里挑一个能放下的最高档（文件名按 tier 排序：low < mid < high）。 */
  std::string find_dict_for_tier_(DictTier want);
  DictTier pick_tier_for_free_(size_t free_b, size_t big_b) const;

  std::string dict_dir_;
  std::string dict_package_;
  size_t psram_limit_{1024 * 1024};
  bool attach_all_{true};
  bool auto_load_{true};

  ImeDict dict_;
  PinyinDecoder *decoder_{nullptr};
  DictTier tier_{DictTier::TIER_NONE};
  std::string last_error_;
  bool dirty_{true};       // 需要重新扫描/装载
  bool failed_once_{false};  // 失败后不每次按键重试

  /*provider 的输出缓冲：candidates() 返回的指针要活到下一次调用。*/
  mutable std::vector<std::string> cand_buf_;
  mutable std::vector<const char *> cand_ptrs_;
  mutable std::string preedit_buf_;
  /** preedit_buf_ 对应的拼音；键盘同一轮会先问候选再问预编辑，
   *拼音没变时复用同一次 beam 的结果。 */
  mutable std::string preedit_key_;
};

}  // namespace pinyin_ime
}  // namespace esphome
