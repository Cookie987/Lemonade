#include "pinyin_ime.h"

#include <sys/stat.h>

#include <algorithm>
#include <cstring>

#include "esp_heap_caps.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"
#include "lvgl.h"

namespace esphome {
namespace pinyin_ime {

static const char *const TAG = "pinyin_ime";

/* ───────────────────────── 生命周期 ───────────────────────── */

PinyinImeComponent::~PinyinImeComponent() {
  this->unload();
  delete this->decoder_;
  this->decoder_ = nullptr;
}

void PinyinImeComponent::setup() {
  ESP_LOGCONFIG(TAG, "拼音输入法引擎");
  ESP_LOGCONFIG(TAG, "  词库目录: %s", this->dict_dir_.c_str());
  ESP_LOGCONFIG(TAG, "  PSRAM 上限: %u KB", (unsigned) (this->psram_limit_ / 1024));
  if (this->attach_all_) {
    this->attach_default();
  }
}

void PinyinImeComponent::loop() {
  /*装载放在 loop 里做，而不是 setup：setup 时 SD 卡可能还没挂好。
   *dirty 标记保证只在需要时扫一次目录；失败后不反复重试。*/
  if (this->dirty_ && this->auto_load_ && this->dict_dir_.empty() == false) {
    this->dirty_ = false;
    this->load_now();
  }
}

void PinyinImeComponent::dump_config() {
  ESP_LOGCONFIG(TAG, "状态: %s", this->loaded() ? "已装载" : "内置词库");
  if (this->loaded()) {
    ESP_LOGCONFIG(TAG, "  档位: %u  词条: %u  占用: %u KB", (unsigned) this->tier_,
                  (unsigned) this->dict_.word_count(), (unsigned) (this->dict_.size_bytes() / 1024));
  }
  if (!this->last_error_.empty()) {
    ESP_LOGCONFIG(TAG, "  上次错误: %s", this->last_error_.c_str());
  }
}

/* ───────────────────────── 装载 / 释放 ───────────────────────── */

void PinyinImeComponent::unload() {
  this->dict_.unload();
  delete this->decoder_;
  this->decoder_ = nullptr;
  this->tier_ = DictTier::TIER_NONE;
  this->cand_buf_.clear();
  this->preedit_buf_.clear();
  this->preedit_key_.clear();
  this->cand_ptrs_.clear();
}

DictTier PinyinImeComponent::pick_tier_for_free_(size_t free_b, size_t big_b) const {
  /*阈值来自 docs/ime-pinyin-improvement.md §7.3，按实测体积反推并留余量：
   *  high 748KB / mid 568KB / low 419KB（单字全保留后的实际大小）
   *装完必须给运行时留 ≥1.1MB（Lua 在 PSRAM < 1MB 时会停应用）。
   *两个量都要看：PSRAM 碎片会让「总量够但拿不到连续块」。*/
  if (free_b >= 2000 * 1024 && big_b >= 800 * 1024) return DictTier::TIER_HIGH;
  if (free_b >= 1800 * 1024 && big_b >= 640 * 1024) return DictTier::TIER_MID;
  if (free_b >= 1600 * 1024 && big_b >= 480 * 1024) return DictTier::TIER_LOW;
  return DictTier::TIER_NONE;
}

std::string PinyinImeComponent::find_dict_for_tier_(DictTier want) {
  /*文件名约定：<dict_dir>/<pkg>/ime/dict-<tier>.bin，tier ∈ {low, mid, high}。
   *也可以是一个包里放多个档，按档位挑。*/
  const char *tier_name = want == DictTier::TIER_HIGH ? "high" : want == DictTier::TIER_MID ? "mid" : "low";
  std::string direct = this->dict_dir_ + "/" + this->dict_package_ + "/ime/dict-" + tier_name + ".bin";
  struct stat st;
  if (stat(direct.c_str(), &st) == 0) return direct;
  /*兼容单文件包：dict.bin 不带档位后缀。*/
  std::string single = this->dict_dir_ + "/" + this->dict_package_ + "/ime/dict.bin";
  if (stat(single.c_str(), &st) == 0) return single;
  return "";
}

DictTier PinyinImeComponent::load_now() {
  if (this->dict_dir_.empty()) {
    this->last_error_ = "未配置 dict_dir";
    return DictTier::TIER_NONE;
  }
  size_t free_b = heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  size_t big_b = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  DictTier want = this->pick_tier_for_free_(free_b, big_b);
  if (want == DictTier::TIER_NONE) {
    this->last_error_ = "PSRAM 不足以装载任何档位";
    ESP_LOGW(TAG, "%s（空闲 %u KB，最大块 %u KB）", this->last_error_.c_str(), (unsigned) (free_b / 1024),
             (unsigned) (big_b / 1024));
    return DictTier::TIER_NONE;
  }

  /*从想要的档位往下逐个试，任何一个成功就停。*/
  for (int t = (int) want; t >= (int) DictTier::TIER_LOW; t--) {
    DictTier tier = (DictTier) t;
    std::string path = this->find_dict_for_tier_(tier);
    if (path.empty()) {
      ESP_LOGD(TAG, "档位 %u 没有文件", (unsigned) tier);
      continue;
    }
    /*PSRAM 偏紧时先装「不带 bigram」的版本：BIGRAM 段在文件末尾，跳过它
     *能少占 100KB+（high 档 745KB → 636KB），代价是整句正确率掉几个点。
     *先试带 bigram 的，装不下再退。*/
    bool want_bigram = free_b >= (size_t) (BIGRAM_MIN_FREE_KB * 1024);
    for (int attempt = 0; attempt < 2; attempt++) {
      std::string err;
      const uint32_t start = millis();
      if (this->dict_.load(path, err, this->psram_limit_, want_bigram)) {
        delete this->decoder_;
        this->decoder_ = new PinyinDecoder(this->dict_);
        this->tier_ = tier;
        this->last_error_.clear();
        ESP_LOGI(TAG, "装载 %s（%u 词，%u KB，bigram %u，%u ms）", path.c_str(),
                 (unsigned) this->dict_.word_count(), (unsigned) (this->dict_.size_bytes() / 1024),
                 (unsigned) this->dict_.bigram_count(), (unsigned) (millis() - start));
        return tier;
      }
      this->last_error_ = path + ": " + err;
      if (want_bigram) {
        ESP_LOGW(TAG, "带 bigram 装不下（%s），改试精简版", err.c_str());
        want_bigram = false;
        continue;
      }
      ESP_LOGW(TAG, "装载失败 %s", this->last_error_.c_str());
      break;
    }
  }
  this->last_error_ = "没有可用的词库文件";
  return DictTier::TIER_NONE;
}

bool PinyinImeComponent::ensure_loaded_() {
  if (this->dict_.loaded()) return true;
  /*惰性装载：SD 插回后第一次按键时装。失败一次后不再在按键路径里重试，
   *要等下一次 SD 插拔或显式 load_now()。*/
  if (this->failed_once_ || !this->auto_load_) return false;
  this->load_now();
  if (!this->dict_.loaded()) this->failed_once_ = true;
  return this->dict_.loaded();
}

void PinyinImeComponent::on_sdcard(bool inserted) {
  if (!inserted) {
    /*拔出必须先释放再让 umount 发生，否则缓冲里可能还有未关闭的句柄。*/
    if (this->dict_.loaded()) {
      ESP_LOGI(TAG, "SD 拔出，释放词库");
      this->unload();
    }
    this->dirty_ = false;
    this->failed_once_ = false;
    return;
  }
  /*插入：不立刻装（卡可能还没挂好），标记 dirty 让 loop 里做。*/
  this->dirty_ = true;
  this->failed_once_ = false;
}

/* ───────────────────────── provider 挂接 ───────────────────────── */

void PinyinImeComponent::attach(lv_obj_t *keyboard) {
  if (keyboard == nullptr) return;
  /*每个键盘一个 provider，生命周期 = 程序（量很小，不值得做释放跟踪）。*/
  lv_keyboard_ime_provider_t *prov = new lv_keyboard_ime_provider_t{
      &PinyinImeComponent::provider_candidates,
      &PinyinImeComponent::provider_preedit,
      &PinyinImeComponent::provider_learn,
      this,
  };
  lv_keyboard_set_ime_provider(keyboard, prov);
}

void PinyinImeComponent::attach_default() {
  /*全局默认 provider：堆上分配一次，永远不释放（生命周期 = 程序）。*/
  static lv_keyboard_ime_provider_t *prov = nullptr;
  if (prov == nullptr) {
    prov = new lv_keyboard_ime_provider_t{
        &PinyinImeComponent::provider_candidates,
        &PinyinImeComponent::provider_preedit,
        &PinyinImeComponent::provider_learn,
        this,
    };
  }
  lv_keyboard_set_default_ime_provider(prov);
}

/* ───────────────────────── provider 回调 ───────────────────────── */

int PinyinImeComponent::provider_candidates(const char *pinyin, const char **out, int max, void *user) {
  auto *self = static_cast<PinyinImeComponent *>(user);
  if (self == nullptr || pinyin == nullptr || out == nullptr || max <= 0) return 0;
  if (!self->ensure_loaded_()) return 0;

  /*返回的指针要活到下一次调用，所以字符串放成员里。*/
  self->cand_buf_.clear();
  DecodeResult best;
  int n = self->decoder_->candidates(pinyin, self->cand_buf_, max, &best);
  /*顺手把预编辑文本算出来缓存：键盘同一轮里紧接着会调 preedit，拼音没变就
   *直接复用这次 beam 的结果，长输入能省掉整整一遍解码（约一半耗时）。*/
  self->preedit_key_.assign(pinyin);
  if (!self->decoder_->format_preedit(pinyin, best, self->preedit_buf_)) {
    self->decoder_->segment(pinyin, self->preedit_buf_);
  }
  if (n <= 0) return 0;
  self->cand_ptrs_.clear();
  self->cand_ptrs_.reserve(self->cand_buf_.size());
  for (auto &s : self->cand_buf_) self->cand_ptrs_.push_back(s.c_str());
  for (int i = 0; i < n && i < max; i++) out[i] = self->cand_ptrs_[i];
  return n;
}

const char *PinyinImeComponent::provider_preedit(const char *pinyin, void *user) {
  auto *self = static_cast<PinyinImeComponent *>(user);
  if (self == nullptr || pinyin == nullptr) return nullptr;
  if (!self->ensure_loaded_()) return nullptr;
  /*预编辑区显示「分词后的拼音」（`jintian` → `jin'tian`），不显示中文。
   *
   *产品决定：textarea 里始终是用户打的字母，中文只出现在候选条上。这样
   *回车/切到英文时直接留下字母就是用户本来打的东西，不会被输入法改写；
   *分词显示只是帮着看清 IME 把音节切在哪。
   *
   *分词边界必须来自**实际解码路径**：之前用独立的最长匹配，`nier` 会显示成
   *`nie'r` 而候选是「你而」（ni+er），显示和候选互相矛盾。
   *
   *候选回调刚跑过同一次 beam 并把结果缓存下来，拼音没变就直接返回，
   *省掉长输入的第二次完整解码。*/
  if (self->preedit_key_ == pinyin) {
    return self->preedit_buf_.empty() ? nullptr : self->preedit_buf_.c_str();
  }
  self->preedit_buf_.clear();
  if (!self->decoder_->preedit(pinyin, self->preedit_buf_)) return nullptr;
  return self->preedit_buf_.c_str();
}

void PinyinImeComponent::provider_learn(const char *pinyin, const char *word, void *user) {
  auto *self = static_cast<PinyinImeComponent *>(user);
  if (self == nullptr) return;
  /*M5：用户词学习。先留钩子。*/
  (void) pinyin;
  (void) word;
}

}  // namespace pinyin_ime
}  // namespace esphome
