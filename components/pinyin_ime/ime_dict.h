#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace esphome {
namespace pinyin_ime {

/**
 * LemonadeOS 拼音词库（dict.bin，格式 "LIMD"）的运行时视图。
 *
 * 整个文件读进 PSRAM 后原地访问，不做反序列化拷贝：各 section 的偏移存在头部，
 * 这里只记下指针。字节级规范见 docs/ime-pinyin-improvement.md §10，生成器是
 * tools/ime/ime_dict.py。
 *
 * 线程模型：LVGL 回调里调用，只在主线程；加载/释放在主线程或持有调用方保证的互斥下。
 */
class ImeDict {
 public:
  ImeDict() = default;
  ~ImeDict();

  ImeDict(const ImeDict &) = delete;
  ImeDict &operator=(const ImeDict &) = delete;

  /**
   * 把文件读进 PSRAM 并校验。失败返回 false 并把原因写进 error。
   * @param path       dict.bin 路径（由调用方给，组件里不写死）
   * @param error      失败原因（面向日志）
   * @param psram_cap  允许占用的 PSRAM 上限（字节），超过直接拒绝，不做部分加载
   */
  /** 装载词库。want_bigram=false 时只读 BIGRAM 之前的部分，省 100KB+ PSRAM；
   * 代价是少了词间二元加成，整句正确率下降几个点。 */
  bool load(const std::string &path, std::string &error, size_t psram_cap, bool want_bigram = true);

  /** 释放全部缓冲。可以重复调用。 */
  void unload();

  bool loaded() const { return blob_ != nullptr; }
  size_t size_bytes() const { return size_; }

  uint32_t word_count() const { return word_count_; }
  uint32_t key_count() const { return key_count_; }
  uint32_t char_count() const { return char_count_; }
  uint32_t bigram_count() const { return bigram_count_; }

  /** 第 wid 个词的字数（UTF-8 字符数）。wid 必须在 [0, word_count)。 */
  uint8_t word_char_count(uint32_t wid) const;

  /** 把第 wid 个词写成 UTF-8 到 out（容量 >= 64），返回写入的字节数。 */
  size_t word_text(uint32_t wid, char *out, size_t cap) const;

  /** 第 wid 个词的权重（Q4.4 定点的相对 log 概率，0 = 最高频）。 */
  int8_t word_weight(uint32_t wid) const;

  /**
   * 精确查找音节序列 key，把词 id 写进 out（按词频降序），最多 max 个。
   * @return 写入的个数
   */
  int lookup(const uint16_t *key, uint8_t key_len, uint32_t *out, int max) const;

  /** 二元词对加分（Q4.4 定点 nat），没有这一对返回 0。 */
  int8_t bigram(uint32_t prev, uint32_t next) const;

  /** POSTINGS 里第 k 个词（即某个键的第 k 个候选）的权重，给统计用。 */
  int8_t posting_weight(uint32_t k) const;

  /** 音节拼写表（供解码器建快查表）。 */
  uint16_t syllable_count() const { return syl_count_; }
  /** 第 i 个音节的拼写（ASCII，'\0' 结尾）和长度。 */
  const char *syllable(uint16_t i, uint8_t *len) const;

  /**
   * 遍历所有拼音键。解码器用它统计「某个音节在词首/词尾有多常用」，
   * 给首字母缩写展开排序。只遍历一次，装载阶段调用。
   * @param cb 回调：(音节序列, 音节数, 该键在 POSTINGS 里的起点, 词数, 用户数据)
   */
  using KeyVisitor = void (*)(const uint16_t *syl, uint8_t syl_len, uint32_t post_start, uint32_t post_count,
                              void *user);
  void for_each_key(KeyVisitor cb, void *user) const;

 private:
  bool parse_header_(std::string &error);
  void normalize_offsets_();

  uint8_t *blob_{nullptr};
  size_t size_{0};

  uint32_t flags_{0};
  uint32_t word_count_{0};
  uint32_t key_count_{0};
  uint32_t char_count_{0};
  uint32_t block_size_{32};
  uint32_t off_chars_{0}, off_syl_{0}, off_words_{0}, off_weights_{0};
  uint32_t off_keys_{0}, off_blocks_{0}, off_postings_{0}, off_bigram_{0};

  uint16_t syl_count_{0};
  uint8_t max_syl_len_{0};
  uint16_t page_size_{64};
  uint32_t page_count_{0};
  uint32_t postings_count_{0};
  uint32_t block_count_{0};
  uint32_t bigram_count_{0};
};

}  // namespace pinyin_ime
}  // namespace esphome
